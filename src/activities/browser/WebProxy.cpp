#include "WebProxy.h"

#include <Arduino.h>
#include <HalStorage.h>
#include <Logging.h>
#include <WiFi.h>
#include <esp_heap_caps.h>
#include <esp_mac.h>

#include <cstdio>
#include <cstring>

#include "WebForm.h"
#include "network/HttpDownloader.h"

namespace WebProxy {

namespace {
constexpr uint32_t HEALTH_TTL_MS = 60000;  // a healthy answer is trusted this long
constexpr uint32_t DOWN_TTL_MS = 15000;    // a failed probe / unreachable host is retried after this long
constexpr uint32_t HEALTH_TIMEOUT_MS = 1500;

bool g_loaded = false;
std::string g_address;
std::string g_token;
std::string g_name;  // paired name (line 3), "" = old-style /v1 proxy without pairing
std::string g_type;  // "ha" / "android" (line 4)
bool g_liteOff = false;  // line 5 "direct": paired, but pages are fetched directly
uint32_t g_ttlMs = HEALTH_TTL_MS;

bool g_checked = false;
bool g_healthy = false;
uint32_t g_checkedAt = 0;

std::string trim(const std::string& s) {
  size_t a = 0, b = s.size();
  while (a < b && static_cast<unsigned char>(s[a]) <= 0x20) a++;
  while (b > a && static_cast<unsigned char>(s[b - 1]) <= 0x20) b--;
  return s.substr(a, b - a);
}

void load() {
  if (g_loaded) return;
  g_loaded = true;
  g_address.clear();
  g_token.clear();
  g_name.clear();
  g_type.clear();
  g_liteOff = false;
  std::string text;
  if (!Storage.exists(CONFIG_PATH) || !Storage.readFileToString("WPX", CONFIG_PATH, 512, text)) return;
  // Lines: 1 host:port, 2 token, 3 paired name, 4 paired type.
  std::string mode;
  std::string* fields[5] = {&g_address, &g_token, &g_name, &g_type, &mode};
  size_t pos = 0;
  for (int i = 0; i < 5 && pos <= text.size(); i++) {
    const size_t nl = text.find('\n', pos);
    *fields[i] = trim(text.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos));
    if (nl == std::string::npos) break;
    pos = nl + 1;
  }
  g_liteOff = mode == "direct";
  LOG_INF("WEB", "proxy config: %s%s", g_address.empty() ? "(none)" : g_address.c_str(), g_token.empty() ? "" : " +token");
}

const std::string& readerId() {
  static std::string id;
  if (id.empty()) {
    uint8_t mac[6] = {};
    char buf[16];
    if (esp_read_mac(mac, ESP_MAC_WIFI_STA) == ESP_OK) {
      snprintf(buf, sizeof(buf), "%02x%02x%02x%02x%02x%02x", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
      id = buf;
    } else {
      id = "reader";
    }
  }
  return id;
}

void fillHeaders(HttpDownloader::FetchOptions& opt) {
  opt.headers.push_back({"X-Reader-Id", readerId()});
  if (!g_token.empty()) opt.headers.push_back({"X-Proxy-Token", g_token});
}

bool probe() {
  HttpDownloader::FetchOptions opt;
  int status = 0;
  opt.statusOut = &status;
  opt.timeoutMs = HEALTH_TIMEOUT_MS;
  opt.deliverErrorBodies = true;
  // The health probe never carries the token: whatever host answers must not learn it.
  opt.headers.push_back({"X-Reader-Id", readerId()});
  std::string body;
  const uint32_t t0 = millis();
  const bool ok = HttpDownloader::fetchUrl(
      baseUrl() + "/v1/health",
      [&](const uint8_t* d, size_t n) {
        if (body.size() + n > 1024) return false;
        body.append(reinterpret_cast<const char*>(d), n);
        return true;
      },
      opt);
  const bool healthy = ok && status == 200 && body.find("inkproxy") != std::string::npos;
  bool needsToken = false;
  if (healthy) {
    // Accept compact ("auth_required":true) and spaced ("auth_required": true) JSON.
    size_t k = body.find("\"auth_required\"");
    if (k != std::string::npos) {
      k += 15;
      while (k < body.size() && (body[k] == ' ' || body[k] == ':')) k++;
      needsToken = body.compare(k, 4, "true") == 0;
    }
  }
  if (needsToken && g_token.empty())
    LOG_ERR("WEB", "proxy needs a token (second line of %s)", CONFIG_PATH);
  LOG_INF("WEB", "proxy health %s: %s status %d in %lu ms", baseUrl().c_str(), healthy ? "up" : "DOWN", status,
          (unsigned long)(millis() - t0));
  return healthy;
}
}  // namespace

bool Body::append(const uint8_t* d, size_t n, size_t maxBytes) {
  if (len + n > maxBytes) return false;
  if (len + n + 1 > cap) {
    size_t ncap = cap ? cap * 2 : 32 * 1024;
    while (ncap < len + n + 1) ncap *= 2;
    auto* nb = static_cast<uint8_t*>(heap_caps_realloc(data, ncap, MALLOC_CAP_SPIRAM));
    if (!nb) return false;
    data = nb;
    cap = ncap;
  }
  memcpy(data + len, d, n);
  len += n;
  data[len] = 0;
  return true;
}

void Body::release() {
  if (data) heap_caps_free(data);
  data = nullptr;
  len = cap = 0;
}

bool configured() {
  load();
  return !g_address.empty();
}

std::string address() {
  load();
  return g_address;
}

std::string token() {
  load();
  return g_token;
}

bool setAddress(const std::string& text) {
  load();
  g_checked = false;
  g_healthy = false;
  std::string t = trim(text);
  if (t.empty()) {
    g_address.clear();
    g_token.clear();
    g_name.clear();
    g_type.clear();
    if (Storage.exists(CONFIG_PATH)) return Storage.remove(CONFIG_PATH);
    return true;
  }
  std::string addr = t, tok;
  const size_t sp = t.find_first_of(" \t");
  if (sp != std::string::npos) {
    addr = t.substr(0, sp);
    tok = trim(t.substr(sp + 1));
  }
  if (addr.rfind("http://", 0) == 0) addr.erase(0, 7);
  while (!addr.empty() && addr.back() == '/') addr.pop_back();
  if (addr.empty() || addr.find('/') != std::string::npos) return false;
  if (addr.find(':') == std::string::npos) addr += ":8099";
  return setPairing(addr, tok, "", "", false);
}

bool setPairing(const std::string& hostPort, const std::string& tok, const std::string& name,
                const std::string& type, const bool liteOff) {
  load();
  g_checked = false;
  g_healthy = false;
  std::string content = hostPort + "\n" + tok + "\n";
  if (!name.empty()) content += name + "\n" + type + "\n";
  if (!name.empty() && liteOff) content += "direct\n";
  Storage.mkdir("/.crosspoint");
  const bool ok = Storage.writeFile(CONFIG_PATH, String(content.c_str()));
  WebFormCodec::secureClear(content);
  if (!ok) return false;
  g_address = hostPort;
  g_token = tok;
  g_name = name;
  g_type = type;
  g_liteOff = liteOff;
  LOG_INF("WEB", "proxy paired: %s%s%s", hostPort.c_str(), tok.empty() ? "" : " +token",
          name.empty() ? "" : (" name " + name).c_str());
  return true;
}

void forget() { setAddress(""); }

std::string pairedName() {
  load();
  return g_name;
}

std::string pairedType() {
  load();
  return g_type;
}

bool isLite() {
  load();
  return !g_address.empty() && !g_name.empty() && !g_liteOff;
}

bool setLiteEnabled(const bool on) {
  load();
  if (g_address.empty() || g_name.empty()) return false;
  return setPairing(g_address, g_token, g_name, g_type, !on);
}

std::string baseUrl() {
  load();
  return g_address.empty() ? std::string() : "http://" + g_address;
}

bool available() {
  if (!configured()) return false;
  if (!g_name.empty()) return false;  // paired (new protocol) proxies do not speak /v1: ProxyClient handles them
  if (WiFi.status() != WL_CONNECTED) return false;
  const uint32_t now = millis();
  if (g_checked && now - g_checkedAt < g_ttlMs) return g_healthy;
  g_healthy = probe();
  g_ttlMs = g_healthy ? HEALTH_TTL_MS : DOWN_TTL_MS;
  g_checked = true;
  g_checkedAt = millis();
  return g_healthy;
}

void markDown() {
  g_checked = true;
  g_healthy = false;
  g_checkedAt = millis();
  g_ttlMs = DOWN_TTL_MS;
  LOG_INF("WEB", "proxy marked down for %u s", (unsigned)(DOWN_TTL_MS / 1000));
}

void resetHealth() { g_checked = false; }

std::string urlEncode(const std::string& s) {
  static const char hex[] = "0123456789ABCDEF";
  std::string out;
  out.reserve(s.size() + s.size() / 2);
  for (const char ch : s) {
    const unsigned char c = static_cast<unsigned char>(ch);
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '.' ||
        c == '_' || c == '~') {
      out += ch;
    } else {
      out += '%';
      out += hex[c >> 4];
      out += hex[c & 15];
    }
  }
  return out;
}

bool requestStream(const std::string& path, const std::function<bool()>& shouldAbort, const uint32_t timeoutMs,
                   const std::function<bool(const uint8_t*, size_t)>& onData, int& statusOut) {
  statusOut = 0;
  HttpDownloader::FetchOptions opt;
  opt.statusOut = &statusOut;
  opt.shouldAbort = shouldAbort;
  opt.timeoutMs = timeoutMs;
  opt.deliverErrorBodies = true;  // error answers carry a JSON reason
  fillHeaders(opt);
  const bool ok = HttpDownloader::fetchUrl(baseUrl() + path, onData, opt);
  return ok && statusOut > 0;
}

bool request(const std::string& path, const bool post, std::string& jsonBody, const std::function<bool()>& shouldAbort,
             const uint32_t timeoutMs, Body& out, int& statusOut, const size_t maxBytes) {
  statusOut = 0;
  HttpDownloader::FetchOptions opt;
  opt.statusOut = &statusOut;
  opt.shouldAbort = shouldAbort;
  opt.timeoutMs = timeoutMs;
  opt.deliverErrorBodies = true;
  fillHeaders(opt);
  if (post) {
    opt.method = "POST";
    opt.body = jsonBody;  // our copy is wiped by fetchUrl; the caller's below
    opt.contentType = "application/json";
  }
  bool tooBig = false;
  const bool ok = HttpDownloader::fetchUrl(
      baseUrl() + path,
      [&](const uint8_t* d, size_t n) {
        if (!out.append(d, n, maxBytes)) {
          tooBig = true;
          return false;
        }
        return true;
      },
      opt);
  if (post) {
    WebFormCodec::secureClear(opt.body);
    WebFormCodec::secureClear(jsonBody);
  }
  if (tooBig) {
    statusOut = 0;
    return false;
  }
  return ok && statusOut > 0;
}

}  // namespace WebProxy

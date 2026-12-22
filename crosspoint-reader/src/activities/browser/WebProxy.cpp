#include "WebProxy.h"

#include <Arduino.h>
#include <HalStorage.h>
#include <Logging.h>
#include <WiFi.h>
#include <esp_heap_caps.h>
#include <esp_mac.h>

#include <cstdio>
#include <cstring>
#include <vector>

#include "WebForm.h"
#include "network/HttpDownloader.h"

namespace WebProxy {

namespace {
constexpr uint32_t HEALTH_TTL_MS = 60000;  // a healthy answer is trusted this long
constexpr uint32_t DOWN_TTL_MS = 15000;    // a failed probe / unreachable host is retried after this long
constexpr uint32_t HEALTH_TIMEOUT_MS = 1500;

struct Helper {
  std::string address;
  std::string token;
  std::string name;  // "" = old-style /v1 proxy
  std::string type;  // "android" / "ha"
  int slot = 0;      // which config file
};

bool g_loaded = false;
std::vector<Helper> g_helpers;
int g_selected = 0;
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

const char* slotPath(const int slot) { return slot == 0 ? CONFIG_PATH : CONFIG_PATH_2; }

int indexOf(const std::string& type) {
  for (size_t i = 0; i < g_helpers.size(); i++)
    if (g_helpers[i].type == type) return static_cast<int>(i);
  return -1;
}

void load() {
  if (g_loaded) return;
  g_loaded = true;
  g_helpers.clear();
  for (int slot = 0; slot < MAX_HELPERS; slot++) {
    std::string text;
    if (!Storage.exists(slotPath(slot)) || !Storage.readFileToString("WPX", slotPath(slot), 512, text)) continue;
    Helper h;
    h.slot = slot;
    std::string* fields[4] = {&h.address, &h.token, &h.name, &h.type};
    size_t pos = 0;
    for (int i = 0; i < 4 && pos <= text.size(); i++) {
      const size_t nl = text.find('\n', pos);
      *fields[i] = trim(text.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos));
      if (nl == std::string::npos) break;
      pos = nl + 1;
    }
    WebFormCodec::secureClear(text);
    if (h.name.empty()) h.type.clear();
    if (h.address.empty() || indexOf(h.type) >= 0) continue;
    LOG_INF("WEB", "helper config %d: %s %s%s", slot + 1, h.address.c_str(), h.type.empty() ? "/v1" : h.type.c_str(),
            h.token.empty() ? "" : " +token");
    g_helpers.push_back(std::move(h));
  }
}

const Helper* at(const int i) {
  load();
  return i >= 0 && i < static_cast<int>(g_helpers.size()) ? &g_helpers[i] : nullptr;
}

const Helper& current() {
  static const Helper none;
  const Helper* h = at(g_selected);
  return h ? *h : none;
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
  if (!current().token.empty()) opt.headers.push_back({"X-Proxy-Token", current().token});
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
  if (needsToken && current().token.empty()) LOG_ERR("WEB", "proxy needs a token (second line of its config file)");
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

int helperCount() {
  load();
  return static_cast<int>(g_helpers.size());
}

int helperIndexOf(const std::string& type) {
  load();
  return indexOf(type);
}

std::string helperName(const int i) { return at(i) ? at(i)->name : std::string(); }
std::string helperType(const int i) { return at(i) ? at(i)->type : std::string(); }
std::string helperAddress(const int i) { return at(i) ? at(i)->address : std::string(); }
bool helperHasToken(const int i) { return at(i) && !at(i)->token.empty(); }

void select(const int i) {
  if (!at(i) || i == g_selected) return;
  g_selected = i;
  g_checked = false;
}

int selected() { return at(g_selected) ? g_selected : -1; }

bool forgetHelper(const int i) {
  if (!at(i)) return false;
  const char* path = slotPath(g_helpers[i].slot);
  if (Storage.exists(path) && !Storage.remove(path)) return false;
  WebFormCodec::secureClear(g_helpers[i].token);
  g_helpers.erase(g_helpers.begin() + i);
  if (g_selected == i)
    g_selected = 0;
  else if (g_selected > i)
    g_selected--;
  g_checked = false;
  return true;
}

bool configured() { return helperCount() > 0; }

std::string address() { return current().address; }

std::string token() { return current().token; }

bool setAddress(const std::string& text) {
  const std::string t = trim(text);
  if (t.empty()) return selected() < 0 || forgetHelper(selected());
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
  return setPairing(addr, tok, "", "");
}

bool setPairing(const std::string& hostPort, const std::string& tok, const std::string& name,
                const std::string& type) {
  load();
  if (hostPort.empty()) return false;
  Helper h;
  h.address = hostPort;
  h.token = tok;
  h.name = name;
  if (!name.empty()) h.type = type;  // no name = old-style proxy, stored without a type
  int i = indexOf(h.type);
  if (i < 0 && g_helpers.size() >= static_cast<size_t>(MAX_HELPERS)) i = indexOf("");  // an old-style one makes room
  if (i < 0 && g_helpers.size() >= static_cast<size_t>(MAX_HELPERS)) return false;
  if (i >= 0)
    h.slot = g_helpers[i].slot;
  else
    h.slot = !g_helpers.empty() && g_helpers[0].slot == 0 ? 1 : 0;

  std::string content = h.address + "\n" + h.token + "\n";
  if (!h.name.empty()) content += h.name + "\n" + h.type + "\n";
  Storage.mkdir("/.crosspoint");
  const bool ok = Storage.writeFile(slotPath(h.slot), String(content.c_str()));
  WebFormCodec::secureClear(content);
  if (!ok) return false;
  LOG_INF("WEB", "helper stored: %s %s%s", h.address.c_str(), h.type.empty() ? "/v1" : h.type.c_str(),
          h.token.empty() ? "" : " +token");
  if (i >= 0) {
    WebFormCodec::secureClear(g_helpers[i].token);
    g_helpers[i] = std::move(h);
  } else {
    g_helpers.push_back(std::move(h));
    i = static_cast<int>(g_helpers.size()) - 1;
  }
  g_selected = i;
  g_checked = false;
  return true;
}

void forget() { forgetHelper(selected()); }

std::string pairedName() { return current().name; }

std::string pairedType() { return current().type; }

bool isLite() { return !current().name.empty(); }

std::string baseUrl() { return current().address.empty() ? std::string() : "http://" + current().address; }

bool available() {
  if (!configured()) return false;
  if (isLite()) return false;  // paired (new protocol) proxies do not speak /v1: ProxyClient handles them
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

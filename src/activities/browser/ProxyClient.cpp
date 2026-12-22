#include "ProxyClient.h"

#include <ArduinoJson.h>
#include <Arduino.h>
#include <HalStorage.h>
#include <Logging.h>
#include <WiFi.h>

#include "WebForm.h"
#include "WebProxy.h"
#include "network/HttpDownloader.h"

namespace ProxyClient {

namespace {
constexpr uint32_t kVerifyTtlMs = 5 * 60 * 1000;  // /info is repeated after this much idle time
constexpr uint32_t kReachTtlMs = 60 * 1000;       // a recent successful answer skips the TCP pre-check
constexpr size_t kMaxJson = 2048;

bool g_verified = false;
uint32_t g_verifiedAt = 0;
uint32_t g_lastOkAt = 0;
bool g_down = false;
uint32_t g_downAt = 0;

bool splitHostPort(const std::string& hp, std::string& host, uint16_t& port) {
  const size_t c = hp.rfind(':');
  host = c == std::string::npos ? hp : hp.substr(0, c);
  const long p = c == std::string::npos ? 80 : atol(hp.c_str() + c + 1);
  if (host.empty() || p <= 0 || p > 65535) return false;
  port = static_cast<uint16_t>(p);
  return true;
}

std::string pct(const std::string& s) { return WebProxy::urlEncode(s); }

// Message from a JSON error body {"error":"..."} (or "message"), else "HTTP <status>".
std::string errorText(const std::string& body, int status) {
  JsonDocument doc;
  if (!body.empty() && !deserializeJson(doc, body)) {
    const char* e = doc["error"] | doc["message"] | "";
    if (e[0]) return std::string(e).substr(0, 120);
  }
  return "proxy answered HTTP " + std::to_string(status);
}

void markDownNow() {
  g_down = true;
  g_downAt = millis();
  g_verified = false;
  LOG_INF("PXC", "host unreachable: down for %u s", (unsigned)(kDownMs / 1000));
}

// Pre-check before anything is sent: skipped while a recent answer proves the host is up.
Status ensureReachable(const std::string& hostPort, std::string& error) {
  const uint32_t now = millis();
  if (g_down && now - g_downAt < kDownMs) {
    error = "Proxy not reachable (retrying in a few seconds)";
    return Status::Unreachable;
  }
  g_down = false;
  if (g_lastOkAt != 0 && now - g_lastOkAt < kReachTtlMs) return Status::Ok;
  if (!tcpReachable(hostPort)) {
    markDownNow();
    error = "Proxy not reachable: " + hostPort;
    return Status::Unreachable;
  }
  return Status::Ok;
}

// GET /info and compare with the stored pairing. The token is not involved.
Status ensureVerified(const std::string& hostPort, std::string& error) {
  const uint32_t now = millis();
  if (g_verified && now - g_verifiedAt < kVerifyTtlMs) return Status::Ok;
  Info info;
  if (!fetchInfo(hostPort, info, error)) {  // fetchInfo retries a lost first request itself
    g_verified = false;
    return Status::Failed;
  }
  if (info.name != WebProxy::pairedName() || info.type != WebProxy::pairedType()) {
    error = "Another device answers at " + hostPort + " (" + info.name + "). Pair again.";
    LOG_ERR("PXC", "pairing mismatch: got %s/%s", info.name.c_str(), info.type.c_str());
    g_verified = false;
    return Status::Mismatch;
  }
  g_verified = true;
  g_verifiedAt = millis();
  return Status::Ok;
}

// Streams one authenticated GET to onData. Returns the status mapping; `status` is the HTTP status (0 = none).
bool authGet(const std::string& pathAndQuery, uint32_t timeoutMs, const std::function<bool()>& shouldAbort,
             const std::function<bool(const uint8_t*, size_t)>& onData, int& status) {
  status = 0;
  HttpDownloader::FetchOptions opt;
  opt.statusOut = &status;
  opt.shouldAbort = shouldAbort;
  opt.timeoutMs = timeoutMs;
  opt.maxRedirects = 0;
  opt.deliverErrorBodies = true;
  if (!WebProxy::token().empty()) opt.headers.push_back({"X-Token", WebProxy::token()});
  const bool ok = HttpDownloader::fetchUrl(WebProxy::baseUrl() + pathAndQuery, onData, opt);
  return ok && status > 0;
}
}  // namespace

bool tcpReachable(const std::string& hostPort) {
  if (WiFi.status() != WL_CONNECTED) return false;
  std::string host;
  uint16_t port = 0;
  if (!splitHostPort(hostPort, host, port)) return false;
  IPAddress ip;
  if (!ip.fromString(host.c_str())) {
    if (!WiFi.hostByName(host.c_str(), ip)) return false;
  }
  // The Wi-Fi link drops some first packets (seen on the S31 after joining and after idle): try twice.
  for (int attempt = 0; attempt < 2; attempt++) {
    WiFiClient c;
    const bool ok = c.connect(ip, port, 3000);
    c.stop();
    if (ok) return true;
    delay(150);
  }
  return false;
}

namespace {
std::function<void(const std::string&)> g_progress;
}  // namespace

void setProgressHandler(std::function<void(const std::string&)> handler) { g_progress = std::move(handler); }

bool fetchInfo(const std::string& hostPort, Info& out, std::string& error) {
  std::string body;
  int status = 0;
  bool ok = false;
  // The first request after joining Wi-Fi or after idle is often lost: up to 3 attempts with backoff
  // (0.5 s, then 1 s), only when the proxy gave no answer at all (a real HTTP error is not retried).
  for (int attempt = 0; attempt < 3; attempt++) {
    if (attempt > 0) {
      LOG_INF("PXC", "no answer to /info, retry %d of 2", attempt);
      if (g_progress) g_progress("Proxy: no answer, attempt " + std::to_string(attempt + 1) + " of 3");
      delay(500u << (attempt - 1));
    }
    body.clear();
    status = 0;
    HttpDownloader::FetchOptions opt;  // no token header on purpose
    opt.statusOut = &status;
    opt.timeoutMs = 6000;
    opt.maxRedirects = 0;
    opt.deliverErrorBodies = true;
    ok = HttpDownloader::fetchUrl(
        "http://" + hostPort + "/info",
        [&](const uint8_t* d, size_t n) {
          if (body.size() + n > kMaxJson) return false;
          body.append(reinterpret_cast<const char*>(d), n);
          return true;
        },
        opt);
    if (status != 0) break;  // the proxy answered (200 or an error): do not retry
  }
  if (!ok || status != 200) {
    error = status ? errorText(body, status) : "No answer after 3 attempts";
    return false;
  }
  JsonDocument doc;
  if (deserializeJson(doc, body)) {
    error = "Proxy /info answer unreadable";
    return false;
  }
  out.name = doc["name"] | "";
  out.type = doc["type"] | "";
  out.version = doc["version"] | "";
  out.haReady = doc["ha_ready"] | true;
  out.auth = doc["auth"] | true;
  if (out.name.empty() || out.type.empty()) {
    error = "This is not an e-ink proxy";
    return false;
  }
  return true;
}

bool checkToken(const std::string& hostPort, const std::string& token, std::string& error) {
  std::string body;
  int status = 0;
  HttpDownloader::FetchOptions opt;
  opt.statusOut = &status;
  opt.timeoutMs = 4000;
  opt.maxRedirects = 0;
  opt.deliverErrorBodies = true;
  opt.headers.push_back({"X-Token", token});
  // Empty url: a proxy with the right token answers 400, a wrong token 401/403 (no page is fetched).
  const bool ok = HttpDownloader::fetchUrl(
      "http://" + hostPort + "/lite?url=&w=" + std::to_string(kLiteWidth),
      [&](const uint8_t* d, size_t n) {
        if (body.size() + n > kMaxJson) return true;  // keep draining
        body.append(reinterpret_cast<const char*>(d), n);
        return true;
      },
      opt);
  if (!ok || status == 0) {
    error = "No answer from the proxy";
    return false;
  }
  if (status == 401 || status == 403) {
    error = "Wrong token";
    return false;
  }
  return true;
}

Status fetchLite(const std::string& url, const std::function<bool()>& shouldAbort, std::string& error) {
  error.clear();
  if (!WebProxy::isLite()) {
    error = "No proxy paired";
    return Status::NotPaired;
  }
  const std::string hostPort = WebProxy::address();
  Status s = ensureReachable(hostPort, error);
  if (s != Status::Ok) return s;
  s = ensureVerified(hostPort, error);
  if (s != Status::Ok) return s;  // token not sent

  Storage.mkdir("/.crosspoint");
  Storage.remove(kLiteTmpPath);
  HalFile file;
  if (!Storage.openFileForWrite("PXC", kLiteTmpPath, file)) {
    error = "Cannot write the SD card";
    return Status::Failed;
  }
  bool writeFailed = false;
  size_t total = 0;
  int status = 0;
  const bool answered = authGet(
      "/lite?url=" + pct(url) + "&w=" + std::to_string(kLiteWidth), 30000, shouldAbort,
      [&](const uint8_t* d, size_t n) {
        if (file.write(d, n) != n) {
          writeFailed = true;
          return false;
        }
        total += n;
        return true;
      },
      status);
  file.close();
  if (shouldAbort && shouldAbort()) {
    Storage.remove(kLiteTmpPath);
    error = "cancelled";
    return Status::Cancelled;
  }
  if (writeFailed) {
    Storage.remove(kLiteTmpPath);
    error = "SD card write failed";
    return Status::Failed;
  }
  if (!answered) {
    Storage.remove(kLiteTmpPath);
    // We connected a moment ago, so this is a timeout / broken stream, not a dead host: not marked down.
    g_verified = false;  // check /info again next time
    error = "The proxy did not answer in time";
    return Status::Failed;
  }
  g_lastOkAt = millis();
  if (status != 200) {
    std::string body;
    Storage.readFileToString("PXC", kLiteTmpPath, kMaxJson, body);
    Storage.remove(kLiteTmpPath);
    error = errorText(body, status);
    if (status == 401 || status == 403) error = "Wrong or expired token. Pair again (>> Proxy).";
    LOG_INF("PXC", "lite HTTP %d: %s", status, error.c_str());
    return Status::Rejected;
  }
  LOG_INF("PXC", "lite ok: %u B to SD", (unsigned)total);
  return Status::Ok;
}

Status fetchImage(const std::string& imageUrl, const int width, const std::function<bool()>& shouldAbort,
                  const std::function<bool(const uint8_t*, size_t)>& onData, std::string& error) {
  error.clear();
  if (!WebProxy::isLite()) {
    error = "No proxy paired";
    return Status::NotPaired;
  }
  const std::string hostPort = WebProxy::address();
  Status s = ensureReachable(hostPort, error);
  if (s != Status::Ok) return s;
  s = ensureVerified(hostPort, error);
  if (s != Status::Ok) return s;
  // A rewritten address already is "http://host:port/img?..."; take its path and query (the token header
  // is sent in any case, and only to the paired host).
  std::string path;
  const std::string base = WebProxy::baseUrl();
  if (imageUrl.rfind(base + "/img?", 0) == 0) {
    path = imageUrl.substr(base.size());
  } else if (imageUrl.rfind("/img?", 0) == 0) {
    path = imageUrl;
  } else {
    path = "/img?u=" + pct(imageUrl) + "&w=" + std::to_string(width);
  }
  std::string body;
  int status = 0;
  const bool answered = authGet(
      path, 30000, shouldAbort,
      [&](const uint8_t* d, size_t n) {
        if (status != 0 && status != 200) return true;  // never true while streaming; kept for safety
        return onData(d, n);
      },
      status);
  if (shouldAbort && shouldAbort()) {
    error = "cancelled";
    return Status::Cancelled;
  }
  if (!answered) {
    error = "The proxy did not answer in time";
    return Status::Failed;
  }
  g_lastOkAt = millis();
  if (status != 200) {
    error = "proxy answered HTTP " + std::to_string(status);
    return Status::Rejected;
  }
  return Status::Ok;
}

std::string modeLabel() {
  if (!WebProxy::isLite()) return "";
  return "Lite (" + WebProxy::pairedName() + ")";
}

void reset() {
  g_verified = false;
  g_down = false;
  g_lastOkAt = 0;
}

}  // namespace ProxyClient

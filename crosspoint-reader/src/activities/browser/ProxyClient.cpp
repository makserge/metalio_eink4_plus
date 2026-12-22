#include "ProxyClient.h"

#include <ArduinoJson.h>
#include <Arduino.h>
#include <HalStorage.h>
#include <Logging.h>
#include <WiFi.h>

#include <cstdlib>
#include <cstring>

#include "ProxyDiscovery.h"
#include "WebProxy.h"
#include "network/HttpDownloader.h"

namespace ProxyClient {

namespace {
constexpr uint32_t kVerifyTtlMs = 5 * 60 * 1000;  // /info is repeated after this much idle time
constexpr uint32_t kReachTtlMs = 10 * 1000;       // a recent successful answer skips the TCP pre-check
constexpr uint32_t kPageTimeoutMs = 30000;        // the helpers answer within about 25 s
constexpr size_t kMaxJson = 2048;
constexpr uint32_t kSearchTtlMs = 30 * 1000;  // one browse serves both helpers
constexpr uint32_t kSearchAgainMs = 5 * 60 * 1000;  // per helper: one that is just off must not cost a browse each time
constexpr uint32_t kSearchWaitMs = 6000;      // a browse takes about 3 s

using AbortFn = std::function<bool()>;

// State per stored helper; it belongs to one address + name and starts empty when another helper takes the index.
struct Health {
  std::string key;
  bool verified = false;
  bool down = false;    // last contact failed
  bool hasOk = false;
  bool authFailed = false;  // the last answer to the stored code was 401
  bool mismatch = false;    // another device answered /info
  bool searched = false;    // its new address was looked for at searchedAt
  uint32_t searchedAt = 0;
  uint32_t verifiedAt = 0;
  uint32_t downAt = 0;
  uint32_t lastOkAt = 0;
};
Health g_health[WebProxy::MAX_HELPERS];

std::function<void(const std::string&)> g_progress;
bool g_searched = false;
uint32_t g_searchedAt = 0;

Health& healthOf(const int helper) {
  Health& h = g_health[helper];
  const std::string key = WebProxy::helperAddress(helper) + "|" + WebProxy::helperName(helper);
  if (h.key != key) {
    h = Health{};
    h.key = key;
  }
  return h;
}

bool aborted(const AbortFn& shouldAbort) { return shouldAbort && shouldAbort(); }

// delay() in short steps. False when cancelled.
bool waitMs(uint32_t ms, const AbortFn& shouldAbort) {
  const uint32_t t0 = millis();
  while (millis() - t0 < ms) {
    if (aborted(shouldAbort)) return false;
    delay(50);
  }
  return true;
}

// Remembers a cancel: the caller's function may report the touch only once.
struct AbortLatch {
  const AbortFn& fn;
  bool hit = false;
  bool operator()() {
    if (!hit && fn && fn()) hit = true;
    return hit;
  }
};

bool splitHostPort(const std::string& hp, std::string& host, uint16_t& port) {
  const size_t c = hp.rfind(':');
  host = c == std::string::npos ? hp : hp.substr(0, c);
  const long p = c == std::string::npos ? 80 : atol(hp.c_str() + c + 1);
  if (host.empty() || p <= 0 || p > 65535) return false;
  port = static_cast<uint16_t>(p);
  return true;
}

// Message from a JSON error body {"error":"..."} (or "message"), else "HTTP <status>".
std::string errorText(const std::string& body, int status) {
  JsonDocument doc;
  if (!body.empty() && !deserializeJson(doc, body)) {
    const char* e = doc["error"] | doc["message"] | "";
    if (e[0]) return std::string(e).substr(0, 120);
  }
  return "HTTP " + std::to_string(status);
}

void markDown(const int helper) {
  Health& h = healthOf(helper);
  h.down = true;
  h.downAt = millis();
  h.verified = false;
  h.hasOk = false;
  LOG_INF("PXC", "helper %s is down for %u s", WebProxy::helperType(helper).c_str(), (unsigned)(kDownMs / 1000));
}

void markOk(const int helper) {
  Health& h = healthOf(helper);
  h.down = false;
  h.hasOk = true;
  h.lastOkAt = millis();
}

// Browses the network unless that was done a moment ago. False: no result to read (cancelled, no memory).
bool searchHelpers(const AbortFn& shouldAbort) {
  if (g_searched && millis() - g_searchedAt < kSearchTtlMs) return ProxyDiscovery::state() == ProxyDiscovery::State::Done;
  if (!ProxyDiscovery::start() && ProxyDiscovery::state() != ProxyDiscovery::State::Running) return false;
  const uint32_t t0 = millis();
  while (ProxyDiscovery::state() == ProxyDiscovery::State::Running) {
    if (millis() - t0 >= kSearchWaitMs || !waitMs(50, shouldAbort)) return false;
  }
  g_searched = true;
  g_searchedAt = millis();
  return true;
}

// The router can give a helper a new address. It is followed when exactly one helper of its type is found and /info
// there names the stored helper. Only without a code: anyone on the network can announce a name and type, so a code is
// never sent to a new address unasked. A typed host name is kept. True: the new address is stored and verified.
bool relocate(const int helper, const AbortFn& shouldAbort) {
  const std::string oldAddress = WebProxy::helperAddress(helper);
  const std::string name = WebProxy::helperName(helper);
  const std::string type = WebProxy::helperType(helper);
  std::string host;
  uint16_t port = 0;
  IPAddress ip;
  if (name.empty() || WebProxy::helperHasToken(helper) || !splitHostPort(oldAddress, host, port) ||
      !ip.fromString(host.c_str()))
    return false;
  Health& before = healthOf(helper);
  if (before.searched && millis() - before.searchedAt < kSearchAgainMs) return false;
  if (!searchHelpers(shouldAbort)) return false;  // cancelled: may be tried again at once
  before.searched = true;
  before.searchedAt = millis();

  ProxyDiscovery::Found found[ProxyDiscovery::kMaxResults];
  const int count = ProxyDiscovery::results(found, ProxyDiscovery::kMaxResults);
  std::string address;
  for (int i = 0; i < count; i++) {
    if (type != found[i].type) continue;
    if (!address.empty()) return false;  // two of a kind: the user chooses
    address = std::string(found[i].host) + ":" + std::to_string(found[i].port);
  }
  if (address.empty() || address == oldAddress) return false;

  Info info;
  std::string error;
  if (!fetchInfo(address, info, error, shouldAbort)) {
    if (aborted(shouldAbort)) before.searched = false;  // cancelled: may be tried again at once
    return false;
  }
  if (info.name != name || info.type != type || info.auth) return false;
  if (!WebProxy::setPairing(address, "", name, type)) return false;
  LOG_INF("PXC", "helper %s moved: %s -> %s", type.c_str(), oldAddress.c_str(), address.c_str());
  Health& h = healthOf(helper);  // a new address: starts empty
  h.verified = true;
  h.verifiedAt = millis();
  markOk(helper);
  return true;
}

// Reachable (skipped while a recent answer proves it) and really the stored helper (GET /info). The token is not
// involved.
Status ensureReady(const int helper, const AbortFn& shouldAbort, std::string& error) {
  Health& h = healthOf(helper);
  const std::string hostPort = WebProxy::helperAddress(helper);
  uint32_t now = millis();
  if (h.down && now - h.downAt < kDownMs) {
    error = "helper is down";
    return Status::Unreachable;
  }
  if (!h.hasOk || now - h.lastOkAt >= kReachTtlMs) {
    if (!tcpReachable(hostPort, shouldAbort)) {
      if (aborted(shouldAbort)) return Status::Cancelled;
      if (WiFi.status() == WL_CONNECTED) {  // no Wi-Fi says nothing about the helper
        markDown(helper);
        if (relocate(helper, shouldAbort)) return Status::Ok;
        if (aborted(shouldAbort)) return Status::Cancelled;
      }
      error = "helper not reachable: " + hostPort;
      return Status::Unreachable;
    }
  }
  now = millis();
  if (h.verified && now - h.verifiedAt < kVerifyTtlMs) return Status::Ok;
  h.verified = false;
  Info info;
  if (!fetchInfo(hostPort, info, error, shouldAbort)) {
    if (aborted(shouldAbort)) return Status::Cancelled;
    markDown(helper);
    if (relocate(helper, shouldAbort)) return Status::Ok;
    return aborted(shouldAbort) ? Status::Cancelled : Status::Unreachable;
  }
  if (info.name != WebProxy::helperName(helper) || info.type != WebProxy::helperType(helper)) {
    LOG_ERR("PXC", "another device answers: got %s/%s", info.name.c_str(), info.type.c_str());
    error = "another device answers at " + hostPort;
    h.mismatch = true;
    if (relocate(helper, shouldAbort)) return Status::Ok;
    if (aborted(shouldAbort)) return Status::Cancelled;
    return Status::Mismatch;
  }
  h.verified = true;
  h.verifiedAt = millis();
  h.mismatch = false;
  markOk(helper);
  return Status::Ok;
}

// One GET to the selected helper with its token. True when a complete answer arrived (an error status is enough). The body of an error answer
// reaches onData only with errorBodies.
bool authGet(const std::string& pathAndQuery, const AbortFn& shouldAbort,
             const std::function<bool(const uint8_t*, size_t)>& onData, const bool errorBodies, int& status,
             std::string* liteHeader = nullptr) {
  status = 0;
  bool complete = false;
  HttpDownloader::FetchOptions opt;
  opt.statusOut = &status;
  opt.completeOut = &complete;
  opt.shouldAbort = shouldAbort;
  opt.timeoutMs = kPageTimeoutMs;
  opt.maxRedirects = 0;
  opt.deliverErrorBodies = errorBodies;
  opt.responseHeaderName = "X-Lite";
  opt.responseHeaderOut = liteHeader;
  const std::string token = WebProxy::token();
  if (!token.empty()) opt.headers.push_back({"X-Token", token});
  const bool ok = HttpDownloader::fetchUrl(WebProxy::baseUrl() + pathAndQuery, onData, opt);
  if (status == 200 || status == 401) healthOf(WebProxy::selected()).authFailed = status == 401;
  return status == 200 ? ok && complete : status > 0;
}

Status statusOf(const int http) {
  if (http == 200) return Status::Ok;
  if (http == 401) return Status::AuthFailed;
  if (http == 400 || http == 403) return Status::Refused;
  return Status::Rejected;
}

// "chars=1200;forms=1;challenge=0"
void parseLiteHeader(const std::string& v, LiteResult& out) {
  const auto num = [&v](const char* key, const int fallback) {
    const size_t p = v.find(key);
    return p == std::string::npos ? fallback : atoi(v.c_str() + p + strlen(key));
  };
  out.chars = num("chars=", -1);
  out.forms = num("forms=", 0);
  out.challenge = num("challenge=", 0) == 1;
}

// GET /lite of the selected helper into kLiteTmpPath.
Status fetchLite(const int helper, const std::string& url, const AbortFn& shouldAbort, std::string& error,
                 LiteResult& out) {
  const Status ready = ensureReady(helper, shouldAbort, error);
  if (ready != Status::Ok) return ready;

  Storage.mkdir("/.crosspoint");
  Storage.remove(kLiteTmpPath);
  HalFile file;
  if (!Storage.openFileForWrite("PXC", kLiteTmpPath, file)) {
    error = "cannot write the SD card";
    return Status::Failed;
  }
  bool writeFailed = false;
  size_t total = 0;
  int http = 0;
  std::string header;
  const bool answered = authGet(
      "/lite?url=" + WebProxy::urlEncode(url) + "&w=" + std::to_string(kLiteWidth), shouldAbort,
      [&](const uint8_t* d, size_t n) {
        if (file.write(d, n) != n) {
          writeFailed = true;
          return false;
        }
        total += n;
        return true;
      },
      true, http, &header);
  file.close();
  Status result = Status::Ok;
  if (aborted(shouldAbort)) {
    result = Status::Cancelled;
  } else if (writeFailed) {
    error = "SD card write failed";
    result = Status::Failed;
  } else if (!answered) {
    // We connected a moment ago, so this is a timeout / broken stream, not a dead host: not marked down.
    healthOf(helper).verified = false;  // check /info again next time
    healthOf(helper).hasOk = false;
    error = "no answer in time";
    result = Status::Failed;
  } else {
    markOk(helper);
    result = statusOf(http);
    if (result != Status::Ok) {
      std::string body;
      Storage.readFileToString("PXC", kLiteTmpPath, kMaxJson, body);
      error = errorText(body, http);
    }
  }
  if (result != Status::Ok) {
    Storage.remove(kLiteTmpPath);
    return result;
  }
  parseLiteHeader(header, out);
  LOG_INF("PXC", "lite ok: %u B to SD, chars %d, forms %d, challenge %d", (unsigned)total, out.chars, out.forms,
          (int)out.challenge);
  return Status::Ok;
}
}  // namespace

bool tcpReachable(const std::string& hostPort, const std::function<bool()>& shouldAbort) {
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
    if (aborted(shouldAbort) || (attempt > 0 && !waitMs(150, shouldAbort))) return false;
    WiFiClient c;
    const bool ok = c.connect(ip, port, kProbeTimeoutMs);
    c.stop();
    if (ok) return true;
  }
  return false;
}

void setProgressHandler(std::function<void(const std::string&)> handler) { g_progress = std::move(handler); }

bool fetchInfo(const std::string& hostPort, Info& out, std::string& error, const std::function<bool()>& shouldAbort) {
  std::string body;
  int status = 0;
  bool ok = false;
  // The first request after joining Wi-Fi or after idle is often lost: a second attempt, only when there was no answer
  // at all (a real HTTP error is not repeated).
  for (int attempt = 0; attempt < 2; attempt++) {
    if (attempt > 0) {
      LOG_INF("PXC", "no answer to /info, trying again");
      if (g_progress) g_progress("No answer yet, trying again");
      if (!waitMs(300, shouldAbort)) break;
    }
    body.clear();
    status = 0;
    HttpDownloader::FetchOptions opt;  // no token header on purpose
    opt.statusOut = &status;
    opt.shouldAbort = shouldAbort;
    opt.timeoutMs = kInfoTimeoutMs;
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
    if (status != 0) break;  // the helper answered (200 or an error)
  }
  if (status == 0) {
    error = "No answer.";
    return false;
  }
  JsonDocument doc;
  if (ok && status == 200 && !deserializeJson(doc, body)) {
    out.name = doc["name"] | "";
    out.type = doc["type"] | "";
    out.version = doc["version"] | "";
    out.haReady = doc["ha_ready"] | true;
    out.auth = doc["auth"] | true;
    if (!out.name.empty() && !out.type.empty()) return true;
  }
  LOG_INF("PXC", "/info of %s: status %d, not a helper", hostPort.c_str(), status);
  error = "There is no helper at this address.";
  return false;
}

bool checkToken(const std::string& hostPort, const std::string& token, std::string& error) {
  int status = 0;
  HttpDownloader::FetchOptions opt;
  opt.statusOut = &status;
  opt.timeoutMs = 4000;
  opt.maxRedirects = 0;
  opt.headers.push_back({"X-Token", token});
  // Empty url: a helper answers 400 to the right token and 401 to a wrong one (no page is fetched).
  HttpDownloader::fetchUrl(
      "http://" + hostPort + "/lite?url=&w=" + std::to_string(kLiteWidth),
      [](const uint8_t*, size_t) { return true; }, opt);
  if (status == 0) {
    error = "No answer.";
    return false;
  }
  if (status == 401) {
    error = "That code did not match.";
    return false;
  }
  return true;
}

Status fetchLiteAny(const std::string& url, const std::function<bool()>& shouldAbort, std::string& error,
                    LiteResult& out) {
  out = LiteResult{};
  error = "no helper stored";
  const int before = WebProxy::selected();
  AbortLatch latch{shouldAbort};
  const AbortFn abort = [&latch] { return latch(); };
  Status last = Status::NotPaired;
  bool authFailed = false;
  static const char* const kOrder[] = {"ha", "android"};
  for (const char* type : kOrder) {
    const int i = WebProxy::helperIndexOf(type);
    if (i < 0) continue;
    WebProxy::select(i);
    last = fetchLite(i, url, abort, error, out);
    if (last == Status::Ok) {
      out.helper = i;
      return last;
    }
    if (last == Status::Cancelled) error = "cancelled";
    LOG_INF("PXC", "helper %s: %s", type, error.c_str());
    if (last == Status::Cancelled || last == Status::Refused) break;
    if (last == Status::AuthFailed) authFailed = true;
  }
  WebProxy::select(before);
  if (authFailed && last != Status::Cancelled) return Status::AuthFailed;
  return last;
}

Status acquire(const int helper, const std::function<bool()>& shouldAbort, std::string& error) {
  error = "no helper stored";
  AbortLatch latch{shouldAbort};
  const AbortFn abort = [&latch] { return latch(); };
  const int count = WebProxy::helperCount();
  if (helper >= count) return Status::NotPaired;
  const int first = helper >= 0 ? helper : WebProxy::selected();
  Status last = Status::NotPaired;
  for (int k = 0; k < (helper >= 0 ? 1 : count); k++) {
    const int i = (first + k) % count;
    if (WebProxy::helperName(i).empty()) continue;  // an old-style proxy cannot do this
    const Status s = ensureReady(i, abort, error);
    if (s == Status::Ok) WebProxy::select(i);
    if (s == Status::Ok || s == Status::Cancelled) return s;
    last = s;
  }
  return last;
}

bool isDown(const int helper) { return helper >= 0 && helper < WebProxy::helperCount() && healthOf(helper).down; }

bool needsCode(const int helper) {
  if (helper < 0 || helper >= WebProxy::helperCount()) return false;
  const Health& h = healthOf(helper);
  return h.authFailed || h.mismatch;
}

void noteAuthFailed() {
  const int helper = WebProxy::selected();
  if (helper >= 0) healthOf(helper).authFailed = true;
}

Status fetchImage(const std::string& imageUrl, const int width, const std::function<bool()>& shouldAbort,
                  const std::function<bool(const uint8_t*, size_t)>& onData, std::string& error) {
  AbortLatch latch{shouldAbort};
  const AbortFn abort = [&latch] { return latch(); };
  const Status ready = acquire(-1, abort, error);
  if (ready != Status::Ok) return ready;
  int http = 0;
  const bool answered = authGet("/img?u=" + WebProxy::urlEncode(imageUrl) + "&w=" + std::to_string(width), abort,
                                onData, false, http);
  if (latch.hit) {
    error = "cancelled";
    return Status::Cancelled;
  }
  if (!answered) {
    error = "no answer in time";
    return Status::Failed;
  }
  markOk(WebProxy::selected());
  if (http != 200) error = "HTTP " + std::to_string(http);
  return statusOf(http);
}

void reset() {
  for (Health& h : g_health) h = Health{};
  g_searched = false;
}

}  // namespace ProxyClient

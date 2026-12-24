#include "ReaderApi.h"

#include <ArduinoJson.h>
#include <BoardConfig.h>
#include <HalPowerManager.h>
#include <Logging.h>
#include <WebServer.h>
#include <WiFi.h>

#include <cstdio>
#include <cstring>

#include "RequestGuard.h"
#include "activities/browser/WebBookmarks.h"
#include "activities/browser/WebReadLater.h"

namespace ReaderApi {

namespace {
// Byte length of the UTF-8 sequence that starts with c; 0 if c cannot start one.
size_t seqLen(unsigned char c) {
  if (c < 0x80) return 1;
  if ((c >> 5) == 0x6) return 2;
  if ((c >> 4) == 0xE) return 3;
  if ((c >> 3) == 0x1E) return 4;
  return 0;
}

bool validSeq(const char* p, size_t n) {
  for (size_t k = 1; k < n; k++) {
    if ((static_cast<unsigned char>(p[k]) & 0xC0) != 0x80) return false;  // also stops at '\0'
  }
  return true;
}
}  // namespace

size_t utf8Prefix(const char* s, size_t maxBytes) {
  size_t i = 0;
  while (s[i] && i < maxBytes) {
    size_t n = seqLen(static_cast<unsigned char>(s[i]));
    if (n == 0 || !validSeq(s + i, n)) n = 1;  // invalid byte: treated as one char (escaped to '?' later)
    if (i + n > maxBytes) break;
    i += n;
  }
  return i;
}

void appendJsonEscaped(std::string& out, const char* in) {
  for (size_t i = 0; in[i];) {
    const unsigned char c = static_cast<unsigned char>(in[i]);
    if (c == '"' || c == '\\') {
      out += '\\';
      out += static_cast<char>(c);
      i++;
    } else if (c < 0x20) {
      char buf[8];
      snprintf(buf, sizeof(buf), "\\u%04x", c);
      out += buf;
      i++;
    } else if (c < 0x80) {
      out += static_cast<char>(c);
      i++;
    } else {
      const size_t n = seqLen(c);
      if (n != 0 && validSeq(in + i, n)) {
        out.append(in + i, n);
        i += n;
      } else {
        out += '?';
        i++;
      }
    }
  }
}

namespace {

void sendError(WebServer& server, int code, const char* msg) {
  char buf[64];
  snprintf(buf, sizeof(buf), "{\"error\":\"%s\"}", msg);
  server.send(code, "application/json", buf);
}

// Chunked JSON reply collected into ~512 byte chunks (small RAM use, few socket writes).
class Stream {
 public:
  explicit Stream(WebServer& server) : server_(server) {
    server_.setContentLength(CONTENT_LENGTH_UNKNOWN);
    server_.send(200, "application/json", "");
    buf_.reserve(1024);
  }
  void raw(const char* s) { buf_ += s; }
  void str(const char* s) {
    buf_ += '"';
    appendJsonEscaped(buf_, s);
    buf_ += '"';
  }
  void num(unsigned long v) {
    char b[16];
    snprintf(b, sizeof(b), "%lu", v);
    buf_ += b;
  }
  // Call after each list item.
  void maybeFlush() {
    if (buf_.size() >= 512) flush();
  }
  void end() {
    flush();
    server_.sendContent("");
  }

 private:
  void flush() {
    if (buf_.empty()) return;
    server_.sendContent(buf_.c_str(), buf_.size());
    buf_.clear();
  }
  WebServer& server_;
  std::string buf_;
};

}  // namespace

bool requestAllowed(WebServer& server) {
  const String host = server.header("Host");
  return requestguard::isAllowedHost(host.c_str(), WiFi.getHostname()) &&
         requestguard::isSameOrigin(server.header("Origin").c_str(), host.c_str());
}

void handleStatus(WebServer& server) {
  JsonDocument doc;
  doc["name"] = BoardConfig::ACTIVE.name;
  doc["api"] = 1;
  doc["firmware"] = CROSSPOINT_VERSION;
  doc["battery"]["percent"] = powerManager.getBatteryPercentage();
  if (WiFi.getMode() & WIFI_MODE_STA) doc["wifi"]["rssi"] = WiFi.RSSI();  // dBm; not meaningful in AP mode

  {
    WebReadLater::Queue queue;  // one short-lived block
    if (queue.load()) {
      JsonObject q = doc["queue"].to<JsonObject>();
      q["total"] = queue.size();
      q["max"] = WebReadLater::MAX_ENTRIES;
      q["queued"] = queue.countState(WebReadLater::State::Queued);
      q["fetched"] = queue.countState(WebReadLater::State::Fetched);
      q["failed"] = queue.countState(WebReadLater::State::Failed);
    }
  }

  String out;
  serializeJson(doc, out);
  server.send(200, "application/json", out);
}

void handleBookmarks(WebServer& server) {
  WebEntryList list;
  WebBookmarks::loadBookmarks(list);  // false = no file = empty list
  Stream s(server);
  s.raw("{\"items\":[");
  for (size_t i = 0; i < list.size(); i++) {
    if (i) s.raw(",");
    s.raw("{\"title\":");
    s.str(list[i].title);
    s.raw(",\"url\":");
    s.str(list[i].url);
    s.raw("}");
    s.maybeFlush();
  }
  s.raw("]}");
  s.end();
}

void handleReadLaterList(WebServer& server) {
  WebReadLater::Queue queue;
  if (!queue.load()) {
    sendError(server, 503, "cannot read the saved pages list");
    return;
  }
  Stream s(server);
  s.raw("{\"items\":[");
  for (size_t i = 0; i < queue.size(); i++) {
    const WebReadLater::Entry& e = queue.at(i);
    if (i) s.raw(",");
    s.raw("{\"id\":");
    s.num(e.id);
    const char state[2] = {static_cast<char>(e.state), 0};
    s.raw(",\"state\":");
    s.str(state);
    s.raw(",\"title\":");
    s.str(e.title);
    s.raw(",\"url\":");
    s.str(e.url);
    s.raw(",\"bytes\":");
    s.num(e.bytes);
    s.raw(",\"error\":");
    s.str(e.error);
    s.raw("}");
    s.maybeFlush();
  }
  s.raw("]}");
  s.end();
}

void handleReadLaterAdd(WebServer& server) {
  if (!requestguard::isJsonContentType(server.header("Content-Type").c_str())) {
    sendError(server, 415, "content type must be application/json");
    return;
  }
  if (!server.hasArg("plain")) {
    sendError(server, 400, "bad request");
    return;
  }
  if (server.arg("plain").length() > MAX_BODY_BYTES) {
    sendError(server, 413, "too large");
    return;
  }
  std::string url, title;
  {
    JsonDocument req;
    if (deserializeJson(req, server.arg("plain")) != DeserializationError::Ok || !req["url"].is<const char*>()) {
      sendError(server, 400, "bad request");
      return;
    }
    url = req["url"].as<const char*>();
    if (req["title"].is<const char*>()) title = req["title"].as<const char*>();
  }
  const bool schemeOk = url.rfind("http://", 0) == 0 || url.rfind("https://", 0) == 0;
  if (!schemeOk || url.size() <= 8 || url.size() > WebReadLater::MAX_URL_BYTES) {
    sendError(server, 400, "bad request");
    return;
  }
  title.resize(utf8Prefix(title.c_str(), WebReadLater::MAX_TITLE_BYTES));

  WebReadLater::Queue queue;
  if (!queue.load()) {
    sendError(server, 503, "cannot read the saved pages list");
    return;
  }
  switch (queue.add(title, url)) {
    case WebReadLater::AddResult::Added: {
      const int idx = queue.indexOfUrl(url.c_str());
      char buf[48];
      snprintf(buf, sizeof(buf), "{\"result\":\"added\",\"id\":%lu}",
               idx >= 0 ? static_cast<unsigned long>(queue.at(static_cast<size_t>(idx)).id) : 0UL);
      server.send(201, "application/json", buf);
      break;
    }
    case WebReadLater::AddResult::Exists:
      server.send(200, "application/json", "{\"result\":\"exists\"}");
      break;
    case WebReadLater::AddResult::Full:
      server.send(507, "application/json", "{\"result\":\"full\"}");
      break;
    case WebReadLater::AddResult::Error:
      sendError(server, 500, "storage");
      break;
  }
}

MiniServer::MiniServer() = default;
MiniServer::~MiniServer() { stop(); }

bool MiniServer::begin() {
  if (srv) return true;
  srv.reset(new (std::nothrow) WebServer(80));
  if (!srv) return false;
  WebServer* s = srv.get();
  const char* headers[] = {"Origin", "Host", "Content-Type"};
  s->collectHeaders(headers, 3);
  s->addMiddleware([](WebServer& server, Middleware::Callback next) {
    if (requestAllowed(server)) return next();
    sendError(server, 403, "forbidden");
    return true;
  });
  s->on(PATH_STATUS, HTTP_GET, [s] { handleStatus(*s); });
  s->on(PATH_BOOKMARKS, HTTP_GET, [s] { handleBookmarks(*s); });
  s->on(PATH_READLATER, HTTP_GET, [s] { handleReadLaterList(*s); });
  s->on(PATH_READLATER, HTTP_POST, [s] { handleReadLaterAdd(*s); });
  s->onNotFound([s] { s->send(404, "application/json", "{\"error\":\"not found\"}"); });
  s->begin();
  return true;
}

void MiniServer::stop() {
  if (!srv) return;
  srv->stop();
  srv.reset();
}

void MiniServer::poll() {
  if (srv) srv->handleClient();
}


MiniServer& shared() {
  static MiniServer instance;
  return instance;
}

}  // namespace ReaderApi

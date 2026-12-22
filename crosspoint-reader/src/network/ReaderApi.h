#pragma once
// inkbrowser fork: minimal JSON API for companion apps (phone, Home Assistant), served by the file-transfer web
// server (CrossPointWebServer). Read: status, bookmarks, read-later queue. Write: add one URL to the read-later queue.
// No authentication: the server is reachable on the local network only while the user has it open. Requests from
// other web sites are refused (RequestGuard.h), and POST needs "Content-Type: application/json".
#include <cstddef>
#include <memory>
#include <string>

class WebServer;

namespace ReaderApi {

constexpr const char* PATH_STATUS = "/api/v1/status";
constexpr const char* PATH_BOOKMARKS = "/api/v1/bookmarks";
constexpr const char* PATH_READLATER = "/api/v1/readlater";
constexpr size_t MAX_BODY_BYTES = 1024;  // POST body limit

// False for a request made by another web site or under a foreign Host name. The server must collect the Origin
// and Host headers.
bool requestAllowed(WebServer& server);

void handleStatus(WebServer& server);         // GET  /api/v1/status
void handleBookmarks(WebServer& server);      // GET  /api/v1/bookmarks
void handleReadLaterList(WebServer& server);  // GET  /api/v1/readlater
void handleReadLaterAdd(WebServer& server);   // POST /api/v1/readlater

// Appends `in` to `out` as a JSON string body (no quotes). Control characters are escaped and invalid UTF-8 bytes
// become '?', so the reply is always valid JSON.
void appendJsonEscaped(std::string& out, const char* in);

// Length of the longest prefix of `s` that is at most `maxBytes` and does not cut a UTF-8 sequence.
size_t utf8Prefix(const char* s, size_t maxBytes);


// A tiny stand-alone server (port 80) with only the four routes above, for use while the web browser screen is open
// (the full file-transfer server also offers upload/delete and is not run while browsing). Poll it from the
// activity loop; it never blocks longer than one request.
class MiniServer {
 public:
  MiniServer();
  ~MiniServer();
  bool begin();  // false when the socket cannot be opened (port in use, out of memory)
  void stop();
  void poll();   // handle waiting clients (call often)
  bool running() const { return srv != nullptr; }

 private:
  std::unique_ptr<WebServer> srv;
};


// The one instance used while the web browser is open (started/stopped by WebBrowserActivity, polled by loop()).
MiniServer& shared();

}  // namespace ReaderApi

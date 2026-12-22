#pragma once
// inkbrowser fork: client of the new e-ink proxy protocol (HA add-on / Android app):
//   GET /info                  no token; {name,type,version,ha_ready,modes,w,h}
//   GET /lite?url=&w=660       X-Token; cleaned HTML (images already point at /img?u=..&w=..&t=<token>)
//   GET /img?u=&w=             X-Token; 16-level grayscale PNG
// Rules: the token is sent only after GET /info matched the stored pairing (name + type). A TCP connect failure
// marks the proxy down for 15 s; a request that timed out after connecting does not. Errors are surfaced.
// The pairing itself lives in WebProxy (/.crosspoint/web-proxy.txt, lines: host:port, token, name, type).
#include <cstdint>
#include <functional>
#include <string>

namespace ProxyClient {

constexpr const char* kLiteTmpPath = "/.crosspoint/lite-page.tmp";  // streamed /lite body (caller deletes it)
constexpr uint32_t kConnectTimeoutMs = 1500;
constexpr uint32_t kDownMs = 15000;
constexpr int kLiteWidth = 660;

struct Info {
  std::string name, type, version;
  bool haReady = true;
  bool auth = true;           // false = home-network mode: no token needed for pages/streams
};

enum class Status : uint8_t {
  Ok,
  NotPaired,    // no pairing in the config
  Unreachable,  // TCP connect failed (host marked down for 15 s)
  Mismatch,     // /info answered with another name/type: token not sent
  Failed,       // connected, but no (complete) answer: timeout, aborted stream. Not marked down.
  Rejected,     // proxy answered with an error status; `error` has the server's text
  Cancelled,
};

// TCP connect test with the short connect timeout ("host" is an IP or a name, hostPort is "host:port").
bool tcpReachable(const std::string& hostPort);
// Called with a short text before each retry of /info ("Proxy: no answer, retry 2 of 3"), so the screen can show it.
// Pass nullptr to remove. The handler runs on the calling task while the request blocks.
void setProgressHandler(std::function<void(const std::string&)> handler);
// Unauthenticated GET /info of hostPort (3 attempts when there is no answer at all). error is filled when false.
bool fetchInfo(const std::string& hostPort, Info& out, std::string& error);
// Checks a token against the proxy (no page is fetched). 401/403 -> false + error; any other answer -> true.
bool checkToken(const std::string& hostPort, const std::string& token, std::string& error);

// GET /lite for the paired proxy: body streamed to kLiteTmpPath on the SD card (never into heap).
// On Ok the file holds the HTML. On any other status `error` says why (text of the server's JSON when there is one).
Status fetchLite(const std::string& url, const std::function<bool()>& shouldAbort, std::string& error);

// GET /img for an image address of the page (already absolute /img?... as rewritten by the proxy, or any
// page image address that is then fetched through /img?u=). Streams the PNG to onData.
Status fetchImage(const std::string& imageUrl, int width, const std::function<bool()>& shouldAbort,
                  const std::function<bool(const uint8_t*, size_t)>& onData, std::string& error);

// "Lite (name)" or "" when not paired; for the page info.
std::string modeLabel();
// Forget the verified / down state (after a pairing change).
void reset();

}  // namespace ProxyClient

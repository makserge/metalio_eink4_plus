#pragma once
// inkbrowser fork: client of the helpers' protocol (Home Assistant add-on / Android app):
//   GET /info                  no token; {name,type,version,ha_ready,modes,w,h}
//   GET /lite?url=&w=660       X-Token; cleaned HTML, header "X-Lite: chars=N;forms=N;challenge=0|1"
//   GET /img?u=&w=             X-Token; 16-level grayscale PNG
// Rules: the token is sent only after GET /info matched the stored helper (name + type). A helper that cannot be
// reached is marked down for 60 s and skipped meanwhile; a page that took too long does not mark it down.
// A helper without a code that changed its address is searched for (mDNS) and followed.
// The helpers are stored by WebProxy. `error` texts of fetchInfo() and checkToken() may be shown on the screen; the
// others are for the log.
#include <cstdint>
#include <functional>
#include <string>

namespace ProxyClient {

constexpr const char* kLiteTmpPath = "/.crosspoint/lite-page.tmp";  // streamed /lite body (caller deletes it)
constexpr uint32_t kConnectTimeoutMs = 1500;                        // connect to a helper (live view)
constexpr uint32_t kProbeTimeoutMs = 800;                           // "is it there?", per try, 2 tries
constexpr uint32_t kInfoTimeoutMs = 2500;                           // per try, 2 tries
constexpr uint32_t kDownMs = 60000;
constexpr int kLiteWidth = 660;

struct Info {
  std::string name, type, version;
  bool haReady = true;
  bool auth = true;  // false = home-network mode: no token needed for pages/streams
};

enum class Status : uint8_t {
  Ok,
  NotPaired,    // no helper stored
  Unreachable,  // no TCP connection or no answer to /info (marked down for 60 s)
  Mismatch,     // /info answered with another name/type: token not sent
  Failed,       // connected, but no (complete) answer: timeout, broken stream, SD card
  Rejected,     // error status other than the two below
  AuthFailed,   // 401: the stored code is not valid (any more)
  Refused,      // 400/403: the helper does not open this address; load it directly
  Cancelled,
};

struct LiteResult {
  bool challenge = false;  // the page is a robot check
  int chars = -1;          // text characters found by the helper, -1 = not told (old helper)
  int forms = 0;
  int helper = -1;         // WebProxy index of the helper that answered (it is also selected)
};

// TCP connect test with the short probe timeout ("host" is an IP or a name, hostPort is "host:port").
bool tcpReachable(const std::string& hostPort, const std::function<bool()>& shouldAbort = nullptr);
// Called with a short text before /info is repeated. Pass nullptr to remove. The handler runs on the calling task while
// the request blocks.
void setProgressHandler(std::function<void(const std::string&)> handler);
// Unauthenticated GET /info of hostPort (2 attempts when there is no answer at all). error is filled when false.
bool fetchInfo(const std::string& hostPort, Info& out, std::string& error,
               const std::function<bool()>& shouldAbort = nullptr);
// Checks a token against the helper (no page is fetched). 401 or no answer -> false + error; anything else -> true.
bool checkToken(const std::string& hostPort, const std::string& token, std::string& error);

// GET /lite: tries "ha", then "android"; helpers that are down are skipped, a refused address is not tried again.
// On Ok the HTML is in kLiteTmpPath on the SD card (never in heap) and the helper that answered is selected.
Status fetchLiteAny(const std::string& url, const std::function<bool()>& shouldAbort, std::string& error,
                    LiteResult& out);

// Makes a stored helper ready for own requests (live view): reachable and verified by /info, then selected, so
// WebProxy::baseUrl() and token() may be used. helper -1 = the selected one, else the other. The token is
// not sent here.
Status acquire(int helper, const std::function<bool()>& shouldAbort, std::string& error);
// The last contact with this helper failed (stays true after the 60 s, until it answers or reset()).
bool isDown(int helper);
// This helper answers but must be connected again: it refused the stored code, or another device answers at its address.
// Kept until it accepts the code, a new helper is stored or reset().
bool needsCode(int helper);
// The selected helper answered 401 to an own request of the caller (live view).
void noteAuthFailed();

// GET /img for a picture of the page (its original address) through the selected helper, else the other one. Only the
// picture's bytes reach onData, but a broken transfer can deliver a part: use them only after Status::Ok.
Status fetchImage(const std::string& imageUrl, int width, const std::function<bool()>& shouldAbort,
                  const std::function<bool(const uint8_t*, size_t)>& onData, std::string& error);

// Forget the verified / down state (after a change, or before the user tries again).
void reset();

}  // namespace ProxyClient

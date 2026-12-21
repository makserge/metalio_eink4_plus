#pragma once
// inkbrowser fork: optional page/image proxy (see companion-ha/proxy/PROXY-API.md).
//
// Config: SD file /.crosspoint/web-proxy.txt, line 1 "host:port", optional line 2 = token. Read once, cached.
// available() = configured and GET /v1/health answered within 2 s; the answer (also a failure) is cached for 60 s,
// so a dead proxy costs one 1.5 s probe per 15 s (healthy answers are trusted 60 s). The probe never carries the token and direct fetching is not delayed otherwise.
// Every request carries X-Reader-Id (MAC without colons) and, when set, X-Proxy-Token.
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>

namespace WebProxy {

constexpr const char* CONFIG_PATH = "/.crosspoint/web-proxy.txt";

// A response body collected in PSRAM.
struct Body {
  uint8_t* data = nullptr;
  size_t len = 0;
  size_t cap = 0;
  Body() = default;
  Body(const Body&) = delete;
  Body& operator=(const Body&) = delete;
  ~Body() { release(); }
  bool append(const uint8_t* d, size_t n, size_t maxBytes);  // false: too big or out of memory
  void release();
};

bool configured();
std::string address();  // "host:port" or ""
std::string token();    // "" = none
// "host:port" or "host:port token" (also "http://host:port/"). Empty text deletes the file (proxy off).
bool setAddress(const std::string& text);

// True when configured and the proxy answered /v1/health (probes at most once per 60 s).
bool available();
// A request failed at network level: treat the proxy as down for 60 s.
void markDown();
// Forget the cached health answer (a retry probes again at once).
void resetHealth();
// Pairing (new /info protocol): config lines 3 = paired name, 4 = type ("ha"/"android"). The old code ignores them.
// setPairing writes all four lines (hostPort is "host:port"). forget() = proxy off and pairing deleted.
bool setPairing(const std::string& hostPort, const std::string& token, const std::string& name,
                const std::string& type, bool liteOff = false);
void forget();
// Paired proxy on (Lite) or off (Direct fetching; the pairing is kept). Line 5 of the file: "direct".
bool setLiteEnabled(bool on);
std::string pairedName();  // "" = not paired (old /v1 proxy or none)
std::string pairedType();
bool isLite();             // configured, paired and not switched off: pages go through ProxyClient (/lite)

// "http://host:port" (no trailing slash), "" when not configured.
std::string baseUrl();
// Percent-encoding for a query value (unreserved characters kept, everything else %XX).
std::string urlEncode(const std::string& s);

// One request to the proxy. `path` starts with "/v1/...". post: JSON `jsonBody` is sent (and wiped here).
// Returns true when the proxy answered with any HTTP status (statusOut); false when there was no answer.
// Non-2xx bodies are delivered too. The body is capped at maxBytes (false + statusOut 0 when exceeded).
bool request(const std::string& path, bool post, std::string& jsonBody, const std::function<bool()>& shouldAbort,
             uint32_t timeoutMs, Body& out, int& statusOut, size_t maxBytes);

// Same for a GET whose body is streamed to onData (return false to abort); used for images.
bool requestStream(const std::string& path, const std::function<bool()>& shouldAbort, uint32_t timeoutMs,
                   const std::function<bool(const uint8_t*, size_t)>& onData, int& statusOut);

}  // namespace WebProxy

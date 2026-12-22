#pragma once
// inkbrowser fork: the stored helpers (page proxies). At most two, at most one per type ("android" = phone app,
// "ha" = Home Assistant add-on). A stored helper is always on.
//
// Config: one SD file per helper, /.crosspoint/web-proxy.txt and /.crosspoint/web-proxy-2.txt. Lines: 1 "host:port",
// 2 token (may be empty), 3 name, 4 type. A fifth line "direct" of older versions is ignored. Read once, cached.
// A file without a name is an old-style /v1 proxy (name and type are ""). Paired helpers are used through
// ProxyClient.h; available(), request() and requestStream() below are only for the old /v1 protocol.
// address(), token(), baseUrl(), pairedName() and pairedType() refer to the selected helper.
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>

namespace WebProxy {

constexpr const char* CONFIG_PATH = "/.crosspoint/web-proxy.txt";
constexpr const char* CONFIG_PATH_2 = "/.crosspoint/web-proxy-2.txt";
constexpr int MAX_HELPERS = 2;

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

// The stored helpers, 0 .. helperCount()-1. Strings are "" for an index out of range. An index is valid until the next
// setPairing(), setAddress() or forgetHelper().
int helperCount();
int helperIndexOf(const std::string& type);  // -1 = no helper of this type
std::string helperName(int i);
std::string helperType(int i);
std::string helperAddress(int i);  // "host:port"
bool helperHasToken(int i);
bool forgetHelper(int i);
// The helper that the functions below refer to. Not stored: 0 after a restart. selected() is -1 without a helper.
void select(int i);
int selected();

bool configured();      // at least one helper is stored
std::string address();  // "host:port" or ""
std::string token();    // "" = none; never log it
// Old-style /v1 proxy: "host:port" or "host:port token" (also "http://host:port/"). Empty text = forget().
bool setAddress(const std::string& text);

// True when the selected helper is an old-style one and answered /v1/health (asked again after 60 s, or
// after 15 s when it was down).
bool available();
// A /v1 request failed at network level: treat the old-style proxy as down for 15 s.
void markDown();
// Forget the cached health answer (a retry probes again at once).
void resetHealth();
// Stores a helper (hostPort is "host:port"), replaces the one of the same type and selects it. False: not stored.
bool setPairing(const std::string& hostPort, const std::string& token, const std::string& name,
                const std::string& type);
void forget();             // forgetHelper(selected())
std::string pairedName();  // "" = old-style /v1 proxy or none
std::string pairedType();
bool isLite();             // the selected helper is a paired one (pages go through ProxyClient)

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

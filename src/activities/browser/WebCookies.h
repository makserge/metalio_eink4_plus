#pragma once
// inkbrowser fork: small cookie jar for the web browser (RFC 6265, reduced).
//
// - Set-Cookie parsing: name, value, Domain, Path, Max-Age, Expires, Secure, HttpOnly. SameSite is ignored.
// - Limits: MAX_COOKIES cookies, MAX_COOKIE_BYTES (name + value) each. Oldest cookie is evicted first.
// - Cookie header builder for a URL (domain/path/secure/expiry matching, longer paths first).
// - Cookies with an expiry are copied to the SD card (PERSIST_PATH); session cookies stay in RAM only.
//   The persisted file holds login sessions in plain text: clear() + save() wipes it.
// - No public-suffix list: only a tiny built-in deny list (see isPublicSuffix()).
//
// The pure logic (parse, match, serialize) has no firmware dependencies, so it compiles on a PC.
// Only load()/save()/jar()/nowSeconds() touch the SD card and the clock (not built when WEB_HOST_TEST is defined).
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

struct WebCookie {
  std::string name;
  std::string value;
  std::string domain;      // lower case, no leading dot
  std::string path;        // starts with '/'
  int64_t expires = 0;     // epoch seconds; 0 = session cookie
  uint32_t seq = 0;        // creation order (eviction, and ordering of equal paths)
  bool hostOnly = true;    // no Domain attribute: matches only the exact host
  bool secure = false;
  bool httpOnly = false;   // kept for completeness; there is no script engine, so it changes nothing
};

class WebCookieJar {
 public:
  static constexpr size_t MAX_COOKIES = 60;
  static constexpr size_t MAX_COOKIE_BYTES = 4096;  // name + value
  static constexpr size_t MAX_SET_COOKIE_BYTES = 6144;  // whole header line, attributes included
  static constexpr size_t MAX_HEADER_BYTES = 6144;      // Cookie header we build
  static constexpr size_t MAX_PERSIST_FILE_BYTES = 320 * 1024;
  static constexpr const char* PERSIST_PATH = "/.crosspoint/web-cookies.txt";

  // Handles one Set-Cookie header value received for requestUrl (absolute http(s) address).
  // `now` = epoch seconds, or 0 when the clock is not trustworthy: cookies then become session cookies
  // (an Expires date cannot be compared and is ignored; Max-Age <= 0 still deletes).
  // Returns true when the jar changed.
  bool setFromHeader(const std::string& requestUrl, const std::string& setCookie, int64_t now);

  // Value of the Cookie request header for url ("" when no cookie applies). Secure cookies are only
  // returned for https URLs. Expired cookies are skipped.
  std::string cookieHeader(const std::string& url, int64_t now) const;

  void purgeExpired(int64_t now);
  void clear();
  size_t size() const { return cookies.size(); }
  const std::vector<WebCookie>& all() const { return cookies; }

  // True when a persistent cookie was added, changed or removed since the last save()/load().
  bool needsSave() const { return dirty; }

  // Text form used for the SD file: one cookie per line, tab separated. Session cookies are left out.
  std::string serialize() const;
  // Replaces the jar content with the persisted cookies in `text` (expired ones dropped; bad lines ignored).
  void deserialize(const char* text, size_t len, int64_t now);

  // SD card (firmware only).
  bool load();
  bool save();

  // Pure helpers (public for tests).
  static bool parseHttpDate(const std::string& s, int64_t& epoch);
  static bool splitUrl(const std::string& url, std::string& scheme, std::string& host, std::string& path);
  static bool domainMatches(const std::string& host, const std::string& domain);
  static bool pathMatches(const std::string& requestPath, const std::string& cookiePath);
  static std::string defaultPath(const std::string& requestPath);
  static bool isPublicSuffix(const std::string& domain);

 private:
  std::vector<WebCookie> cookies;
  uint32_t nextSeq = 1;
  bool dirty = false;

  void evictOne();
};

namespace WebCookies {
// The one jar of the browser; loaded from the SD card on first use (firmware only).
WebCookieJar& jar();
// Epoch seconds when the clock is trustworthy, else 0.
int64_t nowSeconds();
}  // namespace WebCookies

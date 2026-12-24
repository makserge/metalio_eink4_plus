#include "WebCookies.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>

#ifndef WEB_HOST_TEST
#include <HalStorage.h>
#include <Logging.h>
#include <TrustedTime.h>
#endif

namespace {

std::string lower(std::string s) {
  for (char& c : s) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
  return s;
}

std::string trim(const std::string& s) {
  size_t a = 0, b = s.size();
  while (a < b && (s[a] == ' ' || s[a] == '\t')) a++;
  while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t')) b--;
  return s.substr(a, b - a);
}

bool hasBadChars(const std::string& s) {  // control characters (tab and newline too) would break the SD file
  for (unsigned char c : s)
    if (c < 0x20 || c == 0x7F) return true;
  return false;
}

bool looksLikeIp(const std::string& host) {
  if (host.empty()) return false;
  if (host.find(':') != std::string::npos || host[0] == '[') return true;  // IPv6
  for (char c : host)
    if (!isdigit(static_cast<unsigned char>(c)) && c != '.') return false;
  return true;
}

// Days since 1970-01-01 for a proleptic Gregorian date (Howard Hinnant's algorithm).
int64_t daysFromCivil(int64_t y, unsigned m, unsigned d) {
  y -= m <= 2;
  const int64_t era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = static_cast<unsigned>(y - era * 400);
  const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + static_cast<int64_t>(doe) - 719468;
}

bool isDateDelimiter(unsigned char c) {
  return c == 0x09 || (c >= 0x20 && c <= 0x2F) || (c >= 0x3B && c <= 0x40) || (c >= 0x5B && c <= 0x60) ||
         (c >= 0x7B && c <= 0x7E);
}

bool allDigits(const std::string& t, size_t minLen, size_t maxLen) {
  if (t.size() < minLen || t.size() > maxLen) return false;
  for (char c : t)
    if (!isdigit(static_cast<unsigned char>(c))) return false;
  return true;
}

// Digits at the start of t (at most maxLen of them); the rest may be anything (RFC 6265 5.1.1).
bool leadingDigits(const std::string& t, size_t maxLen, int& value) {
  size_t n = 0;
  int v = 0;
  while (n < t.size() && n < maxLen && isdigit(static_cast<unsigned char>(t[n]))) v = v * 10 + (t[n++] - '0');
  if (n == 0) return false;
  value = v;
  return true;
}

bool pathPrefix(const std::string& a, const std::string& b) {  // b is a prefix of a
  return a.size() >= b.size() && a.compare(0, b.size(), b) == 0;
}

}  // namespace

// ---------------------------------------------------------------------------------------------
// pure helpers

bool WebCookieJar::splitUrl(const std::string& url, std::string& scheme, std::string& host, std::string& path) {
  const size_t se = url.find("://");
  if (se == std::string::npos || se == 0) return false;
  scheme = lower(url.substr(0, se));
  if (scheme != "http" && scheme != "https") return false;
  const size_t hs = se + 3;
  const size_t pe = url.find_first_of("/?#", hs);
  std::string auth = pe == std::string::npos ? url.substr(hs) : url.substr(hs, pe - hs);
  const size_t at = auth.rfind('@');
  if (at != std::string::npos) auth.erase(0, at + 1);
  if (!auth.empty() && auth[0] == '[') {  // [v6]:port
    const size_t rb = auth.find(']');
    host = rb == std::string::npos ? auth : auth.substr(0, rb + 1);
  } else {
    const size_t colon = auth.rfind(':');
    host = colon == std::string::npos ? auth : auth.substr(0, colon);
  }
  host = lower(host);
  if (host.empty()) return false;
  path = "/";
  if (pe != std::string::npos && url[pe] == '/') {
    const size_t pq = url.find_first_of("?#", pe);
    path = pq == std::string::npos ? url.substr(pe) : url.substr(pe, pq - pe);
  }
  return true;
}

bool WebCookieJar::domainMatches(const std::string& host, const std::string& domain) {
  if (host == domain) return true;
  if (domain.empty() || looksLikeIp(host)) return false;
  if (host.size() <= domain.size()) return false;
  const size_t off = host.size() - domain.size();
  return host.compare(off, domain.size(), domain) == 0 && host[off - 1] == '.';
}

bool WebCookieJar::pathMatches(const std::string& requestPath, const std::string& cookiePath) {
  if (requestPath == cookiePath) return true;
  if (!pathPrefix(requestPath, cookiePath)) return false;
  if (!cookiePath.empty() && cookiePath.back() == '/') return true;
  return requestPath[cookiePath.size()] == '/';
}

std::string WebCookieJar::defaultPath(const std::string& requestPath) {
  if (requestPath.empty() || requestPath[0] != '/') return "/";
  const size_t last = requestPath.rfind('/');
  if (last == 0) return "/";
  return requestPath.substr(0, last);
}

bool WebCookieJar::isPublicSuffix(const std::string& domain) {
  if (domain.find('.') == std::string::npos) return true;  // "com", "localhost"
  static const char* const kSuffixes[] = {
      "co.uk",  "org.uk", "ac.uk",  "gov.uk", "me.uk",  "com.au", "net.au", "org.au", "co.jp",
      "ne.jp",  "or.jp",  "co.nz",  "com.br", "co.in",  "co.za",  "com.cn", "com.mx", "com.tr",
      "co.kr",  "com.ar", "com.tw", "com.hk", "com.sg", "co.il",  "com.ua", "com.pl",
      // shared hosting: every subdomain belongs to a different owner
      "github.io", "githubusercontent.com", "gitlab.io", "pages.dev", "workers.dev", "r2.dev",
      "vercel.app", "netlify.app", "herokuapp.com", "web.app", "firebaseapp.com", "appspot.com",
      "run.app", "blogspot.com", "cloudfront.net", "s3.amazonaws.com", "azurewebsites.net",
      "azurestaticapps.net", "onrender.com", "fly.dev", "up.railway.app", "glitch.me", "repl.co",
      "replit.dev", "surge.sh", "neocities.org", "ngrok.io", "ngrok-free.app", "trycloudflare.com",
      "duckdns.org", "wixsite.com", "weebly.com", "translate.goog"};
  for (const char* s : kSuffixes) {
    // Also the parent of a listed suffix ("amazonaws.com", "railway.app"): a cookie for it would reach the suffix.
    const size_t len = std::strlen(s);
    if (domain == s) return true;
    if (len > domain.size() && s[len - domain.size() - 1] == '.' && domain == s + len - domain.size()) return true;
  }
  return false;
}

bool WebCookieJar::parseHttpDate(const std::string& s, int64_t& epoch) {
  static const char* const kMonths[] = {"jan", "feb", "mar", "apr", "may", "jun",
                                        "jul", "aug", "sep", "oct", "nov", "dec"};
  bool haveTime = false, haveDay = false, haveMonth = false, haveYear = false;
  int hh = 0, mm = 0, ss = 0, day = 0, month = 0, year = 0;
  size_t i = 0;
  while (i < s.size()) {
    while (i < s.size() && isDateDelimiter(static_cast<unsigned char>(s[i]))) i++;
    size_t j = i;
    while (j < s.size() && !isDateDelimiter(static_cast<unsigned char>(s[j]))) j++;
    if (j > i) {
      const std::string t = s.substr(i, j - i);
      int a = 0, c = 0;
      const size_t c1 = t.find(':');
      const size_t c2 = c1 == std::string::npos ? std::string::npos : t.find(':', c1 + 1);
      if (!haveTime && c1 != std::string::npos && c2 != std::string::npos &&
          allDigits(t.substr(0, c1), 1, 2) && allDigits(t.substr(c1 + 1, c2 - c1 - 1), 1, 2) &&
          leadingDigits(t.substr(c2 + 1), 2, c)) {
        hh = atoi(t.substr(0, c1).c_str());
        mm = atoi(t.substr(c1 + 1, c2 - c1 - 1).c_str());
        ss = c;
        haveTime = true;
      } else if (!haveDay && leadingDigits(t, 2, a)) {
        day = a;
        haveDay = true;
      } else {
        int mon = 0;
        if (!haveMonth && t.size() >= 3) {
          const std::string m3 = lower(t.substr(0, 3));
          for (int k = 0; k < 12; k++) {
            if (m3 == kMonths[k]) mon = k + 1;
          }
        }
        if (mon) {
          month = mon;
          haveMonth = true;
        } else if (!haveYear && leadingDigits(t, 4, a)) {
          year = a;
          haveYear = true;
        }
      }
    }
    i = j;
  }
  if (!haveTime || !haveDay || !haveMonth || !haveYear) return false;
  if (year >= 70 && year <= 99) year += 1900;
  if (year >= 0 && year <= 69) year += 2000;
  if (day < 1 || day > 31 || year < 1601 || hh > 23 || mm > 59 || ss > 59) return false;
  epoch = daysFromCivil(year, static_cast<unsigned>(month), static_cast<unsigned>(day)) * 86400 + hh * 3600 + mm * 60 + ss;
  return true;
}

// ---------------------------------------------------------------------------------------------
// jar

void WebCookieJar::evictOne() {
  if (cookies.empty()) return;
  auto oldest = std::min_element(cookies.begin(), cookies.end(),
                                 [](const WebCookie& a, const WebCookie& b) { return a.seq < b.seq; });
  if (oldest->expires != 0) dirty = true;
  cookies.erase(oldest);
}

void WebCookieJar::purgeExpired(int64_t now) {
  if (now <= 0) return;
  for (size_t i = cookies.size(); i-- > 0;) {
    if (cookies[i].expires != 0 && cookies[i].expires <= now) {
      dirty = true;
      cookies.erase(cookies.begin() + static_cast<std::ptrdiff_t>(i));
    }
  }
}

void WebCookieJar::clear() {
  for (const auto& c : cookies)
    if (c.expires != 0) dirty = true;
  cookies.clear();
  cookies.shrink_to_fit();
}

bool WebCookieJar::setFromHeader(const std::string& requestUrl, const std::string& setCookie, int64_t now) {
  if (setCookie.size() > MAX_SET_COOKIE_BYTES || hasBadChars(setCookie)) return false;
  std::string scheme, host, reqPath;
  if (!splitUrl(requestUrl, scheme, host, reqPath)) return false;
  const bool https = scheme == "https";

  // name=value is the part before the first ';'
  size_t semi = setCookie.find(';');
  const std::string pair = trim(setCookie.substr(0, semi));
  const size_t eq = pair.find('=');
  if (eq == std::string::npos) return false;
  WebCookie c;
  c.name = trim(pair.substr(0, eq));
  c.value = trim(pair.substr(eq + 1));
  if (c.name.empty() || c.name.size() + c.value.size() > MAX_COOKIE_BYTES) return false;

  std::string domainAttr, pathAttr;
  bool haveMaxAge = false, haveExpires = false;
  long long maxAge = 0;
  while (semi != std::string::npos) {
    const size_t next = setCookie.find(';', semi + 1);
    const std::string attr = trim(setCookie.substr(semi + 1, next == std::string::npos ? std::string::npos : next - semi - 1));
    semi = next;
    if (attr.empty()) continue;
    const size_t aeq = attr.find('=');
    const std::string an = lower(trim(aeq == std::string::npos ? attr : attr.substr(0, aeq)));
    const std::string av = aeq == std::string::npos ? "" : trim(attr.substr(aeq + 1));
    if (an == "domain") {
      domainAttr = lower(av);
      if (!domainAttr.empty() && domainAttr[0] == '.') domainAttr.erase(0, 1);
    } else if (an == "path") {
      pathAttr = av;
    } else if (an == "max-age") {
      // digits with an optional leading '-'
      size_t k = (!av.empty() && av[0] == '-') ? 1 : 0;
      if (k < av.size() && allDigits(av.substr(k), 1, 12)) {
        maxAge = atoll(av.c_str());
        haveMaxAge = true;
      }
    } else if (an == "expires") {
      int64_t e = 0;
      if (parseHttpDate(av, e)) {
        haveExpires = true;
        c.expires = e;
      }
    } else if (an == "secure") {
      c.secure = true;
    } else if (an == "httponly") {
      c.httpOnly = true;
    }  // SameSite and anything else: ignored
  }

  // Domain
  c.domain = host;
  c.hostOnly = true;
  if (!domainAttr.empty()) {
    if (domainAttr == host) {
      // exact host: stays host-only when the name is a public suffix, else a domain cookie
      if (!isPublicSuffix(domainAttr) && !looksLikeIp(host)) c.hostOnly = false;
    } else {
      if (!domainMatches(host, domainAttr) || isPublicSuffix(domainAttr)) return false;
      c.domain = domainAttr;
      c.hostOnly = false;
    }
  }
  // Path
  c.path = (!pathAttr.empty() && pathAttr[0] == '/') ? pathAttr : defaultPath(reqPath);
  if (c.secure && !https) return false;
  // Name prefixes (RFC 6265bis)
  if (c.name.compare(0, 9, "__Secure-") == 0 && !(c.secure && https)) return false;
  if (c.name.compare(0, 7, "__Host-") == 0 && !(c.secure && https && c.hostOnly && c.path == "/")) return false;

  // Expiry
  bool remove = false;
  if (haveMaxAge) {
    if (maxAge <= 0) {
      remove = true;
    } else if (now > 0) {
      c.expires = now + maxAge;
    } else {
      c.expires = 0;  // clock unknown: keep it for this run only
    }
  } else if (haveExpires) {
    if (now > 0) {
      if (c.expires <= now) remove = true;
    } else {
      // Clock unknown: a date before 2001 can only mean "delete" (servers send 1970); any other date is not
      // comparable, so the cookie lives for this run only.
      if (c.expires < 1000000000) remove = true;
      c.expires = 0;
    }
  } else {
    c.expires = 0;
  }

  // Same name+domain+path replaces the old cookie.
  for (size_t i = 0; i < cookies.size(); i++) {
    WebCookie& o = cookies[i];
    if (o.name != c.name || o.domain != c.domain || o.path != c.path) continue;
    if (o.secure && !https) return false;  // a plain-http answer may not overwrite a Secure cookie
    const bool wasPersistent = o.expires != 0;
    if (remove) {
      cookies.erase(cookies.begin() + static_cast<std::ptrdiff_t>(i));
      if (wasPersistent) dirty = true;
      return true;
    }
    c.seq = o.seq;
    o = c;
    if (wasPersistent || c.expires != 0) dirty = true;
    return true;
  }
  if (remove) return false;
  if (cookies.size() >= MAX_COOKIES) {
    purgeExpired(now);
    if (cookies.size() >= MAX_COOKIES) evictOne();
  }
  c.seq = nextSeq++;
  if (c.expires != 0) dirty = true;
  cookies.push_back(std::move(c));
  return true;
}

std::string WebCookieJar::cookieHeader(const std::string& url, int64_t now) const {
  std::string scheme, host, path;
  if (cookies.empty() || !splitUrl(url, scheme, host, path)) return "";
  const bool https = scheme == "https";
  std::vector<const WebCookie*> hits;
  for (const auto& c : cookies) {
    if (c.expires != 0 && now > 0 && c.expires <= now) continue;
    if (c.secure && !https) continue;
    if (c.hostOnly ? c.domain != host : !domainMatches(host, c.domain)) continue;
    if (!pathMatches(path, c.path)) continue;
    hits.push_back(&c);
  }
  std::sort(hits.begin(), hits.end(), [](const WebCookie* a, const WebCookie* b) {
    if (a->path.size() != b->path.size()) return a->path.size() > b->path.size();
    return a->seq < b->seq;
  });
  std::string out;
  for (const WebCookie* c : hits) {
    const size_t add = c->name.size() + c->value.size() + 3;
    if (out.size() + add > MAX_HEADER_BYTES) break;
    if (!out.empty()) out += "; ";
    out += c->name;
    out += '=';
    out += c->value;
  }
  return out;
}

// ---------------------------------------------------------------------------------------------
// persistence (text form)

static void formatLine(const WebCookie& c, std::string& line) {
  line.clear();
  line += c.domain;
  line += '\t';
  line += c.hostOnly ? '1' : '0';
  line += '\t';
  line += c.path;
  line += '\t';
  line += c.secure ? '1' : '0';
  line += '\t';
  line += c.httpOnly ? '1' : '0';
  line += '\t';
  line += std::to_string(static_cast<long long>(c.expires));
  line += '\t';
  line += c.name;
  line += '\t';
  line += c.value;
  line += '\n';
}

std::string WebCookieJar::serialize() const {
  std::string out, line;
  for (const auto& c : cookies) {
    if (c.expires == 0) continue;  // session cookies are never written
    formatLine(c, line);
    out += line;
  }
  return out;
}

// One persisted line (without the newline). Returns true when a cookie was added.
static bool parsePersistedLine(const std::string& line, WebCookie& c) {
  std::string f[8];
  size_t start = 0;
  for (int i = 0; i < 8; i++) {
    const size_t tab = i < 7 ? line.find('\t', start) : std::string::npos;
    if (i < 7 && tab == std::string::npos) return false;
    f[i] = line.substr(start, tab == std::string::npos ? std::string::npos : tab - start);
    start = tab + 1;
  }
  if (f[0].empty() || f[2].empty() || f[2][0] != '/' || f[6].empty()) return false;
  if (f[6].size() + f[7].size() > WebCookieJar::MAX_COOKIE_BYTES) return false;
  c.domain = f[0];
  c.hostOnly = f[1] == "1";
  c.path = f[2];
  c.secure = f[3] == "1";
  c.httpOnly = f[4] == "1";
  c.expires = atoll(f[5].c_str());
  c.name = f[6];
  c.value = f[7];
  // A domain cookie for a public suffix may be left over from a shorter list.
  if (!c.hostOnly && WebCookieJar::isPublicSuffix(c.domain)) return false;
  return c.expires != 0;
}

void WebCookieJar::deserialize(const char* text, size_t len, int64_t now) {
  cookies.clear();
  nextSeq = 1;
  size_t p = 0;
  std::string line;
  while (p < len && cookies.size() < MAX_COOKIES) {
    size_t e = p;
    while (e < len && text[e] != '\n') e++;
    line.assign(text + p, e - p);
    if (!line.empty() && line.back() == '\r') line.pop_back();
    p = e + 1;
    WebCookie c;
    if (!parsePersistedLine(line, c)) continue;
    if (now > 0 && c.expires <= now) continue;
    c.seq = nextSeq++;
    cookies.push_back(std::move(c));
  }
  dirty = false;
}

// ---------------------------------------------------------------------------------------------
// SD card and the shared jar (firmware only)

#ifndef WEB_HOST_TEST

bool WebCookieJar::save() {
  Storage.mkdir("/.crosspoint");
  const std::string tmpPath = std::string(PERSIST_PATH) + ".tmp";
  if (Storage.exists(tmpPath.c_str())) Storage.remove(tmpPath.c_str());
  size_t count = 0;
  for (const auto& c : cookies) count += c.expires != 0;
  if (count == 0) {  // nothing persistent: remove the file
    if (Storage.exists(PERSIST_PATH) && !Storage.remove(PERSIST_PATH)) return false;
    dirty = false;
    return true;
  }
  HalFile file;
  if (!Storage.openFileForWrite("WCK", tmpPath, file)) {
    LOG_ERR("WCK", "cannot write cookie file");
    return false;
  }
  bool ok = true;
  std::string line;
  for (const auto& c : cookies) {
    if (c.expires == 0) continue;
    formatLine(c, line);
    if (file.write(line.data(), line.size()) != line.size()) {
      ok = false;
      break;
    }
  }
  file.close();
  if (!ok || !Storage.replaceFile(tmpPath.c_str(), PERSIST_PATH)) {
    LOG_ERR("WCK", "cookie file write failed");
    if (Storage.exists(tmpPath.c_str())) Storage.remove(tmpPath.c_str());
    return false;
  }
  dirty = false;
  LOG_DBG("WCK", "saved %u persistent cookies", static_cast<unsigned>(count));  // counts only, never names or values
  return true;
}

bool WebCookieJar::load() {
  cookies.clear();
  nextSeq = 1;
  dirty = false;
  if (!Storage.exists(PERSIST_PATH)) return false;
  HalFile file;
  if (!Storage.openFileForRead("WCK", PERSIST_PATH, file)) return false;
  if (file.size() > MAX_PERSIST_FILE_BYTES) {
    LOG_ERR("WCK", "cookie file too large, ignored");
    return false;
  }
  const int64_t now = WebCookies::nowSeconds();
  // Stream line by line: no big buffer in internal RAM.
  std::string line;
  uint8_t chunk[512];
  bool dropped = false;
  for (;;) {
    const int n = file.read(chunk, sizeof(chunk));
    if (n <= 0) break;
    for (int i = 0; i < n; i++) {
      const char ch = static_cast<char>(chunk[i]);
      if (ch != '\n') {
        if (line.size() < MAX_COOKIE_BYTES + 600) line += ch;
        continue;
      }
      if (!line.empty() && line.back() == '\r') line.pop_back();
      WebCookie c;
      if (cookies.size() < MAX_COOKIES && parsePersistedLine(line, c)) {
        if (now > 0 && c.expires <= now) {
          dropped = true;
        } else {
          c.seq = nextSeq++;
          cookies.push_back(std::move(c));
        }
      }
      line.clear();
    }
  }
  file.close();
  dirty = dropped;  // expired cookies were left out: rewrite the file at the next save
  LOG_DBG("WCK", "loaded %u cookies", static_cast<unsigned>(cookies.size()));
  return true;
}

namespace WebCookies {
int64_t nowSeconds() { return trustedtime::trustedNow(); }

WebCookieJar& jar() {
  static WebCookieJar instance;
  static bool loaded = false;
  if (!loaded) {
    loaded = true;
    instance.load();
  }
  return instance;
}
}  // namespace WebCookies

#endif  // WEB_HOST_TEST

#include "RssFever.h"

#include <Arduino.h>
#include <FetchOrigin.h>
#include <HalStorage.h>
#include <Logging.h>
#include <MD5Builder.h>
#include <ObfuscationUtils.h>
#include <SecureHttpClient.h>
#include <WiFi.h>
#include <esp_heap_caps.h>

#include <algorithm>
#include <functional>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "CoverCache.h"
#include "HttpDownloader.h"
#include "RssParser.h"
#include "RssRules.h"
#include "RssStore.h"
#include "TlsTrust.h"

namespace rss {
namespace fever {

// ---- settings -------------------------------------------------------------------------------------------------

void ServerStore::toJson(JsonDocument& doc) const {
  doc["base"] = base_;
  doc["user"] = user_;
  doc["pass_obf"] = obfuscation::obfuscateToBase64(pass_);
  doc["since"] = std::to_string(sinceId_);
}

bool ServerStore::fromJson(JsonVariantConst doc) {
  base_ = doc["base"] | "";
  user_ = doc["user"] | "";
  bool tooLong = false;
  bool ok = false;
  pass_ = obfuscation::deobfuscateFromBase64(doc["pass_obf"] | "", MAX_PASS, &ok, &tooLong);
  if (!ok || tooLong) pass_.clear();
  sinceId_ = std::strtoull(doc["since"] | "0", nullptr, 10);
  return true;
}

bool ServerStore::set(const std::string& base, const std::string& user, const std::string& password) {
  std::string b;
  for (const char c : base)
    if (static_cast<unsigned char>(c) > 0x20) b.push_back(c);
  if (b.empty()) return false;
  if (b.rfind("http://", 0) != 0 && b.rfind("https://", 0) != 0) {
    if (b.find("://") != std::string::npos) return false;
    b = "https://" + b;
  }
  while (!b.empty() && b.back() == '/') b.pop_back();
  if (b.size() < 11 || b.size() > MAX_BASE || user.empty() || user.size() > MAX_USER || password.empty() ||
      password.size() > MAX_PASS)
    return false;
  if (b != base_ || user != user_) sinceId_ = 0;  // another server / account: start over
  base_ = b;
  user_ = user;
  pass_ = password;
  return true;
}

void ServerStore::clear() {
  base_.clear();
  user_.clear();
  pass_.clear();
  sinceId_ = 0;
}

ServerStore& store() {
  static bool loaded = false;
  ServerStore& s = ServerStore::getInstance();
  if (!loaded) {
    loaded = true;
    s.loadFromFile();  // a missing file = not configured
  }
  return s;
}

std::string feedUrl() { return "fever:" + store().base(); }
uint32_t feedHash() {
  const std::string u = feedUrl();
  return fnv1a32(u.data(), u.size());
}
std::string hostName() {
  const std::string& b = store().base();
  size_t p = b.find("://");
  p = p == std::string::npos ? 0 : p + 3;
  size_t e = p;
  while (e < b.size() && b[e] != '/' && b[e] != '?' && b[e] != '#') e++;
  return b.substr(p, e - p);
}

// ---- helpers ------------------------------------------------------------------------------------------------------

namespace {
constexpr size_t MAX_ANSWER_BYTES = 2 * 1024 * 1024;  // one items answer (50 items with html)
constexpr size_t MAX_SMALL_ANSWER = 512 * 1024;       // feeds / unread_item_ids
constexpr size_t MAX_UNREAD_IDS = 20000;
constexpr size_t MAX_FEED_TITLES = 300;
constexpr size_t MAX_MARKS_PER_SYNC = 200;
constexpr uint16_t MAX_PAGES_PER_SYNC = 8;
constexpr size_t SNIPPET_BYTES = 140;

using RssSync::FeedResult;

bool tlsHeapOk() {
  return heap_caps_get_free_size(MALLOC_CAP_INTERNAL) >= HttpDownloader::MIN_TLS_FREE_HEAP &&
         heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) >= HttpDownloader::MIN_TLS_MAX_ALLOC;
}

enum class Req : uint8_t { Ok, BadAddress, Net, Http, Auth, NotFound, TooBig, Aborted, Timeout, Memory, Json, Clock, Tls, Redirect };

struct Ctx {
  freeink::SecureHttpClient& http;
  std::string apiUrl;   // ".../?api"
  std::string keyBody;  // "api_key=<md5>" (a hash, but still never logged)
  std::function<bool()> abortFn;
  bool timedOut = false;
  int lastStatus = 0;
  bool clockOk = false;  // synced for the certificate check
};

// A redirect the key may follow: the same origin, or the http -> https upgrade of the same host.
bool sameServer(const std::string& from, const std::string& to) {
  const std::string a = freeink::fetchOrigin(from);
  const std::string b = freeink::fetchOrigin(to);
  if (a == b) return true;
  return a.rfind("http://", 0) == 0 && a.size() > 10 && a.compare(a.size() - 3, 3, ":80") == 0 &&
         b == "https://" + a.substr(7, a.size() - 10) + ":443";
}

std::string md5Hex(const std::string& s) {
  MD5Builder md5;
  md5.begin();
  md5.add(s.c_str());
  md5.calculate();
  return std::string(md5.toString().c_str());
}

std::string apiUrlOf(const std::string& base) {
  if (base.find('?') != std::string::npos) return base + "&api";
  if (base.size() > 4 && base.compare(base.size() - 4, 4, ".php") == 0) return base + "?api";
  return base + "/?api";
}

std::string u64s(uint64_t v) { return std::to_string(v); }

uint64_t u64Of(JsonVariantConst v) {
  if (v.is<const char*>()) return std::strtoull(v.as<const char*>(), nullptr, 10);
  return v.as<uint64_t>();
}

// POST <apiUrl><query> with body api_key=...<extra>; the answer goes into `out` (limit cap).
Req call(Ctx& c, const char* query, const std::string& extra, PsBuffer& out, const size_t cap) {
  std::string url = c.apiUrl + query;
  const std::string body = c.keyBody + extra;
  // The client does not follow redirects here: it would replay the key to whatever host is named.
  for (int hop = 0;; ++hop) {
    out.clear();
    out.setLimit(cap);
    if (url.rfind("https://", 0) == 0 && !tlsHeapOk()) {
      c.http.end();  // a kept-alive session of another host may hold the memory
      if (!tlsHeapOk()) return Req::Memory;
    }
    const bool verify = tls_trust::needsVerification(url);
    if (verify && !c.clockOk) {
      c.clockOk = tls_trust::syncClock();
      if (!c.clockOk) return Req::Clock;
    }
    if (!c.http.begin(url)) return Req::BadAddress;
    tls_trust::apply(c.http, verify);
    c.http.addHeader("Accept", "application/json");
    c.http.addHeader("Content-Type", "application/x-www-form-urlencoded");
    bool tooBig = false;
    const int status = c.http.sendRequest(
        "POST", reinterpret_cast<const uint8_t*>(body.data()), body.size(),
        [&](const uint8_t* d, const size_t n) {
          if (!out.append(reinterpret_cast<const char*>(d), n)) {
            tooBig = true;
            return false;
          }
          return true;
        },
        c.abortFn);
    c.lastStatus = status < 0 ? 0 : status;
    if (tooBig) return Req::TooBig;
    if (status < 0) {
      if (c.timedOut) return Req::Timeout;
      if (c.abortFn && c.abortFn()) return Req::Aborted;
      return verify && c.http.tcpConnected() ? Req::Tls : Req::Net;
    }
    if (status == 301 || status == 302 || status == 303 || status == 307 || status == 308) {
      std::string next;
      const std::string location = c.http.getHeader("location");
      if (hop >= 5 || location.empty() || !freeink::SecureHttpClient::resolveUrl(url, location, next) ||
          !sameServer(url, next))
        return Req::Redirect;
      url = next;
      continue;
    }
    if (status == 401 || status == 403) return Req::Auth;
    if (status == 404) return Req::NotFound;
    if (status < 200 || status >= 300) return Req::Http;
    if (!c.http.responseComplete())
      return c.timedOut ? Req::Timeout : (c.abortFn && c.abortFn() ? Req::Aborted : Req::Net);
    return Req::Ok;
  }
}

const char* reqError(const Req r, const int status, char* buf, const size_t n) {
  switch (r) {
    case Req::BadAddress: return "bad server address";
    case Req::Net: return "no answer from the server";
    case Req::Http:
      std::snprintf(buf, n, "server error HTTP %d", status);
      return buf;
    case Req::Auth: return "login failed (user / password)";
    case Req::NotFound: return "Fever API not found (address / plugin)";
    case Req::TooBig: return "server answer too large";
    case Req::Aborted: return "cancelled";
    case Req::Timeout: return "time limit (partly synced)";
    case Req::Memory: return "not enough memory";
    case Req::Json: return "answer is not Fever JSON";
    case Req::Clock: return "clock not set: cannot check the certificate";
    case Req::Tls: return "secure connection failed (certificate?)";
    case Req::Redirect: return "server redirects elsewhere (address)";
    default: return "failed";
  }
}

// Parses `buf` (an object) with a filter into doc. Json error -> false.
bool parse(const PsBuffer& buf, JsonDocument& doc, const JsonDocument& filter) {
  const DeserializationError err =
      deserializeJson(doc, buf.data(), buf.size(), DeserializationOption::Filter(filter));
  if (err) {
    LOG_ERR("FEVER", "JSON: %s", err.c_str());
    return false;
  }
  return !doc.overflowed();
}

// "auth" of an answer: 1 = ok. Missing (a non-Fever page answered 200) = Json error.
Req checkAuth(const PsBuffer& buf) {
  JsonDocument filter;
  filter["auth"] = true;
  JsonDocument doc(JsonPsramAllocator::instance());
  if (!parse(buf, doc, filter) || doc["auth"].isNull()) return Req::Json;
  return u64Of(doc["auth"]) == 1 ? Req::Ok : Req::Auth;
}

struct FeedTitle {
  uint64_t id;
  PsString title;
};

const PsString* titleOf(const PsVector<FeedTitle>& t, const uint64_t id) {
  for (const FeedTitle& f : t)
    if (f.id == id) return &f.title;
  return nullptr;
}

std::string absoluteImage(const PsString& img, const PsString& link, const std::string& base) {
  if (img.empty()) return std::string();
  std::string s(img.c_str());
  const auto isHttp = [](const std::string& u) { return u.rfind("http://", 0) == 0 || u.rfind("https://", 0) == 0; };
  if (!isHttp(s)) {
    std::string abs;
    if (!freeink::SecureHttpClient::resolveUrl(link.empty() ? base : std::string(link.c_str()), s, abs)) return std::string();
    s = abs;
  }
  if (!isHttp(s) || s.size() > MAX_IMAGE_URL_BYTES) return std::string();
  return s;
}

std::string hostOfUrl(const std::string& url) {
  size_t p = url.find("://");
  p = p == std::string::npos ? 0 : p + 3;
  size_t e = p;
  while (e < url.size() && url[e] != '/' && url[e] != '?' && url[e] != '#' && url[e] != ':') e++;
  return url.substr(p, e - p);
}

void setLabel(RssSync::Progress& p, const std::string& s) {
  const size_t n = utf8Prefix(s.c_str(), s.size(), sizeof(p.label) - 1);
  std::memcpy(p.label, s.c_str(), n);
  p.label[n] = '\0';
}

// The numbers of "unread_item_ids":"1,2,3" into ids (sorted). False when the key is missing or too many.
bool parseUnreadIds(const PsBuffer& buf, PsVector<uint64_t>& ids) {
  const char* s = buf.data();
  const char* key = std::strstr(s, "\"unread_item_ids\"");
  if (!key) return false;
  const char* p = std::strchr(key + 17, ':');
  if (!p) return false;
  p++;
  while (*p == ' ') p++;
  if (*p == '"') p++;  // string form; an array form ([1,2]) is read the same way below
  else if (*p == '[') p++;
  while (*p && *p != '"' && *p != ']' && *p != '}') {
    while (*p == ',' || *p == ' ') p++;
    if (*p < '0' || *p > '9') break;
    char* end = nullptr;
    const uint64_t v = std::strtoull(p, &end, 10);
    if (end == p) break;
    if (ids.size() >= MAX_UNREAD_IDS) return false;
    ids.push_back(v);
    p = end;
    if (*p == '"') p++;  // numbers quoted one by one
  }
  std::sort(ids.begin(), ids.end());
  return true;
}

uint32_t articleHash(const uint64_t id) {
  const std::string k = "fever:" + u64s(id);
  const uint32_t h = fnv1a32(k.data(), k.size());
  return h ? h : 1;
}

}  // namespace

// ---- sync ---------------------------------------------------------------------------------------------------------

RssSync::FeedResult sync(freeink::SecureHttpClient& http, const RssSync::Options& opt, RssSync::Progress& progress,
                         const RssSync::ProgressFn& onProgress, const bool images) {
  FeedResult r;
  ServerStore& cfg = store();
  r.hash = feedHash();
  if (!cfg.configured()) {
    r.error = "no server set";
    return r;
  }
  const uint32_t t0 = millis();
  Ctx c{http, apiUrlOf(cfg.base()), "api_key=" + md5Hex(cfg.user() + ":" + cfg.password()), nullptr};
  c.abortFn = [&c, &opt, t0]() {
    if (opt.shouldAbort && opt.shouldAbort()) return true;
    if (millis() - t0 > opt.serverTimeMs) {
      c.timedOut = true;
      return true;
    }
    return false;
  };
  const std::string host = hostName();
  setLabel(progress, host);
  if (onProgress) onProgress(progress);

  char errBuf[32];
  const auto fail = [&](const Req q) {
    r.status = static_cast<int16_t>(c.lastStatus);
    r.error = reqError(q, c.lastStatus, errBuf, sizeof(errBuf));
    LOG_ERR("FEVER", "%s: %s", host.c_str(), r.error.c_str());
  };

  RssIndex index;
  if (!index.load(r.hash)) LOG_ERR("FEVER", "index damaged: starting fresh");
  r.unread = index.unreadCount();
  r.total = static_cast<uint16_t>(index.size());
  if (WiFi.status() != WL_CONNECTED) {
    r.error = "Wi-Fi not connected";
    return r;
  }
  Storage.mkdir(RssPaths::feedDir(r.hash).c_str());

  // The client is shared with the feeds, which are not checked: drop its connection before the key is sent,
  // and hand it back unverified and following redirects.
  struct ClientRestore {
    freeink::SecureHttpClient& http;
    void now() const {
      http.setInsecure();
      http.setFollowRedirects(5);
    }
    ~ClientRestore() { now(); }
  } const restore{http};
  http.end();
  http.setFollowRedirects(0);

  PsBuffer ans(MAX_SMALL_ANSWER);

  // 1. login
  Req q = call(c, "", "", ans, MAX_SMALL_ANSWER);
  if (q == Req::Ok) q = checkAuth(ans);
  if (q != Req::Ok) {
    fail(q);
    return r;
  }
  r.status = 200;
  bool indexDirty = false;

  // 2. local read state -> server
  size_t marks = 0;
  for (size_t i = 0; i < index.size() && marks < MAX_MARKS_PER_SYNC; i++) {
    RssArticle& a = index.at(i);
    if (a.extId == 0 || !readMarkPending(a.read, a.extSent)) continue;
    if (c.abortFn()) break;
    const char* as = a.read ? "&mark=item&as=read&id=" : "&mark=item&as=unread&id=";
    q = call(c, "", as + u64s(a.extId), ans, 16 * 1024);
    if (q == Req::Auth || q == Req::NotFound || q == Req::Aborted || q == Req::Timeout || q == Req::Memory) {
      fail(q);
      break;
    }
    if (q != Req::Ok) break;  // network trouble: the rest stays queued (extSent stays false)
    a.extSent = a.read;
    indexDirty = true;
    marks++;
  }
  if (!r.error.empty()) {
    if (indexDirty) index.save();
    r.unread = index.unreadCount();
    return r;
  }

  // 3. server read state -> local (articles read elsewhere)
  q = call(c, "&unread_item_ids", "", ans, MAX_SMALL_ANSWER);
  if (q == Req::Ok) {
    PsVector<uint64_t> unreadIds;
    if (parseUnreadIds(ans, unreadIds)) {
      for (size_t i = 0; i < index.size(); i++) {
        RssArticle& a = index.at(i);
        if (a.extId == 0 || a.read || a.extSent) continue;  // extSent here: "unread" not delivered yet
        if (!std::binary_search(unreadIds.begin(), unreadIds.end(), a.extId)) {
          a.read = true;
          a.extSent = true;
          indexDirty = true;
        }
      }
    }
  } else if (q == Req::Aborted || q == Req::Timeout || q == Req::Auth) {
    fail(q);
    if (indexDirty) index.save();
    return r;
  }

  // 4. feed titles (small, only used for the article headers)
  PsVector<FeedTitle> titles;
  q = call(c, "&feeds", "", ans, MAX_SMALL_ANSWER);
  if (q == Req::Ok) {
    JsonDocument filter;
    filter["feeds"][0]["id"] = true;
    filter["feeds"][0]["title"] = true;
    JsonDocument doc(JsonPsramAllocator::instance());
    if (parse(ans, doc, filter)) {
      for (JsonObjectConst o : doc["feeds"].as<JsonArrayConst>()) {
        if (titles.size() >= MAX_FEED_TITLES) break;
        FeedTitle t;
        t.id = u64Of(o["id"]);
        const char* s = o["title"] | "";
        assignClean(t.title, s, std::strlen(s), 60);
        titles.push_back(std::move(t));
      }
    }
  } else if (q == Req::Aborted || q == Req::Timeout) {
    fail(q);
    if (indexDirty) index.save();
    return r;
  }
  ans.release();

  // 5. new items
  PsBuffer readable(MAX_ARTICLE_BYTES);
  PsVector<uint32_t> imageWanted;
  bool writeFailed = false;
  bool capHit = false;
  uint64_t since = cfg.sinceId();
  uint64_t cursor = since;
  bool pageError = false;
  for (uint16_t page = 0; page < MAX_PAGES_PER_SYNC && r.error.empty(); page++) {
    if (c.abortFn()) {
      fail(c.timedOut ? Req::Timeout : Req::Aborted);
      break;
    }
    if (r.newItems >= opt.maxServerItems) {
      capHit = true;
      break;
    }
    PsBuffer body(MAX_ANSWER_BYTES);
    const std::string query = cursor ? "&items&since_id=" + u64s(cursor) : std::string("&items");
    q = call(c, query.c_str(), "", body, MAX_ANSWER_BYTES);
    if (q != Req::Ok) {
      fail(q);
      pageError = true;
      break;
    }
    JsonDocument filter;
    filter["auth"] = true;
    JsonObject f0 = filter["items"][0].to<JsonObject>();
    f0["id"] = true;
    f0["feed_id"] = true;
    f0["title"] = true;
    f0["url"] = true;
    f0["html"] = true;
    f0["created_on_time"] = true;
    f0["is_read"] = true;
    JsonDocument doc(JsonPsramAllocator::instance());
    const bool parsed = parse(body, doc, filter);
    body.release();
    if (!parsed || doc["auth"].isNull()) {
      fail(Req::Json);
      pageError = true;
      break;
    }
    if (u64Of(doc["auth"]) != 1) {
      fail(Req::Auth);
      pageError = true;
      break;
    }
    JsonArrayConst items = doc["items"].as<JsonArrayConst>();
    const size_t count = items.size();
    if (count == 0) break;  // caught up
    uint64_t pageMax = cursor;
    for (JsonObjectConst it : items) {
      const uint64_t id = u64Of(it["id"]);
      if (id == 0) continue;
      pageMax = std::max(pageMax, id);
      if ((it["is_read"] | 0) != 0) continue;
      if (r.newItems >= opt.maxServerItems) {
        capHit = true;
        pageMax = cursor;  // do not skip the rest of this page next time: re-read it (known ones are skipped)
        break;
      }
      const uint32_t h = articleHash(id);
      if (index.contains(h)) continue;

      RssArticle a;
      a.hash = h;
      a.extId = id;
      const char* title = it["title"] | "";
      assignClean(a.title, title, std::strlen(title), 300);
      const char* url = it["url"] | "";
      if (std::strncmp(url, "http://", 7) == 0 || std::strncmp(url, "https://", 8) == 0)
        a.link.assign(url, std::min(std::strlen(url), static_cast<size_t>(1024)));
      a.published = static_cast<uint32_t>(u64Of(it["created_on_time"]));
      a.fetched = nowUnix();
      if (a.title.empty()) a.title = a.link.empty() ? PsString("(untitled)") : a.link;
      const char* html = it["html"] | "";
      const size_t htmlLen = std::strlen(html);
      {
        PsString img;
        if (RssText::firstImage(html, htmlLen, img, MAX_IMAGE_URL_BYTES)) {
          const std::string abs = absoluteImage(img, a.link, cfg.base());
          if (!abs.empty()) a.image.assign(abs.data(), abs.size());
        }
      }
      const PsString* ft = titleOf(titles, u64Of(it["feed_id"]));

      readable.clear();
      char date[11];
      RssText::formatDate(a.published, date);
      const std::string linkHost = a.link.empty() ? std::string() : hostOfUrl(std::string(a.link.c_str()));
      const std::string origin = ft && !ft->empty() ? std::string(ft->c_str()) : linkHost;
      if (date[0] || !origin.empty()) {
        readable.append("<p>");
        RssText::appendEscaped(readable, date, std::strlen(date));
        if (date[0] && !origin.empty()) readable.append(" - ");
        RssText::appendEscaped(readable, origin.data(), origin.size());
        readable.append("</p>\n");
      }
      const size_t headerBytes = readable.size();
      RssText::toReadable(html, htmlLen, true, readable);
      if (readable.size() == headerBytes)
        readable.append("<p>(The server has no text for this article. Hold the article to fetch the web page.)</p>\n");
      RssText::toPlain(html, htmlLen, true, a.snippet, SNIPPET_BYTES);
      if (ft && !ft->empty()) {
        PsString s = *ft;
        s += ": ";
        s += a.snippet;
        a.snippet = std::move(s);
        a.snippet.resize(utf8Prefix(a.snippet.data(), a.snippet.size(), 190));
      }
      if (!writeFileAtomic("RSS", RssPaths::articlePath(r.hash, h), readable.data(), readable.size())) {
        writeFailed = true;
        pageMax = cursor;
        break;
      }
      a.bodyBytes = static_cast<uint32_t>(readable.size());
      if (images && !a.image.empty() && imageWanted.size() < opt.maxImagesPerFeed) imageWanted.push_back(h);
      index.insert(std::move(a));
      indexDirty = true;
      r.newItems++;
      progress.newArticles++;
      if (onProgress) onProgress(progress);
    }
    doc.clear();
    if (writeFailed) {
      r.error = "SD card write failed";
      break;
    }
    // Advance only after the whole page was handled; the server returns items in ascending id order after since_id.
    if (pageMax > cursor) cursor = pageMax;
    // The cursor goes to disk only after the articles below it are listed in the saved index.
    if (indexDirty) {
      index.trim();
      if (!index.save()) {
        r.error = "SD card write failed";
        break;
      }
      indexDirty = false;
    }
    if (cursor != cfg.sinceId()) {
      cfg.setSinceId(cursor);
      cfg.saveToFile();
    }
    if (capHit || count < 50 || pageMax == since) break;  // caught up / capped / no progress
    since = cursor;
  }
  (void)pageError;

  // 6. pictures (what is left of the time)
  restore.now();  // no key in these requests, and they may come from any host
  for (const uint32_t h : imageWanted) {
    if (c.abortFn()) break;
    const int i = index.indexOfHash(h);
    if (i < 0) continue;
    const std::string img(index.at(static_cast<size_t>(i)).image.c_str());
    if (img.rfind("https://", 0) == 0 && !tlsHeapOk()) {
      http.end();
      if (!tlsHeapOk()) break;
    }
    const CoverCache::FetchResult fr = CoverCache::fetchWith(http, img, THUMB_W, THUMB_H, c.abortFn);
    if (fr == CoverCache::FetchResult::Ok) r.images++;
    if (fr == CoverCache::FetchResult::NotReady || fr == CoverCache::FetchResult::Aborted) break;
  }

  if (indexDirty) {
    index.trim();
    if (!index.save()) {
      r.error = "SD card write failed";
    }
  }
  r.unread = index.unreadCount();
  r.total = static_cast<uint16_t>(index.size());
  r.ok = r.error.empty();
  LOG_INF("FEVER", "%s: %u new, %u marked read, %u images, %u ms%s%s", host.c_str(), (unsigned)r.newItems,
          (unsigned)marks, (unsigned)r.images, (unsigned)(millis() - t0), r.error.empty() ? "" : ", ",
          r.error.c_str());
  return r;
}

}  // namespace fever
}  // namespace rss

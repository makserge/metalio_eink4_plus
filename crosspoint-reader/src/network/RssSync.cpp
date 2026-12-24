#include "RssSync.h"

#include <Arduino.h>
#include <HalStorage.h>
#include <Logging.h>
#include <Memory.h>
#include <ResumableFetch.h>  // freeink::fetchOrigin
#include <SecureHttpClient.h>
#include <WiFi.h>
#include <esp_heap_caps.h>
#include <esp_idf_version.h>
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 1, 0)
#include <freertos/idf_additions.h>
#define RSSSYNC_PSRAM_STACK 1
#else
#define RSSSYNC_PSRAM_STACK 0
#endif

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <new>
#include <string>

#include "HttpDownloader.h"
#include "RssFever.h"
#include "RssParser.h"
#include "RssRules.h"
#include "RssStore.h"
#include "WifiPowerSaveGuard.h"

namespace rss {
namespace RssSync {

namespace {
// CoverCache's worker runs the image converters on 12 KB; here they run below syncAll/syncFeed frames
// (fetchWith), so 4 KB more (the stack is in PSRAM when the IDF allows it).
constexpr uint32_t STACK_BYTES = 16 * 1024;
constexpr UBaseType_t TASK_PRIORITY = 1;
constexpr size_t MAX_ITEMS_PARSED = 300;     // items looked at per feed (new or known)
constexpr size_t DRAIN_AFTER_STOP = 256 * 1024;  // keep reading a stopped feed this far to keep the socket
constexpr size_t SNIPPET_BYTES = 140;

bool tlsHeapOk() {
  return heap_caps_get_free_size(MALLOC_CAP_INTERNAL) >= HttpDownloader::MIN_TLS_FREE_HEAP &&
         heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) >= HttpDownloader::MIN_TLS_MAX_ALLOC;
}

bool wifiUp() { return WiFi.status() == WL_CONNECTED; }

std::string hostOf(const std::string& url) {
  size_t p = url.find("://");
  p = p == std::string::npos ? 0 : p + 3;
  size_t e = p;
  while (e < url.size() && url[e] != '/' && url[e] != '?' && url[e] != '#' && url[e] != ':') e++;
  return url.substr(p, e - p);
}

void setLabel(Progress& p, const char* s) {
  const size_t n = utf8Prefix(s, std::strlen(s), sizeof(p.label) - 1);
  std::memcpy(p.label, s, n);
  p.label[n] = '\0';
}

void configure(freeink::SecureHttpClient& http, const Options& opt) {
  http.setTimeout(opt.requestTimeoutMs);
  http.setInsecure();  // feeds, pages, pictures: not checked (fever::sync checks its server, see TlsTrust.h)
  http.setUserAgent("CrossPoint-ESP32-" CROSSPOINT_VERSION);
  http.setFollowRedirects(5);
  http.setReuse(true);
}

struct FeedContext {
  freeink::SecureHttpClient& http;
  const FeedJob& job;
  const Options& opt;
  Progress& progress;
  const ProgressFn& onProgress;
  bool images;  // the CoverCache picture namespace is open (CoverCache::begin succeeded)
};

// Absolute http(s) address of an item's picture (relative ones against the article link, else the feed).
std::string resolveImage(const RssItem& it, const PsString& articleLink, const std::string& feedUrl) {
  if (it.image.empty()) return std::string();
  std::string img(it.image.c_str());
  const auto isHttp = [](const std::string& u) { return u.rfind("http://", 0) == 0 || u.rfind("https://", 0) == 0; };
  if (!isHttp(img)) {
    const std::string base = articleLink.empty() ? feedUrl : std::string(articleLink.c_str());
    std::string abs;
    if (!freeink::SecureHttpClient::resolveUrl(base, img, abs)) return std::string();
    img = abs;
  }
  if (!isHttp(img) || img.size() > MAX_IMAGE_URL_BYTES) return std::string();
  return img;
}

// ---- feed autodiscovery (a plain site address answers with an HTML page) ---------------------------------------

constexpr size_t HTML_SCAN_BYTES = 64 * 1024;  // how much of the page is kept and scanned for <link rel=alternate>
constexpr size_t MAX_TAG_BYTES = 2048;         // a <link ...> tag longer than this is ignored

inline bool isWs(const char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f'; }
inline char lower(const char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + 32) : c; }

// Case-insensitive: does [s, s+n) start with the (lower-case) literal?
bool startsWithCi(const char* s, const size_t n, const char* lit) {
  const size_t m = std::strlen(lit);
  if (n < m) return false;
  for (size_t i = 0; i < m; i++)
    if (lower(s[i]) != lit[i]) return false;
  return true;
}

bool equalsCi(const char* s, const size_t n, const char* lit) {
  return std::strlen(lit) == n && startsWithCi(s, n, lit);
}

// First bytes of a body without leading BOM / white space.
void skipLead(const char*& s, size_t& n) {
  if (n >= 3 && static_cast<uint8_t>(s[0]) == 0xEF && static_cast<uint8_t>(s[1]) == 0xBB &&
      static_cast<uint8_t>(s[2]) == 0xBF) {
    s += 3;
    n -= 3;
  }
  while (n > 0 && isWs(*s)) {
    s++;
    n--;
  }
}

// The answer is an HTML page (not a feed): Content-Type text/html unless the body is clearly XML, or the body
// starts with <!doctype html / <html.
bool looksLikeHtml(const char* d, size_t n, const std::string& contentType) {
  skipLead(d, n);
  if (startsWithCi(d, n, "<!doctype html") || startsWithCi(d, n, "<html")) return true;
  if (contentType.find("text/html") == std::string::npos) return false;
  return !(startsWithCi(d, n, "<?xml") || startsWithCi(d, n, "<rss") || startsWithCi(d, n, "<feed") ||
           startsWithCi(d, n, "<rdf"));
}

// Replaces "&amp;" by "&" (the only entity that matters in an address).
void unescapeAmp(std::string& s) {
  size_t p = 0;
  while ((p = s.find("&amp;", p)) != std::string::npos) s.replace(p, 5, "&"), p++;
}

// Looks at one <link ...> tag body [p, e) (after "<link"): true and `href` set when it is
// rel=alternate with type application/rss+xml or application/atom+xml.
bool feedLinkTag(const char* p, const char* e, std::string& href) {
  bool rel = false, type = false;
  std::string h;
  while (p < e) {
    while (p < e && (isWs(*p) || *p == '/')) p++;
    const char* name = p;
    while (p < e && !isWs(*p) && *p != '=' && *p != '/') p++;
    const size_t nameLen = static_cast<size_t>(p - name);
    while (p < e && isWs(*p)) p++;
    const char* val = p;
    size_t valLen = 0;
    if (p < e && *p == '=') {
      p++;
      while (p < e && isWs(*p)) p++;
      if (p < e && (*p == '"' || *p == '\'')) {
        const char q = *p++;
        val = p;
        while (p < e && *p != q) p++;
        valLen = static_cast<size_t>(p - val);
        if (p < e) p++;
      } else {
        val = p;
        while (p < e && !isWs(*p)) p++;
        valLen = static_cast<size_t>(p - val);
      }
    } else {
      valLen = 0;
    }
    if (nameLen == 0) continue;
    if (equalsCi(name, nameLen, "rel")) {
      // a space separated token list: "alternate", "alternate feed" ...
      const char* t = val;
      const char* te = val + valLen;
      while (t < te) {
        while (t < te && isWs(*t)) t++;
        const char* s = t;
        while (t < te && !isWs(*t)) t++;
        if (equalsCi(s, static_cast<size_t>(t - s), "alternate")) rel = true;
      }
    } else if (equalsCi(name, nameLen, "type")) {
      const char* te = val;
      while (te < val + valLen && *te != ';' && !isWs(*te)) te++;
      const size_t tl = static_cast<size_t>(te - val);
      type = equalsCi(val, tl, "application/rss+xml") || equalsCi(val, tl, "application/atom+xml");
    } else if (equalsCi(name, nameLen, "href")) {
      h.assign(val, std::min(valLen, static_cast<size_t>(RssStore::MAX_URL_BYTES)));
    }
  }
  if (!rel || !type || h.empty()) return false;
  href = h;
  return true;
}

// Scans the first bytes of an HTML page for the first <link rel="alternate" type="application/rss+xml|atom+xml"
// href="...">. Bounded: single pass over `n` bytes, no allocation except the result. The address is resolved
// against `base` (the page address) and must be http(s).
bool discoverFeedUrl(const char* html, const size_t n, const std::string& base, std::string& out) {
  const char* p = html;
  const char* const end = html + n;
  while (p < end) {
    const char* lt = static_cast<const char*>(std::memchr(p, '<', static_cast<size_t>(end - p)));
    if (!lt) break;
    p = lt + 1;
    if (startsWithCi(lt, static_cast<size_t>(end - lt), "<!--")) {  // comments may hold commented-out links
      const char* c = lt + 4;
      while (c + 2 < end && !(c[0] == '-' && c[1] == '-' && c[2] == '>')) c++;
      p = c + 2 < end ? c + 3 : end;
      continue;
    }
    if (!startsWithCi(lt, static_cast<size_t>(end - lt), "<link") || lt + 5 >= end || !(isWs(lt[5]) || lt[5] == '/'))
      continue;
    // find the closing '>' outside quotes, at most MAX_TAG_BYTES
    const char* q = lt + 5;
    const char* lim = std::min(end, lt + MAX_TAG_BYTES);
    char quote = 0;
    while (q < lim && (quote || *q != '>')) {
      if (quote) {
        if (*q == quote) quote = 0;
      } else if (*q == '"' || *q == '\'') {
        quote = *q;
      }
      q++;
    }
    if (q >= lim) continue;  // unterminated or too long
    std::string href;
    if (feedLinkTag(lt + 5, q, href)) {
      unescapeAmp(href);
      std::string abs;
      if (freeink::SecureHttpClient::resolveUrl(base, href, abs) &&
          (abs.rfind("http://", 0) == 0 || abs.rfind("https://", 0) == 0) && abs.size() <= RssStore::MAX_URL_BYTES) {
        out = abs;
        return true;
      }
    }
    p = q;
  }
  return false;
}

// Saves the linked page of an article as raw HTML (<hash>.html) for WebPageProbe to extract on opening.
uint32_t savePage(FeedContext& c, const uint32_t feedHash, const std::string& link, const uint32_t itemHash,
                  const std::function<bool()>& abortFn) {
  const std::string path = RssPaths::pagePath(feedHash, itemHash);
  const std::string part = path + ".part";
  if (Storage.exists(part.c_str())) Storage.remove(part.c_str());
  HalFile file;
  if (!Storage.openFileForWrite("RSS", part, file)) return 0;
  if (!c.http.begin(link)) {
    file.close();
    Storage.remove(part.c_str());
    return 0;
  }
  c.http.addHeader("Accept", "text/html,application/xhtml+xml;q=0.9,*/*;q=0.3");
  size_t got = 0;
  bool fileError = false;
  const int status = c.http.GET(
      [&](const uint8_t* d, const size_t n) {
        if (got + n > MAX_PAGE_BYTES) return false;
        if (file.write(d, n) != n) {
          fileError = true;
          return false;
        }
        got += n;
        return true;
      },
      abortFn);
  file.close();
  const std::string type = c.http.getHeader("content-type");
  const bool html = type.empty() || type.find("html") != std::string::npos;
  if (status >= 200 && status < 300 && c.http.responseComplete() && !fileError && got > 0 && html &&
      Storage.replaceFile(part.c_str(), path.c_str())) {
    return static_cast<uint32_t>(got);
  }
  LOG_INF("RSS", "page not saved (HTTP %d, %u B, %s): %s", status, (unsigned)got, type.c_str(), link.c_str());
  if (Storage.exists(part.c_str())) Storage.remove(part.c_str());
  return 0;
}

FeedResult syncFeed(FeedContext& c) {
  FeedResult r;
  r.hash = c.job.hash;
  std::string url(c.job.url.c_str());   // replaced by the discovered feed address after an HTML answer
  uint32_t feedHash = c.job.hash;       // names the article folder: follows `url` (r.hash keeps the job's hash)
  const uint32_t t0 = millis();
  bool timedOut = false;
  const std::function<bool()> abortFn = [&]() {
    if (c.opt.shouldAbort && c.opt.shouldAbort()) return true;
    if (millis() - t0 > c.opt.perFeedTimeMs) {
      timedOut = true;
      return true;
    }
    return false;
  };

  RssIndex index;
  if (!index.load(c.job.hash)) LOG_ERR("RSS", "index of %08lx damaged: starting fresh", (unsigned long)c.job.hash);
  r.unread = index.unreadCount();
  r.total = static_cast<uint16_t>(index.size());

  if (!wifiUp()) {
    r.error = "Wi-Fi not connected";
    return r;
  }
  if (url.rfind("https://", 0) == 0 && !tlsHeapOk()) {
    // The kept-alive session of another host may hold the memory: drop it and look again.
    c.http.end();
    if (!tlsHeapOk()) {
      LOG_ERR("RSS", "heap too low for https: free=%u", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
      r.error = "not enough memory";
      return r;
    }
  }
  Storage.mkdir(RssPaths::feedDir(c.job.hash).c_str());

  PsBuffer readable(MAX_ARTICLE_BYTES);
  PsVector<uint32_t> pageWanted;
  PsVector<uint32_t> imageWanted;
  bool writeFailed = false;
  bool capHit = false;  // more new articles than maxNewItemsPerFeed: keep no validators, fetch the rest next time

  size_t position = 0;  // of the item in the feed
  const auto onItem = [&](const RssItem& it) -> bool {
    const size_t pos = position++;
    const uint32_t h = it.identityHash();
    if (h == 0 || index.contains(h)) return true;
    // Older than everything a full index keeps: it would be saved, trimmed and fetched again next time.
    uint32_t cutoff = 0;
    if (index.size() >= RssIndex::MAX_ITEMS) {
      const RssArticle& last = index.at(RssIndex::MAX_ITEMS - 1);
      cutoff = last.published ? last.published : last.fetched;
    }
    if (beyondIndexLimit(it.published, pos, index.size(), it.published ? it.published : nowUnix(), cutoff,
                         RssIndex::MAX_ITEMS))
      return true;
    if (r.newItems >= c.opt.maxNewItemsPerFeed) {
      capHit = true;
      return false;  // feeds list newest first: the rest is older
    }

    RssArticle a;
    a.hash = h;
    assignClean(a.title, it.title.data(), it.title.size(), 300);
    if (!it.link.empty()) {
      std::string link(it.link.c_str());
      if (link.rfind("http://", 0) != 0 && link.rfind("https://", 0) != 0) {
        std::string abs;
        if (freeink::SecureHttpClient::resolveUrl(url, link, abs)) link = abs;
      }
      a.link.assign(link.data(), std::min(link.size(), static_cast<size_t>(1024)));
    }
    {
      const std::string img = resolveImage(it, a.link, url);
      if (!img.empty()) a.image.assign(img.data(), img.size());
    }
    a.published = it.published;
    a.fetched = nowUnix();
    if (a.title.empty()) a.title = a.link.empty() ? PsString("(untitled)") : a.link;

    // Article text: a small header line, then the feed's own body.
    readable.clear();
    char date[11];
    RssText::formatDate(a.published, date);
    const std::string host = a.link.empty() ? std::string() : hostOf(std::string(a.link.c_str()));
    if (date[0] || !host.empty()) {
      readable.append("<p>");
      RssText::appendEscaped(readable, date, std::strlen(date));
      if (date[0] && !host.empty()) readable.append(" - ");
      RssText::appendEscaped(readable, host.data(), host.size());
      readable.append("</p>\n");
    }
    const size_t headerBytes = readable.size();
    const PsBuffer& body = it.body();
    const bool isHtml = it.bodyKind() == BodyKind::Html;
    RssText::toReadable(body.data(), body.size(), isHtml, readable);
    const size_t textBytes = readable.size() - headerBytes;
    if (textBytes == 0) readable.append("<p>(The feed has no text for this article. Hold the article to fetch the web page.)</p>\n");
    RssText::toPlain(body.data(), body.size(), isHtml, a.snippet, SNIPPET_BYTES);

    if (!writeFileAtomic("RSS", RssPaths::articlePath(feedHash, h), readable.data(), readable.size())) {
      writeFailed = true;
      return false;  // SD full or gone: stop this feed
    }
    a.bodyBytes = static_cast<uint32_t>(readable.size());
    const bool wantPage = !a.link.empty() &&
                          (c.job.fullPages || (c.opt.pageWhenBodyBelow && textBytes < c.opt.pageWhenBodyBelow));
    // Feeds that only have a short text get at most a few pages per sync (a full-pages feed gets maxPagesPerFeed).
    const size_t pageLimit = c.job.fullPages ? c.opt.maxPagesPerFeed : std::min<size_t>(c.opt.maxPagesPerFeed, 4);
    if (wantPage && pageWanted.size() < pageLimit) pageWanted.push_back(h);
    if (c.images && !a.image.empty() && imageWanted.size() < c.opt.maxImagesPerFeed) imageWanted.push_back(h);
    index.insert(std::move(a));
    r.newItems++;
    c.progress.newArticles++;
    if (c.onProgress) c.onProgress(c.progress);
    return true;
  };

  int status = 0;
  size_t bytes = 0;
  // Two rounds at most: the address as given, then (one hop only) the feed found on an HTML page.
  for (int hop = 0; hop < 2; hop++) {
  RssParser parser(onItem, MAX_ITEMS_PARSED);
  if (parser.failed()) {
    r.error = "out of memory";
    return r;
  }
  if (!c.http.begin(url)) {
    r.error = hop == 0 ? "bad address" : "bad feed address";
    return r;
  }
  c.http.addHeader("Accept",
                   "application/rss+xml, application/atom+xml, application/xml;q=0.9, text/xml;q=0.8, */*;q=0.5");
  if (hop == 0 && !c.job.etag.empty()) c.http.addHeader("If-None-Match", c.job.etag.c_str());
  if (hop == 0 && !c.job.lastModified.empty()) c.http.addHeader("If-Modified-Since", c.job.lastModified.c_str());

  bytes = 0;
  size_t drained = 0;
  bool tooBig = false;
  PsBuffer page(HTML_SCAN_BYTES);  // first bytes of an HTML answer (stays empty, no allocation, for a feed)
  int kind = 0;                    // 0 = first chunk not seen, 1 = HTML page, 2 = feed
  status = c.http.GET(
      [&](const uint8_t* d, const size_t n) {
        bytes += n;
        if (bytes > MAX_FEED_BYTES) {
          tooBig = true;
          return false;
        }
        if (kind == 0 && n > 0) {
          kind = looksLikeHtml(reinterpret_cast<const char*>(d), n, c.http.getHeader("content-type")) ? 1 : 2;
        }
        if (kind == 1) {
          if (!page.truncated()) page.append(reinterpret_cast<const char*>(d), n);  // the <head> is in the first 64 KB
          if (!page.truncated()) return true;
          drained += n;  // rest of the page is not needed: read on a little so the status stays valid
          return drained < DRAIN_AFTER_STOP;
        }
        if (parser.stopped() || parser.failed()) {
          drained += n;  // keep the connection reusable for a while
          return drained < DRAIN_AFTER_STOP;
        }
        parser.write(d, n);
        return true;
      },
      abortFn);
  r.status = static_cast<int16_t>(status < 0 ? 0 : status);

  if (kind == 1 && status >= 200 && status < 300) {
    std::string found;
    if (hop == 0 && !abortFn() && discoverFeedUrl(page.data(), page.size(), url, found) && found != url) {
      LOG_INF("RSS", "%s is a web page, feed found: %s", url.c_str(), found.c_str());
      page.release();
      url = found;
      feedHash = fnv1a32(url.data(), url.size());
      r.newUrl.assign(url.data(), url.size());
      index.load(feedHash);
      r.unread = index.unreadCount();
      r.total = static_cast<uint16_t>(index.size());
      Storage.mkdir(RssPaths::feedDir(feedHash).c_str());
      continue;  // fetch the feed (no validators: they belong to the page)
    }
    r.error = hop == 0 ? "no feed found on this page" : "not a feed";
    break;
  }

  if (status == 304) {
    r.ok = true;
    r.notModified = true;
    r.etag = c.job.etag;
    r.lastModified = c.job.lastModified;
  } else if (status >= 200 && status < 300) {
    // Validators belong to this answer; keep them only when the whole feed was read.
    const std::string etag = c.http.getHeader("etag");
    const std::string lastMod = c.http.getHeader("last-modified");
    const bool complete = !tooBig && !timedOut && (c.http.responseComplete() || parser.stopped());
    if (complete && !parser.stopped()) parser.finish();
    const bool parsed = !parser.failed() || parser.itemCount() > 0;
    // Articles saved before a time limit / cancel stay in the index (saved below), but the feed counts as
    // not synced and keeps no validators, so the next sync reads it again.
    r.ok = complete && parsed && !writeFailed && parser.format() != FeedFormat::Unknown;
    if (r.ok && !parser.failed() && !capHit) {
      r.etag.assign(etag.data(), std::min(etag.size(), static_cast<size_t>(200)));
      r.lastModified.assign(lastMod.data(), std::min(lastMod.size(), static_cast<size_t>(64)));
    }
    assignClean(r.title, parser.feedTitle().data(), parser.feedTitle().size(), RssStore::MAX_TITLE_BYTES);
    assignClean(r.siteLink, parser.siteLink().data(), parser.siteLink().size(), RssStore::MAX_URL_BYTES);
    if (!r.ok) {
      r.error = writeFailed                             ? "SD card write failed"
                : tooBig                                 ? "feed too large"
                : timedOut                               ? "time limit (partly synced)"
                : !complete                              ? (c.opt.shouldAbort && c.opt.shouldAbort() ? "cancelled"
                                                                                                     : "connection lost")
                : parser.format() == FeedFormat::Unknown ? "not a feed"
                                                         : parser.errorText();
      if (r.error.empty()) r.error = "unreadable feed";
    }
  } else if (status > 0) {
    char e[24];
    std::snprintf(e, sizeof(e), "HTTP %d", status);
    r.error = e;
  } else {
    r.error = timedOut ? "time limit" : (c.opt.shouldAbort && c.opt.shouldAbort()) ? "cancelled" : !c.http.tcpConnected() ? "no connection" : "no answer";
  }
  if (tooBig) r.error = "feed too large";
  if (timedOut && r.error.empty()) r.error = "time limit (partly synced)";
  break;
  }  // hop loop

  // Full pages of the new articles (same client: a page on the feed's host reuses the connection).
  for (const uint32_t h : pageWanted) {
    if (abortFn()) break;
    const int i = index.indexOfHash(h);
    if (i < 0) continue;
    RssArticle& a = index.at(static_cast<size_t>(i));
    const std::string link(a.link.c_str());
    if (link.rfind("https://", 0) == 0 && freeink::fetchOrigin(link) != freeink::fetchOrigin(url) && !tlsHeapOk()) {
      c.http.end();
      if (!tlsHeapOk()) break;
    }
    a.pageBytes = savePage(c, feedHash, link, h, abortFn);
    if (a.pageBytes) r.pages++;
  }

  // Pictures of the new articles: same client (a picture on an already open host reuses the session),
  // CoverCache converts, stores and LRU-evicts them. Last, with what is left of the feed's time.
  for (const uint32_t h : imageWanted) {
    if (abortFn()) break;
    const int i = index.indexOfHash(h);
    if (i < 0) continue;
    const std::string img(index.at(static_cast<size_t>(i)).image.c_str());
    if (img.rfind("https://", 0) == 0 && !tlsHeapOk()) {
      c.http.end();  // the kept-alive session of another host may hold the memory
      if (!tlsHeapOk()) break;
    }
    const CoverCache::FetchResult fr = CoverCache::fetchWith(c.http, img, THUMB_W, THUMB_H, abortFn);
    if (fr == CoverCache::FetchResult::Ok) r.images++;
    if (fr == CoverCache::FetchResult::NotReady || fr == CoverCache::FetchResult::Aborted) break;
  }

  if (r.newItems > 0 || r.pages > 0) {
    index.trim();
    if (!index.save()) {
      r.ok = false;
      r.error = "SD card write failed";
    }
  }
  r.unread = index.unreadCount();
  r.total = static_cast<uint16_t>(index.size());
  LOG_INF("RSS", "%s: HTTP %d, %u B, %u new, %u pages, %u images, %u ms%s%s", url.c_str(), status, (unsigned)bytes,
          (unsigned)r.newItems, (unsigned)r.pages, (unsigned)r.images, (unsigned)(millis() - t0),
          r.error.empty() ? "" : ", ", r.error.c_str());
  return r;
}

}  // namespace

// ---- UI-side helpers -----------------------------------------------------------------------------------------

Jobs jobsFrom(const RssStore& store) {
  Jobs jobs;
  jobs.reserve(store.size());
  for (size_t i = 0; i < store.size(); i++) {
    const RssFeed& f = store.at(i);
    if (f.isServer()) continue;  // synced by fever::sync, not as an RSS address
    FeedJob j;
    j.url = f.url;
    j.etag = f.etag;
    j.lastModified = f.lastModified;
    j.hash = f.hash;
    j.fullPages = f.fullPages;
    jobs.push_back(std::move(j));
  }
  return jobs;
}

bool applyResults(RssStore& store, const Results& results) {
  for (const FeedResult& r : results) {
    const int i = store.indexOfHash(r.hash);
    if (i < 0) continue;  // removed meanwhile
    RssFeed& f = store.at(static_cast<size_t>(i));
    f.lastStatus = r.status;
    f.unread = r.unread;
    f.total = r.total;
    if (r.ok) {
      if (!r.newUrl.empty()) {
        // Autodiscovery: later syncs go straight to the feed (its articles are already in the new folder).
        const uint32_t nh = fnv1a32(r.newUrl.data(), r.newUrl.size());
        if (store.indexOfHash(nh) >= 0) {
          f.error = "feed already in the list";
          continue;
        }
        const std::string oldDir = RssPaths::feedDir(f.hash);
        if (Storage.exists(oldDir.c_str())) Storage.removeDir(oldDir.c_str());
        f.url = r.newUrl;
        f.hash = nh;
      }
      f.error.clear();
      f.lastSync = nowUnix();
      if (!r.notModified) {
        f.etag = r.etag;
        f.lastModified = r.lastModified;
      }
      if (!r.title.empty()) f.title = r.title;
      if (!r.siteLink.empty()) f.siteLink = r.siteLink;
    } else {
      f.error = r.error.empty() ? PsString("failed") : r.error;
    }
  }
  return store.save();
}

// ---- blocking sync ---------------------------------------------------------------------------------------------

bool syncAll(const Jobs& jobs, Results& out, const Options& options, const ProgressFn& onProgress) {
  out.clear();
  const bool useServer = options.useServer && fever::store().configured();
  out.resize(jobs.size() + (useServer ? 1 : 0));
  for (size_t i = 0; i < jobs.size(); i++) out[i].hash = jobs[i].hash;
  if (useServer) out[jobs.size()].hash = fever::feedHash();  // the server result is the last element
  if (jobs.empty() && !useServer) return true;

  // Visit feeds grouped by origin (first appearance order) so the kept-alive connection is reused.
  PsVector<std::string> origins;
  PsVector<uint16_t> order;
  order.reserve(jobs.size());
  for (size_t i = 0; i < jobs.size(); i++) {
    const std::string o = freeink::fetchOrigin(std::string(jobs[i].url.c_str()));
    if (std::find(origins.begin(), origins.end(), o) == origins.end()) origins.push_back(o);
  }
  for (const std::string& o : origins) {
    for (size_t i = 0; i < jobs.size(); i++)
      if (freeink::fetchOrigin(std::string(jobs[i].url.c_str())) == o) order.push_back(static_cast<uint16_t>(i));
  }
  origins.clear();
  origins.shrink_to_fit();

  WifiPowerSaveGuard psGuard;
  // The client object lives in PSRAM (its TLS session buffers are wolfSSL's own business).
  void* mem = heap_caps_malloc(sizeof(freeink::SecureHttpClient), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!mem) {
    for (FeedResult& r : out) r.error = "out of memory";
    return false;
  }
  auto* http = new (mem) freeink::SecureHttpClient();
  configure(*http, options);
  // Picture namespace of the cover cache, index only (no second worker / TLS session): this task fetches.
  const bool images = options.images && CoverCache::begin(imageCacheConfig(false));
  if (options.images && !images) LOG_ERR("RSS", "picture cache not available: no thumbnails this time");

  Progress progress;
  progress.feedCount = static_cast<uint16_t>(jobs.size() + (useServer ? 1 : 0));
  bool aborted = false;
  uint16_t step = 0;
  if (useServer) {
    // The aggregator first: its articles and read marks are what the user cares about most.
    progress.feedIndex = ++step;
    if (onProgress) onProgress(progress);
    out[jobs.size()] = fever::sync(*http, options, progress, onProgress, images);
    if (!out[jobs.size()].ok) progress.failedFeeds++;
    if (onProgress) onProgress(progress);
  }
  // Retry of feeds that failed at the transport level (right after a Wi-Fi join the router may stall the first
  // connections). Once per feed: fresh connection, short pause, abort polled during the wait.
  PsVector<uint16_t> retryable;       // transport failures not retried yet (visited after the first pass)
  PsVector<uint8_t> retried(jobs.size(), 0);
  const auto isTransportFailure = [](const FeedResult& r) {
    // syncFeed maps every http.GET() < 0 (connect / TLS handshake failure or timeout, empty read) to status 0
    // + "no answer" (TCP was up: worth a retry) or "no connection" (TCP connect failed: not retried); HTTP statuses, parse errors, "time limit", "cancelled", memory errors have other texts.
    return !r.ok && r.status == 0 && r.error == "no answer";
  };
  const auto pauseAbortable = [&](const uint32_t ms) {
    const uint32_t t = millis();
    while (millis() - t < ms) {
      if (options.shouldAbort && options.shouldAbort()) return false;
      vTaskDelay(pdMS_TO_TICKS(50));
    }
    return !(options.shouldAbort && options.shouldAbort());
  };
  // One extra attempt for jobs[i] (out[i] holds the failed first result). Replaces out[i]; true when it is ok now.
  const auto retryFeed = [&](const uint16_t i) {
    retried[i] = 1;
    http->end();  // fresh connection
    if (!pauseAbortable(1500)) return false;
    FeedContext ctx{*http, jobs[i], options, progress, onProgress, images};
    FeedResult second = syncFeed(ctx);
    LOG_INF("RSS", "retry %s: %s%s%s", std::string(jobs[i].url.c_str()).c_str(), second.ok ? "ok" : "failed",
            second.ok ? "" : ", ", second.ok ? "" : second.error.c_str());
    if (!second.ok) {
      const std::string merged = std::string(out[i].error.c_str()) + "; retry: " + std::string(second.error.c_str());
      second.error.assign(merged.data(), merged.size());
    }
    out[i] = std::move(second);
    return out[i].ok;
  };

  bool firstFeed = true;
  for (const uint16_t i : order) {
    if (options.shouldAbort && options.shouldAbort()) {
      aborted = true;
      break;
    }
    progress.feedIndex = ++step;
    setLabel(progress, hostOf(std::string(jobs[i].url.c_str())).c_str());
    if (onProgress) onProgress(progress);
    FeedContext ctx{*http, jobs[i], options, progress, onProgress, images};
    out[i] = syncFeed(ctx);
    if (firstFeed && isTransportFailure(out[i]) && !(options.shouldAbort && options.shouldAbort())) {
      // The very first feed hit the stall: consume it now with one immediate extra attempt.
      setLabel(progress, "Retrying first feed");
      if (onProgress) onProgress(progress);
      retryFeed(i);
    } else if (isTransportFailure(out[i])) {
      retryable.push_back(i);
    }
    firstFeed = false;
    if (!out[i].ok) progress.failedFeeds++;
    if (onProgress) onProgress(progress);
  }
  // Retry pass (no total time budget exists in Options; each retry has its own per-feed limit).
  if (!aborted && !retryable.empty()) {
    char buf[40];
    std::snprintf(buf, sizeof(buf), "Retrying %u feeds", (unsigned)retryable.size());
    setLabel(progress, buf);
    if (onProgress) onProgress(progress);
    for (const uint16_t i : retryable) {
      if (options.shouldAbort && options.shouldAbort()) {
        aborted = true;
        break;
      }
      if (retried[i] || !isTransportFailure(out[i])) continue;
      if (retryFeed(i) && progress.failedFeeds > 0) progress.failedFeeds--;
      if (onProgress) onProgress(progress);
    }
  }
  if (aborted) {
    for (FeedResult& r : out)
      if (!r.ok && r.error.empty()) r.error = "cancelled";
  }
  if (images) CoverCache::end();  // saves the picture index
  http->end();
  http->~SecureHttpClient();
  heap_caps_free(mem);
  return !aborted && !(options.shouldAbort && options.shouldAbort());
}

CoverCache::Config imageCacheConfig(const bool worker) {
  CoverCache::Config cfg;
  cfg.dir = IMAGE_DIR;
  cfg.maxBytes = 6u * 1024 * 1024;  // ~4.6 KB per 64x48 thumbnail (1-bit + gray copy): ~1300 pictures
  cfg.maxEntries = 1500;
  cfg.maxDownloadBytes = 768u * 1024;  // article pictures are larger than OPDS thumbnails
  cfg.startWorker = worker;
  return cfg;  // beginWaitMs: default (a UI caller should lower it, see RssArticleListActivity)
}

// ---- Runner ---------------------------------------------------------------------------------------------------

bool Runner::start(Jobs&& jobs, const Options& options, const BaseType_t core) {
  if (task_) return false;
  jobs_ = std::move(jobs);
  results_.clear();
  options_ = options;
  const std::function<bool()> user = options.shouldAbort;
  options_.shouldAbort = [this, user]() { return abort_.load() || (user && user()); };
  abort_.store(false);
  done_.store(false);
  completed_ = false;
  progress_ = Progress{};
  progress_.feedCount = static_cast<uint16_t>(jobs_.size() + (options.useServer ? 1 : 0));

  BaseType_t ok = pdFAIL;
#if RSSSYNC_PSRAM_STACK
  ok = xTaskCreatePinnedToCoreWithCaps(&Runner::taskMain, "rssSync", STACK_BYTES, this, TASK_PRIORITY, &task_, core,
                                       MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  stackInPsram_ = ok == pdPASS;
#endif
  if (ok != pdPASS) {
    ok = xTaskCreatePinnedToCore(&Runner::taskMain, "rssSync", STACK_BYTES, this, TASK_PRIORITY, &task_, core);
    stackInPsram_ = false;
  }
  if (ok != pdPASS) {
    task_ = nullptr;
    jobs_.clear();
    LOG_ERR("RSS", "sync task not created");
    return false;
  }
  return true;
}

void Runner::taskMain(void* arg) {
  auto* self = static_cast<Runner*>(arg);
  const ProgressFn report = [self](const Progress& p) {
    portENTER_CRITICAL(&self->lock_);
    self->progress_ = p;
    portEXIT_CRITICAL(&self->lock_);
  };
  self->completed_ = syncAll(self->jobs_, self->results_, self->options_, report);
  self->done_.store(true);
  vTaskSuspend(nullptr);  // collect() deletes the task (a WithCaps task cannot delete itself)
}

Progress Runner::progress() const {
  portENTER_CRITICAL(&lock_);
  const Progress p = progress_;
  portEXIT_CRITICAL(&lock_);
  return p;
}

void Runner::reap() {
  if (!task_) return;
  for (int i = 0; i < 200 && eTaskGetState(task_) != eSuspended; i++) vTaskDelay(pdMS_TO_TICKS(5));
#if RSSSYNC_PSRAM_STACK
  if (stackInPsram_)
    vTaskDeleteWithCaps(task_);
  else
    vTaskDelete(task_);
#else
  vTaskDelete(task_);
#endif
  task_ = nullptr;
}

bool Runner::collect(Results& out) {
  if (!finished()) return false;
  reap();
  out = std::move(results_);
  results_ = Results{};
  jobs_.clear();
  jobs_.shrink_to_fit();
  return completed_;
}

Runner::~Runner() {
  if (!task_) return;
  abort();
  // Every wait inside the sync polls the abort flag; socket operations end within requestTimeoutMs.
  uint32_t waited = 0;
  while (!done_.load()) {
    vTaskDelay(pdMS_TO_TICKS(20));
    waited += 20;
    if (waited % 5000 == 0) LOG_ERR("RSS", "waiting for the sync task to stop (%u s)", (unsigned)(waited / 1000));
  }
  reap();
}

}  // namespace RssSync
}  // namespace rss

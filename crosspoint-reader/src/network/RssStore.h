#pragma once
// inkbrowser fork: offline storage of the RSS / Atom reader on the SD card.
//
//   /cache/nav/rss/feeds.json               feed list (ArduinoJson): address, title, ETag, Last-Modified,
//                                           last result, unread/total counts (so the list needs no index reads)
//   /cache/nav/rss/<feedhash>/index.json    the feed's articles, newest first: title, link, date, snippet,
//                                           read flag, sizes, picture address ("img", optional)
//   /cache/nav/rss/img/                     list thumbnails of the pictures (CoverCache namespace)
//   /cache/nav/rss/<feedhash>/<itemhash>.xhtml  article text as readable XHTML (WebTextViewActivity input)
//   /cache/nav/rss/<feedhash>/<itemhash>.html   optional: the full web page of the article (raw HTML),
//                                           extracted with WebPageProbe ("sd:" address) when opened
// Hashes are FNV-1a 32 of the feed address / article id, as 8 hex digits.
//
// All lists live in PSRAM (PsVector/PsString). Not thread-safe: the UI task owns RssStore; RssSync's
// worker only touches the per-feed folders of the feeds it was given (RssIndex instances of its own) and
// hands its results back, the UI applies them with applySyncResult() and saves feeds.json.
#include <cstddef>
#include <cstdint>
#include <string>

#include "RssCommon.h"

namespace rss {

struct RssFeed {
  PsString url;
  PsString title;         // from the feed (or as entered); empty until the first sync
  PsString siteLink;
  PsString etag;          // validators for conditional GET
  PsString lastModified;
  PsString error;         // last sync failure, empty when fine
  uint32_t hash = 0;      // fnv1a32(url)
  uint32_t lastSync = 0;  // unix seconds of the last successful sync (0 = never / clock unknown)
  int16_t lastStatus = 0; // HTTP status of the last sync (304 = not modified, 0 = no answer)
  uint16_t unread = 0;
  uint16_t total = 0;
  bool fullPages = false; // also download the linked web page of every new article

  // The virtual feed of the Fever server (url "fever:<base address>", see RssFever.h): never fetched as RSS.
  bool isServer() const { return url.size() > 6 && std::memcmp(url.data(), "fever:", 6) == 0; }
  const char* displayTitle() const { return title.empty() ? url.c_str() : title.c_str(); }
};

struct RssArticle {
  PsString title;
  PsString link;
  PsString snippet;       // first ~140 bytes of plain text
  PsString image;         // absolute http(s) address of the article's picture, empty = none ("img")
  uint32_t hash = 0;      // RssItem::identityHash()
  uint32_t published = 0; // unix seconds, 0 = unknown
  uint32_t fetched = 0;   // unix seconds when saved (0 = clock unknown); orders undated items
  uint64_t extId = 0;     // id on the Fever server (0 = plain RSS article)
  uint32_t bodyBytes = 0; // size of the .xhtml file
  uint32_t pageBytes = 0; // size of the .html page file, 0 = none
  bool read = false;
  bool extSent = false;   // the Fever server was told "read"; differs from `read` = a mark is pending
};

namespace RssPaths {
constexpr const char* ROOT = "/cache/nav/rss";
constexpr const char* FEEDS = "/cache/nav/rss/feeds.json";
std::string feedDir(uint32_t feedHash);
std::string indexPath(uint32_t feedHash);
std::string articlePath(uint32_t feedHash, uint32_t itemHash);  // .xhtml
std::string pagePath(uint32_t feedHash, uint32_t itemHash);     // .html
}  // namespace RssPaths

class RssStore {
 public:
  static constexpr size_t MAX_FEEDS = 40;
  static constexpr size_t MAX_URL_BYTES = 600;
  static constexpr size_t MAX_TITLE_BYTES = 160;
  static constexpr size_t MAX_FILE_BYTES = 64 * 1024;

  enum class AddResult : uint8_t { Added, Exists, Full, Invalid, WriteFailed };

  // Missing file = empty list (true). A damaged file is logged and treated as empty (false); the next save()
  // first renames it to feeds.json.bad.
  bool load();
  bool save() const;
  void release();

  size_t size() const { return feeds_.size(); }
  RssFeed& at(size_t i) { return feeds_[i]; }
  const RssFeed& at(size_t i) const { return feeds_[i]; }
  int indexOfHash(uint32_t hash) const;
  uint32_t unreadTotal() const;

  // Adds an http(s) address (saved at once). "example.com/feed" gets "https://".
  AddResult addFeed(const std::string& url, const std::string& title = "");
  // Adds / finds the virtual feed of the Fever server (url = "fever:<base>", title as shown in lists).
  // Returns its index, -1 when the list is full or cannot be saved.
  int ensureServerFeed(const std::string& url, const std::string& title);
  // Removes the feed and its folder (saved at once).
  bool removeFeed(size_t index);
  // Re-reads the counts of one feed from its index (after the article screen changed read flags).
  void refreshCounts(size_t index);

  static std::string normalizeUrl(const std::string& in);

 private:
  void addMissingSeeds();
  // Default feeds, offered once per device. Order = order for a brand-new install.
  // seedVersion_ ("seeded" in feeds.json, old files hold the boolean true = version 1): when it is below
  // SEED_VERSION, missing defaults are appended once and the version is raised, so removed feeds stay removed.
  static constexpr int SEED_VERSION = 3;
  struct SeedFeed {
    const char* url;
    const char* title;
  };
  static constexpr SeedFeed SEED_FEEDS[] = {
      {"https://feeds.bbci.co.uk/news/rss.xml", "BBC News"},
      {"https://news.ycombinator.com/rss", "Hacker News"},
  };
  PsVector<RssFeed> feeds_;
  int seedVersion_ = 0;
  mutable bool loadFailed_ = false;  // feeds.json exists but was not read
};

class RssIndex {
 public:
  static constexpr size_t MAX_ITEMS = 100;          // per feed; older articles (and their files) are dropped
  static constexpr size_t MAX_FILE_BYTES = 320 * 1024;  // PSRAM; room for the "img" addresses

  // Missing index = empty (true). feedHash names the folder.
  bool load(uint32_t feedHash);
  bool save() const;
  void release();

  uint32_t feedHash() const { return feedHash_; }
  size_t size() const { return items_.size(); }
  RssArticle& at(size_t i) { return items_[i]; }
  const RssArticle& at(size_t i) const { return items_[i]; }
  int indexOfHash(uint32_t hash) const;
  bool contains(uint32_t hash) const { return indexOfHash(hash) >= 0; }
  uint16_t unreadCount() const;

  // Inserts keeping the list newest first (by published, else fetched).
  void insert(RssArticle&& a);
  // Drops the oldest articles beyond `max` and deletes their files.
  void trim(size_t max = MAX_ITEMS);
  void setRead(size_t i, bool read) { items_[i].read = read; }
  void markAllRead();
  // Removes one article and its files.
  void remove(size_t i);

  // Reads the readable XHTML of an article (PSRAM-backed result is up to the caller's std::string).
  bool readArticle(size_t i, std::string& out) const;

 private:
  void deleteFiles(const RssArticle& a) const;

  uint32_t feedHash_ = 0;
  PsVector<RssArticle> items_;
};

// Reads a whole SD file into a PsBuffer (limit = cap). False when missing, empty or larger than cap.
bool readFileToPs(const char* module, const std::string& path, size_t cap, PsBuffer& out);
// Writes data to path via "<path>.tmp" and Storage.replaceFile.
bool writeFileAtomic(const char* module, const std::string& path, const char* data, size_t len);
// Current time as unix seconds when the clock was set (after 2024), else 0.
uint32_t nowUnix();

}  // namespace rss

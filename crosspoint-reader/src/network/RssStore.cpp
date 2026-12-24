#include "RssStore.h"

#include <HalStorage.h>
#include <Logging.h>

#include <algorithm>
#include <ctime>

namespace rss {

namespace {
constexpr int FILE_VERSION = 1;

std::string hexName(uint32_t h) {
  char b[9];
  hex8(h, b);
  return std::string(b);
}

template <typename Str>
void assignJson(Str& out, JsonVariantConst v, size_t maxBytes) {
  const char* s = v | "";
  assignClean(out, s, std::strlen(s), maxBytes);
}

uint32_t sortKey(const RssArticle& a) { return a.published ? a.published : a.fetched; }
}  // namespace

// ---- paths -------------------------------------------------------------------------------------------------

namespace RssPaths {
std::string feedDir(uint32_t feedHash) { return std::string(ROOT) + "/" + hexName(feedHash); }
std::string indexPath(uint32_t feedHash) { return feedDir(feedHash) + "/index.json"; }
std::string articlePath(uint32_t feedHash, uint32_t itemHash) {
  return feedDir(feedHash) + "/" + hexName(itemHash) + ".xhtml";
}
std::string pagePath(uint32_t feedHash, uint32_t itemHash) {
  return feedDir(feedHash) + "/" + hexName(itemHash) + ".html";
}
}  // namespace RssPaths

// ---- file helpers ----------------------------------------------------------------------------------------

bool readFileToPs(const char* module, const std::string& path, const size_t cap, PsBuffer& out) {
  out.clear();
  out.setLimit(cap);
  if (!Storage.exists(path.c_str())) return false;
  HalFile file;
  if (!Storage.openFileForRead(module, path, file)) return false;
  const size_t size = file.size();
  if (size == 0 || size > cap) {
    if (size > cap) LOG_ERR("RSS", "file too large (%u): %s", (unsigned)size, path.c_str());
    file.close();
    return false;
  }
  char chunk[512];
  size_t got = 0;
  while (got < size) {
    const int n = file.read(chunk, sizeof(chunk));
    if (n <= 0) break;
    if (!out.append(chunk, static_cast<size_t>(n))) break;
    got += static_cast<size_t>(n);
  }
  file.close();
  return got == size;
}

bool writeFileAtomic(const char* module, const std::string& path, const char* data, const size_t len) {
  const std::string tmp = path + ".tmp";
  if (Storage.exists(tmp.c_str())) Storage.remove(tmp.c_str());
  HalFile file;
  if (!Storage.openFileForWrite(module, tmp, file)) {
    LOG_ERR("RSS", "cannot write %s", tmp.c_str());
    return false;
  }
  const bool ok = file.write(data, len) == len;
  file.close();
  if (!ok) {
    LOG_ERR("RSS", "write failed: %s", tmp.c_str());
    Storage.remove(tmp.c_str());
    return false;
  }
  if (!Storage.replaceFile(tmp.c_str(), path.c_str())) {
    LOG_ERR("RSS", "replace failed: %s", path.c_str());
    return false;
  }
  return true;
}

uint32_t nowUnix() {
  const time_t t = time(nullptr);
  return t > 1704067200 ? static_cast<uint32_t>(t) : 0;  // after 2024-01-01: the clock was set
}

// ---- RssStore ----------------------------------------------------------------------------------------------

std::string RssStore::normalizeUrl(const std::string& in) {
  std::string u;
  for (const char c : in) {
    if (static_cast<unsigned char>(c) > 0x20) u.push_back(c);
  }
  if (u.empty()) return u;
  // Common feed scheme aliases.
  if (u.rfind("feed://", 0) == 0) u = "https://" + u.substr(7);
  if (u.rfind("feed:", 0) == 0) u = u.substr(5);
  if (u.rfind("http://", 0) != 0 && u.rfind("https://", 0) != 0) {
    if (u.find("://") != std::string::npos) return "";  // another scheme
    u = "https://" + u;
  }
  if (u.size() > MAX_URL_BYTES || u.size() < 11) return "";
  return u;
}

bool RssStore::load() {
  release();
  seedVersion_ = 0;
  loadFailed_ = false;
  PsBuffer buf;
  if (!readFileToPs("RSS", RssPaths::FEEDS, MAX_FILE_BYTES, buf)) {
    if (Storage.exists(RssPaths::FEEDS)) {
      loadFailed_ = true;
      return false;
    }
    // First load ever (no feeds.json): seed the default feeds once. The seed version in feeds.json keeps
    // them from coming back after the user removes them.
    addMissingSeeds();
    seedVersion_ = SEED_VERSION;
    if (!save()) LOG_ERR("RSS", "default feeds not saved (kept in memory)");
    return true;
  }
  JsonDocument doc(JsonPsramAllocator::instance());
  const DeserializationError err = deserializeJson(doc, buf.data(), buf.size());
  buf.release();
  if (err) {
    LOG_ERR("RSS", "feeds.json unreadable: %s", err.c_str());
    loadFailed_ = true;
    return false;
  }
  // "seeded": integer version; the old boolean true means version 1.
  if (doc["seeded"].is<int>()) {
    seedVersion_ = doc["seeded"].as<int>();
  } else if (doc["seeded"].is<bool>()) {
    seedVersion_ = doc["seeded"].as<bool>() ? 1 : 0;
  }
  JsonArrayConst arr = doc["feeds"].as<JsonArrayConst>();
  feeds_.reserve(std::min(arr.size(), MAX_FEEDS));
  for (JsonObjectConst o : arr) {
    if (feeds_.size() >= MAX_FEEDS) break;
    RssFeed f;
    assignJson(f.url, o["url"], MAX_URL_BYTES);
    if (f.url.empty()) continue;
    assignJson(f.title, o["title"], MAX_TITLE_BYTES);
    assignJson(f.siteLink, o["site"], MAX_URL_BYTES);
    assignJson(f.etag, o["etag"], 200);
    assignJson(f.lastModified, o["lastmod"], 64);
    assignJson(f.error, o["error"], 80);
    f.hash = fnv1a32(f.url.data(), f.url.size());
    f.lastSync = o["synced"] | 0u;
    f.lastStatus = static_cast<int16_t>(o["status"] | 0);
    f.unread = static_cast<uint16_t>(o["unread"] | 0u);
    f.total = static_cast<uint16_t>(o["total"] | 0u);
    f.fullPages = o["full"] | false;
    feeds_.push_back(std::move(f));
  }
  if (seedVersion_ < SEED_VERSION) {
    // Older seed: offer the new defaults once (appended after the user's feeds).
    addMissingSeeds();
    seedVersion_ = SEED_VERSION;
    if (!save()) LOG_ERR("RSS", "default feeds not saved (kept in memory)");
  }
  return true;
}

void RssStore::addMissingSeeds() {
  for (const SeedFeed& s : SEED_FEEDS) {
    if (feeds_.size() >= MAX_FEEDS) break;
    const size_t urlLen = std::strlen(s.url);
    const uint32_t h = fnv1a32(s.url, urlLen);
    if (indexOfHash(h) >= 0) continue;
    RssFeed f;
    f.url.assign(s.url, urlLen);
    f.title.assign(s.title, std::strlen(s.title));
    f.hash = h;
    feeds_.push_back(std::move(f));
  }
}

bool RssStore::save() const {
  JsonDocument doc(JsonPsramAllocator::instance());
  doc["v"] = FILE_VERSION;
  if (seedVersion_ > 0) doc["seeded"] = seedVersion_;
  JsonArray arr = doc["feeds"].to<JsonArray>();
  for (const RssFeed& f : feeds_) {
    JsonObject o = arr.add<JsonObject>();
    o["url"] = f.url.c_str();
    if (!f.title.empty()) o["title"] = f.title.c_str();
    if (!f.siteLink.empty()) o["site"] = f.siteLink.c_str();
    if (!f.etag.empty()) o["etag"] = f.etag.c_str();
    if (!f.lastModified.empty()) o["lastmod"] = f.lastModified.c_str();
    if (!f.error.empty()) o["error"] = f.error.c_str();
    o["synced"] = f.lastSync;
    o["status"] = f.lastStatus;
    o["unread"] = f.unread;
    o["total"] = f.total;
    if (f.fullPages) o["full"] = true;
  }
  if (doc.overflowed()) {
    LOG_ERR("RSS", "feeds.json: out of memory");
    return false;
  }
  PsBuffer out(MAX_FILE_BYTES);
  serializeJson(doc, out);
  if (out.truncated()) {
    LOG_ERR("RSS", "feeds.json too large");
    return false;
  }
  Storage.mkdir(RssPaths::ROOT);
  if (loadFailed_ && Storage.exists(RssPaths::FEEDS)) {
    // Keep the list that could not be read: it is the only copy.
    const std::string bad = std::string(RssPaths::FEEDS) + ".bad";
    if (Storage.exists(bad.c_str())) Storage.remove(bad.c_str());
    if (!Storage.rename(RssPaths::FEEDS, bad.c_str())) {
      LOG_ERR("RSS", "cannot back up the unreadable feeds.json");
      return false;
    }
  }
  loadFailed_ = false;
  return writeFileAtomic("RSS", RssPaths::FEEDS, out.data(), out.size());
}

void RssStore::release() {
  feeds_.clear();
  feeds_.shrink_to_fit();
}

int RssStore::indexOfHash(const uint32_t hash) const {
  for (size_t i = 0; i < feeds_.size(); i++)
    if (feeds_[i].hash == hash) return static_cast<int>(i);
  return -1;
}

uint32_t RssStore::unreadTotal() const {
  uint32_t n = 0;
  for (const RssFeed& f : feeds_) n += f.unread;
  return n;
}

RssStore::AddResult RssStore::addFeed(const std::string& url, const std::string& title) {
  const std::string u = normalizeUrl(url);
  if (u.empty()) return AddResult::Invalid;
  const uint32_t h = fnv1a32(u.data(), u.size());
  if (indexOfHash(h) >= 0) return AddResult::Exists;
  if (feeds_.size() >= MAX_FEEDS) return AddResult::Full;
  RssFeed f;
  f.url.assign(u.data(), u.size());
  assignClean(f.title, title.data(), title.size(), MAX_TITLE_BYTES);
  f.hash = h;
  feeds_.push_back(std::move(f));
  if (!save()) {
    feeds_.pop_back();
    return AddResult::WriteFailed;
  }
  return AddResult::Added;
}

int RssStore::ensureServerFeed(const std::string& url, const std::string& title) {
  const uint32_t h = fnv1a32(url.data(), url.size());
  const int found = indexOfHash(h);
  if (found >= 0) return found;
  if (feeds_.size() >= MAX_FEEDS || url.size() > MAX_URL_BYTES) return -1;
  RssFeed f;
  f.url.assign(url.data(), url.size());
  assignClean(f.title, title.data(), title.size(), MAX_TITLE_BYTES);
  f.hash = h;
  feeds_.push_back(std::move(f));
  if (!save()) {
    feeds_.pop_back();
    return -1;
  }
  return static_cast<int>(feeds_.size() - 1);
}

bool RssStore::removeFeed(const size_t index) {
  if (index >= feeds_.size()) return false;
  const uint32_t h = feeds_[index].hash;
  feeds_.erase(feeds_.begin() + static_cast<long>(index));
  const std::string dir = RssPaths::feedDir(h);
  if (Storage.exists(dir.c_str())) Storage.removeDir(dir.c_str());
  return save();
}

void RssStore::refreshCounts(const size_t index) {
  if (index >= feeds_.size()) return;
  RssIndex idx;
  if (!idx.load(feeds_[index].hash)) return;
  feeds_[index].unread = idx.unreadCount();
  feeds_[index].total = static_cast<uint16_t>(idx.size());
}

// ---- RssIndex ----------------------------------------------------------------------------------------------

bool RssIndex::load(const uint32_t feedHash) {
  release();
  feedHash_ = feedHash;
  const std::string path = RssPaths::indexPath(feedHash);
  PsBuffer buf;
  if (!readFileToPs("RSS", path, MAX_FILE_BYTES, buf)) return !Storage.exists(path.c_str());
  JsonDocument doc(JsonPsramAllocator::instance());
  const DeserializationError err = deserializeJson(doc, buf.data(), buf.size());
  buf.release();
  if (err) {
    LOG_ERR("RSS", "%s unreadable: %s", path.c_str(), err.c_str());
    return false;
  }
  JsonArrayConst arr = doc["items"].as<JsonArrayConst>();
  items_.reserve(std::min(arr.size(), MAX_ITEMS));
  for (JsonObjectConst o : arr) {
    if (items_.size() >= MAX_ITEMS) break;
    RssArticle a;
    a.hash = o["h"] | 0u;
    if (a.hash == 0) continue;
    assignJson(a.title, o["t"], 300);
    assignJson(a.link, o["l"], 1024);
    assignJson(a.snippet, o["s"], 200);
    assignJson(a.image, o["img"], MAX_IMAGE_URL_BYTES);  // missing in older index files: no picture
    a.published = o["d"] | 0u;
    a.fetched = o["f"] | 0u;
    a.bodyBytes = o["b"] | 0u;
    a.pageBytes = o["p"] | 0u;
    a.read = (o["r"] | 0) != 0;
    a.extSent = (o["xs"] | 0) != 0;
    a.extId = std::strtoull(o["x"] | "0", nullptr, 10);  // Fever ids may exceed 2^53: kept as text
    items_.push_back(std::move(a));
  }
  return true;
}

bool RssIndex::save() const {
  const std::string dir = RssPaths::feedDir(feedHash_);
  Storage.mkdir(dir.c_str());
  JsonDocument doc(JsonPsramAllocator::instance());
  doc["v"] = FILE_VERSION;
  JsonArray arr = doc["items"].to<JsonArray>();
  for (const RssArticle& a : items_) {
    JsonObject o = arr.add<JsonObject>();
    o["h"] = a.hash;
    o["t"] = a.title.c_str();
    if (!a.link.empty()) o["l"] = a.link.c_str();
    if (!a.snippet.empty()) o["s"] = a.snippet.c_str();
    if (!a.image.empty()) o["img"] = a.image.c_str();
    if (a.published) o["d"] = a.published;
    if (a.fetched) o["f"] = a.fetched;
    o["b"] = a.bodyBytes;
    if (a.pageBytes) o["p"] = a.pageBytes;
    if (a.read) o["r"] = 1;
    if (a.extId) {
      o["x"] = std::to_string(a.extId);  // copied by ArduinoJson
      if (a.extSent) o["xs"] = 1;
    }
  }
  if (doc.overflowed()) {
    LOG_ERR("RSS", "index: out of memory");
    return false;
  }
  PsBuffer out(MAX_FILE_BYTES);
  serializeJson(doc, out);
  if (out.truncated()) {
    LOG_ERR("RSS", "index too large");
    return false;
  }
  return writeFileAtomic("RSS", RssPaths::indexPath(feedHash_), out.data(), out.size());
}

void RssIndex::release() {
  items_.clear();
  items_.shrink_to_fit();
}

int RssIndex::indexOfHash(const uint32_t hash) const {
  for (size_t i = 0; i < items_.size(); i++)
    if (items_[i].hash == hash) return static_cast<int>(i);
  return -1;
}

uint16_t RssIndex::unreadCount() const {
  uint16_t n = 0;
  for (const RssArticle& a : items_) n += a.read ? 0 : 1;
  return n;
}

void RssIndex::insert(RssArticle&& a) {
  const uint32_t key = sortKey(a);
  auto pos = std::find_if(items_.begin(), items_.end(), [key](const RssArticle& b) { return sortKey(b) < key; });
  items_.insert(pos, std::move(a));
}

void RssIndex::trim(const size_t max) {
  while (items_.size() > max) {
    deleteFiles(items_.back());
    items_.pop_back();
  }
}

void RssIndex::markAllRead() {
  for (RssArticle& a : items_) a.read = true;
}

void RssIndex::remove(const size_t i) {
  if (i >= items_.size()) return;
  deleteFiles(items_[i]);
  items_.erase(items_.begin() + static_cast<long>(i));
}

void RssIndex::deleteFiles(const RssArticle& a) const {
  const std::string body = RssPaths::articlePath(feedHash_, a.hash);
  if (Storage.exists(body.c_str())) Storage.remove(body.c_str());
  if (a.pageBytes) {
    const std::string page = RssPaths::pagePath(feedHash_, a.hash);
    if (Storage.exists(page.c_str())) Storage.remove(page.c_str());
  }
}

bool RssIndex::readArticle(const size_t i, std::string& out) const {
  out.clear();
  if (i >= items_.size()) return false;
  return Storage.readFileToString("RSS", RssPaths::articlePath(feedHash_, items_[i].hash),
                                  MAX_ARTICLE_BYTES + 1024, out);
}

}  // namespace rss

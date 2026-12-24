#include "WebReadLater.h"

#include <Arduino.h>
#include <HalStorage.h>
#include <Logging.h>
#include <WiFi.h>
#include <esp_heap_caps.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

#include "WebProxy.h"
#include "activities/ActivityManager.h"

// Queue file (text, one entry per line, fields separated by TAB):
//   WRLQ1
//   <id>\t<seq>\t<bytes>\t<state Q|F|X>\t<error>\t<title>\t<url>
//
// Page file p<id>.wrl:
//   "WRL1 <titleLen> <urlLen> <linksBytes> <linkCount> <readableLen> <fnv32 hex>\n"
//   then exactly that many bytes of: title, url, links, readable XHTML.
//   links = linkCount x ( link text '\0' link url '\0' ). fnv32 = FNV-1a over all payload bytes.
//   File size must equal header + titleLen + urlLen + linksBytes + readableLen (detects cut files).

namespace WebReadLater {

namespace {

constexpr size_t MAX_QUEUE_FILE_BYTES = 64 * 1024;
constexpr uint32_t FNV_INIT = 2166136261u;

uint32_t fnv(uint32_t h, const void* data, size_t n) {
  const auto* p = static_cast<const uint8_t*>(data);
  for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 16777619u;
  return h;
}

void* psramAlloc(size_t n) {
  void* p = heap_caps_malloc(n, MALLOC_CAP_SPIRAM);
  if (!p) p = heap_caps_malloc(n, MALLOC_CAP_8BIT);
  return p;
}

// Copies s into dst (capacity cap+1): control characters become blanks, the text is cut at cap bytes
// on a UTF-8 boundary, trailing blanks are dropped.
void copyText(char* dst, size_t cap, const char* s) {
  size_t n = std::strlen(s);
  if (n > cap) {
    n = cap;
    while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) n--;
  }
  for (size_t i = 0; i < n; i++) dst[i] = static_cast<unsigned char>(s[i]) < 0x20 ? ' ' : s[i];
  while (n > 0 && dst[n - 1] == ' ') n--;
  dst[n] = '\0';
}

void setError(Entry& e, const char* text) { copyText(e.error, MAX_ERROR_BYTES, text); }

bool cleanUrl(const std::string& in, char* out) {
  size_t n = 0;
  for (char c : in) {
    if (static_cast<unsigned char>(c) <= 0x20) continue;  // an address has no blanks or control characters
    if (n >= MAX_URL_BYTES) return false;                 // a cut address would be a different address
    out[n++] = c;
  }
  out[n] = '\0';
  return std::strncmp(out, "http://", 7) == 0 || std::strncmp(out, "https://", 8) == 0;
}

bool mkdirs() {
  // mkdir may report false for a folder that already exists: trust exists() instead.
  Storage.mkdir("/.crosspoint");
  Storage.mkdir(PAGE_DIR);
  return Storage.exists("/.crosspoint") && Storage.exists(PAGE_DIR);
}

// Splits a line at TABs into up to `max` fields (in place); returns the number of fields.
int splitTabs(char* line, char** fields, int max) {
  int n = 0;
  fields[n++] = line;
  for (char* p = line; *p && n < max; p++) {
    if (*p == '\t') {
      *p = '\0';
      fields[n++] = p + 1;
    }
  }
  return n;
}

}  // namespace

// ---- Queue --------------------------------------------------------------------------------------

Queue::~Queue() {
  if (items) heap_caps_free(items);
}

void Queue::release() {
  if (items) heap_caps_free(items);
  items = nullptr;
  count = 0;
}

bool Queue::ensureStorage() {
  if (items) return true;
  items = static_cast<Entry*>(psramAlloc(MAX_ENTRIES * sizeof(Entry)));
  if (!items) return false;
  std::memset(static_cast<void*>(items), 0, MAX_ENTRIES * sizeof(Entry));
  return true;
}

bool Queue::load() {
  if (!ensureStorage()) return false;
  // A file that is there but cannot be read, or has another format, is a failure: it must not be saved over.
  std::string text;
  if (Storage.exists(QUEUE_PATH) && !Storage.readFileToString("WRL", QUEUE_PATH, MAX_QUEUE_FILE_BYTES, text)) {
    HalFile file;  // an empty file is an empty queue
    if (!Storage.openFileForRead("WRL", QUEUE_PATH, file) || file.fileSize() != 0) {
      LOG_ERR("WRL", "queue file cannot be read");
      return false;
    }
    text.clear();
  }
  size_t pos = 0;
  if (!text.empty()) {
    pos = text.find('\n');
    const size_t headerEnd = pos != std::string::npos && pos > 0 && text[pos - 1] == '\r' ? pos - 1 : pos;
    if (pos == std::string::npos || text.compare(0, headerEnd, "WRLQ1") != 0) {
      LOG_ERR("WRL", "queue file has an unknown format");
      return false;
    }
    pos++;
  }
  count = 0;
  nextId = 1;
  nextSeq = 1;
  while (pos < text.size() && count < MAX_ENTRIES) {
    size_t end = text.find('\n', pos);
    if (end == std::string::npos) end = text.size();
    std::string line = text.substr(pos, end - pos);  // small copy: fields are split in place
    pos = end + 1;
    if (!line.empty() && line.back() == '\r') line.pop_back();
    char* f[8];
    const int nf = splitTabs(&line[0], f, 8);
    if (nf != 7 && nf != 8) continue;  // 8th field (fetch time) is optional: old queue files still load
    if (f[3][0] != 'Q' && f[3][0] != 'F' && f[3][0] != 'X') continue;
    Entry& e = items[count];
    std::memset(static_cast<void*>(&e), 0, sizeof(Entry));
    e.id = static_cast<uint32_t>(std::strtoul(f[0], nullptr, 10));
    e.seq = static_cast<uint32_t>(std::strtoul(f[1], nullptr, 10));
    e.bytes = static_cast<uint32_t>(std::strtoul(f[2], nullptr, 10));
    e.state = static_cast<State>(f[3][0]);
    e.saved = nf == 8 ? static_cast<uint32_t>(std::strtoul(f[7], nullptr, 10)) : 0;
    copyText(e.error, MAX_ERROR_BYTES, f[4]);
    copyText(e.title, MAX_TITLE_BYTES, f[5]);
    if (!cleanUrl(f[6], e.url) || e.id == 0) continue;
    if (e.id >= nextId) nextId = e.id + 1;
    if (e.seq >= nextSeq) nextSeq = e.seq + 1;
    count++;
  }
  return true;
}

bool Queue::save() const {
  if (!mkdirs()) return false;
  if (count == 0) {
    if (Storage.exists(QUEUE_PATH)) Storage.remove(QUEUE_PATH);
    return true;
  }
  const std::string tmp = std::string(QUEUE_PATH) + ".tmp";
  if (Storage.exists(tmp.c_str())) Storage.remove(tmp.c_str());
  HalFile file;
  if (!Storage.openFileForWrite("WRL", tmp, file)) return false;
  bool ok = file.write("WRLQ1\n", 6) == 6;
  std::string line;
  line.reserve(MAX_URL_BYTES + MAX_TITLE_BYTES + 96);
  for (size_t i = 0; i < count && ok; i++) {
    const Entry& e = items[i];
    line = std::to_string(e.id);
    line += '\t';
    line += std::to_string(e.seq);
    line += '\t';
    line += std::to_string(e.bytes);
    line += '\t';
    line += static_cast<char>(e.state);
    line += '\t';
    line += e.error;
    line += '\t';
    line += e.title;
    line += '\t';
    line += e.url;
    line += '\t';
    line += std::to_string(e.saved);
    line += '\n';
    ok = file.write(line.data(), line.size()) == line.size();
  }
  file.close();
  if (!ok) {
    Storage.remove(tmp.c_str());
    return false;
  }
  return Storage.replaceFile(tmp.c_str(), QUEUE_PATH);
}

size_t Queue::countState(State s) const {
  size_t n = 0;
  for (size_t i = 0; i < count; i++) n += items[i].state == s;
  return n;
}

int Queue::indexOfUrl(const char* url) const {
  for (size_t i = 0; i < count; i++)
    if (std::strcmp(items[i].url, url) == 0) return static_cast<int>(i);
  return -1;
}

int Queue::indexOfId(uint32_t id) const {
  for (size_t i = 0; i < count; i++)
    if (items[i].id == id) return static_cast<int>(i);
  return -1;
}

AddResult Queue::add(const std::string& title, const std::string& url) {
  if (!ensureStorage()) return AddResult::Error;
  char clean[MAX_URL_BYTES + 1];
  if (!cleanUrl(url, clean)) return AddResult::Error;
  const int existing = indexOfUrl(clean);
  if (existing >= 0) {
    if (items[existing].state != State::Failed) return AddResult::Exists;
    return requeue(static_cast<size_t>(existing)) ? AddResult::Added : AddResult::Error;
  }
  if (count >= MAX_ENTRIES) return AddResult::Full;  // never drops the user's entries silently
  Entry& e = items[count];
  std::memset(static_cast<void*>(&e), 0, sizeof(Entry));
  e.id = nextId++;
  e.state = State::Queued;
  copyText(e.title, MAX_TITLE_BYTES, title.c_str());
  std::memcpy(e.url, clean, std::strlen(clean) + 1);
  count++;
  if (!save()) {
    count--;
    return AddResult::Error;
  }
  return AddResult::Added;
}

bool Queue::reloadAt(size_t& index) {
  if (index >= count) return false;
  const uint32_t id = items[index].id;
  if (!load()) return false;
  const int found = indexOfId(id);
  if (found < 0) return false;
  index = static_cast<size_t>(found);
  return true;
}

void Queue::removeAt(size_t index) {
  removePage(items[index].id);
  if (index + 1 < count) std::memmove(static_cast<void*>(&items[index]), &items[index + 1], (count - index - 1) * sizeof(Entry));
  count--;
}

bool Queue::remove(size_t index) {
  if (!reloadAt(index)) return false;
  removeAt(index);
  return save();
}

bool Queue::removeAll() {
  // Only the entries this object holds (the ones the user saw): links added meanwhile stay.
  uint32_t ids[MAX_ENTRIES];
  const size_t n = count;
  for (size_t i = 0; i < n; i++) ids[i] = items[i].id;
  if (!load()) return false;
  bool removed = false;
  for (size_t i = 0; i < n; i++) {
    const int found = indexOfId(ids[i]);
    if (found < 0) continue;
    removeAt(static_cast<size_t>(found));
    removed = true;
  }
  return !removed || save();  // nothing found (maybe an unreadable file): do not touch it
}

bool Queue::requeue(size_t index) {
  if (!reloadAt(index)) return false;
  Entry& e = items[index];
  if (e.state == State::Fetched) removePage(e.id);
  e.state = State::Queued;
  e.seq = 0;
  e.bytes = 0;
  e.saved = 0;
  e.error[0] = '\0';
  return save();
}

bool Queue::markFetched(size_t index, uint32_t bytes, const char* title) {
  if (!reloadAt(index)) return false;
  Entry& e = items[index];
  if (title && !e.title[0]) copyText(e.title, MAX_TITLE_BYTES, title);
  e.state = State::Fetched;
  e.seq = nextSeq++;
  e.bytes = bytes;
  e.error[0] = '\0';
  const time_t now = time(nullptr);
  e.saved = now >= 1704067200 ? static_cast<uint32_t>(now) : 0;  // only a clock that was really set
  // Keep at most MAX_PAGES fetched pages: the oldest fetch goes first.
  while (countState(State::Fetched) > MAX_PAGES) {
    size_t oldest = count;
    for (size_t i = 0; i < count; i++) {
      if (items[i].state != State::Fetched) continue;
      if (oldest == count || items[i].seq < items[oldest].seq) oldest = i;
    }
    if (oldest == count) break;
    LOG_INF("WRL", "store full: removing oldest page %u", (unsigned)items[oldest].id);
    removeAt(oldest);
  }
  return save();
}

bool Queue::markFailed(size_t index, const char* error) {
  if (!reloadAt(index)) return false;
  Entry& e = items[index];
  e.state = State::Failed;
  e.seq = 0;
  e.bytes = 0;
  setError(e, error);
  return save();
}

AddResult addToQueue(const std::string& title, const std::string& url) {
  Queue queue;
  if (!queue.load()) return AddResult::Error;
  return queue.add(title, url);
}

// ---- page store ---------------------------------------------------------------------------------

std::string pagePath(uint32_t id) { return std::string(PAGE_DIR) + "/p" + std::to_string(id) + ".wrl"; }

void removePage(uint32_t id) {
  const std::string path = pagePath(id);
  if (Storage.exists(path.c_str())) Storage.remove(path.c_str());
}

namespace {

// End offset (<= limit) of the last complete element ("</p>", "</h2>", optionally plus a newline) in
// s, or 0 when none fits.
size_t findCut(const std::string& s, size_t limit) {
  if (limit >= s.size()) return s.size();
  size_t p = limit >= 2 ? s.rfind("</", limit - 2) : std::string::npos;
  while (p != std::string::npos) {
    const size_t q = s.find('>', p);
    if (q != std::string::npos && q + 1 <= limit) {
      size_t end = q + 1;
      if (end < limit && s[end] == '\n') end++;
      return end;
    }
    p = p > 0 ? s.rfind("</", p - 1) : std::string::npos;
  }
  return 0;
}

// Buffers small writes into 2 KB SD writes.
class ChunkWriter {
 public:
  explicit ChunkWriter(HalFile& f) : file(f) {}
  void put(const void* data, size_t n) {
    const auto* p = static_cast<const char*>(data);
    while (ok && n > 0) {
      const size_t room = sizeof(buf) - used;
      const size_t take = n < room ? n : room;
      std::memcpy(buf + used, p, take);
      used += take;
      p += take;
      n -= take;
      if (used == sizeof(buf)) flush();
    }
  }
  bool finish() {
    flush();
    return ok;
  }

 private:
  void flush() {
    if (used > 0 && ok) ok = file.write(buf, used) == used;
    used = 0;
  }
  HalFile& file;
  char buf[2048];
  size_t used = 0;
  bool ok = true;
};

bool readFully(HalFile& f, void* dst, size_t n) {
  auto* p = static_cast<uint8_t*>(dst);
  while (n > 0) {
    const int got = f.read(p, n);
    if (got <= 0) return false;
    p += got;
    n -= static_cast<size_t>(got);
  }
  return true;
}

}  // namespace

bool savePage(uint32_t id, const std::string& title, const std::string& url, const WebPageStats& stats,
              const std::string& readable, uint32_t* fileBytes, std::string* error) {
  const auto fail = [&](const char* msg) {
    if (error) *error = msg;
    return false;
  };
  if (!mkdirs()) return fail("SD card error");

  // Which links fit, and how much room is left for the text.
  size_t linkBytes = 0, linkCount = 0;
  for (const auto& l : stats.linkList) {
    const size_t need = std::strlen(l.text) + std::strlen(l.url) + 2;
    if (linkBytes + need > MAX_LINK_BYTES) break;
    linkBytes += need;
    linkCount++;
  }
  const size_t overhead = 96 + title.size() + url.size() + linkBytes;  // 96 = header line (at most)
  if (overhead + 1024 > MAX_PAGE_BYTES) return fail("page too big");
  const size_t budget = MAX_PAGE_BYTES - overhead;
  const size_t readableLen = findCut(readable, budget);
  if (readableLen == 0) return fail("page too big");
  if (readableLen < readable.size()) LOG_INF("WRL", "page cut to %u of %u bytes", (unsigned)readableLen, (unsigned)readable.size());

  // The same sequence of pieces is hashed first and then written.
  const auto pieces = [&](const auto& sink) {
    sink(title.data(), title.size());
    sink(url.data(), url.size());
    for (size_t i = 0; i < linkCount; i++) {
      sink(stats.linkList[i].text, std::strlen(stats.linkList[i].text) + 1);
      sink(stats.linkList[i].url, std::strlen(stats.linkList[i].url) + 1);
    }
    sink(readable.data(), readableLen);
  };
  uint32_t hash = FNV_INIT;
  pieces([&](const void* d, size_t n) { hash = fnv(hash, d, n); });

  char header[96];
  const int hn = std::snprintf(header, sizeof(header), "WRL1 %u %u %u %u %u %08x\n", (unsigned)title.size(),
                               (unsigned)url.size(), (unsigned)linkBytes, (unsigned)linkCount, (unsigned)readableLen,
                               (unsigned)hash);
  if (hn <= 0 || static_cast<size_t>(hn) >= sizeof(header)) return fail("internal error");

  const std::string path = pagePath(id);
  const std::string tmp = path + ".tmp";
  if (Storage.exists(tmp.c_str())) Storage.remove(tmp.c_str());
  HalFile file;
  if (!Storage.openFileForWrite("WRL", tmp, file)) return fail("SD write failed");
  bool ok;
  {
    ChunkWriter w(file);
    w.put(header, static_cast<size_t>(hn));
    pieces([&](const void* d, size_t n) { w.put(d, n); });
    ok = w.finish();
  }
  file.close();
  if (!ok || !Storage.replaceFile(tmp.c_str(), path.c_str())) {
    Storage.remove(tmp.c_str());
    return fail("SD write failed");
  }
  if (fileBytes) *fileBytes = static_cast<uint32_t>(hn + title.size() + url.size() + linkBytes + readableLen);
  return true;
}

bool loadPage(uint32_t id, WebPageStats& stats, std::string& readable, std::string* urlOut, bool* damaged) {
  stats = WebPageStats{};
  readable.clear();
  if (damaged) *damaged = false;
  const auto bad = [damaged] {  // proven: the file is gone or its content is wrong
    if (damaged) *damaged = true;
    return false;
  };
  HalFile file;
  if (!Storage.openFileForRead("WRL", pagePath(id), file)) {
    // Gone only when the card still answers for the folder.
    if (!Storage.exists(pagePath(id).c_str()) && Storage.exists(PAGE_DIR)) return bad();
    return false;
  }
  const size_t fileSize = file.fileSize();
  if (fileSize < 16 || fileSize > MAX_PAGE_BYTES) return bad();

  char header[96] = {};
  const int got = file.read(header, sizeof(header) - 1);
  if (got <= 0) return false;
  char* nl = static_cast<char*>(std::memchr(header, '\n', static_cast<size_t>(got)));
  if (!nl || std::strncmp(header, "WRL1 ", 5) != 0) return bad();
  const size_t headerLen = static_cast<size_t>(nl - header) + 1;
  *nl = '\0';
  char* p = header + 5;
  unsigned long v[5];
  for (int i = 0; i < 5; i++) {
    char* endp = nullptr;
    v[i] = std::strtoul(p, &endp, 10);
    if (endp == p) return bad();
    p = endp;
  }
  const unsigned long storedHash = std::strtoul(p, nullptr, 16);
  const size_t titleLen = v[0], urlLen = v[1], linkBytes = v[2], linkCount = v[3], readableLen = v[4];
  if (titleLen > 400 || urlLen > MAX_URL_BYTES || linkBytes > MAX_LINK_BYTES) return bad();
  if (headerLen + titleLen + urlLen + linkBytes + readableLen != fileSize) return bad();  // cut or damaged
  if (heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM) < readableLen + 4096) return false;

  // title + url + links in one small PSRAM block (it becomes the link arena of the page).
  const size_t smallLen = titleLen + urlLen + linkBytes;
  char* block = static_cast<char*>(psramAlloc(smallLen + 1));
  if (!block) return false;
  std::shared_ptr<char> arena(block, [](char* q) { heap_caps_free(q); });
  if (!file.seekSet(headerLen) || !readFully(file, block, smallLen)) return false;
  block[smallLen] = '\0';
  readable.resize(readableLen);
  if (!readFully(file, readable.data(), readableLen)) {
    readable.clear();
    return false;
  }
  uint32_t hash = fnv(FNV_INIT, block, smallLen);
  hash = fnv(hash, readable.data(), readableLen);
  if (hash != static_cast<uint32_t>(storedHash)) {
    LOG_ERR("WRL", "page %u: checksum mismatch", (unsigned)id);
    readable.clear();
    return bad();
  }

  // Links: linkCount pairs "text\0url\0" inside [links, links+linkBytes).
  const char* links = block + titleLen + urlLen;
  const char* const linksEnd = links + linkBytes;
  stats.linkList.reserve(linkCount);
  for (size_t i = 0; i < linkCount; i++) {
    const char* t = links;
    const char* tEnd = static_cast<const char*>(std::memchr(t, '\0', static_cast<size_t>(linksEnd - t)));
    if (!tEnd) break;
    const char* u = tEnd + 1;
    if (u >= linksEnd) break;
    const char* uEnd = static_cast<const char*>(std::memchr(u, '\0', static_cast<size_t>(linksEnd - u)));
    if (!uEnd) break;
    WebLinkRef ref;
    ref.text = t;
    ref.url = u;
    stats.linkList.push_back(ref);
    links = uEnd + 1;
  }
  stats.title.assign(block, titleLen);
  if (urlOut) urlOut->assign(block + titleLen, urlLen);
  stats.linkArena = std::move(arena);
  stats.links = stats.linkList.size();
  stats.httpStatus = 200;
  stats.readableBytes = readableLen;
  stats.ok = true;
  return true;
}

// ---- fetch runner -------------------------------------------------------------------------------

namespace Fetcher {

bool wifiUp() { return WiFi.status() == WL_CONNECTED && WiFi.localIP() != IPAddress(0, 0, 0, 0); }

bool allowed() { return wifiUp() && !activityManager.isReaderActivity(); }

namespace {
// Reason kept with a failed entry, in plain words (at most MAX_ERROR_BYTES).
const char* reasonText(const WebError kind) {
  switch (kind) {
    case WebError::Network:
      return "No answer";
    case WebError::NotFound:
      return "Page not found";
    case WebError::TooBig:
    case WebError::Memory:  // too heavy to hold or to parse
      return "Page too big";
    case WebError::HelperAuth:
      return "Connect the helper again";
    case WebError::RobotCheck:
      return "The site asks for a check";
    case WebError::NoText:
      return "No text on this page";
    default:
      return "Page not readable";
  }
}

// Site of an address, for the log.
std::string siteOf(const std::string& url) {
  const size_t scheme = url.find("://");
  const size_t start = scheme == std::string::npos ? 0 : scheme + 3;
  std::string host = url.substr(start, url.find_first_of("/?#", start) - start);
  const size_t at = host.rfind('@');
  return at == std::string::npos ? host : host.substr(at + 1);
}
}  // namespace

Result fetchEntry(Queue& queue, size_t index, const Options& options) {
  if (index >= queue.size()) return Result::Failed;
  const std::string url = queue.at(index).url;
  const uint32_t id = queue.at(index).id;
  if (!wifiUp()) return Result::NoNetwork;
  const auto aborted = [&] { return options.shouldAbort && options.shouldAbort(); };
  WebPageStats stats;
  std::string readable;
  const uint32_t t0 = millis();
  const uint32_t window =
      WebProxy::configured() ? std::min<uint32_t>(options.retryWindowMs, 20000) : options.retryWindowMs;
  bool ok = false;
  for (int attempt = 0;; attempt++) {
    readable.clear();
    ok = WebPageProbe::run(url, stats, &readable, options.shouldAbort);
    if (ok) break;
    if (aborted()) return Result::Cancelled;
    LOG_INF("WRL", "fetch try %d failed: %s (status %d)", attempt + 1, stats.error.c_str(), stats.httpStatus);
    if (stats.errorKind != WebError::Network) break;
    // A site that answered with an error (5xx, 429) is asked only twice more.
    if (millis() - t0 >= window || attempt >= (stats.httpStatus ? 2 : 9)) {
      queue.markFailed(index, reasonText(WebError::Network));
      return Result::NetworkFailed;
    }
    for (int i = 0; i < 20; i++) {  // one second between tries, still abortable
      if (aborted()) return Result::Cancelled;
      delay(50);
    }
    if (options.onWait) options.onWait(millis() - t0);
  }

  if (!ok) {
    if (stats.errorKind == WebError::Memory && stats.lowTlsHeap) return Result::LowMemory;
    queue.markFailed(index, reasonText(stats.errorKind));
    return Result::Failed;
  }
  if (readable.empty()) {
    queue.markFailed(index, reasonText(WebError::NoText));
    return Result::Failed;
  }
  std::string title = queue.at(index).title;
  if (title.empty()) {  // links saved without a title take the page's own
    char cut[MAX_TITLE_BYTES + 1];
    copyText(cut, MAX_TITLE_BYTES, stats.title.c_str());
    title = cut;
  }
  std::string err;
  uint32_t bytes = 0;
  if (!savePage(id, title, url, stats, readable, &bytes, &err)) {
    queue.markFailed(index, err.c_str());
    return Result::Failed;
  }
  if (!queue.markFetched(index, bytes, title.c_str())) return Result::Failed;
  LOG_INF("WRL", "fetched a page of %s: %u B file, %lu ms", siteOf(url).c_str(), (unsigned)bytes,
          (unsigned long)(millis() - t0));
  return Result::Done;
}

}  // namespace Fetcher

}  // namespace WebReadLater

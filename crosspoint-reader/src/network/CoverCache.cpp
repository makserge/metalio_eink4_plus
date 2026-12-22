#include "CoverCache.h"

#include <Arduino.h>
#include <GifToBmpConverter.h>
#include <HalStorage.h>
#include <JpegToBmpConverter.h>
#include <Logging.h>
#include <Memory.h>
#include <PngToBmpConverter.h>
#include <Print.h>
#include <ResumableFetch.h>  // freeink::fetchOrigin
#include <SecureHttpClient.h>
#include <esp_heap_caps.h>
#include <esp_idf_version.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 1, 0)
#include <freertos/idf_additions.h>
#define COVERCACHE_PSRAM_STACK 1
#else
#define COVERCACHE_PSRAM_STACK 0
#endif

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>

#include "HttpDownloader.h"
#include "WifiPowerSaveGuard.h"

#ifndef CROSSPOINT_GRAY_UI_FULL_TONE
#define CROSSPOINT_GRAY_UI_FULL_TONE 0
#endif

namespace CoverCache {
namespace {

constexpr const char* TAG = "CCACHE";
// File names inside the namespace folder (g.dir).
constexpr const char* INDEX_NAME = "index.bin";
constexpr const char* INDEX_TMP_NAME = "index.tmp";
constexpr const char* RAW_TMP_NAME = "_raw.tmp";    // worker
constexpr const char* OUT_TMP_NAME = "_out.tmp";    // worker
constexpr const char* SRAW_TMP_NAME = "_sraw.tmp";  // fetchWith (another task may use the worker's files)
constexpr const char* SOUT_TMP_NAME = "_sout.tmp";
constexpr size_t DIR_CAP = 48;
constexpr uint32_t INDEX_MAGIC = 0x31494343;  // "CCI1"
constexpr uint32_t INDEX_VERSION = 1;
constexpr int QUEUE_CAP = 64;
constexpr uint32_t STACK_BYTES = 12 * 1024;
constexpr uint8_t FLAG_BAD = 1;  // fetch/decode failed for good: no file, never refetched
constexpr uint8_t MAX_RETRIES = 2;
constexpr uint32_t END_WAIT_MS = 300;  // end(): longest wait for the worker before it is left to finish alone
constexpr const char* ACCEPT_IMAGES = "image/jpeg,image/png,image/gif;q=0.9,*/*;q=0.1";  // no WebP/AVIF: not decodable

// ---------------------------------------------------------------- memory

void* psramAlloc(size_t n) { return heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT); }

char* psramStrdup(const std::string& s) {
  auto* p = static_cast<char*>(psramAlloc(s.size() + 1));
  if (p) memcpy(p, s.c_str(), s.size() + 1);
  return p;
}

void wipe(std::string& s) {
  volatile char* p = s.empty() ? nullptr : &s[0];
  for (size_t i = 0; p && i < s.size(); i++) p[i] = 0;
  s.clear();
}

// Growable PSRAM buffer that the converters write their BMP into (they take a Print&).
class PsramSink : public Print {
 public:
  ~PsramSink() { reset(); }
  size_t write(uint8_t b) override { return write(&b, 1); }
  size_t write(const uint8_t* d, size_t n) override {
    if (failed_ || !reserve(len_ + n)) {
      failed_ = true;
      return 0;
    }
    memcpy(buf_ + len_, d, n);
    len_ += n;
    return n;
  }
  bool reserve(size_t want) {
    if (want <= cap_) return true;
    if (want > limit_) return false;
    size_t next = cap_ ? cap_ * 2 : 4096;
    while (next < want) next *= 2;
    next = std::min(next, limit_);
    auto* p = static_cast<uint8_t*>(heap_caps_realloc(buf_, next, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!p) return false;
    buf_ = p;
    cap_ = next;
    return true;
  }
  void reset() {
    if (buf_) heap_caps_free(buf_);
    buf_ = nullptr;
    len_ = cap_ = 0;
    failed_ = false;
  }
  void setLimit(size_t limit) { limit_ = limit; }
  uint8_t* data() { return buf_; }
  size_t size() const { return len_; }
  bool failed() const { return failed_; }

 private:
  uint8_t* buf_ = nullptr;
  size_t len_ = 0, cap_ = 0, limit_ = 4u * 1024 * 1024;
  bool failed_ = false;
};

// ---------------------------------------------------------------- state

struct Entry {  // 24 bytes, PSRAM array; also the on-disk index record
  uint64_t hash;
  uint32_t bytes;
  uint32_t lastUse;
  uint16_t w, h;
  uint8_t flags;
  uint8_t pad[3];
};
static_assert(sizeof(Entry) == 24, "index record layout");

struct Job {
  char* url = nullptr;  // PSRAM
  uint64_t hash = 0;
  uint32_t seq = 0;
  uint16_t w = 0, h = 0;
  uint8_t prio = 2;
  uint8_t retries = 0;
};

struct State {
  Config cfg;
  char dir[DIR_CAP] = {0};  // namespace folder; changed only by begin() while no worker exists
  SemaphoreHandle_t mutex = nullptr;
  std::atomic<TaskHandle_t> task{nullptr};  // the live worker (accepts jobs)
  bool psramStack = false;
  // A worker that end() asked to stop but that was still busy (owned by begin()/end() only).
  TaskHandle_t zombie = nullptr;
  bool zombiePsram = false;
  std::atomic<bool> active{false};   // between a successful begin() and end()
  std::atomic<bool> stopReq{false};  // read by the worker under the mutex when deciding to exit
  std::atomic<bool> exiting{false};  // the worker has decided to exit (cannot be revived any more)
  std::atomic<bool> stopped{false};  // the worker released everything and is about to suspend
  std::atomic<uint32_t> abortEpoch{0};
  std::atomic<uint32_t> generation{0};
  std::atomic<int> pauseCount{0};
  std::atomic<bool> jobActive{false};
  std::atomic<bool> connOpen{false};

  // Guarded by mutex.
  Entry* entries = nullptr;
  uint16_t entriesCap = 0;
  uint16_t count = 0;
  uint64_t totalBytes = 0;
  uint32_t useClock = 1;
  uint32_t dirty = 0;
  Job queue[QUEUE_CAP];
  int queued = 0;
  uint32_t seqClock = 0;
  Auth auth;
  Stats stats;
};

State g;

struct Lock {
  Lock() { xSemaphoreTake(g.mutex, portMAX_DELAY); }
  ~Lock() { xSemaphoreGive(g.mutex); }
};

bool ensureMutex() {
  if (!g.mutex) g.mutex = xSemaphoreCreateMutex();
  return g.mutex != nullptr;
}

uint64_t keyHash(const std::string& url, uint16_t w, uint16_t h) {
  uint64_t x = 1469598103934665603ull;
  auto mix = [&x](const uint8_t c) {
    x ^= c;
    x *= 1099511628211ull;
  };
  for (const char c : url) mix(static_cast<uint8_t>(c));
  char tail[16];
  const int n = snprintf(tail, sizeof(tail), "|%ux%u", (unsigned)w, (unsigned)h);
  for (int i = 0; i < n; i++) mix(static_cast<uint8_t>(tail[i]));
  return x ? x : 1;
}

const char* curDir() { return g.dir[0] ? g.dir : DIR; }

std::string inDir(const char* leaf) {
  char buf[DIR_CAP + 32];
  snprintf(buf, sizeof(buf), "%s/%s", curDir(), leaf);
  return buf;
}

std::string pathOf(uint64_t hash) {
  char buf[DIR_CAP + 32];
  snprintf(buf, sizeof(buf), "%s/%016llx.bmp", curDir(), static_cast<unsigned long long>(hash));
  return buf;
}

bool isHttpUrl(const std::string& url) {
  return url.rfind("http://", 0) == 0 || url.rfind("https://", 0) == 0 || url.rfind("HTTP://", 0) == 0 ||
         url.rfind("HTTPS://", 0) == 0;
}

int findLocked(uint64_t hash) {
  for (int i = 0; i < g.count; i++)
    if (g.entries[i].hash == hash) return i;
  return -1;
}

void removeAtLocked(int i) {
  g.totalBytes -= g.entries[i].bytes;
  g.entries[i] = g.entries[g.count - 1];
  g.count--;
  g.dirty++;
}

int findJobLocked(uint64_t hash) {
  for (int i = 0; i < g.queued; i++)
    if (g.queue[i].hash == hash) return i;
  return -1;
}

void dropJobLocked(int i) {
  heap_caps_free(g.queue[i].url);
  g.queue[i] = g.queue[g.queued - 1];
  g.queue[g.queued - 1] = Job{};
  g.queued--;
}

void clearQueueLocked() {
  for (int i = 0; i < g.queued; i++) {
    heap_caps_free(g.queue[i].url);
    g.queue[i] = Job{};
  }
  g.queued = 0;
}

bool popJobLocked(Job& out) {
  if (g.queued == 0) return false;
  int best = 0;
  for (int i = 1; i < g.queued; i++) {
    const Job& a = g.queue[i];
    const Job& b = g.queue[best];
    if (a.prio < b.prio || (a.prio == b.prio && a.seq < b.seq)) best = i;
  }
  out = g.queue[best];
  g.queue[best] = g.queue[g.queued - 1];
  g.queue[g.queued - 1] = Job{};
  g.queued--;
  return true;
}

// Never call with the mutex held. The handle is read under the mutex: end() clears it under the same
// mutex before the task can be deleted, so a notify never reaches a deleted task.
void wake() {
  if (!g.mutex) return;
  Lock lock;
  TaskHandle_t t = g.task.load();
  if (t) xTaskNotifyGive(t);
}

// ---------------------------------------------------------------- index file

void saveIndex() {
  Entry* snapshot = nullptr;
  uint16_t n = 0;
  {
    Lock lock;
    if (!g.dirty || !g.entries) return;
    n = g.count;
    snapshot = static_cast<Entry*>(psramAlloc(sizeof(Entry) * (n ? n : 1)));
    if (!snapshot) return;
    memcpy(snapshot, g.entries, sizeof(Entry) * n);
    g.dirty = 0;
  }
  const std::string tmp = inDir(INDEX_TMP_NAME);
  const std::string path = inDir(INDEX_NAME);
  Storage.remove(tmp.c_str());
  HalFile f;
  bool ok = Storage.openFileForWrite(TAG, tmp, f);
  if (ok) {
    const uint32_t head[3] = {INDEX_MAGIC, INDEX_VERSION, n};
    ok = f.write(reinterpret_cast<const uint8_t*>(head), sizeof(head)) == sizeof(head) &&
         f.write(reinterpret_cast<const uint8_t*>(snapshot), sizeof(Entry) * n) == sizeof(Entry) * n;
    ok = f.close() && ok;
  }
  heap_caps_free(snapshot);
  if (!ok || !Storage.replaceFile(tmp.c_str(), path.c_str())) {
    Storage.remove(tmp.c_str());
    Lock lock;
    g.dirty++;
    LOG_ERR(TAG, "index save failed (%s)", curDir());
  }
}

bool loadIndexLocked() {
  HalFile f;
  if (!Storage.openFileForRead(TAG, inDir(INDEX_NAME), f)) return false;
  uint32_t head[3] = {};
  bool ok = f.read(head, sizeof(head)) == static_cast<int>(sizeof(head)) && head[0] == INDEX_MAGIC &&
            head[1] == INDEX_VERSION && head[2] <= g.cfg.maxEntries &&
            f.size() == sizeof(head) + head[2] * sizeof(Entry);
  if (ok && head[2] > 0)
    ok = f.read(g.entries, sizeof(Entry) * head[2]) == static_cast<int>(sizeof(Entry) * head[2]);
  f.close();
  if (!ok) return false;
  g.count = static_cast<uint16_t>(head[2]);
  g.totalBytes = 0;
  g.useClock = 1;
  for (int i = 0; i < g.count; i++) {
    g.totalBytes += g.entries[i].bytes;
    g.useClock = std::max(g.useClock, g.entries[i].lastUse + 1);
  }
  return true;
}

// No (valid) index: take what is in the folder, oldest use unknown (0).
void rebuildIndexLocked() {
  g.count = 0;
  g.totalBytes = 0;
  HalFile dir = Storage.open(curDir());
  if (!dir || !dir.isDirectory()) return;
  for (HalFile f = dir.openNextFile(); f; f = dir.openNextFile()) {
    char name[40];
    if (f.isDirectory() || f.getName(name, sizeof(name)) == 0) continue;
    name[sizeof(name) - 1] = 0;
    if (strlen(name) != 20 || strcmp(name + 16, ".bmp") != 0) continue;
    char* end = nullptr;
    const unsigned long long hash = strtoull(name, &end, 16);
    if (end != name + 16 || g.count >= g.cfg.maxEntries) continue;
    uint8_t hdr[26] = {};
    const bool hasHdr = f.read(hdr, sizeof(hdr)) == static_cast<int>(sizeof(hdr)) && hdr[0] == 'B' && hdr[1] == 'M';
    Entry e{};
    e.hash = hash;
    e.bytes = static_cast<uint32_t>(f.size());
    e.lastUse = 0;
    if (hasHdr) {
      int32_t w, h;
      memcpy(&w, hdr + 18, 4);
      memcpy(&h, hdr + 22, 4);
      e.w = static_cast<uint16_t>(std::abs(w));
      e.h = static_cast<uint16_t>(std::abs(h));
    }
    g.entries[g.count++] = e;
    g.totalBytes += e.bytes;
  }
  g.dirty++;
}

// Picks LRU victims until the cap holds; returns how many paths it filled.
int collectVictimsLocked(uint64_t* victims, int max) {
  int n = 0;
  const uint64_t target = static_cast<uint64_t>(g.cfg.maxBytes) * 9 / 10;  // hysteresis: not one evict per insert
  const bool overBytes = g.totalBytes > g.cfg.maxBytes;
  const bool overCount = g.count >= g.cfg.maxEntries;
  if (!overBytes && !overCount) return 0;
  while (n < max && g.count > 0 &&
         ((overBytes && g.totalBytes > target) || (overCount && g.count >= g.cfg.maxEntries - g.cfg.maxEntries / 10))) {
    int oldest = 0;
    for (int i = 1; i < g.count; i++)
      if (g.entries[i].lastUse < g.entries[oldest].lastUse) oldest = i;
    if (!(g.entries[oldest].flags & FLAG_BAD)) victims[n++] = g.entries[oldest].hash;
    removeAtLocked(oldest);
    g.stats.evicted++;
  }
  return n;
}

void evictIfNeeded() {
  uint64_t victims[32];
  int n;
  {
    Lock lock;
    n = collectVictimsLocked(victims, 32);
  }
  for (int i = 0; i < n; i++) Storage.remove(pathOf(victims[i]).c_str());
  if (n) LOG_INF(TAG, "evicted %d", n);
}

void addEntry(uint64_t hash, uint32_t bytes, uint16_t w, uint16_t h, uint8_t flags) {
  {
    Lock lock;
    // The mutex is given back around the SD delete below, so another task (worker and fetchWith)
    // may add meanwhile: re-check the duplicate and the capacity after every re-take.
    for (;;) {
      const int i = findLocked(hash);
      if (i >= 0) removeAtLocked(i);
      if (g.count < g.cfg.maxEntries) break;
      // collectVictims runs below; make room for this one now by dropping the LRU entry.
      int oldest = 0;
      for (int k = 1; k < g.count; k++)
        if (g.entries[k].lastUse < g.entries[oldest].lastUse) oldest = k;
      const bool bad = (g.entries[oldest].flags & FLAG_BAD) != 0;
      const uint64_t victim = g.entries[oldest].hash;
      removeAtLocked(oldest);
      if (!bad) {
        xSemaphoreGive(g.mutex);
        Storage.remove(pathOf(victim).c_str());
        xSemaphoreTake(g.mutex, portMAX_DELAY);
      }
    }
    Entry e{};
    e.hash = hash;
    e.bytes = bytes;
    e.lastUse = g.useClock++;
    e.w = w;
    e.h = h;
    e.flags = flags;
    g.entries[g.count++] = e;
    g.totalBytes += bytes;
    g.dirty++;
    g.stats.entries = g.count;
    g.stats.bytes = g.totalBytes;
  }
  evictIfNeeded();
}

// ---------------------------------------------------------------- dithering

// Floyd-Steinberg (serpentine) on the 8-bit gray copy, to the panel's 16
// levels. The converters write that copy undithered, and the renderer maps it
// with lum / 17 (truncation, no error diffusion), which bands on covers. The
// output keeps the 8-bit identity palette; values become k * 17, so lum / 17
// is exactly the dithered level k.
bool ditherGray8To16(uint8_t* bmp, size_t len) {
  if (len < 54 + 1024 || bmp[0] != 'B' || bmp[1] != 'M') return false;
  uint32_t off;
  int32_t w, h;
  uint16_t bpp;
  memcpy(&off, bmp + 10, 4);
  memcpy(&w, bmp + 18, 4);
  memcpy(&h, bmp + 22, 4);
  memcpy(&bpp, bmp + 28, 2);
  if (bpp != 8 || w <= 0 || h == 0) return false;
  for (int i = 0; i < 256; i += 15) {  // identity gray palette (BmpStreamWriter): value == index
    const uint8_t* p = bmp + 54 + 4 * i;
    if (p[0] != i || p[1] != i || p[2] != i) return false;
  }
  const int rows = std::abs(h);
  const size_t stride = (static_cast<size_t>(w) + 3) & ~static_cast<size_t>(3);
  if (off + stride * rows > len) return false;
  auto* err = static_cast<int16_t*>(psramAlloc(sizeof(int16_t) * 2 * (w + 2)));
  if (!err) return false;
  memset(err, 0, sizeof(int16_t) * 2 * (w + 2));
  int16_t* cur = err;
  int16_t* next = err + (w + 2);
  for (int y = 0; y < rows; y++) {
    uint8_t* row = bmp + off + stride * y;
    const bool ltr = (y & 1) == 0;
    for (int i = 0; i < w; i++) {
      const int x = ltr ? i : w - 1 - i;
      int v = row[x] + (cur[x + 1] >> 4);  // errors kept in 1/16 units
      v = v < 0 ? 0 : (v > 255 ? 255 : v);
      const int level = (v * 15 + 127) / 255;
      const int q = level * 17;
      row[x] = static_cast<uint8_t>(q);
      const int e = v - q;
      const int fwd = ltr ? 1 : -1;
      cur[x + 1 + fwd] += static_cast<int16_t>(e * 7);
      next[x + 1 - fwd] += static_cast<int16_t>(e * 3);
      next[x + 1] += static_cast<int16_t>(e * 5);
      next[x + 1 + fwd] += static_cast<int16_t>(e * 1);
    }
    std::swap(cur, next);
    memset(next, 0, sizeof(int16_t) * (w + 2));
  }
  heap_caps_free(err);
  return true;
}

// ---------------------------------------------------------------- conversion (worker and fetchWith)

enum class Fmt { Unknown, Jpeg, Png, Gif };
enum class Res { Ok, Retry, Bad, Aborted };

Fmt sniff(const uint8_t* d, size_t n) {
  if (n >= 3 && d[0] == 0xFF && d[1] == 0xD8 && d[2] == 0xFF) return Fmt::Jpeg;
  if (n >= 4 && d[0] == 0x89 && d[1] == 'P' && d[2] == 'N' && d[3] == 'G') return Fmt::Png;
  if (n >= 4 && d[0] == 'G' && d[1] == 'I' && d[2] == 'F' && d[3] == '8') return Fmt::Gif;
  return Fmt::Unknown;
}

// Raw bytes -> SD temp (the converters read a HalFile) -> BMP in PSRAM.
Res convertBody(uint16_t w, uint16_t h, PsramSink& raw, PsramSink& oneBit, PsramSink& gray, int64_t& decodeUs,
                int64_t& ditherUs, const std::string& rawTmp) {
  const Fmt fmt = sniff(raw.data(), raw.size());
  if (fmt == Fmt::Unknown) return Res::Bad;
  Storage.remove(rawTmp.c_str());
  {
    HalFile f;
    if (!Storage.openFileForWrite(TAG, rawTmp, f)) return Res::Retry;
    const bool ok = f.write(raw.data(), raw.size()) == raw.size();
    if (!f.close() || !ok) return Res::Retry;
  }
  raw.reset();  // the download buffer is not needed any more
  HalFile in;
  if (!Storage.openFileForRead(TAG, rawTmp, in)) return Res::Retry;
  const int64_t t0 = esp_timer_get_time();
  bool ok = false;
  bool wantGray = CROSSPOINT_GRAY_UI_FULL_TONE != 0;
  switch (fmt) {
    case Fmt::Jpeg:
      ok = JpegToBmpConverter::jpegFileTo1BitBmpStreamWithSize(in, oneBit, w, h);
      if (ok && wantGray) wantGray = in.seek(0) && JpegToBmpConverter::jpegFileToGray8BmpStreamWithSize(in, gray, w, h);
      break;
    case Fmt::Png:
      ok = PngToBmpConverter::pngFileTo1BitBmpStreamWithSize(in, oneBit, w, h);
      if (ok && wantGray) wantGray = in.seek(0) && PngToBmpConverter::pngFileToGray8BmpStreamWithSize(in, gray, w, h);
      break;
    case Fmt::Gif:
      ok = GifToBmpConverter::gifFileTo1BitBmpStreamWithSize(in, oneBit, w, h);
      wantGray = false;  // no gray8 GIF converter: 1-bit only
      break;
    default:
      break;
  }
  in.close();
  Storage.remove(rawTmp.c_str());
  decodeUs = esp_timer_get_time() - t0;
  if (!ok || oneBit.failed() || oneBit.size() < 62) return Res::Bad;

  const int64_t t1 = esp_timer_get_time();
  if (wantGray && !gray.failed() && gray.size() > 54) {
    // Same size as the 1-bit picture, or the renderer ignores the copy anyway.
    int32_t w1, h1, w8, h8;
    memcpy(&w1, oneBit.data() + 18, 4);
    memcpy(&h1, oneBit.data() + 22, 4);
    memcpy(&w8, gray.data() + 18, 4);
    memcpy(&h8, gray.data() + 22, 4);
    if (w1 != w8 || h1 != h8 || !ditherGray8To16(gray.data(), gray.size())) gray.reset();
  } else {
    gray.reset();
  }
  ditherUs = esp_timer_get_time() - t1;
  return Res::Ok;
}

bool writeBmp(uint64_t hash, PsramSink& oneBit, PsramSink& gray, uint32_t& bytes, const std::string& outTmp) {
  Storage.remove(outTmp.c_str());
  HalFile f;
  if (!Storage.openFileForWrite(TAG, outTmp, f)) return false;
  bool ok = f.write(oneBit.data(), oneBit.size()) == oneBit.size();
  if (ok && gray.size()) ok = f.write(gray.data(), gray.size()) == gray.size();
  ok = f.close() && ok;
  if (!ok || !Storage.replaceFile(outTmp.c_str(), pathOf(hash).c_str())) {
    Storage.remove(outTmp.c_str());
    return false;
  }
  bytes = static_cast<uint32_t>(oneBit.size() + gray.size());
  return true;
}

// ---------------------------------------------------------------- worker

struct Worker {
  std::unique_ptr<freeink::SecureHttpClient> http;
  std::unique_ptr<WifiPowerSaveGuard> psGuard;
  std::string connOrigin;
  uint32_t lastUseMs = 0;

  void closeConn() {
    if (http) http->end();
    http.reset();
    psGuard.reset();
    std::string().swap(connOrigin);  // the task is deleted without unwinding: leave nothing on the heap
    g.connOpen = false;
  }

  bool tlsHeapOk() const {
    return heap_caps_get_free_size(MALLOC_CAP_INTERNAL) >= HttpDownloader::MIN_TLS_FREE_HEAP &&
           heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) >= HttpDownloader::MIN_TLS_MAX_ALLOC;
  }

  Res fetch(const Job& job, PsramSink& body, bool& reused, const std::function<bool()>& shouldAbort) {
    const std::string url = job.url;
    const std::string origin = freeink::fetchOrigin(url);
    reused = !connOrigin.empty() && origin == connOrigin && http;
    const bool https = url.rfind("https://", 0) == 0 || url.rfind("HTTPS://", 0) == 0;
    if (https && !reused && !tlsHeapOk()) {
      LOG_INF(TAG, "low internal heap for TLS (%u free): later", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
      return Res::Retry;
    }
    if (!http) {
      http = makeUniqueNoThrow<freeink::SecureHttpClient>();
      if (!http) return Res::Retry;
      psGuard = makeUniqueNoThrow<WifiPowerSaveGuard>();
    }
    if (!http->begin(url)) return Res::Bad;
    g.connOpen = true;
    http->setInsecure();  // as HttpDownloader: wolfSSL has no CA bundle wired (see SecureHttpClient.h)
    http->setTimeout(g.cfg.timeoutMs);
#ifdef CROSSPOINT_VERSION
    http->setUserAgent("CrossPoint-ESP32-" CROSSPOINT_VERSION);
#endif
    http->setFollowRedirects(3);
    http->clearBasicAuth();
    {
      Lock lock;  // credentials only for the catalog's own origin
      if (!g.auth.origin.empty() && g.auth.origin == origin) {
        if (!g.auth.bearer.empty())
          http->addHeader("Authorization", "Bearer " + g.auth.bearer);
        else if (!g.auth.username.empty() && !g.auth.password.empty())
          http->setBasicAuth(g.auth.username, g.auth.password);
        for (const auto& hd : g.auth.headers) http->addHeader(hd.first, hd.second);
      }
    }
    http->addHeader("Accept", ACCEPT_IMAGES);
    body.setLimit(g.cfg.maxDownloadBytes);
    bool tooBig = false;
    const int status = http->GET(
        [&](const uint8_t* d, size_t n) {
          if (body.write(d, n) != n) {
            tooBig = true;
            return false;
          }
          return true;
        },
        shouldAbort);
    http->clearBasicAuth();
    if (shouldAbort()) {
      closeConn();
      return Res::Aborted;
    }
    if (tooBig) {  // checked first: the sink abort may also make GET report a negative status
      closeConn();
      return Res::Bad;
    }
    if (status < 0) {
      closeConn();
      return Res::Retry;
    }
    connOrigin = origin;  // the client stays connected only when the answer allowed it; a mismatch just reconnects
    lastUseMs = millis();
    if (status == 404 || status == 410 || status == 415 || status == 400) return Res::Bad;
    if (status < 200 || status >= 300 || !http->responseComplete() || body.size() == 0) return Res::Retry;
    return Res::Ok;
  }

  void requeue(Job& job) {
    Lock lock;
    if (findJobLocked(job.hash) >= 0 || g.queued >= QUEUE_CAP) return;  // run() frees job.url
    job.retries++;
    job.prio = static_cast<uint8_t>(Priority::Background);
    job.seq = ++g.seqClock;
    g.queue[g.queued++] = job;
    job.url = nullptr;
  }

  void run(Job& job) {
    const uint32_t epoch = g.abortEpoch.load();
    const std::function<bool()> shouldAbort = [epoch] {
      return g.stopReq.load() || g.abortEpoch.load() != epoch || g.pauseCount.load() > 0;
    };
    PsramSink raw, oneBit, gray;
    bool reused = false;
    const int64_t t0 = esp_timer_get_time();
    Res r = fetch(job, raw, reused, shouldAbort);
    const int64_t fetchUs = esp_timer_get_time() - t0;
    int64_t decodeUs = 0, ditherUs = 0, writeUs = 0;
    const size_t rawBytes = raw.size();
    if (r == Res::Ok && shouldAbort()) r = Res::Aborted;
    if (r == Res::Ok) r = convertBody(job.w, job.h, raw, oneBit, gray, decodeUs, ditherUs, inDir(RAW_TMP_NAME));
    uint32_t bytes = 0;
    if (r == Res::Ok) {
      const int64_t t1 = esp_timer_get_time();
      if (!writeBmp(job.hash, oneBit, gray, bytes, inDir(OUT_TMP_NAME))) r = Res::Retry;
      writeUs = esp_timer_get_time() - t1;
    }

    switch (r) {
      case Res::Ok:
        addEntry(job.hash, bytes, job.w, job.h, 0);
        g.generation.fetch_add(1);
        LOG_INF(TAG, "cover %ux%u: fetch %lld us (%u B, %s), decode %lld us, dither %lld us, write %lld us (%u B%s)",
                (unsigned)job.w, (unsigned)job.h, (long long)fetchUs, (unsigned)rawBytes, reused ? "reused" : "new conn",
                (long long)decodeUs, (long long)ditherUs, (long long)writeUs, (unsigned)bytes,
                gray.size() ? ", gray16" : "");
        break;
      case Res::Bad:
        addEntry(job.hash, 0, job.w, job.h, FLAG_BAD);
        LOG_INF(TAG, "cover unusable after %lld us: %s", (long long)fetchUs, job.url);
        break;
      case Res::Retry:
        LOG_INF(TAG, "cover failed (try %u) after %lld us: %s", (unsigned)job.retries + 1, (long long)fetchUs, job.url);
        if (job.retries < MAX_RETRIES && !shouldAbort()) {
          requeue(job);
          vTaskDelay(pdMS_TO_TICKS(500));
        }
        break;
      case Res::Aborted:
        LOG_DBG(TAG, "cover aborted after %lld us", (long long)fetchUs);
        break;
    }
    {
      Lock lock;
      g.stats.lastFetchUs = fetchUs;
      g.stats.lastDecodeUs = decodeUs;
      g.stats.lastDitherUs = ditherUs;
      g.stats.lastWriteUs = writeUs;
      g.stats.lastReused = reused;
      if (r == Res::Ok) g.stats.fetched++;
      if (r == Res::Bad || r == Res::Retry) g.stats.failed++;
    }
    heap_caps_free(job.url);
    job.url = nullptr;
  }
};

void taskMain(void*) {
  Worker w;
  uint32_t lastSaveMs = millis();
  for (;;) {
    Job job;
    bool have = false;
    {
      Lock lock;
      // The exit decision is taken under the mutex: begin() revives a stopping worker only while
      // `exiting` is still false (see begin()).
      if (g.stopReq.load()) {
        g.exiting = true;
        break;
      }
      if (g.pauseCount.load() == 0) {
        have = popJobLocked(job);
        g.jobActive = have;
      }
    }
    if (!have) {
      if (g.pauseCount.load() > 0 || (w.http && millis() - w.lastUseMs > g.cfg.idleCloseMs)) w.closeConn();
      if (g.dirty && millis() - lastSaveMs > 30000) {
        saveIndex();
        lastSaveMs = millis();
      }
      ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(500));
      continue;
    }
    w.run(job);
    if (g.pauseCount.load() > 0) w.closeConn();
    g.jobActive = false;
    if (g.dirty >= 16) {
      saveIndex();
      lastSaveMs = millis();
    }
  }
  // Leaving on our own (end() may have returned long ago): give back the TLS session, save the index.
  w.closeConn();
  g.jobActive = false;
  saveIndex();
  g.stopped = true;
  vTaskSuspend(nullptr);  // begin()/end() delete the task (a WithCaps task cannot delete itself)
}

void deleteTask(TaskHandle_t t, bool psram) {
#if COVERCACHE_PSRAM_STACK
  if (psram)
    vTaskDeleteWithCaps(t);
  else
    vTaskDelete(t);
#else
  (void)psram;
  vTaskDelete(t);
#endif
}

// Deletes the worker that end() left finishing, once it has suspended itself. Only a suspended task
// is deleted: one that is still running may hold the mutex, the SD card or a TLS session.
bool reapZombie(uint32_t waitMs) {
  if (!g.zombie) return true;
  const uint32_t t0 = millis();
  while (!(g.stopped.load() && eTaskGetState(g.zombie) == eSuspended)) {
    if (millis() - t0 >= waitMs) return false;
    vTaskDelay(pdMS_TO_TICKS(10));
  }
  deleteTask(g.zombie, g.zombiePsram);
  g.zombie = nullptr;
  return true;
}

bool startWorkerTask() {
  g.stopReq = false;
  g.exiting = false;
  g.stopped = false;
  TaskHandle_t t = nullptr;
  BaseType_t ok = pdFAIL;
  bool psram = false;
#if COVERCACHE_PSRAM_STACK
  ok = xTaskCreatePinnedToCoreWithCaps(taskMain, "coverCache", STACK_BYTES, nullptr, g.cfg.taskPriority, &t,
                                       g.cfg.coreId, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  psram = ok == pdPASS;
#endif
  if (ok != pdPASS) {
    t = nullptr;
    ok = xTaskCreatePinnedToCore(taskMain, "coverCache", STACK_BYTES, nullptr, g.cfg.taskPriority, &t, g.cfg.coreId);
    psram = false;
  }
  if (ok != pdPASS || !t) {
    LOG_ERR(TAG, "worker task not created");
    return false;
  }
  g.psramStack = psram;
  g.task = t;
  return true;
}

}  // namespace

// ---------------------------------------------------------------- public API

bool begin(const Config& config) {
  if (!ensureMutex()) return false;
  const char* wantDir = (config.dir && config.dir[0]) ? config.dir : DIR;
  if (strlen(wantDir) >= DIR_CAP) {
    LOG_ERR(TAG, "folder name too long: %s", wantDir);
    return false;
  }

  // A worker that end() left finishing: reuse it when it serves the same folder and has not begun
  // to exit (decided under the mutex, see taskMain), else wait until it has suspended itself.
  if (g.zombie) {
    bool revived = false;
    if (strcmp(curDir(), wantDir) == 0) {
      Lock lock;
      if (!g.exiting.load()) {
        g.stopReq = false;
        g.psramStack = g.zombiePsram;
        g.task = g.zombie;
        g.zombie = nullptr;
        g.active = true;
        revived = true;
      }
    }
    if (revived) {
      LOG_INF(TAG, "worker reused (%s)", wantDir);
      wake();
      return true;
    }
    if (!reapZombie(config.beginWaitMs)) {
      LOG_ERR(TAG, "previous worker still busy after %u ms", (unsigned)config.beginWaitMs);
      return false;
    }
  }

  if (g.active.load()) {
    if (strcmp(curDir(), wantDir) == 0) {
      if (config.startWorker && !g.task.load()) {  // index-only so far: add the worker
        g.cfg.coreId = config.coreId;
        g.cfg.taskPriority = config.taskPriority;
        return startWorkerTask();
      }
      return true;
    }
    end();  // another namespace: save its index, stop its worker
    if (!reapZombie(config.beginWaitMs)) {
      LOG_ERR(TAG, "previous worker still busy after %u ms", (unsigned)config.beginWaitMs);
      return false;
    }
  }

  // No worker exists from here on: the state is ours alone.
  g.cfg = config;
  if (g.cfg.maxEntries < 16) g.cfg.maxEntries = 16;
  if (!Storage.exists(wantDir) && !Storage.mkdir(wantDir, true)) {
    LOG_ERR(TAG, "cannot create %s", wantDir);
    return false;
  }
  {
    Lock lock;
    strncpy(g.dir, wantDir, DIR_CAP - 1);
    g.dir[DIR_CAP - 1] = 0;
    g.cfg.dir = g.dir;
    clearQueueLocked();
    // The array is reused across begin() calls: grow it when this config wants more entries.
    if (!g.entries || g.entriesCap < g.cfg.maxEntries) {
      auto* grown = static_cast<Entry*>(heap_caps_realloc(g.entries, sizeof(Entry) * g.cfg.maxEntries,
                                                          MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
      if (!grown) {
        LOG_ERR(TAG, "no memory for the index");
        return false;
      }
      g.entries = grown;
      g.entriesCap = g.cfg.maxEntries;
    }
    g.count = 0;
    g.totalBytes = 0;
    g.dirty = 0;
    const int64_t t0 = esp_timer_get_time();
    const bool loaded = loadIndexLocked();
    if (!loaded) rebuildIndexLocked();
    g.stats.entries = g.count;
    g.stats.bytes = g.totalBytes;
    LOG_INF(TAG, "%s index %s: %u covers, %llu B in %lld us", g.dir, loaded ? "loaded" : "rebuilt", (unsigned)g.count,
            (unsigned long long)g.totalBytes, (long long)(esp_timer_get_time() - t0));
  }
  Storage.remove(inDir(RAW_TMP_NAME).c_str());
  Storage.remove(inDir(OUT_TMP_NAME).c_str());
  Storage.remove(inDir(SRAW_TMP_NAME).c_str());
  Storage.remove(inDir(SOUT_TMP_NAME).c_str());
  evictIfNeeded();
  g.stopReq = false;
  g.active = true;
  if (!g.cfg.startWorker) return true;
  return startWorkerTask();  // on failure the index stays usable (lookup / fetchWith)
}

void end() {
  if (!g.mutex) return;
  const bool wasActive = g.active.exchange(false);
  TaskHandle_t t = nullptr;
  {
    Lock lock;
    g.stopReq = true;
    clearQueueLocked();
    t = g.task.exchange(nullptr);  // request()/setVisible()/wake() stop reaching it from here on
    if (t) {
      g.zombie = t;  // begin() reaps or reuses a zombie before it creates a worker: never two of them
      g.zombiePsram = g.psramStack;
      xTaskNotifyGive(t);
    }
  }
  g.abortEpoch.fetch_add(1);
  clearAuth();
  if (t) {
    // Usually the job aborts within a few ms; a TLS handshake or a blocked read may not. Then the
    // worker finishes alone (closes its connection, saves the index) and the next begin() reaps it.
    if (!reapZombie(END_WAIT_MS)) LOG_INF(TAG, "worker still finishing; left to stop on its own");
  } else {
    if (wasActive) saveIndex();  // index-only namespace: no worker to save it
    reapZombie(0);
  }
}

bool release(const char* dir, uint32_t waitMs) {
  if (!ensureMutex()) return false;
  if (strcmp(curDir(), dir) != 0) return true;  // another folder is served, or none yet
  if (g.active.load() || !reapZombie(waitMs)) return false;
  Lock lock;
  g.count = 0;
  g.totalBytes = 0;
  g.dirty = 0;
  return true;
}

bool running() { return g.task.load() != nullptr; }

bool ready() { return g.active.load(); }

std::string activeDir() { return std::string(curDir()); }

void setAuth(const Auth& auth) {
  if (!ensureMutex()) return;
  Lock lock;
  wipe(g.auth.password);
  wipe(g.auth.bearer);
  g.auth = auth;
}

void clearAuth() {
  if (!g.mutex) return;
  Lock lock;
  wipe(g.auth.password);
  wipe(g.auth.bearer);
  g.auth = Auth{};
}

std::string pathFor(const std::string& url, uint16_t w, uint16_t h) { return pathOf(keyHash(url, w, h)); }

bool lookup(const std::string& url, uint16_t w, uint16_t h, std::string& pathOut) {
  if (!g.mutex || !g.entries || url.empty()) return false;
  const uint64_t hash = keyHash(url, w, h);
  Lock lock;
  const int i = findLocked(hash);
  if (i < 0 || (g.entries[i].flags & FLAG_BAD)) {
    g.stats.misses++;
    return false;
  }
  g.entries[i].lastUse = g.useClock++;  // saved with the next structural change or end(), not per hit
  g.stats.hits++;
  pathOut = pathOf(hash);
  return true;
}

void invalidate(const std::string& url, uint16_t w, uint16_t h) {
  if (!g.mutex || !g.entries) return;
  const uint64_t hash = keyHash(url, w, h);
  {
    Lock lock;
    const int i = findLocked(hash);
    if (i >= 0) removeAtLocked(i);
  }
  Storage.remove(pathOf(hash).c_str());
}

void request(const std::string& url, uint16_t w, uint16_t h, Priority prio) {
  if (!g.task.load() || url.empty() || w == 0 || h == 0) return;
  const uint64_t hash = keyHash(url, w, h);
  {
    Lock lock;
    if (!g.task.load()) return;  // end() ran meanwhile
    if (findLocked(hash) >= 0) return;  // cached, or known bad
    const int j = findJobLocked(hash);
    if (j >= 0) {
      if (static_cast<uint8_t>(prio) < g.queue[j].prio) g.queue[j].prio = static_cast<uint8_t>(prio);
      return;
    }
    if (g.queued >= QUEUE_CAP) {  // drop the least wanted (lowest priority, oldest)
      int worst = 0;
      for (int i = 1; i < g.queued; i++) {
        const Job& a = g.queue[i];
        const Job& b = g.queue[worst];
        if (a.prio > b.prio || (a.prio == b.prio && a.seq < b.seq)) worst = i;
      }
      if (g.queue[worst].prio < static_cast<uint8_t>(prio)) return;
      dropJobLocked(worst);
    }
    Job job;
    job.url = psramStrdup(url);
    if (!job.url) return;
    job.hash = hash;
    job.w = w;
    job.h = h;
    job.prio = static_cast<uint8_t>(prio);
    job.seq = ++g.seqClock;
    g.queue[g.queued++] = job;
  }
  wake();
}

void setVisible(const std::vector<std::string>& urls, uint16_t w, uint16_t h) {
  if (!g.task.load()) return;
  {
    Lock lock;
    for (int i = 0; i < g.queued; i++) g.queue[i].prio = static_cast<uint8_t>(Priority::Background);
  }
  // In screen order: seq grows, so the top row is fetched first.
  for (const auto& url : urls) {
    if (url.empty()) continue;
    const uint64_t hash = keyHash(url, w, h);
    bool queued = false;
    {
      Lock lock;
      const int j = findJobLocked(hash);
      if (j >= 0) {
        g.queue[j].prio = static_cast<uint8_t>(Priority::Visible);
        g.queue[j].seq = ++g.seqClock;
        queued = true;
      }
    }
    if (!queued) request(url, w, h, Priority::Visible);
  }
  wake();
}

void cancelAll() {
  if (!g.mutex) return;
  {
    Lock lock;
    clearQueueLocked();
  }
  g.abortEpoch.fetch_add(1);
  wake();
}

void pause() {
  g.pauseCount.fetch_add(1);
  g.abortEpoch.fetch_add(1);
  if (!g.mutex) return;
  // The worker checks pauseCount and sets jobActive in one locked step. Passing through the mutex
  // once here means: either that step already ran (jobActive is visible below) or it will see
  // pauseCount > 0 and start nothing.
  { Lock lock; }
  wake();
  // Wait until the job in flight has stopped and the TLS session is closed, so the caller's own TLS
  // handshake finds the internal heap free. Also covers a worker that end() left finishing (no task
  // handle any more, but it may still hold its connection).
  for (int i = 0; i < 300 && (g.jobActive.load() || g.connOpen.load()); i++) vTaskDelay(pdMS_TO_TICKS(10));
  if (g.jobActive.load() || g.connOpen.load()) LOG_ERR(TAG, "pause: worker still busy after 3 s");
}

void resume() {
  // Decrement only above zero (an unbalanced resume() must not hide a later pause()).
  int c = g.pauseCount.load();
  while (c > 0 && !g.pauseCount.compare_exchange_weak(c, c - 1)) {
  }
  if (c == 1) wake();
}

uint32_t generation() { return g.generation.load(); }

Stats stats() {
  if (!g.mutex) return Stats{};
  Lock lock;
  return g.stats;
}

bool readBw1(const std::string& path, uint8_t** data, uint16_t* w, uint16_t* h, const bool inkIsOne) {
  *data = nullptr;
  HalFile f;
  if (!Storage.openFileForRead(TAG, path, f)) return false;
  uint8_t hdr[62];
  if (f.read(hdr, sizeof(hdr)) != static_cast<int>(sizeof(hdr)) || hdr[0] != 'B' || hdr[1] != 'M') {
    f.close();
    return false;
  }
  uint32_t off;
  int32_t bw, bh;
  uint16_t bpp;
  memcpy(&off, hdr + 10, 4);
  memcpy(&bw, hdr + 18, 4);
  memcpy(&bh, hdr + 22, 4);
  memcpy(&bpp, hdr + 28, 2);
  if (bpp != 1 || bw <= 0 || bw > 1024 || bh == 0 || std::abs(bh) > 1024) {
    f.close();
    return false;
  }
  // Palette entry 0 dark means a set bit is white (BmpStreamWriter writes 0 = black, 1 = white).
  const bool setIsWhite = hdr[54] < 128;
  const int rows = std::abs(bh);
  const size_t fileStride = ((static_cast<size_t>(bw) + 31) / 32) * 4;
  const size_t outStride = (static_cast<size_t>(bw) + 7) / 8;
  auto* out = static_cast<uint8_t*>(psramAlloc(outStride * rows));
  auto* row = static_cast<uint8_t*>(psramAlloc(fileStride));
  if (!out || !row) {
    heap_caps_free(out);
    heap_caps_free(row);
    f.close();
    return false;
  }
  const bool flip = setIsWhite == inkIsOne;  // stored bit means white, caller wants 1 = ink (or the reverse)
  const uint8_t tailMask = static_cast<uint8_t>(0xFF << ((8 - (bw & 7)) & 7));
  bool ok = true;
  for (int y = 0; y < rows && ok; y++) {
    const int fileRow = bh < 0 ? y : rows - 1 - y;
    ok = f.seek(off + fileStride * fileRow) && f.read(row, fileStride) == static_cast<int>(fileStride);
    uint8_t* dst = out + outStride * y;
    for (size_t i = 0; ok && i < outStride; i++) dst[i] = flip ? static_cast<uint8_t>(~row[i]) : row[i];
    if (ok) dst[outStride - 1] &= tailMask;
  }
  f.close();
  heap_caps_free(row);
  if (!ok) {
    heap_caps_free(out);
    return false;
  }
  *data = out;
  *w = static_cast<uint16_t>(bw);
  *h = static_cast<uint16_t>(rows);
  return true;
}

FetchResult fetchWith(freeink::SecureHttpClient& http, const std::string& url, uint16_t w, uint16_t h,
                      const std::function<bool()>& shouldAbort) {
  if (!g.mutex || !g.active.load() || !g.entries || url.empty() || w == 0 || h == 0) return FetchResult::NotReady;
  const uint64_t hash = keyHash(url, w, h);
  {
    Lock lock;
    const int i = findLocked(hash);
    if (i >= 0) return (g.entries[i].flags & FLAG_BAD) ? FetchResult::Bad : FetchResult::Cached;
  }
  if (!isHttpUrl(url)) {
    addEntry(hash, 0, w, h, FLAG_BAD);
    return FetchResult::Bad;
  }
  const std::function<bool()> abortFn = [&shouldAbort] {
    return g.stopReq.load() || (shouldAbort && shouldAbort());
  };
  if (abortFn()) return FetchResult::Aborted;
  PsramSink raw, oneBit, gray;
  const int64_t t0 = esp_timer_get_time();
  if (!http.begin(url)) {
    addEntry(hash, 0, w, h, FLAG_BAD);
    return FetchResult::Bad;
  }
  http.addHeader("Accept", ACCEPT_IMAGES);  // no credentials: this is not the worker's catalog origin
  raw.setLimit(g.cfg.maxDownloadBytes);
  bool tooBig = false;
  const int status = http.GET(
      [&](const uint8_t* d, size_t n) {
        if (raw.write(d, n) != n) {
          tooBig = true;
          return false;
        }
        return true;
      },
      abortFn);
  const int64_t fetchUs = esp_timer_get_time() - t0;
  if (abortFn()) {
    http.end();  // the body may be half read
    return FetchResult::Aborted;
  }
  Res r = Res::Ok;
  if (tooBig) {
    http.end();
    r = Res::Bad;
  } else if (status < 0) {
    r = Res::Retry;
  } else if (status == 404 || status == 410 || status == 415 || status == 400) {
    r = Res::Bad;
  } else if (status < 200 || status >= 300 || !http.responseComplete() || raw.size() == 0) {
    r = Res::Retry;
  }
  const size_t rawBytes = raw.size();
  int64_t decodeUs = 0, ditherUs = 0;
  if (r == Res::Ok) r = convertBody(w, h, raw, oneBit, gray, decodeUs, ditherUs, inDir(SRAW_TMP_NAME));
  uint32_t bytes = 0;
  if (r == Res::Ok && !writeBmp(hash, oneBit, gray, bytes, inDir(SOUT_TMP_NAME))) r = Res::Retry;
  {
    Lock lock;
    if (r == Res::Ok) g.stats.fetched++;
    if (r == Res::Bad || r == Res::Retry) g.stats.failed++;
  }
  switch (r) {
    case Res::Ok:
      addEntry(hash, bytes, w, h, 0);
      g.generation.fetch_add(1);
      LOG_INF(TAG, "image %ux%u: fetch %lld us (%u B), decode %lld us, dither %lld us (%u B%s)", (unsigned)w,
              (unsigned)h, (long long)fetchUs, (unsigned)rawBytes, (long long)decodeUs, (long long)ditherUs,
              (unsigned)bytes, gray.size() ? ", gray16" : "");
      return FetchResult::Ok;
    case Res::Bad:
      addEntry(hash, 0, w, h, FLAG_BAD);
      LOG_INF(TAG, "image unusable (HTTP %d, %u B): %s", status, (unsigned)rawBytes, url.c_str());
      return FetchResult::Bad;
    case Res::Aborted:
      return FetchResult::Aborted;
    case Res::Retry:
    default:
      LOG_INF(TAG, "image failed (HTTP %d): %s", status, url.c_str());
      return FetchResult::Retry;
  }
}

}  // namespace CoverCache

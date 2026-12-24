// NavCache implementation. See NavCache.h for the API and NavCacheDesign.md for the design.
#include "NavCache.h"

#include <HalStorage.h>
#include <Logging.h>
#include <esp_heap_caps.h>
#include <esp_idf_version.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 1, 0)
#include <freertos/idf_additions.h>
#define NAVCACHE_PSRAM_STACK 1
#else
#define NAVCACHE_PSRAM_STACK 0
#endif

#include <cstdio>
#include <cstring>
#include <ctime>
#include <new>

#include "NavCacheName.h"

namespace NavCache {

// Gives the implementation access to Entry's private buffer.
struct EntryAccess {
  static void set(Entry& e, uint8_t* data, size_t size) {
    e.data_ = data;
    e.size_ = size;
  }
};

namespace {

constexpr const char* TAG = "NAV";
constexpr const char* kRoot = "/cache/nav";
constexpr const char* kNsDir[kNsCount] = {"web", "rss", "opds"};
constexpr uint32_t kMagic = 0x4356414Eu;  // "NAVC" little-endian
constexpr uint16_t kVersion = 1;
constexpr uint8_t kMaxSlots = 32;
constexpr uint8_t kMaxBusy = 4;
constexpr uint8_t kMaxTombs = 8;
constexpr int64_t kClockValid = 1700000000;  // Unix seconds; below this the RTC was never set
constexpr size_t kIoChunk = 4096;
constexpr size_t kPathMax = 64;

// L2 file: DiskHeader, key bytes, payload bytes. Written and read only by this firmware (little-endian).
struct __attribute__((packed)) DiskHeader {
  uint32_t magic;
  uint16_t version;
  uint8_t ns;
  uint8_t flags;
  uint64_t hash;
  uint32_t seq;  // write sequence: LRU order on SD
  uint32_t ttlSec;
  int64_t fetchedAt;
  uint32_t payloadSize;
  uint32_t payloadSum;  // FNV-1a 32 of the payload
  uint16_t keyLen;
  uint16_t reserved;
  uint8_t view[sizeof(ViewState)];  // raw bytes: keeps the header a POD (packed)
  char etag[kEtagMax];
  char lastModified[kLastModifiedMax];
};
static_assert(sizeof(DiskHeader) == 212, "L2 header layout changed: bump kVersion");

struct Slot {
  bool used;
  bool pinned;
  bool dirty;  // not on SD in this form yet
  bool snapRle;
  uint8_t ns;
  uint16_t keyLen;
  uint16_t snapW, snapH;
  uint64_t hash;
  uint32_t payloadSize;
  uint8_t* blob;  // key bytes, then payload (one PSRAM block)
  uint8_t* snap;  // snapshot (RLE or raw), PSRAM
  uint32_t snapSize;
  uint32_t snapRaw;  // decompressed size
  uint32_t lastUse;
  uint32_t ttlSec;
  int64_t monoUs;  // esp_timer time of put() this boot; 0 = loaded from SD
  int64_t fetchedAt;
  ViewState view;
  Validators val;
};

struct Pending {
  Slot s;  // owns s.blob; s.snap is always null
  Pending* next;
  bool cancelled;
};

enum class JobType : uint8_t { Scan, Spill, Prefetch, Remove, ClearNs, Barrier, Stop };
struct Job {
  JobType type;
  uint8_t ns;
  uint64_t hash;
  void* ptr;  // Pending* | key copy (PSRAM) | SemaphoreHandle_t
};

struct L2Rec {
  uint64_t hash;
  uint32_t size;
  uint32_t seq;
  uint8_t ns;
  bool used;
};

struct Mark {
  uint64_t hash;
  uint8_t ns;
  bool used;
};

struct State {
  Config cfg;
  SemaphoreHandle_t mtx = nullptr;
  QueueHandle_t q = nullptr;
  SemaphoreHandle_t stopped = nullptr;
  TaskHandle_t worker = nullptr;
  bool workerPsram = false;  // worker stack lives in PSRAM (deleted with vTaskDeleteWithCaps)
  bool l1On = false;
  bool l2On = false;

  Slot slots[kMaxSlots];
  uint8_t maxSlots = 0;
  uint32_t tick = 0;
  size_t l1Bytes = 0;
  size_t snapCount = 0;

  Pending* pending = nullptr;
  size_t pendingBytes = 0;

  L2Rec* recs = nullptr;
  uint32_t recCap = 0;
  uint32_t l2Count = 0;
  uint64_t l2Bytes = 0;
  uint32_t seq = 0;
  bool scanned = false;

  Mark busy[kMaxBusy];  // L2 files being read outside the lock (caller threads)
  Mark removing;        // L2 file the worker is deleting right now
  Mark tombs[kMaxTombs];  // invalidated, file not deleted yet
  bool nsClearing[kNsCount] = {false, false, false};
  uint32_t gen = 0;  // bumped by invalidate()/clearNamespace()

  PrefetchMissFn hook = nullptr;
  void* hookUser = nullptr;

  uint32_t hitsL1 = 0, hitsL2 = 0, misses = 0, puts = 0, spills = 0, drops = 0;
  uint64_t usL1 = 0, usL2 = 0;
};

State* g = nullptr;

class Lock {
 public:
  Lock() { xSemaphoreTake(g->mtx, portMAX_DELAY); }
  ~Lock() { xSemaphoreGive(g->mtx); }
  Lock(const Lock&) = delete;
  Lock& operator=(const Lock&) = delete;
};

uint8_t* psramAlloc(size_t n) {
  // PSRAM only: the ~50 KB of internal RAM belong to TLS and Wi-Fi.
  return static_cast<uint8_t*>(heap_caps_malloc(n ? n : 1, MALLOC_CAP_SPIRAM));
}
void psramFree(void* p) {
  if (p) heap_caps_free(p);
}

uint32_t sum32(const uint8_t* p, size_t n) {
  uint32_t h = 2166136261u;
  for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 16777619u;
  return h;
}

int64_t clockNow() {
  const time_t t = time(nullptr);
  return t > kClockValid ? static_cast<int64_t>(t) : 0;
}

bool isStale(int64_t fetchedAt, uint32_t ttl, int64_t monoUs) {
  if (ttl == 0) return true;
  if (ttl == UINT32_MAX) return false;
  const int64_t now = clockNow();
  if (fetchedAt > 0 && now > 0) return now - fetchedAt > static_cast<int64_t>(ttl);
  if (monoUs > 0) return (esp_timer_get_time() - monoUs) / 1000000 > static_cast<int64_t>(ttl);
  return true;  // age unknown (SD entry, clock not set): let the caller revalidate
}

void copyBounded(char* dst, size_t cap, const char* src) {
  dst[0] = 0;
  if (!src) return;
  const size_t n = strlen(src);
  if (n >= cap) return;  // a cut ETag would never match: drop it
  memcpy(dst, src, n + 1);
}

void pathFor(char* buf, uint8_t ns, uint64_t hash, const char* ext) {
  snprintf(buf, kPathMax, "%s/%s/%08lx%08lx.%s", kRoot, kNsDir[ns], static_cast<unsigned long>(hash >> 32),
           static_cast<unsigned long>(hash & 0xffffffffu), ext);
}

bool parseHexName(const char* name, uint64_t& hash) {
  if (strlen(name) != 20 || strcmp(name + 16, ".bin") != 0) return false;
  uint64_t h = 0;
  for (int i = 0; i < 16; i++) {
    const char c = name[i];
    uint8_t v;
    if (c >= '0' && c <= '9')
      v = c - '0';
    else if (c >= 'a' && c <= 'f')
      v = c - 'a' + 10;
    else
      return false;
    h = (h << 4) | v;
  }
  hash = h;
  return true;
}

bool writeAll(HalFile& f, const uint8_t* p, size_t n) {
  while (n > 0) {
    const size_t c = n < kIoChunk ? n : kIoChunk;
    if (f.write(p, c) != c) return false;
    p += c;
    n -= c;
  }
  return true;
}

bool readAll(HalFile& f, uint8_t* p, size_t n) {
  while (n > 0) {
    const size_t c = n < kIoChunk ? n : kIoChunk;
    if (f.read(p, c) != static_cast<int>(c)) return false;
    p += c;
    n -= c;
  }
  return true;
}

// ---- RLE (PackBits variant) for 1-bit framebuffers ------------------------------------------------
// Control byte c < 128: c+1 literal bytes follow. c >= 128: the next byte repeats c-126 times (2..129).
size_t rleBound(size_t n) { return n + n / 128 + 2; }

size_t rleEncode(const uint8_t* src, size_t n, uint8_t* out) {
  size_t i = 0, o = 0;
  while (i < n) {
    size_t run = 1;
    while (i + run < n && run < 129 && src[i + run] == src[i]) run++;
    if (run >= 2) {
      out[o++] = static_cast<uint8_t>(126 + run);
      out[o++] = src[i];
      i += run;
      continue;
    }
    const size_t start = i;
    size_t lit = 0;
    while (i < n && lit < 128) {
      if (i + 2 < n && src[i] == src[i + 1] && src[i + 1] == src[i + 2]) break;
      i++;
      lit++;
    }
    out[o++] = static_cast<uint8_t>(lit - 1);
    memcpy(out + o, src + start, lit);
    o += lit;
  }
  return o;
}

bool rleDecode(const uint8_t* in, size_t inN, uint8_t* out, size_t outN) {
  size_t i = 0, o = 0;
  while (i < inN) {
    const uint8_t c = in[i++];
    if (c < 128) {
      const size_t n = static_cast<size_t>(c) + 1;
      if (i + n > inN || o + n > outN) return false;
      memcpy(out + o, in + i, n);
      i += n;
      o += n;
    } else {
      const size_t n = static_cast<size_t>(c) - 126;
      if (i >= inN || o + n > outN) return false;
      memset(out + o, in[i++], n);
      o += n;
    }
  }
  return o == outN;
}

// Compresses a framebuffer into a PSRAM block (raw copy when RLE does not pay off).
bool packSnapshot(const Snapshot& s, uint8_t*& out, uint32_t& outSize, bool& rle) {
  out = nullptr;
  if (!s.data || s.size == 0) return false;
  uint8_t* buf = psramAlloc(rleBound(s.size));
  if (!buf) return false;
  size_t n = rleEncode(s.data, s.size, buf);
  rle = n < s.size;
  if (!rle) {
    memcpy(buf, s.data, s.size);
    n = s.size;
  }
  auto* shrunk = static_cast<uint8_t*>(heap_caps_realloc(buf, n, MALLOC_CAP_SPIRAM));
  out = shrunk ? shrunk : buf;
  outSize = static_cast<uint32_t>(n);
  return true;
}

// ---- L1 (all under the lock) -----------------------------------------------------------------------
size_t slotBytes(const Slot& s) { return s.keyLen + s.payloadSize + s.snapSize; }

bool keyMatches(const Slot& s, uint8_t ns, uint64_t hash, const char* key, uint16_t keyLen) {
  return s.ns == ns && s.hash == hash && s.keyLen == keyLen && memcmp(s.blob, key, keyLen) == 0;
}

Slot* findSlot(uint8_t ns, uint64_t hash, const char* key, uint16_t keyLen) {
  for (uint8_t i = 0; i < g->maxSlots; i++) {
    Slot& s = g->slots[i];
    if (s.used && keyMatches(s, ns, hash, key, keyLen)) return &s;
  }
  return nullptr;
}

Pending* findPending(uint8_t ns, uint64_t hash, const char* key, uint16_t keyLen) {
  Pending* found = nullptr;  // the newest live one is last in the list
  for (Pending* p = g->pending; p; p = p->next)
    if (!p->cancelled && keyMatches(p->s, ns, hash, key, keyLen)) found = p;
  return found;
}

void dropSnap(Slot& s) {
  if (!s.snap) return;
  psramFree(s.snap);
  g->l1Bytes -= s.snapSize;
  g->snapCount--;
  s.snap = nullptr;
  s.snapSize = s.snapRaw = 0;
}

void freeSlot(Slot& s) {
  dropSnap(s);
  g->l1Bytes -= s.keyLen + s.payloadSize;
  psramFree(s.blob);
  s = Slot{};
}

void cancelPending(uint8_t ns, uint64_t hash, const char* key, uint16_t keyLen) {
  for (Pending* p = g->pending; p; p = p->next)
    if (!p->cancelled && (key ? keyMatches(p->s, ns, hash, key, keyLen) : p->s.ns == ns)) p->cancelled = true;
}

// Evicted entry: dirty ones go to the SD queue (non-blocking), clean ones are freed (SD has them).
void spillOrFree(Slot& s) {
  if (s.dirty && g->l2On) {
    const size_t bytes = s.keyLen + s.payloadSize;
    if (g->pendingBytes + bytes <= g->cfg.spillMaxBytes) {
      auto* p = static_cast<Pending*>(heap_caps_calloc(1, sizeof(Pending), MALLOC_CAP_SPIRAM));
      if (p) {
        dropSnap(s);  // snapshots never go to SD
        p->s = s;
        const Job job{JobType::Spill, s.ns, s.hash, p};
        if (xQueueSend(g->q, &job, 0) == pdTRUE) {
          p->next = nullptr;
          Pending** tail = &g->pending;
          while (*tail) tail = &(*tail)->next;
          *tail = p;
          g->pendingBytes += bytes;
          g->l1Bytes -= bytes;
          s = Slot{};  // ownership of blob moved to p
          return;
        }
        psramFree(p);
      }
    }
    g->drops++;
    LOG_INF(TAG, "spill dropped (%s, %u B): queue or budget full", kNsDir[s.ns], (unsigned)bytes);
  }
  freeSlot(s);
}

bool evictLru(const Slot* keep) {
  Slot* victim = nullptr;
  for (uint8_t i = 0; i < g->maxSlots; i++) {
    Slot& s = g->slots[i];
    if (!s.used || s.pinned || &s == keep) continue;
    if (!victim || static_cast<int32_t>(s.lastUse - victim->lastUse) < 0) victim = &s;
  }
  if (!victim) return false;
  spillOrFree(*victim);
  return true;
}

uint8_t usedSlots() {
  uint8_t n = 0;
  for (uint8_t i = 0; i < g->maxSlots; i++) n += g->slots[i].used ? 1 : 0;
  return n;
}

// Makes room for `need` more bytes (and one slot unless `keep` is the target). Returns a free slot,
// or `keep`, or null.
Slot* makeRoom(size_t need, Slot* keep) {
  if (need > g->cfg.l1PoolBytes) return nullptr;
  while (g->l1Bytes + need > g->cfg.l1PoolBytes)
    if (!evictLru(keep)) return nullptr;
  if (keep) return keep;
  while (usedSlots() >= g->maxSlots)
    if (!evictLru(nullptr)) return nullptr;
  for (uint8_t i = 0; i < g->maxSlots; i++)
    if (!g->slots[i].used) return &g->slots[i];
  return nullptr;
}

void enforceSnapLimit(const Slot* keep) {
  while (g->snapCount > g->cfg.maxSnapshots) {
    Slot* victim = nullptr;
    for (uint8_t i = 0; i < g->maxSlots; i++) {
      Slot& s = g->slots[i];
      if (!s.used || !s.snap || &s == keep) continue;
      if (!victim || static_cast<int32_t>(s.lastUse - victim->lastUse) < 0) victim = &s;
    }
    if (!victim) return;
    dropSnap(*victim);
  }
}

void attachSnap(Slot& s, uint8_t* snap, uint32_t size, uint32_t raw, uint16_t w, uint16_t h, bool rle) {
  dropSnap(s);
  s.snap = snap;
  s.snapSize = size;
  s.snapRaw = raw;
  s.snapW = w;
  s.snapH = h;
  s.snapRle = rle;
  g->l1Bytes += size;
  g->snapCount++;
  enforceSnapLimit(&s);
}

bool copyOut(const Slot& s, Entry& out, Source src, bool snapOk) {
  uint8_t* data = nullptr;
  if (s.payloadSize > 0) {
    data = psramAlloc(s.payloadSize);
    if (!data) return false;
    memcpy(data, s.blob + s.keyLen, s.payloadSize);
  }
  EntryAccess::set(out, data, s.payloadSize);
  out.source = src;
  out.view = s.view;
  out.validators = s.val;
  out.fetchedAt = s.fetchedAt;
  out.ttlSec = s.ttlSec;
  out.stale = isStale(s.fetchedAt, s.ttlSec, s.monoUs);
  out.hasSnapshot = snapOk && s.snap != nullptr;
  return true;
}

bool markMatches(const Mark& m, uint8_t ns, uint64_t hash) { return m.used && m.ns == ns && m.hash == hash; }

bool l2Blocked(uint8_t ns, uint64_t hash) {
  if (!g->l2On || g->nsClearing[ns] || markMatches(g->removing, ns, hash)) return true;
  for (const Mark& t : g->tombs)
    if (markMatches(t, ns, hash)) return true;
  return false;
}

bool busyAdd(uint8_t ns, uint64_t hash) {
  for (Mark& m : g->busy)
    if (!m.used) {
      m = {hash, ns, true};
      return true;
    }
  return false;
}
void busyRemove(uint8_t ns, uint64_t hash) {
  for (Mark& m : g->busy)
    if (markMatches(m, ns, hash)) {
      m.used = false;
      return;
    }
}
bool busyHas(uint8_t ns, const uint64_t* hash) {
  for (const Mark& m : g->busy)
    if (m.used && m.ns == ns && (!hash || m.hash == *hash)) return true;
  return false;
}

// ---- L2 (SD) -----------------------------------------------------------------------------------------
// Reads one L2 entry (header, key, payload) into a PSRAM blob. Runs WITHOUT the lock; the caller marked
// the file busy first. Header only when blobOut is null.
bool readL2(uint8_t ns, uint64_t hash, const char* key, uint16_t keyLen, DiskHeader& h, uint8_t** blobOut) {
  char path[kPathMax];
  pathFor(path, ns, hash, "bin");
  if (!Storage.exists(path)) return false;
  HalFile f;
  if (!Storage.openFileForRead(TAG, path, f)) return false;
  bool ok = f.read(&h, sizeof(h)) == static_cast<int>(sizeof(h)) && h.magic == kMagic && h.version == kVersion &&
            h.ns == ns && h.hash == hash && h.keyLen == keyLen && h.payloadSize <= g->cfg.maxPayloadBytes &&
            f.fileSize() == sizeof(h) + h.keyLen + h.payloadSize;
  if (ok) {
    h.etag[kEtagMax - 1] = 0;
    h.lastModified[kLastModifiedMax - 1] = 0;
  }
  if (ok && blobOut) {
    uint8_t* blob = psramAlloc(static_cast<size_t>(keyLen) + h.payloadSize);
    ok = blob && readAll(f, blob, static_cast<size_t>(keyLen) + h.payloadSize) && memcmp(blob, key, keyLen) == 0 &&
         sum32(blob + keyLen, h.payloadSize) == h.payloadSum;
    if (ok)
      *blobOut = blob;
    else
      psramFree(blob);
  } else if (ok) {
    char kbuf[64];  // compare the key in small pieces (no big allocation for a peek)
    for (uint16_t done = 0; ok && done < keyLen;) {
      const uint16_t c = static_cast<uint16_t>(keyLen - done < sizeof(kbuf) ? keyLen - done : sizeof(kbuf));
      ok = f.read(kbuf, c) == static_cast<int>(c) && memcmp(kbuf, key + done, c) == 0;
      done += c;
    }
  }
  f.close();
  return ok;
}

void indexPut(uint8_t ns, uint64_t hash, uint32_t size, uint32_t seq) {
  L2Rec* freeRec = nullptr;
  for (uint32_t i = 0; i < g->recCap; i++) {
    L2Rec& r = g->recs[i];
    if (r.used && r.ns == ns && r.hash == hash) {
      g->l2Bytes = g->l2Bytes - r.size + size;
      r.size = size;
      r.seq = seq;
      return;
    }
    if (!r.used && !freeRec) freeRec = &r;
  }
  if (!freeRec) return;  // cannot happen: eviction keeps count <= l2MaxFiles < recCap
  *freeRec = {hash, size, seq, ns, true};
  g->l2Count++;
  g->l2Bytes += size;
}

void indexDrop(uint8_t ns, uint64_t hash) {
  for (uint32_t i = 0; i < g->recCap; i++) {
    L2Rec& r = g->recs[i];
    if (r.used && r.ns == ns && r.hash == hash) {
      g->l2Count--;
      g->l2Bytes -= r.size;
      r.used = false;
      return;
    }
  }
}

// Worker: deletes one file once no caller reads it.
void removeFileWorker(uint8_t ns, uint64_t hash) {
  for (int i = 0; i < 200; i++) {
    {
      Lock lock;
      if (!busyHas(ns, &hash)) {
        g->removing = {hash, ns, true};
        indexDrop(ns, hash);
        break;
      }
    }
    vTaskDelay(pdMS_TO_TICKS(5));
  }
  char path[kPathMax];
  pathFor(path, ns, hash, "bin");
  if (Storage.exists(path)) Storage.remove(path);
  Lock lock;
  g->removing.used = false;
}

// Worker: LRU-evicts SD files (lowest write sequence) above the size/count caps.
void evictL2() {
  for (;;) {
    uint8_t ns;
    uint64_t hash;
    {
      Lock lock;
      if (!g->scanned || (g->l2Count <= g->cfg.l2MaxFiles && g->l2Bytes <= g->cfg.l2MaxBytes)) return;
      L2Rec* victim = nullptr;
      for (uint32_t i = 0; i < g->recCap; i++) {
        L2Rec& r = g->recs[i];
        if (!r.used || busyHas(r.ns, &r.hash)) continue;
        if (!victim || static_cast<int32_t>(r.seq - victim->seq) < 0) victim = &r;
      }
      if (!victim) return;
      ns = victim->ns;
      hash = victim->hash;
      g->l2Count--;
      g->l2Bytes -= victim->size;
      victim->used = false;
      g->removing = {hash, ns, true};
      // A clean L1 copy of this key would vanish on its eviction: make it dirty so it is written again.
      for (uint8_t i = 0; i < g->maxSlots; i++)
        if (g->slots[i].used && g->slots[i].ns == ns && g->slots[i].hash == hash) g->slots[i].dirty = true;
    }
    char path[kPathMax];
    pathFor(path, ns, hash, "bin");
    Storage.remove(path);
    LOG_DBG(TAG, "L2 evict %s", path);
    Lock lock;
    g->removing.used = false;
  }
}

void writeSpill(Pending* p) {
  DiskHeader h{};
  {
    Lock lock;
    if (!p->cancelled) {
      h.magic = kMagic;
      h.version = kVersion;
      h.ns = p->s.ns;
      h.hash = p->s.hash;
      h.seq = ++g->seq;
      h.ttlSec = p->s.ttlSec;
      h.fetchedAt = p->s.fetchedAt;
      h.payloadSize = p->s.payloadSize;
      h.keyLen = p->s.keyLen;
      memcpy(h.view, &p->s.view, sizeof(ViewState));
      memcpy(h.etag, p->s.val.etag, kEtagMax);
      memcpy(h.lastModified, p->s.val.lastModified, kLastModifiedMax);
    }
  }
  bool ok = h.magic == kMagic;
  char tmp[kPathMax], path[kPathMax];
  pathFor(tmp, p->s.ns, p->s.hash, "tmp");
  pathFor(path, p->s.ns, p->s.hash, "bin");
  const int64_t t0 = esp_timer_get_time();
  if (ok) {
    h.payloadSum = sum32(p->s.blob + p->s.keyLen, p->s.payloadSize);
    if (Storage.exists(tmp)) Storage.remove(tmp);
    HalFile f;
    ok = Storage.openFileForWrite(TAG, tmp, f) && writeAll(f, reinterpret_cast<const uint8_t*>(&h), sizeof(h)) &&
         writeAll(f, p->s.blob, static_cast<size_t>(p->s.keyLen) + p->s.payloadSize);
    if (f) f.close();
    if (!ok) {
      LOG_ERR(TAG, "SD write failed: %s", tmp);
      Storage.remove(tmp);
    }
  }
  const size_t bytes = p->s.keyLen + p->s.payloadSize;
  {
    Lock lock;
    if (ok && p->cancelled) {  // invalidated while writing
      Storage.remove(tmp);
      ok = false;
    } else if (ok) {
      // Under the lock so invalidate() cannot slip between the cancel check and the rename.
      ok = Storage.replaceFile(tmp, path);
      if (ok) indexPut(h.ns, h.hash, static_cast<uint32_t>(sizeof(h) + bytes), h.seq);
    }
    if (ok)
      g->spills++;
    else if (!p->cancelled)
      g->drops++;
    for (Pending** pp = &g->pending; *pp; pp = &(*pp)->next)
      if (*pp == p) {
        *pp = p->next;
        break;
      }
    g->pendingBytes -= bytes;
  }
  if (ok)
    LOG_DBG(TAG, "spill %s %u B in %lu us", path, (unsigned)bytes,
            static_cast<unsigned long>(esp_timer_get_time() - t0));
  psramFree(p->s.blob);
  psramFree(p);
  evictL2();
}

// Worker: builds the SD index (header reads) and removes leftovers. Runs once, first job after init().
void scanL2() {
  const int64_t t0 = esp_timer_get_time();
  uint32_t maxSeq = 0;
  constexpr size_t kMaxRemove = 32;
  for (uint8_t ns = 0; ns < kNsCount; ns++) {
    char dirPath[kPathMax];
    snprintf(dirPath, sizeof(dirPath), "%s/%s", kRoot, kNsDir[ns]);
    char(*doomed)[24] = static_cast<char(*)[24]>(heap_caps_malloc(kMaxRemove * 24, MALLOC_CAP_SPIRAM));
    size_t doomedN = 0;
    {
      HalFile dir = Storage.open(dirPath);
      if (!dir || !dir.isDirectory()) {
        psramFree(doomed);
        continue;
      }
      for (HalFile f = dir.openNextFile(); f; f = dir.openNextFile()) {
        char name[32];
        if (f.isDirectory() || f.getName(name, sizeof(name)) == 0 || !isOwnFileName(name)) continue;
        uint64_t hash = 0;
        DiskHeader h;
        const bool good = parseHexName(name, hash) && f.read(&h, sizeof(h)) == static_cast<int>(sizeof(h)) &&
                          h.magic == kMagic && h.version == kVersion && h.ns == ns && h.hash == hash &&
                          f.fileSize() == sizeof(h) + h.keyLen + h.payloadSize;
        Lock lock;
        if (good && g->l2Count < g->recCap - 1) {
          indexPut(ns, hash, static_cast<uint32_t>(f.fileSize()), h.seq);
          if (h.seq > maxSeq) maxSeq = h.seq;
        } else if (doomed && doomedN < kMaxRemove && strlen(name) < 24) {
          strcpy(doomed[doomedN++], name);  // .tmp leftovers and broken files
        }
      }
    }
    for (size_t i = 0; i < doomedN; i++) {
      char path[kPathMax + 24];
      snprintf(path, sizeof(path), "%s/%s", dirPath, doomed[i]);
      Storage.remove(path);
    }
    psramFree(doomed);
  }
  {
    Lock lock;
    g->seq = maxSeq;
    g->scanned = true;
    LOG_INF(TAG, "L2 index: %lu files, %lu KB, %lu ms", static_cast<unsigned long>(g->l2Count),
            static_cast<unsigned long>(g->l2Bytes / 1024),
            static_cast<unsigned long>((esp_timer_get_time() - t0) / 1000));
  }
  evictL2();
}

void clearNsWorker(uint8_t ns) {
  for (int i = 0; i < 200; i++) {
    {
      Lock lock;
      if (!busyHas(ns, nullptr)) break;
    }
    vTaskDelay(pdMS_TO_TICKS(5));
  }
  char dirPath[kPathMax];
  snprintf(dirPath, sizeof(dirPath), "%s/%s", kRoot, kNsDir[ns]);
  // Delete in batches: removing while iterating a FAT directory is not safe.
  constexpr size_t kBatch = 32;
  char(*names)[32] = static_cast<char(*)[32]>(heap_caps_malloc(kBatch * 32, MALLOC_CAP_SPIRAM));
  if (names) {
    for (int round = 0; round < 64; round++) {
      size_t n = 0;
      {
        HalFile dir = Storage.open(dirPath);
        if (!dir || !dir.isDirectory()) break;
        for (HalFile f = dir.openNextFile(); f && n < kBatch; f = dir.openNextFile())
          if (!f.isDirectory() && f.getName(names[n], 32) > 0 && isOwnFileName(names[n])) n++;
      }
      if (n == 0) break;
      for (size_t i = 0; i < n; i++) {
        char path[kPathMax + 32];
        snprintf(path, sizeof(path), "%s/%s", dirPath, names[i]);
        Storage.remove(path);
      }
    }
    psramFree(names);
  }
  Lock lock;
  for (uint32_t i = 0; i < g->recCap; i++)
    if (g->recs[i].used && g->recs[i].ns == ns) {
      g->l2Count--;
      g->l2Bytes -= g->recs[i].size;
      g->recs[i].used = false;
    }
  g->nsClearing[ns] = false;
}

// L2 -> L1 (caller thread for get(), worker for prefetch()). Fills `out` when not null.
Source loadFromL2(uint8_t ns, uint64_t hash, const char* key, uint16_t keyLen, Entry* out) {
  uint32_t gen;
  {
    Lock lock;
    if (l2Blocked(ns, hash) || !busyAdd(ns, hash)) return Source::Miss;
    gen = g->gen;
  }
  DiskHeader h;
  uint8_t* blob = nullptr;
  const bool ok = readL2(ns, hash, key, keyLen, h, &blob);
  Lock lock;
  busyRemove(ns, hash);
  if (!ok) return Source::Miss;
  if (gen != g->gen) {  // invalidated while reading
    psramFree(blob);
    return Source::Miss;
  }
  if (Slot* existing = findSlot(ns, hash, key, keyLen)) {  // a newer put() won the race
    psramFree(blob);
    existing->lastUse = ++g->tick;
    if (out && !copyOut(*existing, *out, Source::L1, true)) return Source::Miss;
    return Source::L1;
  }
  Slot tmp{};
  tmp.used = true;
  tmp.ns = ns;
  tmp.hash = hash;
  tmp.keyLen = keyLen;
  tmp.payloadSize = h.payloadSize;
  tmp.blob = blob;
  tmp.ttlSec = h.ttlSec;
  tmp.fetchedAt = h.fetchedAt;
  memcpy(&tmp.view, h.view, sizeof(ViewState));
  memcpy(tmp.val.etag, h.etag, kEtagMax);
  memcpy(tmp.val.lastModified, h.lastModified, kLastModifiedMax);
  tmp.lastUse = ++g->tick;
  bool copied = true;
  if (out) copied = copyOut(tmp, *out, Source::L2, false);
  Slot* s = g->l1On ? makeRoom(static_cast<size_t>(keyLen) + h.payloadSize, nullptr) : nullptr;
  if (s) {
    *s = tmp;  // clean: the SD copy is current
    g->l1Bytes += static_cast<size_t>(keyLen) + h.payloadSize;
  } else {
    psramFree(blob);
  }
  return copied ? Source::L2 : Source::Miss;
}

void workerMain(void*) {
  Job job;
  for (;;) {
    if (xQueueReceive(g->q, &job, portMAX_DELAY) != pdTRUE) continue;
    switch (job.type) {
      case JobType::Scan:
        scanL2();
        break;
      case JobType::Spill:
        writeSpill(static_cast<Pending*>(job.ptr));
        break;
      case JobType::Remove: {
        removeFileWorker(job.ns, job.hash);
        Lock lock;
        for (Mark& t : g->tombs)
          if (markMatches(t, job.ns, job.hash)) t.used = false;
        break;
      }
      case JobType::ClearNs:
        clearNsWorker(job.ns);
        break;
      case JobType::Prefetch: {
        auto* key = static_cast<char*>(job.ptr);
        const auto keyLen = static_cast<uint16_t>(strlen(key));
        const Source src = loadFromL2(job.ns, job.hash, key, keyLen, nullptr);
        if (src == Source::Miss) {
          PrefetchMissFn fn;
          void* user;
          {
            Lock lock;
            fn = g->hook;
            user = g->hookUser;
          }
          if (fn) fn(static_cast<Ns>(job.ns), key, user);
        } else {
          LOG_DBG(TAG, "prefetch %s: warmed from SD", kNsDir[job.ns]);
        }
        psramFree(key);
        break;
      }
      case JobType::Barrier:
        xSemaphoreGive(static_cast<SemaphoreHandle_t>(job.ptr));
        break;
      case JobType::Stop: {
        SemaphoreHandle_t done = g->stopped;
        const bool psram = g->workerPsram;  // read before giving `done`: deinit() frees g afterwards
        xSemaphoreGive(done);
        if (psram) vTaskSuspend(nullptr);  // a WithCaps task cannot delete itself; deinit() deletes it
        vTaskDelete(nullptr);
        return;
      }
    }
  }
}

void deleteWorker(TaskHandle_t t, bool psram) {
#if NAVCACHE_PSRAM_STACK
  if (psram) {
    vTaskDeleteWithCaps(t);
    return;
  }
#endif
  (void)psram;
  vTaskDelete(t);
}

bool keyOk(const char* key, uint16_t& keyLen) {
  if (!g || !g->l1On || !key) return false;
  const size_t n = strlen(key);
  if (n == 0 || n > kKeyMax) return false;
  keyLen = static_cast<uint16_t>(n);
  return true;
}

void logHit(const char* level, Ns ns, size_t bytes, int64_t us, bool stale) {
  LOG_INF(TAG, "hit %s %s: %u B in %lu us%s", level, kNsDir[static_cast<uint8_t>(ns)], (unsigned)bytes,
          static_cast<unsigned long>(us), stale ? " (stale)" : "");
}

}  // namespace

// ---- Entry -------------------------------------------------------------------------------------------
Entry::~Entry() { reset(); }
Entry::Entry(Entry&& o) noexcept { *this = static_cast<Entry&&>(o); }
Entry& Entry::operator=(Entry&& o) noexcept {
  if (this == &o) return *this;
  reset();
  data_ = o.data_;
  size_ = o.size_;
  source = o.source;
  stale = o.stale;
  hasSnapshot = o.hasSnapshot;
  view = o.view;
  validators = o.validators;
  fetchedAt = o.fetchedAt;
  ttlSec = o.ttlSec;
  o.data_ = nullptr;
  o.size_ = 0;
  o.source = Source::Miss;
  return *this;
}
void Entry::reset() {
  psramFree(data_);
  data_ = nullptr;
  size_ = 0;
  source = Source::Miss;
  stale = false;
  hasSnapshot = false;
  view = ViewState();
  validators = Validators();
  fetchedAt = 0;
  ttlSec = 0;
}

// ---- Public API --------------------------------------------------------------------------------------
uint64_t keyHash(const char* key, size_t len) {
  uint64_t h = 1469598103934665603ull;
  for (size_t i = 0; i < len; i++) h = (h ^ static_cast<uint8_t>(key[i])) * 1099511628211ull;
  return h;
}

bool init(const Config& cfg) {
  if (g) return g->l1On;
  if (heap_caps_get_total_size(MALLOC_CAP_SPIRAM) == 0) {
    LOG_ERR(TAG, "no PSRAM: cache disabled");
    return false;
  }
  void* mem = heap_caps_calloc(1, sizeof(State), MALLOC_CAP_SPIRAM);
  if (!mem) {
    LOG_ERR(TAG, "no PSRAM for the slot table: cache disabled");
    return false;
  }
  auto* st = new (mem) State();
  st->cfg = cfg;
  st->maxSlots = cfg.l1MaxEntries == 0 ? 1 : (cfg.l1MaxEntries > kMaxSlots ? kMaxSlots : cfg.l1MaxEntries);
  st->mtx = xSemaphoreCreateMutex();
  st->q = xQueueCreate(cfg.queueDepth ? cfg.queueDepth : 1, sizeof(Job));
  st->stopped = xSemaphoreCreateBinary();
  if (!st->mtx || !st->q || !st->stopped) {
    LOG_ERR(TAG, "no RAM for mutex/queue: cache disabled");
    if (st->mtx) vSemaphoreDelete(st->mtx);
    if (st->q) vQueueDelete(st->q);
    if (st->stopped) vSemaphoreDelete(st->stopped);
    st->~State();
    heap_caps_free(mem);
    return false;
  }
  st->l1On = true;
  g = st;

  if (cfg.enableL2) {
    bool dirs = true;
    for (uint8_t ns = 0; ns < kNsCount; ns++) {
      char dirPath[kPathMax];
      snprintf(dirPath, sizeof(dirPath), "%s/%s", kRoot, kNsDir[ns]);
      dirs = dirs && (Storage.exists(dirPath) || Storage.mkdir(dirPath, true));
    }
    st->recCap = static_cast<uint32_t>(cfg.l2MaxFiles) + 33;
    st->recs = static_cast<L2Rec*>(heap_caps_calloc(st->recCap, sizeof(L2Rec), MALLOC_CAP_SPIRAM));
    bool started = false;
    if (dirs && st->recs) {
#if NAVCACHE_PSRAM_STACK
      // Stack in PSRAM (internal RAM is scarce). Safe: the worker only does SD I/O via HalStorage and
      // never runs with the flash cache disabled.
      started = xTaskCreatePinnedToCoreWithCaps(&workerMain, "NavCacheIO", cfg.workerStackBytes, nullptr,
                                                cfg.workerPriority, &st->worker, cfg.workerCore,
                                                MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) == pdPASS;
      st->workerPsram = started;
#endif
      if (!started) {
        st->worker = nullptr;
        started = xTaskCreatePinnedToCore(&workerMain, "NavCacheIO", cfg.workerStackBytes, nullptr,
                                          cfg.workerPriority, &st->worker, cfg.workerCore) == pdPASS;
      }
    }
    if (started) {
      st->l2On = true;
      const Job scan{JobType::Scan, 0, 0, nullptr};
      xQueueSend(st->q, &scan, 0);
    } else {
      LOG_ERR(TAG, "SD cache off (dirs %d, index %d): L1 only", dirs ? 1 : 0, st->recs ? 1 : 0);
      psramFree(st->recs);
      st->recs = nullptr;
      st->recCap = 0;
      st->worker = nullptr;
    }
  }
  LOG_INF(TAG, "init: L1 %u KB / %u views, %u snapshots, L2 %s; internal free=%u",
          (unsigned)(cfg.l1PoolBytes / 1024), (unsigned)st->maxSlots, (unsigned)cfg.maxSnapshots,
          st->l2On ? "on" : "off", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
  return true;
}

void deinit(bool doFlush, uint32_t flushTimeoutMs) {
  if (!g) return;
  if (doFlush) flush(flushTimeoutMs);
  if (g->worker) {
    const Job stop{JobType::Stop, 0, 0, nullptr};
    if (xQueueSend(g->q, &stop, pdMS_TO_TICKS(flushTimeoutMs)) != pdTRUE ||
        xSemaphoreTake(g->stopped, pdMS_TO_TICKS(flushTimeoutMs)) != pdTRUE) {
      // The worker is stuck on SD: leave everything allocated rather than free memory it still uses.
      LOG_ERR(TAG, "deinit: worker did not stop; cache left allocated");
      return;
    }
    if (g->workerPsram) {
      // The worker suspended itself after giving `stopped`; only a suspended task is deleted (it cannot
      // still hold the SD card or the mutex).
      const TickType_t t0 = xTaskGetTickCount();
      while (eTaskGetState(g->worker) != eSuspended) {
        if ((xTaskGetTickCount() - t0) >= pdMS_TO_TICKS(flushTimeoutMs)) {
          LOG_ERR(TAG, "deinit: worker did not suspend; cache left allocated");
          return;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
      }
      deleteWorker(g->worker, true);
    }
    g->worker = nullptr;
  }
  // Jobs still queued after Stop cannot exist (Stop is last); free what is left.
  for (uint8_t i = 0; i < g->maxSlots; i++)
    if (g->slots[i].used) freeSlot(g->slots[i]);
  for (Pending* p = g->pending; p;) {
    Pending* next = p->next;
    psramFree(p->s.blob);
    psramFree(p);
    p = next;
  }
  vSemaphoreDelete(g->mtx);
  vQueueDelete(g->q);
  vSemaphoreDelete(g->stopped);
  psramFree(g->recs);
  State* st = g;
  g = nullptr;
  st->~State();
  heap_caps_free(st);
  LOG_INF(TAG, "deinit done");
}

bool enabled() { return g && g->l1On; }

bool put(Ns ns, const char* key, const uint8_t* payload, size_t payloadSize, const ViewState& view,
         const PutInfo& info, const Snapshot* snapshot) {
  uint16_t keyLen;
  if (!keyOk(key, keyLen) || payloadSize > g->cfg.maxPayloadBytes || (payloadSize > 0 && !payload)) return false;
  const auto n = static_cast<uint8_t>(ns);
  const uint64_t hash = keyHash(key, keyLen);
  // Copy and compress outside the lock.
  uint8_t* blob = psramAlloc(static_cast<size_t>(keyLen) + payloadSize);
  if (!blob) {
    LOG_ERR(TAG, "put: no PSRAM for %u B", (unsigned)payloadSize);
    return false;
  }
  memcpy(blob, key, keyLen);
  if (payloadSize) memcpy(blob + keyLen, payload, payloadSize);
  uint8_t* snap = nullptr;
  uint32_t snapSize = 0;
  bool rle = false;
  if (snapshot && g->cfg.maxSnapshots > 0) packSnapshot(*snapshot, snap, snapSize, rle);

  Lock lock;
  bool pinned = false;
  if (Slot* old = findSlot(n, hash, key, keyLen)) {
    pinned = old->pinned;
    freeSlot(*old);
  }
  cancelPending(n, hash, key, keyLen);  // an older copy waiting for SD is out of date now
  Slot* s = makeRoom(static_cast<size_t>(keyLen) + payloadSize + snapSize, nullptr);
  if (!s && snap) {  // try again without the snapshot
    psramFree(snap);
    snap = nullptr;
    snapSize = 0;
    s = makeRoom(static_cast<size_t>(keyLen) + payloadSize, nullptr);
  }
  if (!s) {
    psramFree(blob);
    psramFree(snap);
    LOG_INF(TAG, "put: L1 full of pinned entries or entry too big (%u B)", (unsigned)payloadSize);
    return false;
  }
  *s = Slot{};
  s->used = true;
  s->pinned = pinned;
  s->dirty = true;
  s->ns = n;
  s->hash = hash;
  s->keyLen = keyLen;
  s->payloadSize = static_cast<uint32_t>(payloadSize);
  s->blob = blob;
  s->ttlSec = info.ttlSec;
  s->fetchedAt = info.fetchedAt ? info.fetchedAt : clockNow();
  s->monoUs = esp_timer_get_time();
  s->view = view;
  copyBounded(s->val.etag, kEtagMax, info.etag);
  copyBounded(s->val.lastModified, kLastModifiedMax, info.lastModified);
  s->lastUse = ++g->tick;
  g->l1Bytes += static_cast<size_t>(keyLen) + payloadSize;
  if (snap) attachSnap(*s, snap, snapSize, static_cast<uint32_t>(snapshot->size), snapshot->width, snapshot->height, rle);
  g->puts++;
  return true;
}

Source get(Ns ns, const char* key, Entry& out) {
  const int64_t t0 = esp_timer_get_time();
  out.reset();
  uint16_t keyLen;
  if (!keyOk(key, keyLen)) return Source::Miss;
  const auto n = static_cast<uint8_t>(ns);
  const uint64_t hash = keyHash(key, keyLen);
  {
    Lock lock;
    Source src = Source::Miss;
    if (Slot* s = findSlot(n, hash, key, keyLen)) {
      s->lastUse = ++g->tick;
      if (copyOut(*s, out, Source::L1, true)) src = Source::L1;
    } else if (Pending* p = findPending(n, hash, key, keyLen)) {
      if (copyOut(p->s, out, Source::Pending, false)) src = Source::Pending;
    }
    if (src != Source::Miss) {
      const int64_t us = esp_timer_get_time() - t0;
      g->hitsL1++;
      g->usL1 += static_cast<uint64_t>(us);
      logHit(src == Source::L1 ? "L1" : "L1q", ns, out.payloadSize(), us, out.stale);
      return src;
    }
  }
  const Source src = loadFromL2(n, hash, key, keyLen, &out);
  const int64_t us = esp_timer_get_time() - t0;
  Lock lock;
  if (src == Source::Miss) {
    g->misses++;
    LOG_DBG(TAG, "miss %s (%lu us)", kNsDir[n], static_cast<unsigned long>(us));
    return Source::Miss;
  }
  if (src == Source::L2) {
    g->hitsL2++;
    g->usL2 += static_cast<uint64_t>(us);
  } else {
    g->hitsL1++;
    g->usL1 += static_cast<uint64_t>(us);
  }
  logHit(src == Source::L2 ? "L2" : "L1", ns, out.payloadSize(), us, out.stale);
  return src;
}

bool peekState(Ns ns, const char* key, ViewState& out) {
  uint16_t keyLen;
  if (!keyOk(key, keyLen)) return false;
  const auto n = static_cast<uint8_t>(ns);
  const uint64_t hash = keyHash(key, keyLen);
  {
    Lock lock;
    if (Slot* s = findSlot(n, hash, key, keyLen)) {
      out = s->view;
      return true;
    }
    if (Pending* p = findPending(n, hash, key, keyLen)) {
      out = p->s.view;
      return true;
    }
    if (l2Blocked(n, hash) || !busyAdd(n, hash)) return false;
  }
  DiskHeader h;
  const bool ok = readL2(n, hash, key, keyLen, h, nullptr);
  Lock lock;
  busyRemove(n, hash);
  if (ok) memcpy(&out, h.view, sizeof(ViewState));
  return ok;
}

bool updateView(Ns ns, const char* key, const ViewState& view) {
  uint16_t keyLen;
  if (!keyOk(key, keyLen)) return false;
  Lock lock;
  Slot* s = findSlot(static_cast<uint8_t>(ns), keyHash(key, keyLen), key, keyLen);
  if (!s) return false;
  s->view = view;
  s->dirty = true;  // the new position should survive on SD as well
  s->lastUse = ++g->tick;
  return true;
}

bool putSnapshot(Ns ns, const char* key, const Snapshot& snapshot) {
  uint16_t keyLen;
  if (!keyOk(key, keyLen) || g->cfg.maxSnapshots == 0) return false;
  uint8_t* snap;
  uint32_t snapSize;
  bool rle;
  if (!packSnapshot(snapshot, snap, snapSize, rle)) return false;
  Lock lock;
  Slot* s = findSlot(static_cast<uint8_t>(ns), keyHash(key, keyLen), key, keyLen);
  if (s) {
    dropSnap(*s);
    if (!makeRoom(snapSize, s)) s = nullptr;
  }
  if (!s) {
    psramFree(snap);
    return false;
  }
  attachSnap(*s, snap, snapSize, static_cast<uint32_t>(snapshot.size), snapshot.width, snapshot.height, rle);
  s->lastUse = ++g->tick;
  return true;
}

bool restoreSnapshot(Ns ns, const char* key, uint8_t* dst, size_t dstSize, uint16_t width, uint16_t height) {
  const int64_t t0 = esp_timer_get_time();
  uint16_t keyLen;
  if (!keyOk(key, keyLen) || !dst) return false;
  Lock lock;
  Slot* s = findSlot(static_cast<uint8_t>(ns), keyHash(key, keyLen), key, keyLen);
  if (!s || !s->snap || s->snapRaw != dstSize || s->snapW != width || s->snapH != height) return false;
  bool ok;
  if (s->snapRle) {
    ok = rleDecode(s->snap, s->snapSize, dst, dstSize);
  } else {
    memcpy(dst, s->snap, dstSize);
    ok = true;
  }
  if (!ok) {
    LOG_ERR(TAG, "snapshot decode failed: dropped");
    dropSnap(*s);
    return false;
  }
  s->lastUse = ++g->tick;
  LOG_INF(TAG, "snapshot restored: %u -> %u B in %lu us", (unsigned)s->snapSize, (unsigned)dstSize,
          static_cast<unsigned long>(esp_timer_get_time() - t0));
  return true;
}

void dropSnapshot(Ns ns, const char* key) {
  uint16_t keyLen;
  if (!keyOk(key, keyLen)) return;
  Lock lock;
  if (Slot* s = findSlot(static_cast<uint8_t>(ns), keyHash(key, keyLen), key, keyLen)) dropSnap(*s);
}

void invalidate(Ns ns, const char* key) {
  uint16_t keyLen;
  if (!keyOk(key, keyLen)) return;
  const auto n = static_cast<uint8_t>(ns);
  const uint64_t hash = keyHash(key, keyLen);
  bool syncRemove = false;
  {
    Lock lock;
    g->gen++;
    if (Slot* s = findSlot(n, hash, key, keyLen)) freeSlot(*s);
    cancelPending(n, hash, key, keyLen);
    if (!g->l2On) return;
    Mark* tomb = nullptr;
    for (Mark& t : g->tombs)
      if (!t.used) {
        tomb = &t;
        break;
      }
    const Job job{JobType::Remove, n, hash, nullptr};
    if (tomb && xQueueSend(g->q, &job, 0) == pdTRUE)
      *tomb = {hash, n, true};
    else
      syncRemove = true;  // queue or tombstones full: delete here (rare)
  }
  if (syncRemove) {
    char path[kPathMax];
    pathFor(path, n, hash, "bin");
    if (Storage.exists(path)) Storage.remove(path);
    Lock lock;
    indexDrop(n, hash);
  }
}

void clearNamespace(Ns ns) {
  if (!g || !g->l1On) return;
  const auto n = static_cast<uint8_t>(ns);
  bool sync = false;
  {
    Lock lock;
    g->gen++;
    for (uint8_t i = 0; i < g->maxSlots; i++)
      if (g->slots[i].used && g->slots[i].ns == n) freeSlot(g->slots[i]);
    cancelPending(n, 0, nullptr, 0);
    if (!g->l2On) return;
    g->nsClearing[n] = true;
    const Job job{JobType::ClearNs, n, 0, nullptr};
    sync = xQueueSend(g->q, &job, 0) != pdTRUE;
  }
  if (sync) clearNsWorker(n);  // queue full: do it here
  LOG_INF(TAG, "cleared %s", kNsDir[n]);
}

bool pin(Ns ns, const char* key, bool pinned) {
  uint16_t keyLen;
  if (!keyOk(key, keyLen)) return false;
  Lock lock;
  Slot* s = findSlot(static_cast<uint8_t>(ns), keyHash(key, keyLen), key, keyLen);
  if (!s) return false;
  if (pinned && !s->pinned) {
    uint8_t count = 0;
    for (uint8_t i = 0; i < g->maxSlots; i++) count += (g->slots[i].used && g->slots[i].pinned) ? 1 : 0;
    if (count + 1 > g->maxSlots / 2) return false;
  }
  s->pinned = pinned;
  return true;
}

void prefetch(Ns ns, const char* key) {
  uint16_t keyLen;
  if (!keyOk(key, keyLen) || !g->l2On) return;
  const auto n = static_cast<uint8_t>(ns);
  const uint64_t hash = keyHash(key, keyLen);
  {
    Lock lock;
    if (findSlot(n, hash, key, keyLen) || findPending(n, hash, key, keyLen)) return;
  }
  auto* copy = reinterpret_cast<char*>(psramAlloc(keyLen + 1u));
  if (!copy) return;
  memcpy(copy, key, keyLen + 1u);
  const Job job{JobType::Prefetch, n, hash, copy};
  if (xQueueSend(g->q, &job, 0) != pdTRUE) psramFree(copy);
}

void setPrefetchMissHook(PrefetchMissFn fn, void* user) {
  if (!g) return;
  Lock lock;
  g->hook = fn;
  g->hookUser = user;
}

bool flush(uint32_t timeoutMs) {
  if (!g || !g->l2On) return false;
  {
    Lock lock;
    for (uint8_t i = 0; i < g->maxSlots; i++) {
      Slot& s = g->slots[i];
      if (!s.used || !s.dirty) continue;
      // Copy so the entry stays in L1 (the worker owns and frees the copy).
      Slot copy = s;
      copy.snap = nullptr;
      copy.snapSize = copy.snapRaw = 0;
      const size_t bytes = s.keyLen + s.payloadSize;
      if (g->pendingBytes + bytes > g->cfg.spillMaxBytes) break;
      copy.blob = psramAlloc(bytes);
      auto* p = static_cast<Pending*>(heap_caps_calloc(1, sizeof(Pending), MALLOC_CAP_SPIRAM));
      if (!copy.blob || !p) {
        psramFree(copy.blob);
        psramFree(p);
        break;
      }
      memcpy(copy.blob, s.blob, bytes);
      p->s = copy;
      const Job job{JobType::Spill, s.ns, s.hash, p};
      if (xQueueSend(g->q, &job, 0) != pdTRUE) {
        psramFree(copy.blob);
        psramFree(p);
        break;
      }
      Pending** tail = &g->pending;
      while (*tail) tail = &(*tail)->next;
      *tail = p;
      g->pendingBytes += bytes;
      s.dirty = false;
    }
  }
  SemaphoreHandle_t done = xSemaphoreCreateBinary();
  if (!done) return false;
  const Job barrier{JobType::Barrier, 0, 0, done};
  bool ok = xQueueSend(g->q, &barrier, pdMS_TO_TICKS(timeoutMs)) == pdTRUE &&
            xSemaphoreTake(done, pdMS_TO_TICKS(timeoutMs)) == pdTRUE;
  if (ok) {
    vSemaphoreDelete(done);
  } else {
    // The barrier may still be queued and would give a deleted semaphore: leak it (a few bytes, rare).
    LOG_ERR(TAG, "flush: SD queue did not drain in %lu ms", static_cast<unsigned long>(timeoutMs));
  }
  return ok;
}

Stats stats() {
  Stats st;
  if (!g) return st;
  Lock lock;
  st.hitsL1 = g->hitsL1;
  st.hitsL2 = g->hitsL2;
  st.misses = g->misses;
  st.puts = g->puts;
  st.spills = g->spills;
  st.spillDrops = g->drops;
  st.avgUsL1 = g->hitsL1 ? g->usL1 / g->hitsL1 : 0;
  st.avgUsL2 = g->hitsL2 ? g->usL2 / g->hitsL2 : 0;
  st.l1Entries = usedSlots();
  st.l1Bytes = g->l1Bytes;
  st.snapshots = g->snapCount;
  st.pendingBytes = g->pendingBytes;
  st.l2Files = g->l2Count;
  st.l2Bytes = g->l2Bytes;
  st.l1Enabled = g->l1On;
  st.l2Enabled = g->l2On;
  return st;
}

void logStats() {
  if (!g) {
    LOG_INF(TAG, "disabled");
    return;
  }
  const Stats st = stats();
  LOG_INF(TAG,
          "hits L1 %lu (avg %lu us) L2 %lu (avg %lu us) miss %lu | L1 %u views %u KB %u snaps | queue %u KB | "
          "L2 %lu files %lu KB | spills %lu dropped %lu | worker stack free %u",
          (unsigned long)st.hitsL1, (unsigned long)st.avgUsL1, (unsigned long)st.hitsL2, (unsigned long)st.avgUsL2,
          (unsigned long)st.misses, (unsigned)st.l1Entries, (unsigned)(st.l1Bytes / 1024), (unsigned)st.snapshots,
          (unsigned)(st.pendingBytes / 1024), (unsigned long)st.l2Files, (unsigned long)(st.l2Bytes / 1024),
          (unsigned long)st.spills, (unsigned long)st.spillDrops,
          g->worker ? (unsigned)uxTaskGetStackHighWaterMark(g->worker) : 0u);
}

}  // namespace NavCache

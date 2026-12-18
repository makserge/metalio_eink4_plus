#pragma once
// NavCache: shared two-tier LRU cache for back navigation (web browser, RSS reader, OPDS browser).
//
//   L1  PSRAM pool (default 5 MB, 15 views): opaque payload blob + view state + optional RLE-compressed
//       framebuffer snapshot (at most `maxSnapshots` of them).
//   L2  SD card: /cache/nav/{web,rss,opds}/<16 hex>.bin, header + key + payload; LRU by write sequence,
//       capped by total bytes and file count; survives a reboot. Snapshots are never written to SD.
//
// Evicted dirty L1 entries go to a low-priority worker task (core 0) through a queue, so put()/get()
// never wait for an SD write. get() returns cached data at once and sets `stale` when the TTL ran out
// (stale-while-revalidate); the caller sends the stored ETag / Last-Modified and decides itself.
//
// All functions are thread-safe and never throw. With no PSRAM the cache is disabled (every get() is a
// miss, put() returns false); with no SD card it runs L1 only. See NavCacheDesign.md.
#include <cstddef>
#include <cstdint>

namespace NavCache {

enum class Ns : uint8_t { Web = 0, Rss = 1, Opds = 2 };
constexpr uint8_t kNsCount = 3;

// Where get() found the entry. Pending = evicted from L1, still waiting in the SD write queue (served
// from PSRAM like L1).
enum class Source : uint8_t { Miss = 0, L1 = 1, Pending = 2, L2 = 3 };

// Caller-defined view position; plain old data, stored verbatim (32 bytes).
struct ViewState {
  int32_t page = 0;      // page index in a paged viewer
  int32_t scroll = 0;    // scroll offset / first visible row
  int32_t cursor = 0;    // cursor or link focus
  int32_t selected = 0;  // selected list item
  int32_t aux[4] = {0, 0, 0, 0};
};
static_assert(sizeof(ViewState) == 32, "ViewState is stored on SD verbatim");

constexpr size_t kEtagMax = 96;          // incl. terminating 0; longer values are dropped (not cut)
constexpr size_t kLastModifiedMax = 40;  // incl. terminating 0
constexpr size_t kKeyMax = 1024;         // longer keys are not cached

// Conditional-request helpers kept with the entry (empty string = none).
struct Validators {
  char etag[kEtagMax] = {0};                  // send as If-None-Match
  char lastModified[kLastModifiedMax] = {0};  // send as If-Modified-Since
};

struct PutInfo {
  const char* etag = nullptr;
  const char* lastModified = nullptr;
  uint32_t ttlSec = 600;   // 0 = always stale, UINT32_MAX = never stale
  int64_t fetchedAt = 0;   // Unix seconds; 0 = now (time(nullptr)), stays 0 when the clock is not set
};

// Raw 1-bit framebuffer as GfxRenderer::getFrameBuffer()/getBufferSize() hand it out.
struct Snapshot {
  const uint8_t* data = nullptr;
  size_t size = 0;
  uint16_t width = 0;   // renderer.getDisplayWidth(); restore checks it matches
  uint16_t height = 0;  // renderer.getDisplayHeight()
};

struct Config {
  size_t l1PoolBytes = 5u * 1024 * 1024;       // payload + snapshot bytes held in L1
  uint8_t l1MaxEntries = 15;                   // max 32
  uint8_t maxSnapshots = 4;                    // framebuffer snapshots kept in L1
  size_t maxPayloadBytes = 1024u * 1024;       // larger payloads are not cached
  uint64_t l2MaxBytes = 32ull * 1024 * 1024;   // SD size cap (all namespaces)
  uint16_t l2MaxFiles = 300;                   // SD file count cap (all namespaces)
  size_t spillMaxBytes = 2u * 1024 * 1024;     // PSRAM held by entries waiting for SD
  uint8_t queueDepth = 16;                     // worker jobs (8 bytes each, internal RAM)
  uint32_t workerStackBytes = 4096;            // internal RAM (no PSRAM stacks in this codebase)
  uint8_t workerPriority = 1;                  // same as loopTask/render task (1); never above
  int8_t workerCore = 0;                       // core 0 = the non-UI core
  bool enableL2 = true;
};

// Result of get(): owns a PSRAM copy of the payload, so later evictions cannot pull it away.
class Entry {
 public:
  Entry() = default;
  ~Entry();
  Entry(Entry&& other) noexcept;
  Entry& operator=(Entry&& other) noexcept;
  Entry(const Entry&) = delete;
  Entry& operator=(const Entry&) = delete;
  void reset();

  const uint8_t* payload() const { return data_; }
  size_t payloadSize() const { return size_; }

  Source source = Source::Miss;
  bool stale = false;        // TTL expired (or age unknown): show it, then revalidate if wanted
  bool hasSnapshot = false;  // restoreSnapshot() will succeed (L1 only)
  ViewState view;
  Validators validators;
  int64_t fetchedAt = 0;
  uint32_t ttlSec = 0;

 private:
  friend struct EntryAccess;
  uint8_t* data_ = nullptr;
  size_t size_ = 0;
};

struct Stats {
  uint32_t hitsL1 = 0;       // incl. Pending
  uint32_t hitsL2 = 0;
  uint32_t misses = 0;
  uint32_t puts = 0;
  uint32_t spills = 0;       // entries written to SD
  uint32_t spillDrops = 0;   // dirty entries dropped (queue / spill budget full, write error)
  uint64_t avgUsL1 = 0;      // mean hit latency (copy-out incl.), microseconds
  uint64_t avgUsL2 = 0;
  size_t l1Entries = 0;
  size_t l1Bytes = 0;        // payload + snapshot bytes in L1
  size_t snapshots = 0;
  size_t pendingBytes = 0;   // waiting for SD
  uint32_t l2Files = 0;      // valid after the startup scan
  uint64_t l2Bytes = 0;
  bool l1Enabled = false;
  bool l2Enabled = false;
};

// Runs on the worker task when prefetch() finds nothing in L1/L2. Keep it short (e.g. set a flag or
// post to your own task); never fetch from the network inside it (4 KB stack).
using PrefetchMissFn = void (*)(Ns ns, const char* key, void* user);

// init(): allocates the L1 slot table (PSRAM), mutex, queue and worker; the SD index is scanned in the
// background. Returns false only when the cache is fully disabled. Calling twice is harmless.
bool init(const Config& cfg = Config());
// deinit(): optionally writes dirty L1 entries to SD (waits up to flushTimeoutMs), then frees everything.
void deinit(bool flush = true, uint32_t flushTimeoutMs = 3000);
bool enabled();

// Stores (or replaces) an entry. The payload and snapshot are copied; the caller keeps its buffers.
// Marks the entry dirty: it reaches SD when L1 evicts it or on flush()/deinit().
bool put(Ns ns, const char* key, const uint8_t* payload, size_t payloadSize, const ViewState& view,
         const PutInfo& info = PutInfo(), const Snapshot* snapshot = nullptr);
// Looks up L1, then the SD queue, then L2 (synchronous SD read, promoted into L1). Logs the latency.
Source get(Ns ns, const char* key, Entry& out);
// View state only (L1/pending, else the L2 header). No payload copy.
bool peekState(Ns ns, const char* key, ViewState& out);
// Updates the view state of a cached entry (cheap; call it when leaving a page). False if not in L1.
bool updateView(Ns ns, const char* key, const ViewState& view);
// Adds/replaces the snapshot of an entry already in L1.
bool putSnapshot(Ns ns, const char* key, const Snapshot& snapshot);
// Decompresses the entry's snapshot straight into dst (the framebuffer). False when there is none or
// the size/dimensions differ; dst is then untouched.
bool restoreSnapshot(Ns ns, const char* key, uint8_t* dst, size_t dstSize, uint16_t width, uint16_t height);
void dropSnapshot(Ns ns, const char* key);

void invalidate(Ns ns, const char* key);  // L1 + queue + SD file
void clearNamespace(Ns ns);               // SD files are removed by the worker
// Pinned L1 entries are never evicted (at most half of l1MaxEntries may be pinned). False if not in L1.
bool pin(Ns ns, const char* key, bool pinned);

// Warm L1 from SD in the background (e.g. the parent index while a child page is open).
void prefetch(Ns ns, const char* key);
void setPrefetchMissHook(PrefetchMissFn fn, void* user);

// Queues all dirty L1 entries for SD and waits up to timeoutMs for the queue to drain.
bool flush(uint32_t timeoutMs);
Stats stats();
void logStats();

// 64-bit FNV-1a of the key (file name of the L2 entry).
uint64_t keyHash(const char* key, size_t len);

}  // namespace NavCache

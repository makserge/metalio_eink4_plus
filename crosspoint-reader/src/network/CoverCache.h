#pragma once
// inkbrowser fork: OPDS cover / thumbnail cache (see CoverCacheDesign.md).
//
// Disk cache of covers that are already scaled and dithered, ready to blit:
//   /cache/nav/opds/covers/<16 hex>.bmp   (Config::dir; RSS images: /cache/nav/rss/img)
// Each file is the 1-bit Atkinson-dithered BMP the converters write, followed
// (gray-UI builds, JPEG/PNG only) by an 8-bit gray BMP of the same size whose
// values are Floyd-Steinberg dithered to the panel's 16 levels (multiples of
// 17). That is the layout Epub thumbnails use ("gray copy after the 1-bit
// pixels"), so GfxRenderer::drawBitmap() + recordBitmapGray() and
// displayGray16Bitmap() take it as is; lum/17 then lands exactly on the
// dithered level instead of truncating.
//
// A background task (core 0) fetches queued cover URLs over one kept-alive
// connection per origin (freeink::SecureHttpClient), decodes in PSRAM, writes
// one file per cover and keeps an LRU index capped by total size.
//
// Threads: every public function may be called from the UI or render task.
// lookup() takes a mutex for a few microseconds and never touches the SD card.
// begin() and end() must not run concurrently with each other (one owner at a time).
//
// Namespaces: the cache serves one folder at a time (Config::dir). OPDS uses the
// default DIR; the RSS reader uses its own folder (rss::IMAGE_DIR). begin() with
// another folder ends the current one first (its index is saved).

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace freeink {
class SecureHttpClient;
}

namespace CoverCache {

constexpr const char* DIR = "/cache/nav/opds/covers";

struct Config {
  uint32_t maxBytes = 8u * 1024 * 1024;  // LRU size cap of the .bmp files
  uint16_t maxEntries = 2000;            // index capacity (24 B each in PSRAM)
  uint32_t maxDownloadBytes = 512u * 1024;
  uint32_t idleCloseMs = 4000;  // close the kept-alive TLS session after this idle time (gives back ~35 KB internal)
  uint32_t timeoutMs = 15000;   // per socket operation
  int coreId = 0;
  uint8_t taskPriority = 2;  // below the render and input tasks
  // Cache folder (a string with static lifetime, shorter than 48 bytes). Default: the OPDS covers.
  const char* dir = DIR;
  // false: index only (lookup / readBw1 / fetchWith), no background worker; request() is ignored.
  bool startWorker = true;
  // begin(): longest wait for a worker that a previous end() left finishing (a TLS abort can take
  // a while). A worker of the same folder that has not begun to exit is reused at once instead.
  uint32_t beginWaitMs = 15000;
};

// Result of fetchWith().
enum class FetchResult : uint8_t { Ok, Cached, Bad, Retry, Aborted, NotReady };

enum class Priority : uint8_t { Visible = 0, Nearby = 1, Background = 2 };

// Credentials of the catalog's origin. Sent only to URLs of that same origin
// (scheme://host:port), never to a redirect target elsewhere, as HttpDownloader does.
struct Auth {
  std::string origin;  // freeink::fetchOrigin(serverUrl); empty = no credentials
  std::string username;
  std::string password;
  std::string bearer;
  std::vector<std::pair<std::string, std::string>> headers;
};

struct Stats {
  uint32_t hits = 0, misses = 0, fetched = 0, failed = 0, evicted = 0;
  uint32_t entries = 0;
  uint64_t bytes = 0;
  // Last job, microseconds (esp_timer_get_time).
  int64_t lastFetchUs = 0, lastDecodeUs = 0, lastDitherUs = 0, lastWriteUs = 0;
  bool lastReused = false;  // the last fetch rode a kept-alive connection
};

// Loads the index (or rebuilds it from the folder) and starts the worker.
// Idempotent for the same folder. False when the folder or the task cannot be
// created, or a previous worker did not finish within config.beginWaitMs.
bool begin(const Config& config = Config{});
// Does not block for long (at most ~300 ms): empties the queue, aborts the
// running job, asks the worker to stop and wipes credentials. A worker that is
// still inside a network call finishes on its own (closes its connection,
// saves the index) and is reaped by the next begin()/end().
void end();
// The background worker is running.
bool running();
// begin() succeeded and end() was not called since (lookup/fetchWith usable).
bool ready();
// Folder of the current (or last) namespace.
std::string activeDir();

void setAuth(const Auth& auth);
void clearAuth();

// Before the files of `dir` are deleted from outside: waits (up to waitMs) for a worker that end() left
// finishing there and empties the in-memory index. False when the folder is still in use.
bool release(const char* dir, uint32_t waitMs);

// Path of a cached cover for (url, w, h), or false. Instant: in-memory index,
// no SD access. Counts as a use for the LRU.
bool lookup(const std::string& url, uint16_t w, uint16_t h, std::string& pathOut);
// Path the cover for (url, w, h) has or will have (no lookup).
std::string pathFor(const std::string& url, uint16_t w, uint16_t h);
// Drop an entry whose file turned out unreadable (deletes the file).
void invalidate(const std::string& url, uint16_t w, uint16_t h);

// Queue a fetch; duplicates are merged and take the higher priority. Already
// cached or known-bad covers are ignored. The queue holds 64 jobs; the
// lowest-priority oldest job is dropped when it is full.
void request(const std::string& url, uint16_t w, uint16_t h, Priority prio = Priority::Background);
// The rows now on screen: these go first (in the given order), every other
// queued job drops to Background.
void setVisible(const std::vector<std::string>& urls, uint16_t w, uint16_t h);
// Empty the queue and abort the job in flight (new feed, leaving the list).
void cancelAll();
// Foreground network or image work is running (a feed fetch, a book download,
// the detail cover): the worker aborts its job, closes its connection and waits.
// Nests (counter).
void pause();
void resume();

// Increments each time a cover lands on the SD card. The list compares it with
// the value it last drew to know when a repaint shows new covers.
uint32_t generation();
Stats stats();

// For freeink::ui::ListItem::icon (BitmapFormat::BW1): the 1-bit part as packed
// rows, top-down, MSB = left pixel, row stride (w + 7) / 8. inkIsOne selects
// the bit value of black. *data is PSRAM; free with heap_caps_free().
// NOTE: BitmapRef's BW1 polarity was not checked; try inkIsOne = true first.
bool readBw1(const std::string& path, uint8_t** data, uint16_t* w, uint16_t* h, bool inkIsOne = true);

// Synchronous fetch on the CALLER's client and task (e.g. RssSync's kept-alive
// connection): download (no credentials are sent), convert, write and index
// like a worker job. Needs ready(). Cached = already in the index (or known bad
// -> Bad). Bad results are remembered and never fetched again. The caller's
// shouldAbort is polled during the transfer; end() also aborts it.
FetchResult fetchWith(freeink::SecureHttpClient& http, const std::string& url, uint16_t w, uint16_t h,
                      const std::function<bool()>& shouldAbort = nullptr);

}  // namespace CoverCache

// RAII helper for pause()/resume() around foreground network work.
struct CoverCachePause {
  CoverCachePause() { CoverCache::pause(); }
  ~CoverCachePause() { CoverCache::resume(); }
  CoverCachePause(const CoverCachePause&) = delete;
  CoverCachePause& operator=(const CoverCachePause&) = delete;
};

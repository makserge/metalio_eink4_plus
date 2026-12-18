#pragma once
// inkbrowser fork: offline-first sync of the RSS / Atom reader.
//
// For each feed: one conditional GET (If-None-Match / If-Modified-Since; 304 = nothing to do), the body is
// streamed through RssParser, every NEW article is turned into readable XHTML and written to the SD card
// at once (bounded PSRAM: one item at a time), optionally its linked web page is saved too, then the feed's
// index.json is merged and trimmed. All requests share ONE freeink::SecureHttpClient (wolfSSL, keep-alive):
// feeds are visited grouped by origin so a host serving several feeds and their pages costs one handshake.
// Each feed has a time limit; shouldAbort cancels everything (also polled inside connect/TLS/reads).
//
// Runner starts the sync on its own FreeRTOS task pinned to core 0 (stack in PSRAM when possible) so the
// UI keeps drawing; the UI polls progress()/finished(), then collect()s the results, applies them to its
// RssStore (applyResults) and may switch Wi-Fi off.
//
// TODO (not implemented): sync against an aggregator instead of the feeds themselves -- FreshRSS / Google
// Reader API (/api/greader.php: ClientLogin, stream/contents, edit-tag for read state), Miniflux REST API
// (/v1/entries?status=unread, PUT /v1/entries for read state, X-Auth-Token) and the Fever API (api_key =
// md5(user:pass), ?items&since_id, mark=item&as=read). Each would be another FeedJob source plus a
// two-way read-flag sync; credentials would belong in a store like OpdsTokenStore, never in feeds.json.
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>

#include "RssCommon.h"

namespace rss {

class RssStore;

namespace RssSync {

struct FeedJob {
  PsString url;
  PsString etag;
  PsString lastModified;
  uint32_t hash = 0;
  bool fullPages = false;
};

struct FeedResult {
  uint32_t hash = 0;
  bool ok = false;
  bool notModified = false;
  int16_t status = 0;         // HTTP status, 0 = no answer
  PsString title;             // from the feed (empty = keep the stored one)
  PsString siteLink;
  PsString etag;              // new validators (only meaningful when ok)
  PsString lastModified;
  PsString error;             // short reason when !ok
  uint16_t newItems = 0;
  uint16_t pages = 0;         // full pages saved
  uint16_t unread = 0;        // counts after the merge
  uint16_t total = 0;
};

struct Progress {
  uint16_t feedIndex = 0;     // 1-based feed being synced, 0 = not started
  uint16_t feedCount = 0;
  uint16_t newArticles = 0;   // saved so far in this run
  uint16_t failedFeeds = 0;
  char label[72] = {0};       // feed title or host
};

struct Options {
  uint32_t perFeedTimeMs = 60000;    // feed + its pages
  uint32_t requestTimeoutMs = 20000; // per socket operation
  uint16_t maxNewItemsPerFeed = 40;
  uint16_t maxPagesPerFeed = 10;
  // Fetch the linked page also for feeds without fullPages when the feed's own text is this short.
  uint32_t pageWhenBodyBelow = 0;    // 0 = only for fullPages feeds
  std::function<bool()> shouldAbort; // true = stop as soon as possible (polled from the sync task)
};

using Jobs = PsVector<FeedJob>;
using Results = PsVector<FeedResult>;
using ProgressFn = std::function<void(const Progress&)>;

// Snapshot of the store's feeds as jobs (UI task).
Jobs jobsFrom(const RssStore& store);
// Writes results into the store (titles, validators, counts, errors) and saves feeds.json (UI task).
bool applyResults(RssStore& store, const Results& results);

// Blocking sync of all jobs, in any task with >= 12 KB of stack. Returns false when aborted.
bool syncAll(const Jobs& jobs, Results& out, const Options& options, const ProgressFn& onProgress = nullptr);

// Background runner (one sync at a time). Not copyable; the destructor aborts and waits.
class Runner {
 public:
  Runner() = default;
  ~Runner();
  Runner(const Runner&) = delete;
  Runner& operator=(const Runner&) = delete;

  // Takes the jobs. False when a sync is already running or the task cannot be created.
  bool start(Jobs&& jobs, const Options& options, BaseType_t core = 0);
  bool running() const { return task_ != nullptr && !done_.load(); }
  bool finished() const { return task_ != nullptr && done_.load(); }
  void abort() { abort_.store(true); }
  bool aborted() const { return abort_.load(); }
  Progress progress() const;
  // After finished(): moves the results out and frees the task. True when the run completed (not aborted).
  bool collect(Results& out);

 private:
  static void taskMain(void* arg);
  void reap();

  Jobs jobs_;
  Results results_;
  Options options_;
  Progress progress_;
  mutable portMUX_TYPE lock_ = portMUX_INITIALIZER_UNLOCKED;
  std::atomic<bool> abort_{false};
  std::atomic<bool> done_{false};
  bool completed_ = false;
  bool stackInPsram_ = false;
  TaskHandle_t task_ = nullptr;
};

}  // namespace RssSync
}  // namespace rss

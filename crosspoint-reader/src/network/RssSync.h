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
// A Fever aggregator (FreshRSS / Miniflux) is synced first when Options::useServer is set: see RssFever.h.
// Google Reader API and the Miniflux REST API are not implemented.
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>

#include "CoverCache.h"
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
  PsString newUrl;            // autodiscovery: the feed address found on the HTML page (applyResults adopts it)
  uint16_t newItems = 0;
  uint16_t pages = 0;         // full pages saved
  uint16_t images = 0;        // article pictures fetched into the thumbnail cache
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
  uint32_t pageWhenBodyBelow = 1500; // fetch the linked page when the feed text is shorter than this (0 = only fullPages feeds)
  // Article pictures: fetched after the feed and its pages, on the same kept-alive client, converted and
  // stored by CoverCache (namespace IMAGE_DIR, THUMB_W x THUMB_H). They use what is left of perFeedTimeMs.
  bool images = true;
  uint16_t maxImagesPerFeed = 40;
  // Fever server (RssFever.h): synced first when true (needs a configured ServerStore).
  bool useServer = false;
  uint32_t serverTimeMs = 120000;    // whole server sync (mark-read + item pages + pictures)
  uint16_t maxServerItems = 100;     // new articles per sync (the rest follows with the next sync)
  std::function<bool()> shouldAbort; // true = stop as soon as possible (polled from the sync task)
};

// CoverCache configuration of the RSS picture namespace. worker = false: index only (the sync fetches
// with its own client); true: the article list may queue missing pictures while Wi-Fi is up.
CoverCache::Config imageCacheConfig(bool worker);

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

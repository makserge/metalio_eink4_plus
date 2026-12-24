#pragma once
// inkbrowser fork: "read later" queue, offline page store and fetch runner of the web browser.
//
//  1. Queue   (/.crosspoint/web-readlater.txt): up to 50 entries "id, state, title, url". The entries
//             live in ONE PSRAM block while a Queue object exists (no per-entry strings in internal RAM).
//  2. Store   (/.crosspoint/web-offline/p<id>.wrl): one file per fetched page, at most 200 KB, at most 40
//             pages; the oldest fetched page is removed first. File format "WRL1", see WebReadLater.cpp.
//  3. Fetcher: downloads queued pages one at a time (blocking, abortable) with WebPageProbe::run.
//             It is driven only by WebReadLaterActivity, so it never runs while a book is open
//             (allowed() checks that too).
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>

#include "WebPageProbe.h"

namespace WebReadLater {

constexpr size_t MAX_ENTRIES = 50;               // queue length
constexpr size_t MAX_PAGES = 40;                 // fetched pages kept on the SD card
constexpr size_t MAX_PAGE_BYTES = 200 * 1024;    // size of one page file
constexpr size_t MAX_LINK_BYTES = 24 * 1024;     // part of a page file used by the link list
constexpr size_t MAX_TITLE_BYTES = 96;
constexpr size_t MAX_URL_BYTES = 384;
constexpr size_t MAX_ERROR_BYTES = 31;
constexpr const char* QUEUE_PATH = "/.crosspoint/web-readlater.txt";
constexpr const char* PAGE_DIR = "/.crosspoint/web-offline";

enum class State : char { Queued = 'Q', Fetched = 'F', Failed = 'X' };

struct Entry {
  uint32_t id = 0;     // names the page file; never reused while the entry exists
  uint32_t seq = 0;    // fetch order (0 = not fetched); the smallest seq is evicted first
  uint32_t bytes = 0;  // size of the page file (fetched entries)
  uint32_t saved = 0;  // unix time of the fetch (0 = clock not set)
  State state = State::Queued;
  char title[MAX_TITLE_BYTES + 1] = {};
  char url[MAX_URL_BYTES + 1] = {};
  char error[MAX_ERROR_BYTES + 1] = {};  // why a fetch failed
};

enum class AddResult : uint8_t { Added, Exists, Full, Error };

// The queue file, loaded. Every change is written back at once (tmp file + replace).
// Other Queue objects (companion API, browser) may write the file while this one is alive, so
// remove/requeue/mark* read it again before the change: indices may differ afterwards. All users run on
// the Arduino loop task, hence no lock.
class Queue {
 public:
  Queue() = default;
  ~Queue();
  Queue(const Queue&) = delete;
  Queue& operator=(const Queue&) = delete;

  void release();  // frees the PSRAM block (the queue is empty afterwards; load() reads it again)
  // A missing file is an empty queue; false when memory is short or the file cannot be read or has another format.
  bool load();
  size_t size() const { return count; }
  Entry& at(size_t i) { return items[i]; }
  const Entry& at(size_t i) const { return items[i]; }
  size_t countState(State s) const;  // number of entries in state s
  int indexOfUrl(const char* url) const;
  int indexOfId(uint32_t id) const;

  // Appends a Queued entry. An address already in the queue is Exists (a Failed one is queued again).
  AddResult add(const std::string& title, const std::string& url);
  bool remove(size_t index);  // also deletes the page file
  bool removeAll();
  bool requeue(size_t index);  // Fetched/Failed -> Queued (a fetched page file is deleted)
  // After a successful savePage(): marks the entry Fetched, then removes the oldest fetched entries
  // beyond MAX_PAGES (their page files too). Returns false when the file could not be written.
  // `title` (optional) is stored when the entry has none.
  bool markFetched(size_t index, uint32_t bytes, const char* title = nullptr);
  bool markFailed(size_t index, const char* error);

 private:
  bool save() const;
  bool reloadAt(size_t& index);  // reads the file again and finds the same entry; false when it is gone
  Entry* items = nullptr;  // PSRAM, MAX_ENTRIES slots
  size_t count = 0;
  uint32_t nextId = 1;
  uint32_t nextSeq = 1;
  bool ensureStorage();
  void removeAt(size_t index);
};

// One-call helper for the browser: loads the queue, adds the address, saves, frees the memory.
AddResult addToQueue(const std::string& title, const std::string& url);

// ---- offline page store -------------------------------------------------------------------------

std::string pagePath(uint32_t id);
void removePage(uint32_t id);

// Writes the page of an entry. The readable XHTML is cut (at a paragraph end) so that the file stays
// within MAX_PAGE_BYTES; a page with no complete paragraph that fits is refused.
bool savePage(uint32_t id, const std::string& title, const std::string& url, const WebPageStats& stats,
              const std::string& readable, uint32_t* fileBytes, std::string* error);

// Reads a page file back. Fills `stats` like WebPageProbe::run does for the viewer: title, links
// (linkList + linkArena, PSRAM), links, readableBytes, ok. `readable` receives the XHTML. No network.
// `url` (optional) receives the address the page was saved from. `damaged` (optional) is set when the file is gone
// or wrong; false after a failure that may pass (card, memory).
bool loadPage(uint32_t id, WebPageStats& stats, std::string& readable, std::string* url = nullptr,
              bool* damaged = nullptr);

// ---- fetch runner -------------------------------------------------------------------------------

namespace Fetcher {
enum class Result : uint8_t {
  Done,        // page saved, entry is Fetched
  Failed,      // permanent failure, entry is Failed (reason in the entry)
  Cancelled,   // aborted by the user, entry stays Queued
  NetworkFailed,  // no answer within the retry window, entry is Failed
  NoNetwork,   // Wi-Fi is not connected, entry stays Queued
  LowMemory,   // not enough memory for the download, entry stays Queued
};

struct Options {
  std::function<bool()> shouldAbort;              // polled while waiting for the network; true = cancel
  std::function<void(uint32_t waitedMs)> onWait;  // called about once per second while retrying
  // Network errors (no answer, TLS failed) are retried for this long. The eCharge network passes no
  // data for about 45 s after a Wi-Fi join, so the first page of a batch gets the long window.
  // At most 20 s when a helper is stored: each try then already asks it and the site.
  uint32_t retryWindowMs = 75000;
};

// True when a batch may start: Wi-Fi connected and no book open.
bool allowed();
bool wifiUp();

// Fetches queue.at(index) (any state) and stores it. Blocks until done, failed or cancelled.
Result fetchEntry(Queue& queue, size_t index, const Options& options);
}  // namespace Fetcher

}  // namespace WebReadLater

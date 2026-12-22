#pragma once

#include <HalMemory.h>
#include <HalStorage.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>

#include "parsers/ChapterByteSource.h"

// Overlaps a chapter's ZIP inflate with its parse on the chapter's first build.
// A worker task on the other core inflates the spine item into a PSRAM buffer
// sized to the whole entry (so the worker never waits for the parser) and tees
// the same bytes into the temp HTML file, which Section then promotes to the
// HTML cache exactly as the old inflate-first path did. The parser reads the
// buffer as it fills, through ChapterByteSource.
//
// Adapted from prokrypt/CrossDink (MIT): lib/Epub/Epub/HtmlInflateStream.cpp
// and PsramWorker.h. CrossDink's BuildScratch lending, MemoryBudget and PerfLog
// helpers are replaced by: no build-scratch use on the worker at all
// (InflateStream::ScopedWorkerAllocations), a plain PSRAM free-block check, and
// LOG_DBG timing.
//
// Threading: start(), read(), readAt(), finish()/join() and the destructor are
// called from the one task that owns the Section build. The worker only writes
// the buffer past written_ and publishes progress with release stores.
class HtmlInflateStream final : public ChapterByteSource {
 public:
  // Largest entry overlapped; bigger chapters use the inflate-to-SD-first path.
  static constexpr size_t MAX_ITEM_BYTES = 4U * 1024U * 1024U;
  // Same SD/inflate chunk size the inflate-first path uses.
  static constexpr size_t CHUNK_BYTES = 8192;

  HtmlInflateStream() = default;
  ~HtmlInflateStream() override;
  HtmlInflateStream(const HtmlInflateStream&) = delete;
  HtmlInflateStream& operator=(const HtmlInflateStream&) = delete;

  // A second core is free (the caller is not on the worker core) and PSRAM
  // task stacks are supported.
  static bool worthSplitting();

  // Allocates the buffer, opens teePath for writing and starts the worker that
  // inflates zipPath (a plain entry of the archive at epubPath) of exactly
  // itemBytes. False -- with nothing allocated, no task and teePath removed --
  // when the overlap cannot run; the caller then inflates first as before.
  bool start(const std::string& epubPath, const std::string& zipPath, size_t itemBytes, const std::string& teePath);

  // ChapterByteSource (parser side).
  size_t read(void* dst, size_t maxBytes) override;
  size_t readAt(size_t offset, void* dst, size_t maxBytes) override;
  size_t totalBytes() const override { return capacity_; }
  size_t bytesRead() const override { return readPos_; }
  bool failed() const override { return state_.load(std::memory_order_acquire) == State::Failed; }
  bool drained() const override;

  // The worker has finished (successfully or not); join() will not block.
  bool ended() const;
  // Waits for the worker (asking it to stop first when stopEarly) and deletes
  // the task; the tee file is closed by then. Keeps the buffer, so the parser
  // may still read it. True when the whole entry was inflated and written to
  // the tee file. Safe to call repeatedly.
  bool join(bool stopEarly);

 private:
  enum class State : uint8_t { Idle, Running, Done, Failed };
  class Sink;
  static void workerMain(void* param);
  void publish(size_t bytes);
  void waitForData();

  std::string epubPath_;
  std::string zipPath_;
  HalFile teeFile_;               // written and closed by the worker
  HalMemory::PsramBuffer buffer_;  // capacity_ bytes
  size_t capacity_ = 0;
  std::atomic<size_t> written_{0};
  size_t readPos_ = 0;  // parser task only
  std::atomic<State> state_{State::Idle};
  std::atomic<bool> stopRequested_{false};
  SemaphoreHandle_t dataReady_ = nullptr;
  SemaphoreHandle_t workerDone_ = nullptr;
  TaskHandle_t worker_ = nullptr;  // PSRAM stack; join() deletes it
  bool joined_ = true;
};

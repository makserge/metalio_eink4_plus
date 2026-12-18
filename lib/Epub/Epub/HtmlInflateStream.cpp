#include "HtmlInflateStream.h"

// Adapted from prokrypt/CrossDink (MIT), lib/Epub/Epub/HtmlInflateStream.cpp and
// lib/Epub/Epub/PsramWorker.h: worker-core inflate into a whole-entry PSRAM
// buffer, Print sink that tees into the HTML cache file, parser-side blocking
// read, park-then-reap PSRAM-stack task.

#include <Arduino.h>
#include <InflateStream.h>
#include <Logging.h>
#include <Print.h>
#include <ZipFile.h>
#include <esp_heap_caps.h>
#include <esp_idf_version.h>

#include <algorithm>
#include <cstring>

#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 1, 0)
#include <freertos/idf_additions.h>
#define HTML_INFLATE_PSRAM_STACK 1
#else
#define HTML_INFLATE_PSRAM_STACK 0
#endif

namespace {
// Render task and Arduino loop run on core 1 (src/activities/ActivityManager.cpp);
// the inflate worker takes core 0 (CrossDink: include/TaskCores.h kWorker).
constexpr BaseType_t WORKER_CORE = 0;
// The inflater's state, window and chunk buffers live on the heap (PSRAM via
// InflateStream::ScopedWorkerAllocations); the stack holds the ZipFile, the
// entry lookup, SD calls and logging. Same size as CrossDink's worker.
constexpr uint32_t WORKER_STACK_BYTES = 8192;
constexpr UBaseType_t WORKER_PRIORITY = 1;
// Leave PSRAM for covers, image caches and the rest of the app.
constexpr size_t PSRAM_HEADROOM_BYTES = 512U * 1024U;
// The worker is CPU-bound between SD reads; let core 0's idle task (and its
// watchdog feed) run now and then.
constexpr size_t YIELD_EVERY_BYTES = 64U * 1024U;
// Upper bound on one wait for the worker; the loop re-checks state after it.
constexpr TickType_t DATA_WAIT_TICKS = pdMS_TO_TICKS(20) > 0 ? pdMS_TO_TICKS(20) : 1;
}  // namespace

// Print sink for ZipFile::readFileToStream(): appends to the PSRAM buffer,
// publishes the new length to the parser, then tees the bytes into the HTML
// cache file. A short write (stop request, overflow, SD write failure) makes
// readFileToStream() return false, which fails the inflate.
class HtmlInflateStream::Sink final : public Print {
 public:
  explicit Sink(HtmlInflateStream& owner) : owner_(owner) {}

  size_t write(uint8_t byte) override { return write(&byte, 1); }

  size_t write(const uint8_t* data, size_t size) override {
    if (owner_.stopRequested_.load(std::memory_order_relaxed)) return 0;
    const size_t at = owner_.written_.load(std::memory_order_relaxed);
    if (size > owner_.capacity_ - at) {
      LOG_ERR("SCT", "Inflated HTML exceeds its entry size (%u)", static_cast<unsigned>(owner_.capacity_));
      return 0;
    }
    memcpy(owner_.buffer_.get() + at, data, size);
    owner_.publish(at + size);
    if (owner_.teeFile_.write(data, size) != size) {
      LOG_ERR("SCT", "HTML cache write failed during overlapped inflate");
      return 0;
    }
    sinceYield_ += size;
    if (sinceYield_ >= YIELD_EVERY_BYTES) {
      sinceYield_ = 0;
      vTaskDelay(1);
    }
    return size;
  }

 private:
  HtmlInflateStream& owner_;
  size_t sinceYield_ = 0;
};

HtmlInflateStream::~HtmlInflateStream() {
  join(/*stopEarly=*/true);
  buffer_.reset();
  if (dataReady_) vSemaphoreDelete(dataReady_);
  if (workerDone_) vSemaphoreDelete(workerDone_);
}

bool HtmlInflateStream::worthSplitting() {
#if HTML_INFLATE_PSRAM_STACK && defined(configNUM_CORES) && configNUM_CORES > 1
  return HalMemory::getPsramHeap().totalBytes > 0 && xPortGetCoreID() != WORKER_CORE;
#else
  return false;
#endif
}

bool HtmlInflateStream::start(const std::string& epubPath, const std::string& zipPath, const size_t itemBytes,
                              const std::string& teePath) {
  if (!joined_ || worker_) return false;  // one inflate per stream
  if (itemBytes == 0 || itemBytes > MAX_ITEM_BYTES) return false;
  const auto psram = HalMemory::getPsramHeap();
  if (psram.largestBlockBytes < itemBytes || psram.freeBytes < itemBytes + PSRAM_HEADROOM_BYTES) {
    LOG_DBG("SCT", "Overlapped inflate skipped: %u B entry, PSRAM %u free/%u max", static_cast<unsigned>(itemBytes),
            static_cast<unsigned>(psram.freeBytes), static_cast<unsigned>(psram.largestBlockBytes));
    return false;
  }
  buffer_ = HalMemory::allocatePsram(itemBytes);
  if (!dataReady_) dataReady_ = xSemaphoreCreateBinary();
  if (!workerDone_) workerDone_ = xSemaphoreCreateBinary();
  if (!buffer_ || !dataReady_ || !workerDone_) {
    LOG_ERR("SCT", "Overlapped inflate unavailable (%u B); inflating first", static_cast<unsigned>(itemBytes));
    buffer_.reset();
    return false;
  }

  if (Storage.exists(teePath.c_str())) Storage.remove(teePath.c_str());
  if (!Storage.openFileForWrite("SCT", teePath, teeFile_)) {
    buffer_.reset();
    return false;
  }

  epubPath_ = epubPath;
  zipPath_ = zipPath;
  capacity_ = itemBytes;
  written_.store(0, std::memory_order_relaxed);
  readPos_ = 0;
  stopRequested_.store(false, std::memory_order_relaxed);
  state_.store(State::Running, std::memory_order_release);
  joined_ = false;

  BaseType_t created = pdFAIL;
#if HTML_INFLATE_PSRAM_STACK
  // PSRAM stack (as src/network/CoverCache.cpp does): no internal-RAM cost and no
  // idle-task-freed stack hole. The task only touches the SD card, never flash.
  created = xTaskCreatePinnedToCoreWithCaps(workerMain, "htmlInflate", WORKER_STACK_BYTES, this, WORKER_PRIORITY,
                                            &worker_, WORKER_CORE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#endif
  if (created != pdPASS) {
    // No internal-stack fallback on purpose: the inflate-first path costs less internal heap.
    LOG_ERR("SCT", "Cannot start inflate worker; inflating first");
    worker_ = nullptr;
    joined_ = true;
    state_.store(State::Idle, std::memory_order_relaxed);
    teeFile_.close();
    Storage.remove(teePath.c_str());
    buffer_.reset();
    capacity_ = 0;
    return false;
  }
  return true;
}

void HtmlInflateStream::publish(const size_t bytes) {
  written_.store(bytes, std::memory_order_release);
  xSemaphoreGive(dataReady_);
}

void HtmlInflateStream::workerMain(void* param) {
  auto* self = static_cast<HtmlInflateStream*>(param);
  const uint32_t startedAt = millis();
  bool ok;
  {
    // Never claim the lent framebuffer scratch (the loan ends while we still run) and keep the
    // inflater's ~40 KB of state, window and chunk buffers out of internal RAM.
    InflateStream::ScopedWorkerAllocations workerAllocations;
    Sink sink(*self);
    ZipFile zip(self->epubPath_);
    ok = zip.readFileToStream(self->zipPath_.c_str(), sink, CHUNK_BYTES);
  }
  const size_t bytes = self->written_.load(std::memory_order_relaxed);
  if (ok && bytes != self->capacity_) {
    LOG_ERR("SCT", "Inflated %u B of a %u B entry", static_cast<unsigned>(bytes),
            static_cast<unsigned>(self->capacity_));
    ok = false;
  }
  if (!self->teeFile_.close() && ok) {
    LOG_ERR("SCT", "Failed to close overlapped HTML cache file");
    ok = false;
  }
  LOG_DBG("SCT", "Overlapped inflate on core %d: ok=%u %u B in %lu ms", static_cast<int>(xPortGetCoreID()),
          ok ? 1U : 0U, static_cast<unsigned>(bytes), static_cast<unsigned long>(millis() - startedAt));
  // Bytes were published before this store, so a reader that sees Done sees them all.
  self->state_.store(ok ? State::Done : State::Failed, std::memory_order_release);
  xSemaphoreGive(self->dataReady_);
  // Last touch of `self`: after this the owner may join, delete this task and free the stream.
  xSemaphoreGive(self->workerDone_);
  // Park; join() deletes the task (a WithCaps task cannot delete itself).
  for (;;) vTaskSuspend(nullptr);
}

void HtmlInflateStream::waitForData() { xSemaphoreTake(dataReady_, DATA_WAIT_TICKS); }

size_t HtmlInflateStream::read(void* dst, const size_t maxBytes) {
  if (maxBytes == 0 || !buffer_) return 0;
  for (;;) {
    // State before byte count: bytes published before Done are then always seen.
    const State state = state_.load(std::memory_order_acquire);
    const size_t available = written_.load(std::memory_order_acquire);
    if (available > readPos_) {
      const size_t n = std::min(maxBytes, available - readPos_);
      memcpy(dst, buffer_.get() + readPos_, n);
      readPos_ += n;
      return n;
    }
    if (state != State::Running) return 0;
    waitForData();
  }
}

size_t HtmlInflateStream::readAt(const size_t offset, void* dst, const size_t maxBytes) {
  if (maxBytes == 0 || !buffer_ || offset >= capacity_) return 0;
  for (;;) {
    const State state = state_.load(std::memory_order_acquire);
    const size_t available = written_.load(std::memory_order_acquire);
    if (available > offset) {
      const size_t n = std::min(maxBytes, available - offset);
      memcpy(dst, buffer_.get() + offset, n);
      return n;
    }
    if (state != State::Running) return 0;
    waitForData();
  }
}

bool HtmlInflateStream::drained() const {
  return state_.load(std::memory_order_acquire) == State::Done &&
         readPos_ == written_.load(std::memory_order_acquire);
}

bool HtmlInflateStream::ended() const { return state_.load(std::memory_order_acquire) != State::Running; }

bool HtmlInflateStream::join(const bool stopEarly) {
  if (!joined_) {
    if (stopEarly) stopRequested_.store(true, std::memory_order_relaxed);
    xSemaphoreTake(workerDone_, portMAX_DELAY);
    // workerDone_ is given just before the worker suspends itself; never delete it while it
    // still runs on the other core.
    while (eTaskGetState(worker_) != eSuspended) vTaskDelay(1);
#if HTML_INFLATE_PSRAM_STACK
    vTaskDeleteWithCaps(worker_);
#endif
    worker_ = nullptr;
    joined_ = true;
  }
  return state_.load(std::memory_order_acquire) == State::Done;
}

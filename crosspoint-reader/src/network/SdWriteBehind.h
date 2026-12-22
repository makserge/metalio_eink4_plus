#pragma once

// Idea and structure adapted from CrossDink (prokrypt, MIT): SdWriteBehind.
// Re-implemented for this tree (HalFile, Logging.h, own task creation); no
// code copied verbatim, so no further notice is required.
//
// Double-buffered SD writer for network transfers. The network task copies
// data into one PSRAM buffer while a writer task on core 0 writes the other
// one to SD, so receiving/sending overlaps with the SD write. The buffers and
// the task exist only between begin() and finish()/abort(). If PSRAM or the
// task cannot be allocated, begin() still returns true and write() writes
// directly to the file (same result, no overlap); check buffered().

#include <cstddef>
#include <cstdint>

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

class HalFile;

class SdWriteBehind {
 public:
  static constexpr size_t BUF_BYTES = 32 * 1024;  // per buffer, 2 buffers = 64 KB PSRAM

  SdWriteBehind() = default;
  ~SdWriteBehind() { abort(); }
  SdWriteBehind(const SdWriteBehind&) = delete;
  SdWriteBehind& operator=(const SdWriteBehind&) = delete;

  // Attach to an OPEN file. The caller must not touch `file` (write/seek/close)
  // until finish()/abort() returns, except via drain(). `file` must outlive the
  // session. Returns false only if already active or the file is not open.
  // Falls back to direct writes when PSRAM/task allocation fails.
  bool begin(HalFile& file, const char* taskName = "SdWriteBehind", int core = 0);

  // True between a successful begin() and finish()/abort().
  bool active() const { return file_ != nullptr; }
  // True when the PSRAM double buffer is in use (false = direct-write fallback).
  bool buffered() const { return task_ != nullptr; }

  // Copies data into the fill buffer. Blocks only while both buffers are busy
  // (one being written, one full). Returns false once any write has failed
  // (sticky); the caller should then abort() and delete the file.
  bool write(const uint8_t* data, size_t len);

  // Waits until everything accepted so far is on the file. Use before a
  // rewind (close/reopen of the same HalFile object). Returns !failed.
  bool drain();

  // Writes the tail, stops the task, frees buffers. Does NOT close the file.
  // Returns true when every byte was written; totalBytes (optional) receives
  // the number of bytes accepted by write().
  bool finish(size_t* totalBytes = nullptr);

  // Stops the task without writing the unwritten tail (transfer discarded).
  // An in-flight 32 KB SD write cannot be cancelled and completes first.
  // Does NOT close or delete the file.
  void abort();

  bool failed() const { return failed_; }
  size_t totalBytes() const { return total_; }

 private:
  bool submit();
  void stopTask();
  void release();
  static void taskMain(void* param);

  HalFile* file_ = nullptr;
  const char* name_ = nullptr;
  uint8_t* bufs_[2] = {nullptr, nullptr};
  int fill_ = 0;
  size_t fillLen_ = 0;
  const uint8_t* pendingBuf_ = nullptr;
  size_t pendingLen_ = 0;
  size_t total_ = 0;
  volatile bool failed_ = false;
  volatile bool quit_ = false;
  SemaphoreHandle_t work_ = nullptr;    // given by producer: a buffer is pending (or quit)
  SemaphoreHandle_t idle_ = nullptr;    // given by writer: previous buffer done
  SemaphoreHandle_t exited_ = nullptr;  // given by writer right before it deletes itself
  TaskHandle_t task_ = nullptr;
};

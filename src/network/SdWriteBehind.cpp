#include "SdWriteBehind.h"

#include <HalStorage.h>
#include <Logging.h>
#include <esp_heap_caps.h>

#include <algorithm>
#include <cstring>

namespace {
constexpr uint32_t WRITER_STACK_BYTES = 6144;  // SdFat write path; internal RAM
constexpr UBaseType_t WRITER_PRIORITY = 1;
}  // namespace

bool SdWriteBehind::begin(HalFile& file, const char* taskName, int core) {
  if (file_ || !file.isOpen()) return false;
  file_ = &file;
  name_ = taskName;
  failed_ = false;
  quit_ = false;
  fill_ = 0;
  fillLen_ = 0;
  total_ = 0;
  pendingBuf_ = nullptr;
  pendingLen_ = 0;

  for (auto& buf : bufs_) {
    buf = static_cast<uint8_t*>(heap_caps_malloc(BUF_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  }
  work_ = xSemaphoreCreateBinary();
  idle_ = xSemaphoreCreateBinary();
  exited_ = xSemaphoreCreateBinary();

  bool started = false;
  if (bufs_[0] && bufs_[1] && work_ && idle_ && exited_) {
    started = xTaskCreatePinnedToCore(&SdWriteBehind::taskMain, name_, WRITER_STACK_BYTES, this, WRITER_PRIORITY,
                                      &task_, core) == pdPASS;
  }
  if (!started) {
    LOG_ERR("SDW", "%s: write-behind unavailable; writing directly", name_);
    task_ = nullptr;
    release();
    return true;  // direct-write fallback
  }
  xSemaphoreGive(idle_);  // the writer starts idle
  return true;
}

bool SdWriteBehind::write(const uint8_t* data, size_t len) {
  if (!file_) return false;
  if (failed_) return false;
  if (!task_) {
    // Fallback: direct write on the caller's task.
    if (len > 0 && file_->write(data, len) != len) {
      failed_ = true;
      return false;
    }
    total_ += len;
    return true;
  }
  total_ += len;
  while (len > 0) {
    const size_t n = std::min(len, BUF_BYTES - fillLen_);
    memcpy(bufs_[fill_] + fillLen_, data, n);
    fillLen_ += n;
    data += n;
    len -= n;
    if (fillLen_ == BUF_BYTES && !submit()) return false;
  }
  return !failed_;
}

bool SdWriteBehind::drain() {
  if (!file_) return false;
  if (!task_) return !failed_;
  if (fillLen_ > 0 && !submit()) return false;
  xSemaphoreTake(idle_, portMAX_DELAY);  // last submitted buffer done
  xSemaphoreGive(idle_);                 // stay idle for the next submit()
  return !failed_;
}

bool SdWriteBehind::finish(size_t* totalBytes) {
  if (!file_) {
    if (totalBytes) *totalBytes = 0;
    return false;
  }
  bool ok = true;
  if (task_) {
    ok = fillLen_ == 0 || submit();
    stopTask();
    release();
  }
  ok = ok && !failed_;
  if (totalBytes) *totalBytes = total_;
  file_ = nullptr;
  return ok;
}

void SdWriteBehind::abort() {
  if (!file_) return;
  if (task_) {
    stopTask();
    release();
  }
  file_ = nullptr;
}

bool SdWriteBehind::submit() {
  xSemaphoreTake(idle_, portMAX_DELAY);  // previous buffer finished
  if (failed_) {
    xSemaphoreGive(idle_);
    return false;
  }
  pendingBuf_ = bufs_[fill_];
  pendingLen_ = fillLen_;
  fill_ ^= 1;
  fillLen_ = 0;
  xSemaphoreGive(work_);
  return true;
}

void SdWriteBehind::stopTask() {
  xSemaphoreTake(idle_, portMAX_DELAY);  // wait for any in-flight write
  quit_ = true;
  xSemaphoreGive(work_);
  xSemaphoreTake(exited_, portMAX_DELAY);  // writer is done touching this object
  vTaskDelay(1);  // let the writer finish xSemaphoreGive/vTaskDelete before the semaphores are freed
  task_ = nullptr;
}

void SdWriteBehind::release() {
  for (auto& buf : bufs_) {
    if (buf) heap_caps_free(buf);
    buf = nullptr;
  }
  if (work_) vSemaphoreDelete(work_);
  if (idle_) vSemaphoreDelete(idle_);
  if (exited_) vSemaphoreDelete(exited_);
  work_ = idle_ = exited_ = nullptr;
}

void SdWriteBehind::taskMain(void* param) {
  auto* self = static_cast<SdWriteBehind*>(param);
  for (;;) {
    xSemaphoreTake(self->work_, portMAX_DELAY);
    if (self->quit_) break;
    if (!self->failed_ && self->file_->write(self->pendingBuf_, self->pendingLen_) != self->pendingLen_) {
      self->failed_ = true;
    }
    xSemaphoreGive(self->idle_);
  }
  xSemaphoreGive(self->exited_);  // last access to `self`
  vTaskDelete(nullptr);
}

#pragma once
// Small helpers for callers that serialize their parsed page / feed into a NavCache payload.
// Writer grows a PSRAM buffer (never internal RAM); Reader walks a payload with bounds checks.
// Format is caller-defined: start each payload with your own version byte and bump it on change.
#include <esp_heap_caps.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>

namespace NavCache {

class BlobWriter {
 public:
  BlobWriter() = default;
  ~BlobWriter() {
    if (buf_) heap_caps_free(buf_);
  }
  BlobWriter(const BlobWriter&) = delete;
  BlobWriter& operator=(const BlobWriter&) = delete;

  void u8(uint8_t v) { bytes(&v, 1); }
  void u32(uint32_t v) { bytes(&v, 4); }
  void i32(int32_t v) { bytes(&v, 4); }
  void str(const char* s) { str(s, s ? strlen(s) : 0); }
  void str(const std::string& s) { str(s.data(), s.size()); }
  void str(const char* s, size_t n) {
    u32(static_cast<uint32_t>(n));
    bytes(s, n);
  }
  void bytes(const void* p, size_t n) {
    if (!ok_ || n == 0) return;
    if (!reserve(size_ + n)) return;
    memcpy(buf_ + size_, p, n);
    size_ += n;
  }
  bool reserve(size_t need) {
    if (need <= cap_) return true;
    size_t cap = cap_ ? cap_ : 4096;
    while (cap < need) cap *= 2;
    auto* nb = static_cast<uint8_t*>(heap_caps_realloc(buf_, cap, MALLOC_CAP_SPIRAM));
    if (!nb) {
      ok_ = false;
      return false;
    }
    buf_ = nb;
    cap_ = cap;
    return true;
  }
  bool ok() const { return ok_; }  // false after any allocation failure: do not put() the result
  const uint8_t* data() const { return buf_; }
  size_t size() const { return size_; }

 private:
  uint8_t* buf_ = nullptr;
  size_t size_ = 0;
  size_t cap_ = 0;
  bool ok_ = true;
};

class BlobReader {
 public:
  BlobReader(const uint8_t* p, size_t n) : p_(p), n_(n) {}
  uint8_t u8() {
    uint8_t v = 0;
    bytes(&v, 1);
    return v;
  }
  uint32_t u32() {
    uint32_t v = 0;
    bytes(&v, 4);
    return v;
  }
  int32_t i32() {
    int32_t v = 0;
    bytes(&v, 4);
    return v;
  }
  // Zero-copy view of a string inside the payload (not 0-terminated).
  bool strView(const char*& s, size_t& len) {
    len = u32();
    if (!ok_ || len > n_ - pos_) {
      ok_ = false;
      len = 0;
      s = "";
      return false;
    }
    s = reinterpret_cast<const char*>(p_ + pos_);
    pos_ += len;
    return true;
  }
  bool str(std::string& out) {
    const char* s;
    size_t len;
    if (!strView(s, len)) return false;
    out.assign(s, len);
    return true;
  }
  void bytes(void* dst, size_t n) {
    if (!ok_ || n > n_ - pos_) {
      ok_ = false;
      return;
    }
    memcpy(dst, p_ + pos_, n);
    pos_ += n;
  }
  bool ok() const { return ok_; }
  bool atEnd() const { return pos_ == n_; }

 private:
  const uint8_t* p_;
  size_t n_;
  size_t pos_ = 0;
  bool ok_ = true;
};

}  // namespace NavCache

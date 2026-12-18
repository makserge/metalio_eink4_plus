#pragma once
// inkbrowser fork: shared helpers of the RSS / Atom reader (RssParser, RssStore, RssSync, activities/rss).
// Everything the reader keeps (feed list, article index, article text) lives in PSRAM: the internal heap
// has only ~50 KB free while the device is in use and TLS needs ~40 KB of it.
#include <ArduinoJson.h>
#include <esp_heap_caps.h>

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace rss {

// Readable XHTML of one article on the SD card (below WebPageProbe::MAX_READABLE_BYTES = 256 KB).
constexpr size_t MAX_ARTICLE_BYTES = 192 * 1024;
// Raw HTML of a linked full page (WebPageProbe accepts up to 2 MB).
constexpr size_t MAX_PAGE_BYTES = 1024 * 1024;
// Raw feed XML streamed per sync (parsed on the fly, never held whole).
constexpr size_t MAX_FEED_BYTES = 4 * 1024 * 1024;
// Article images: CoverCache namespace folder and the list thumbnail box (CoverCache keys by url + size).
constexpr const char* IMAGE_DIR = "/cache/nav/rss/img";
constexpr uint16_t THUMB_W = 64;
constexpr uint16_t THUMB_H = 48;
constexpr size_t MAX_IMAGE_URL_BYTES = 1024;

// STL allocator for PSRAM (falls back to any 8-bit heap). -fno-exceptions: a failed allocation abort()s, like
// std::allocator does in this build, so every container that uses it is size-capped by its owner.
template <typename T>
struct PsAlloc {
  using value_type = T;
  PsAlloc() noexcept = default;
  template <typename U>
  PsAlloc(const PsAlloc<U>&) noexcept {}
  T* allocate(size_t n) {
    void* p = heap_caps_malloc(n * sizeof(T), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!p) p = heap_caps_malloc(n * sizeof(T), MALLOC_CAP_8BIT);
    if (!p) abort();
    return static_cast<T*>(p);
  }
  void deallocate(T* p, size_t) noexcept { heap_caps_free(p); }
  template <typename U>
  bool operator==(const PsAlloc<U>&) const noexcept {
    return true;
  }
  template <typename U>
  bool operator!=(const PsAlloc<U>&) const noexcept {
    return false;
  }
};

using PsString = std::basic_string<char, std::char_traits<char>, PsAlloc<char>>;
template <typename T>
using PsVector = std::vector<T, PsAlloc<T>>;

// ArduinoJson pool in PSRAM (same as WebPageProbe's PsramJsonAllocator).
struct JsonPsramAllocator : ArduinoJson::Allocator {
  void* allocate(size_t n) override { return heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT); }
  void deallocate(void* p) override { heap_caps_free(p); }
  void* reallocate(void* p, size_t n) override { return heap_caps_realloc(p, n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT); }
  static JsonPsramAllocator* instance() {
    static JsonPsramAllocator a;
    return &a;
  }
};

// Growable byte buffer in PSRAM with a hard limit. append() returns false (and sets truncated) once the
// limit is reached; what fitted is kept. Also an ArduinoJson custom Writer (serializeJson(doc, buf)).
class PsBuffer {
 public:
  explicit PsBuffer(size_t limit = 64 * 1024) : limit_(limit) {}
  ~PsBuffer() { release(); }
  PsBuffer(const PsBuffer&) = delete;
  PsBuffer& operator=(const PsBuffer&) = delete;
  PsBuffer(PsBuffer&& o) noexcept { *this = std::move(o); }
  PsBuffer& operator=(PsBuffer&& o) noexcept {
    if (this != &o) {
      release();
      data_ = o.data_;
      len_ = o.len_;
      cap_ = o.cap_;
      limit_ = o.limit_;
      truncated_ = o.truncated_;
      o.data_ = nullptr;
      o.len_ = o.cap_ = 0;
    }
    return *this;
  }

  void setLimit(size_t limit) { limit_ = limit; }
  size_t limit() const { return limit_; }
  bool append(const char* s, size_t n) {
    if (n == 0) return true;
    bool ok = true;
    if (len_ + n > limit_) {
      n = limit_ > len_ ? limit_ - len_ : 0;
      truncated_ = true;
      ok = false;
      if (n == 0) return false;
    }
    if (!reserve(len_ + n)) {
      truncated_ = true;
      return false;
    }
    std::memcpy(data_ + len_, s, n);
    len_ += n;
    data_[len_] = '\0';
    return ok;
  }
  bool append(const char* s) { return append(s, std::strlen(s)); }
  bool push(char c) { return append(&c, 1); }
  // ArduinoJson Writer interface.
  size_t write(uint8_t c) { return push(static_cast<char>(c)) ? 1 : 0; }
  size_t write(const uint8_t* s, size_t n) { return append(reinterpret_cast<const char*>(s), n) ? n : 0; }

  void clear() {
    len_ = 0;
    truncated_ = false;
    if (data_) data_[0] = '\0';
  }
  void release() {
    heap_caps_free(data_);
    data_ = nullptr;
    len_ = cap_ = 0;
    truncated_ = false;
  }
  void popBack() {
    if (len_) data_[--len_] = '\0';
  }
  const char* data() const { return data_ ? data_ : ""; }
  char* mutableData() { return data_; }
  size_t size() const { return len_; }
  bool empty() const { return len_ == 0; }
  bool truncated() const { return truncated_; }
  char back() const { return len_ ? data_[len_ - 1] : '\0'; }

 private:
  bool reserve(size_t need) {
    if (need + 1 <= cap_) return true;
    size_t ncap = cap_ ? cap_ : 256;
    while (ncap < need + 1) ncap *= 2;
    if (ncap > limit_ + 1) ncap = limit_ + 1;
    if (ncap < need + 1) return false;
    auto* nd = static_cast<char*>(heap_caps_realloc(data_, ncap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!nd) return false;
    data_ = nd;
    cap_ = ncap;
    return true;
  }

  char* data_ = nullptr;
  size_t len_ = 0;
  size_t cap_ = 0;
  size_t limit_ = 0;
  bool truncated_ = false;
};

// FNV-1a 32 bit: names the feed folders and article files (stable across builds).
inline uint32_t fnv1a32(const char* s, size_t n, uint32_t h = 2166136261u) {
  for (size_t i = 0; i < n; i++) {
    h ^= static_cast<uint8_t>(s[i]);
    h *= 16777619u;
  }
  return h;
}
inline uint32_t fnv1a32(const char* s) { return fnv1a32(s, std::strlen(s)); }

inline void hex8(uint32_t v, char out[9]) {
  static const char digits[] = "0123456789abcdef";
  for (int i = 7; i >= 0; i--) {
    out[i] = digits[v & 15];
    v >>= 4;
  }
  out[8] = '\0';
}

// Length of the longest prefix of s[0..n) that is at most maxBytes and does not cut a UTF-8 sequence.
inline size_t utf8Prefix(const char* s, size_t n, size_t maxBytes) {
  if (n <= maxBytes) return n;
  size_t k = maxBytes;
  while (k > 0 && (static_cast<unsigned char>(s[k]) & 0xC0) == 0x80) k--;
  return k;
}

// Copies s into a PsString: control characters become spaces, blanks collapse, cut at maxBytes (UTF-8 safe).
template <typename Str>
inline void assignClean(Str& out, const char* s, size_t n, size_t maxBytes) {
  out.clear();
  bool space = false;
  for (size_t i = 0; i < n; i++) {
    const unsigned char c = static_cast<unsigned char>(s[i]);
    if (c <= 0x20) {
      space = !out.empty();
      continue;
    }
    if (space) out.push_back(' ');
    space = false;
    out.push_back(static_cast<char>(c));
    if (out.size() > maxBytes + 4) break;
  }
  out.resize(utf8Prefix(out.data(), out.size(), maxBytes));
}

}  // namespace rss

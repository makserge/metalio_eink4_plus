#pragma once

// Hardware JPEG decode (ESP32-S31 JPEG codec via esp_driver_jpeg) to 8-bit gray.
//
// Every function returns false on any problem (no codec on this chip, progressive / CMYK / odd subsampling,
// too big, low memory, driver error). The caller then falls back to the software JPEGDEC path.
// On chips without SOC_JPEG_DECODE_SUPPORTED everything compiles to stubs and available() is false.
// Thread-safe: one decode at a time (internal mutex); the codec engine exists only during a decode.

#include <cstddef>
#include <cstdint>

class HalFile;

namespace HwJpeg {

enum class Subsampling : uint8_t { Unknown, Gray, Yuv444, Yuv422, Yuv420, Other };

struct Info {
  uint16_t width{0};
  uint16_t height{0};
  uint8_t components{0};
  uint8_t sofMarker{0};       // 0xC0 baseline, 0xC1 extended, 0xC2 progressive, ...
  uint8_t precision{0};       // bits per sample (8 for normal files)
  Subsampling subsampling{Subsampling::Unknown};
  bool progressive{false};
  bool adobeCmykOrYcck{false};  // 4 components or Adobe APP14 transform without YCbCr
  bool hardwareCapable{false};  // the codec can decode this file (as far as the header tells)
  const char* reason{""};       // why hardwareCapable is false (static string)
};

// Microsecond timings of the last decode (esp_timer_get_time). 0 = step not run.
struct Timing {
  int64_t probeUs{0};
  int64_t allocUs{0};    // input copy/read + output allocation
  int64_t engineUs{0};   // jpeg_new_decoder_engine + jpeg_del_decoder_engine
  int64_t decodeUs{0};   // jpeg_decoder_process (hardware)
  int64_t convertUs{0};  // packed YUV / RGB565 / padded gray -> tight 8-bit gray
};

// Owns a decoded gray picture: width*height bytes, row stride == width, top row first.
// The buffer is the driver's DMA output buffer (PSRAM); it is freed by release() or the destructor.
class GrayImage {
 public:
  GrayImage() = default;
  ~GrayImage() { release(); }
  GrayImage(const GrayImage&) = delete;
  GrayImage& operator=(const GrayImage&) = delete;
  GrayImage(GrayImage&& o) noexcept;
  GrayImage& operator=(GrayImage&& o) noexcept;

  void release();
  const uint8_t* row(int y) const { return pixels + static_cast<size_t>(y) * width; }
  explicit operator bool() const { return pixels != nullptr; }

  uint8_t* pixels{nullptr};
  int width{0};
  int height{0};
};

// True if the chip has a JPEG decoder and it was not disabled (setEnabled(false) or repeated engine failures).
bool available();
// Runtime switch for A/B tests (default: enabled).
void setEnabled(bool enabled);

// Parse the JPEG header only (no hardware, no allocation except a tiny driver struct when SOF0 is found).
bool probe(const uint8_t* data, size_t len, Info& out);

// Size the caller must give to allocOutputBuffer() for decodeToGrayInto() (worst case over the formats used).
size_t outputBufferSize(const Info& info);
// DMA/cache-aligned PSRAM buffer from jpeg_alloc_decoder_mem. Free with freeBuffer().
uint8_t* allocOutputBuffer(size_t size, size_t* allocatedSize);
void freeBuffer(void* p);

// Decode into a caller buffer from allocOutputBuffer(). On success the first width*height bytes of `buf` are the
// tight gray picture. `bufSize` must be the allocatedSize returned by allocOutputBuffer().
bool decodeToGrayInto(const uint8_t* data, size_t len, uint8_t* buf, size_t bufSize, int& width, int& height,
                      Timing* timing = nullptr);

// Decode into an internally allocated PSRAM buffer.
bool decodeToGray(const uint8_t* data, size_t len, GrayImage& out, Timing* timing = nullptr);

// Read a whole JPEG file (from position 0) straight into the driver's input buffer, then decode.
// Rejects files larger than maxFileBytes without reading them.
bool decodeFileToGray(HalFile& file, GrayImage& out, Timing* timing = nullptr, size_t maxFileBytes = 4u << 20);

// Serial test: logs availability, probe, timing, checksum and gray statistics for one in-memory JPEG.
// For color files it also decodes once via RGB565 and logs how far that gray is from the native-YUV gray for
// both possible R/B orders (verifies the output layout assumptions on the device). Returns true if decode worked.
bool selfCheck(const uint8_t* data, size_t len);

}  // namespace HwJpeg

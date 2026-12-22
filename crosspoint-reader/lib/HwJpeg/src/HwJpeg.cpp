#include "HwJpeg.h"

#include <HalStorage.h>
#include <Logging.h>
#include <esp_heap_caps.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <soc/soc_caps.h>

#include <cstdlib>
#include <cstring>
#include <utility>

#if SOC_JPEG_DECODE_SUPPORTED && __has_include(<driver/jpeg_decode.h>)
#include <driver/jpeg_decode.h>
#define HWJPEG_HAS_CODEC 1
#else
#define HWJPEG_HAS_CODEC 0
#endif

// Design notes: lib/HwJpeg/src/HwJpegDesign.md.
//
// Driver facts (esp_driver_jpeg of the prebuilt S31 libs, IDF 6.1, checked against the headers and the strings
// inside libesp_driver_jpeg.a):
//  - Baseline only: the driver parser fails with "SOF0 marker not found" for SOF1/SOF2/... files.
//  - Input and output buffers must satisfy DMA2D/cache alignment: "please use jpeg_alloc_decoder_mem".
//  - YUV420/YUV422 output can be padded to 16-pixel MCU boundaries (jpeg_decode.h note).
//  - Some output format / subsampling combinations are refused ("not support the combination of output
//    format and down sampling format"), so the native-YUV choice below is tried once and remembered.

namespace HwJpeg {
namespace {

constexpr const char* TAG = "HWJ";

// Limits (our own; the hardware maximum is not visible in the headers).
constexpr int kMaxDim = 8192;
constexpr size_t kMaxOutBytes = 12u << 20;  // 12 MB worst-case output buffer
// probe() reason that depends on the driver's parser (not on our own header parse).
constexpr const char* kReasonDriver = "driver header parse disagrees";

bool g_enabled = true;
uint8_t g_engineFailures = 0;

constexpr size_t alignUp(size_t v, size_t a) { return (v + a - 1) / a * a; }

const char* subsamplingName(Subsampling s) {
  switch (s) {
    case Subsampling::Gray:
      return "gray";
    case Subsampling::Yuv444:
      return "4:4:4";
    case Subsampling::Yuv422:
      return "4:2:2";
    case Subsampling::Yuv420:
      return "4:2:0";
    case Subsampling::Other:
      return "other";
    default:
      return "?";
  }
}

size_t worstOutBytes(const Info& info) {
  // Native YUV444 needs 3 B/px; every other path (incl. the RGB565 fallback) needs at most 2 B/px.
  const size_t bpp = (info.subsampling == Subsampling::Yuv444) ? 3 : 2;
  return alignUp(info.width, 16) * alignUp(info.height, 16) * bpp;
}

bool probeImpl(const uint8_t* d, size_t len, Info& out, bool driverCheck);

#if HWJPEG_HAS_CODEC

constexpr size_t kPsramMargin = 512u << 10;     // keep this much PSRAM free after our allocations
constexpr size_t kMinInternalFree = 24u << 10;  // engine struct, ISR, DMA2D descriptors, header tables
constexpr int kTimeoutMs = 3000;                // per picture
constexpr TickType_t kLockWait = pdMS_TO_TICKS(10000);
constexpr uint8_t kMaxEngineFailures = 3;       // then available() turns false until reboot
constexpr size_t kHeaderPeekBytes = 16u << 10;  // first read in decodeFileToGray (early reject, e.g. progressive)

enum class OutFmt : uint8_t { Auto, Gray, Yuv444, Yuv422, Yuv420, Rgb565 };
enum class Rgb565Mode : uint8_t { Le, LeSwapRB, Be };
enum class Tri : uint8_t { Unknown, Yes, No };

// RGB565 byte layout we expect with JPEG_DEC_RGB_ELEMENT_ORDER_BGR (little endian, hal/color_types.h).
// UNVERIFIED on the device: selfCheck() logs which mode matches the native Y path.
constexpr Rgb565Mode kRgb565Mode = Rgb565Mode::Le;

Tri g_nativeOk[6] = {};  // indexed by Subsampling: does the native gray/YUV output work for it?

SemaphoreHandle_t mutex() {
  static StaticSemaphore_t storage;
  static SemaphoreHandle_t m = xSemaphoreCreateMutexStatic(&storage);
  return m;
}

class Lock {
 public:
  Lock() : ok_(xSemaphoreTake(mutex(), kLockWait) == pdTRUE) {}
  ~Lock() {
    if (ok_) xSemaphoreGive(mutex());
  }
  Lock(const Lock&) = delete;
  Lock& operator=(const Lock&) = delete;
  bool ok() const { return ok_; }

 private:
  bool ok_;
};

const char* fmtName(OutFmt f) {
  switch (f) {
    case OutFmt::Gray:
      return "GRAY";
    case OutFmt::Yuv444:
      return "YUV444";
    case OutFmt::Yuv422:
      return "YUV422";
    case OutFmt::Yuv420:
      return "YUV420";
    case OutFmt::Rgb565:
      return "RGB565";
    default:
      return "auto";
  }
}

// Bytes per pixel as num/den (YUV420 packed = 3/2).
void fmtBpp(OutFmt f, size_t& num, size_t& den) {
  den = 1;
  switch (f) {
    case OutFmt::Gray:
      num = 1;
      break;
    case OutFmt::Yuv444:
      num = 3;
      break;
    case OutFmt::Yuv420:
      num = 3;
      den = 2;
      break;
    default:  // Yuv422, Rgb565
      num = 2;
      break;
  }
}

OutFmt nativeFmt(Subsampling s) {
  switch (s) {
    case Subsampling::Gray:
      return OutFmt::Gray;
    case Subsampling::Yuv444:
      return OutFmt::Yuv444;
    case Subsampling::Yuv422:
      return OutFmt::Yuv422;
    case Subsampling::Yuv420:
      return OutFmt::Yuv420;
    default:
      return OutFmt::Rgb565;
  }
}

void mcuSize(Subsampling s, int& mw, int& mh) {
  mw = (s == Subsampling::Yuv422 || s == Subsampling::Yuv420) ? 16 : 8;
  mh = (s == Subsampling::Yuv420) ? 16 : 8;
}

// ---- tight conversion to 8-bit gray, in place -------------------------------------------------------------
// Safe in place: pixel x of row y is written to y*w + x, which is never after the first source byte of that pixel
// (y*stride + f(x) with stride >= w and f(x) >= x), and all source bytes of a pixel are read before its write.
// S31 note: the RISC-V core has a SIMD/PIE extension (128-bit vector loads, 8/16-bit lane multiplies); the YUV
// gathers and the RGB565 weighting could run 8-16 pixels per instruction. Plain C here, no assembly.

inline uint8_t rgb565ToGray(uint8_t b0, uint8_t b1, Rgb565Mode mode) {
  const uint32_t v = (mode == Rgb565Mode::Be) ? ((uint32_t(b0) << 8) | b1) : ((uint32_t(b1) << 8) | b0);
  uint32_t r = v >> 11, g = (v >> 5) & 63, b = v & 31;
  if (mode == Rgb565Mode::LeSwapRB) std::swap(r, b);
  // gray = 0.299 R8 + 0.587 G8 + 0.114 B8 with R8 = r*255/31 etc., fixed point /65536 (rounded constants).
  // 0.299*255/31*65536 = 161187, 0.587*255/63*65536 = 155710, 0.114*255/31*65536 = 61456; max sum < 256<<16.
  return static_cast<uint8_t>((r * 161187u + g * 155710u + b * 61456u + 32768u) >> 16);
}

void yieldEvery(int y) {
  if ((y & 511) == 511) vTaskDelay(1);
}

void toGray(uint8_t* buf, OutFmt fmt, size_t stride, int w, int h, Rgb565Mode mode) {
  for (int y = 0; y < h; y++) {
    const uint8_t* s = buf + static_cast<size_t>(y) * stride;
    uint8_t* d = buf + static_cast<size_t>(y) * w;
    switch (fmt) {
      case OutFmt::Gray:
        if (d != s) memmove(d, s, w);
        break;
      case OutFmt::Yuv444:  // Y U V
        for (int x = 0; x < w; x++) d[x] = s[3 * x];
        break;
      case OutFmt::Yuv422:  // Y0 V0 Y1 U0
        for (int x = 0; x < w; x++) d[x] = s[2 * x];
        break;
      case OutFmt::Yuv420: {  // per line: U|V Y Y, U|V Y Y ...
        int x = 0;
        for (; x + 1 < w; x += 2) {
          const uint8_t* g = s + 3 * (x >> 1);
          const uint8_t y0 = g[1], y1 = g[2];
          d[x] = y0;
          d[x + 1] = y1;
        }
        if (x < w) d[x] = s[3 * (x >> 1) + 1];
        break;
      }
      case OutFmt::Rgb565:
        for (int x = 0; x < w; x++) {
          const uint8_t b0 = s[2 * x], b1 = s[2 * x + 1];
          d[x] = rgb565ToGray(b0, b1, mode);
        }
        break;
      default:
        break;
    }
    yieldEvery(y);
  }
}

// Find the row stride from the driver's out_size. Returns 0 if no layout fits.
size_t strideFor(const Info& info, OutFmt fmt, uint32_t outSize) {
  size_t num, den;
  fmtBpp(fmt, num, den);
  int mw, mh;
  mcuSize(info.subsampling, mw, mh);
  const size_t cands[3][2] = {{alignUp(info.width, mw), alignUp(info.height, mh)},
                              {alignUp(info.width, 16), alignUp(info.height, 16)},
                              {info.width, info.height}};
  for (const auto& c : cands) {
    if (c[0] * c[1] * num / den == outSize) return c[0] * num / den;
  }
  // Unknown padding: assume MCU-aligned height and derive the stride.
  const size_t ph = alignUp(info.height, mh);
  if (ph && outSize % ph == 0) {
    const size_t stride = outSize / ph;
    if (stride * den / num >= info.width) return stride;
  }
  return 0;
}

jpeg_dec_output_format_t driverFmt(OutFmt f) {
  switch (f) {
    case OutFmt::Gray:
      return JPEG_DECODE_OUT_FORMAT_GRAY;
    case OutFmt::Yuv444:
      return JPEG_DECODE_OUT_FORMAT_YUV444;
    case OutFmt::Yuv422:
      return JPEG_DECODE_OUT_FORMAT_YUV422;
    case OutFmt::Yuv420:
      return JPEG_DECODE_OUT_FORMAT_YUV420;
    default:
      return JPEG_DECODE_OUT_FORMAT_RGB565;
  }
}

uint8_t* allocDriverMem(size_t size, bool output, size_t* allocated) {
  jpeg_decode_memory_alloc_cfg_t cfg = {};
  cfg.buffer_direction = output ? JPEG_DEC_ALLOC_OUTPUT_BUFFER : JPEG_DEC_ALLOC_INPUT_BUFFER;
  size_t got = 0;
  void* p = jpeg_alloc_decoder_mem(size, &cfg, &got);
  if (allocated) *allocated = p ? got : 0;
  return static_cast<uint8_t*>(p);
}

struct RawResult {
  OutFmt fmt{OutFmt::Auto};
  size_t stride{0};
};

// Hardware step (lock held). `in` must come from jpeg_alloc_decoder_mem(INPUT). Engine is created and deleted here.
bool runHw(const uint8_t* in, size_t len, const Info& info, uint8_t* buf, size_t bufSize, OutFmt forced,
           RawResult& rr, Timing& t) {
  const size_t internalBefore = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
  if (internalBefore < kMinInternalFree) {
    LOG_INF(TAG, "low internal heap (%u B): software decode", (unsigned)internalBefore);
    return false;
  }

  int64_t t0 = esp_timer_get_time();
  jpeg_decode_engine_cfg_t ecfg = {};
  ecfg.intr_priority = 0;
  ecfg.timeout_ms = kTimeoutMs;
  jpeg_decoder_handle_t eng = nullptr;
  esp_err_t err = jpeg_new_decoder_engine(&ecfg, &eng);
  t.engineUs += esp_timer_get_time() - t0;
  if (err != ESP_OK || !eng) {
    if (++g_engineFailures >= kMaxEngineFailures) {
      g_enabled = false;
      LOG_ERR(TAG, "engine create failed %d times: hardware JPEG disabled", (int)g_engineFailures);
    }
    LOG_ERR(TAG, "jpeg_new_decoder_engine failed: %s", esp_err_to_name(err));
    return false;
  }
  g_engineFailures = 0;
  LOG_DBG(TAG, "engine: %d B internal RAM", (int)(internalBefore - heap_caps_get_free_size(MALLOC_CAP_INTERNAL)));

  const size_t idx = static_cast<size_t>(info.subsampling);
  const OutFmt native = nativeFmt(info.subsampling);
  OutFmt order[2];
  int n = 0;
  if (forced != OutFmt::Auto) {
    order[n++] = forced;
  } else {
    if (native != OutFmt::Rgb565 && g_nativeOk[idx] != Tri::No) order[n++] = native;
    order[n++] = OutFmt::Rgb565;
  }

  bool ok = false;
  bool nativeFailed = false;
  for (int i = 0; i < n && !ok; i++) {
    jpeg_decode_cfg_t dcfg = {};
    dcfg.output_format = driverFmt(order[i]);
    dcfg.rgb_order = JPEG_DEC_RGB_ELEMENT_ORDER_BGR;
    dcfg.conv_std = JPEG_YUV_RGB_CONV_STD_BT601;
    uint32_t outSize = 0;
    t0 = esp_timer_get_time();
    err = jpeg_decoder_process(eng, &dcfg, in, static_cast<uint32_t>(len), buf, static_cast<uint32_t>(bufSize),
                               &outSize);
    t.decodeUs += esp_timer_get_time() - t0;
    if (err != ESP_OK) {
      LOG_INF(TAG, "hw decode %s failed: %s", fmtName(order[i]), esp_err_to_name(err));
      if (order[i] == native && native != OutFmt::Rgb565) nativeFailed = true;
      if (err == ESP_ERR_TIMEOUT) break;  // corrupt stream or stuck engine: do not try again
      continue;
    }
    const size_t stride = strideFor(info, order[i], outSize);
    if (!stride) {
      LOG_ERR(TAG, "unknown output layout: %s %ux%u out_size=%u", fmtName(order[i]), info.width, info.height,
              (unsigned)outSize);
      break;
    }
    if (order[i] == native && native != OutFmt::Rgb565) g_nativeOk[idx] = Tri::Yes;
    // Native refused but RGB565 worked on the same stream: the combination is unsupported, stop trying it.
    if (order[i] == OutFmt::Rgb565 && nativeFailed && g_nativeOk[idx] == Tri::Unknown) {
      g_nativeOk[idx] = Tri::No;
      LOG_INF(TAG, "native %s output not supported for %s: using RGB565", fmtName(native),
              subsamplingName(info.subsampling));
    }
    rr.fmt = order[i];
    rr.stride = stride;
    ok = true;
  }

  t0 = esp_timer_get_time();
  jpeg_del_decoder_engine(eng);
  t.engineUs += esp_timer_get_time() - t0;
  return ok;
}

// Common pre-checks (lock held). Returns false with a log line if the picture should go to software.
bool checkFits(const Info& info, size_t extraPsram, bool needOutput = true) {
  if (!info.hardwareCapable) {
    LOG_DBG(TAG, "not for hardware: %s", info.reason);
    return false;
  }
  const size_t need = (needOutput ? worstOutBytes(info) : 0) + extraPsram + kPsramMargin;
  const size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM);
  if (largest < need) {
    LOG_INF(TAG, "PSRAM too fragmented/full (largest %u B, need %u B): software decode", (unsigned)largest,
            (unsigned)need);
    return false;
  }
  return true;
}

// Decode from a driver input buffer into a driver output buffer, then convert to tight gray (lock held).
bool decodeAligned(const uint8_t* in, size_t len, const Info& info, uint8_t* buf, size_t bufSize, Timing& t) {
  RawResult rr;
  if (!runHw(in, len, info, buf, bufSize, OutFmt::Auto, rr, t)) return false;
  const int64_t t0 = esp_timer_get_time();
  toGray(buf, rr.fmt, rr.stride, info.width, info.height, kRgb565Mode);
  t.convertUs += esp_timer_get_time() - t0;
  LOG_DBG(TAG, "%ux%u %s via %s: probe %lld us, alloc %lld us, engine %lld us, hw %lld us, gray %lld us", info.width,
          info.height, subsamplingName(info.subsampling), fmtName(rr.fmt), (long long)t.probeUs, (long long)t.allocUs,
          (long long)t.engineUs, (long long)t.decodeUs, (long long)t.convertUs);
  return true;
}

#endif  // HWJPEG_HAS_CODEC

}  // namespace

// ---- GrayImage -----------------------------------------------------------------------------------------------

GrayImage::GrayImage(GrayImage&& o) noexcept : pixels(o.pixels), width(o.width), height(o.height) {
  o.pixels = nullptr;
  o.width = o.height = 0;
}

GrayImage& GrayImage::operator=(GrayImage&& o) noexcept {
  if (this != &o) {
    release();
    pixels = o.pixels;
    width = o.width;
    height = o.height;
    o.pixels = nullptr;
    o.width = o.height = 0;
  }
  return *this;
}

void GrayImage::release() {
  freeBuffer(pixels);
  pixels = nullptr;
  width = height = 0;
}

// ---- public API ----------------------------------------------------------------------------------------------

bool available() { return HWJPEG_HAS_CODEC && g_enabled; }

void setEnabled(bool enabled) {
  g_enabled = enabled;
  if (enabled) g_engineFailures = 0;
}

bool probe(const uint8_t* d, size_t len, Info& out) { return probeImpl(d, len, out, true); }

namespace {

// driverCheck=false: header only, without jpeg_decoder_get_info (used on a partial read of the file).
bool probeImpl(const uint8_t* d, size_t len, Info& out, bool driverCheck) {
  const int64_t t0 = esp_timer_get_time();
  out = Info{};
  if (!d || len < 4 || d[0] != 0xFF || d[1] != 0xD8) {
    out.reason = "not a JPEG";
    return false;
  }
  int adobeTransform = -1;
  uint8_t hv[4] = {};
  bool sofFound = false;
  size_t pos = 2;
  while (pos + 4 <= len) {
    if (d[pos] != 0xFF) {
      out.reason = "bad marker";
      return false;
    }
    const uint8_t m = d[pos + 1];
    if (m == 0xFF) {  // fill byte
      pos++;
      continue;
    }
    pos += 2;
    if (m == 0x01 || m == 0xD8 || (m >= 0xD0 && m <= 0xD7)) continue;  // no length field
    if (m == 0xD9) break;
    const size_t segLen = (static_cast<size_t>(d[pos]) << 8) | d[pos + 1];
    if (segLen < 2 || pos + segLen > len) {
      out.reason = "truncated header";
      return false;
    }
    const uint8_t* seg = d + pos + 2;
    const size_t n = segLen - 2;
    const bool isSof = m >= 0xC0 && m <= 0xCF && m != 0xC4 && m != 0xC8 && m != 0xCC;
    if (isSof && !sofFound) {
      if (n < 6) {
        out.reason = "short SOF";
        return false;
      }
      sofFound = true;
      out.sofMarker = m;
      out.precision = seg[0];
      out.height = static_cast<uint16_t>((seg[1] << 8) | seg[2]);
      out.width = static_cast<uint16_t>((seg[3] << 8) | seg[4]);
      out.components = seg[5];
      if (n < 6u + 3u * out.components) {
        out.reason = "short SOF";
        return false;
      }
      for (int c = 0; c < out.components && c < 4; c++) hv[c] = seg[6 + 3 * c + 1];
    } else if (m == 0xEE && n >= 12 && memcmp(seg, "Adobe", 5) == 0) {
      adobeTransform = seg[11];
    } else if (m == 0xDA) {
      break;  // start of scan: header done
    }
    pos += segLen;
  }
  if (!sofFound) {
    out.reason = "no SOF";
    return false;
  }

  out.progressive = (out.sofMarker == 0xC2 || out.sofMarker == 0xC6 || out.sofMarker == 0xCA ||
                     out.sofMarker == 0xCE);
  out.adobeCmykOrYcck = out.components == 4;
  if (out.components == 1) {
    // Gray: require 1x1 factors (other factors are legal but rare; keep them on the software path).
    out.subsampling = (hv[0] == 0x11) ? Subsampling::Gray : Subsampling::Other;
  } else if (out.components == 3) {
    if (hv[1] != 0x11 || hv[2] != 0x11) {
      out.subsampling = Subsampling::Other;
    } else if (hv[0] == 0x11) {
      out.subsampling = Subsampling::Yuv444;
    } else if (hv[0] == 0x21) {
      out.subsampling = Subsampling::Yuv422;
    } else if (hv[0] == 0x22) {
      out.subsampling = Subsampling::Yuv420;
    } else {
      out.subsampling = Subsampling::Other;  // 4:4:0, 4:1:1, ...
    }
  } else {
    out.subsampling = Subsampling::Other;
  }

  // Decide hardware capability; first reason wins.
  if (!HWJPEG_HAS_CODEC) {
    out.reason = "no JPEG codec on this chip";
  } else if (out.sofMarker != 0xC0) {
    out.reason = out.progressive ? "progressive" : "not baseline (SOF0)";
  } else if (out.precision != 8) {
    out.reason = "not 8-bit";
  } else if (out.adobeCmykOrYcck) {
    out.reason = "CMYK/YCCK";
  } else if (out.components == 3 && adobeTransform == 0) {
    out.reason = "Adobe RGB (no YCbCr)";
  } else if (out.subsampling == Subsampling::Other) {
    out.reason = "unsupported subsampling";
  } else if (out.width == 0 || out.height == 0 || out.width > kMaxDim || out.height > kMaxDim) {
    out.reason = "bad or too large size";
  } else if (worstOutBytes(out) > kMaxOutBytes) {
    out.reason = "output buffer too large";
  } else {
    out.hardwareCapable = true;
  }

#if HWJPEG_HAS_CODEC
  // Cross-check with the driver's own parser (no hardware). Only for SOF0 files, to avoid its error logs.
  if (driverCheck && out.hardwareCapable) {
    jpeg_decode_picture_info_t pi = {};
    const uint32_t l = len > UINT32_MAX ? UINT32_MAX : static_cast<uint32_t>(len);
    if (jpeg_decoder_get_info(d, l, &pi) != ESP_OK || pi.width != out.width || pi.height != out.height) {
      out.hardwareCapable = false;
      out.reason = kReasonDriver;
    }
  }
#else
  (void)driverCheck;
#endif
  [[maybe_unused]] const int64_t us = esp_timer_get_time() - t0;
  LOG_DBG(TAG, "probe %ux%u sof=%02X comps=%u %s: %s (%lld us)", out.width, out.height, out.sofMarker,
          out.components, subsamplingName(out.subsampling), out.hardwareCapable ? "hardware" : out.reason,
          (long long)us);
  return true;
}

}  // namespace

size_t outputBufferSize(const Info& info) { return worstOutBytes(info); }

uint8_t* allocOutputBuffer(size_t size, size_t* allocatedSize) {
#if HWJPEG_HAS_CODEC
  return allocDriverMem(size, true, allocatedSize);
#else
  (void)size;
  if (allocatedSize) *allocatedSize = 0;
  return nullptr;
#endif
}

void freeBuffer(void* p) {
  // jpeg_alloc_decoder_mem returns heap_caps memory; free() releases it.
  if (p) free(p);
}

bool decodeToGrayInto(const uint8_t* data, size_t len, uint8_t* buf, size_t bufSize, int& width, int& height,
                      Timing* timing) {
  width = height = 0;
#if HWJPEG_HAS_CODEC
  if (!available() || !data || !buf) return false;
  Timing t;
  Info info;
  int64_t t0 = esp_timer_get_time();
  const bool parsed = probe(data, len, info);
  t.probeUs = esp_timer_get_time() - t0;
  if (!parsed) return false;
  if (bufSize < worstOutBytes(info)) {
    LOG_ERR(TAG, "caller buffer too small (%u < %u)", (unsigned)bufSize, (unsigned)worstOutBytes(info));
    return false;
  }
  Lock lock;
  if (!lock.ok()) {
    LOG_INF(TAG, "codec busy: software decode");
    return false;
  }
  if (!checkFits(info, len, false)) return false;  // output buffer is the caller's
  t0 = esp_timer_get_time();
  uint8_t* in = allocDriverMem(len, false, nullptr);
  if (!in) return false;
  memcpy(in, data, len);
  t.allocUs = esp_timer_get_time() - t0;
  const bool ok = decodeAligned(in, len, info, buf, bufSize, t);
  freeBuffer(in);
  if (timing) *timing = t;
  if (!ok) return false;
  width = info.width;
  height = info.height;
  return true;
#else
  (void)data, (void)len, (void)buf, (void)bufSize, (void)timing;
  return false;
#endif
}

bool decodeToGray(const uint8_t* data, size_t len, GrayImage& out, Timing* timing) {
  out.release();
#if HWJPEG_HAS_CODEC
  if (!available() || !data) return false;
  Timing t;
  Info info;
  int64_t t0 = esp_timer_get_time();
  const bool parsed = probe(data, len, info);
  t.probeUs = esp_timer_get_time() - t0;
  if (!parsed) return false;
  Lock lock;
  if (!lock.ok()) {
    LOG_INF(TAG, "codec busy: software decode");
    return false;
  }
  if (!checkFits(info, len)) return false;
  t0 = esp_timer_get_time();
  uint8_t* in = allocDriverMem(len, false, nullptr);
  size_t outCap = 0;
  uint8_t* buf = in ? allocDriverMem(worstOutBytes(info), true, &outCap) : nullptr;
  if (!in || !buf) {
    LOG_INF(TAG, "PSRAM alloc failed: software decode");
    freeBuffer(in);
    freeBuffer(buf);
    return false;
  }
  memcpy(in, data, len);
  t.allocUs = esp_timer_get_time() - t0;
  const bool ok = decodeAligned(in, len, info, buf, outCap, t);
  freeBuffer(in);
  if (timing) *timing = t;
  if (!ok) {
    freeBuffer(buf);
    return false;
  }
  out.pixels = buf;
  out.width = info.width;
  out.height = info.height;
  return true;
#else
  (void)data, (void)len, (void)timing;
  return false;
#endif
}

bool decodeFileToGray(HalFile& file, GrayImage& out, Timing* timing, size_t maxFileBytes) {
  out.release();
#if HWJPEG_HAS_CODEC
  if (!available() || !file) return false;
  const size_t len = file.size();
  if (len < 4 || len > maxFileBytes) {
    LOG_DBG(TAG, "file size %u outside hardware path", (unsigned)len);
    return false;
  }
  Lock lock;
  if (!lock.ok()) {
    LOG_INF(TAG, "codec busy: software decode");
    return false;
  }
  if (heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM) < len + kPsramMargin) return false;
  Timing t;
  int64_t t0 = esp_timer_get_time();
  uint8_t* in = allocDriverMem(len, false, nullptr);
  if (!in) return false;
  bool readOk = file.seek(0);
  bool headerRejected = false;
  bool peeked = false;
  for (size_t got = 0, chunks = 0; readOk && got < len; chunks++) {
    const size_t want = (len - got) < kHeaderPeekBytes ? (len - got) : kHeaderPeekBytes;
    const int r = file.read(in + got, want);
    if (r <= 0) {
      readOk = false;
      break;
    }
    got += static_cast<size_t>(r);
    if (!peeked && (got >= kHeaderPeekBytes || got == len)) {
      // Header-only look at the first chunk: progressive / CMYK / odd subsampling go to software without reading
      // the rest of the file. A header that does not fit in the chunk is decided after the full read.
      peeked = true;
      Info early;
      if (probeImpl(in, got, early, false) && !early.hardwareCapable) {
        LOG_DBG(TAG, "not for hardware: %s", early.reason);
        headerRejected = true;
        break;
      }
    }
    if ((chunks & 3) == 3) vTaskDelay(1);
  }
  file.seek(0);  // the software fallback expects to start from the beginning
  t.allocUs = esp_timer_get_time() - t0;
  if (headerRejected) {
    freeBuffer(in);
    return false;
  }
  if (!readOk) {
    LOG_ERR(TAG, "file read failed");
    freeBuffer(in);
    return false;
  }
  Info info;
  t0 = esp_timer_get_time();
  const bool parsed = probe(in, len, info);
  t.probeUs = esp_timer_get_time() - t0;
  if (!parsed || !checkFits(info, 0)) {
    freeBuffer(in);
    return false;
  }
  t0 = esp_timer_get_time();
  size_t outCap = 0;
  uint8_t* buf = allocDriverMem(worstOutBytes(info), true, &outCap);
  t.allocUs += esp_timer_get_time() - t0;
  if (!buf) {
    LOG_INF(TAG, "PSRAM alloc failed: software decode");
    freeBuffer(in);
    return false;
  }
  const bool ok = decodeAligned(in, len, info, buf, outCap, t);
  freeBuffer(in);
  if (timing) *timing = t;
  if (!ok) {
    freeBuffer(buf);
    return false;
  }
  out.pixels = buf;
  out.width = info.width;
  out.height = info.height;
  return true;
#else
  (void)file, (void)timing, (void)maxFileBytes;
  return false;
#endif
}

bool selfCheck(const uint8_t* data, size_t len) {
  LOG_INF(TAG, "selfCheck: codec=%d enabled=%d len=%u internal=%u psramLargest=%u", (int)HWJPEG_HAS_CODEC,
          (int)g_enabled, (unsigned)len, (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
          (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
  Info info;
  if (!probe(data, len, info)) {
    LOG_INF(TAG, "selfCheck: probe failed (%s)", info.reason);
    return false;
  }
  LOG_INF(TAG, "selfCheck: %ux%u comps=%u sof=%02X %s progressive=%d capable=%d (%s)", info.width, info.height,
          info.components, info.sofMarker, subsamplingName(info.subsampling), (int)info.progressive,
          (int)info.hardwareCapable, info.hardwareCapable ? "ok" : info.reason);

  GrayImage img;
  Timing t;
  const int64_t t0 = esp_timer_get_time();
  if (!decodeToGray(data, len, img, &t)) {
    LOG_INF(TAG, "selfCheck: hardware decode FAILED (caller would fall back to JPEGDEC)");
    return false;
  }
  const int64_t total = esp_timer_get_time() - t0;
  uint32_t hash = 2166136261u, sum = 0;
  uint8_t lo = 255, hi = 0;
  const size_t px = static_cast<size_t>(img.width) * img.height;
  for (size_t i = 0; i < px; i++) {
    const uint8_t v = img.pixels[i];
    hash = (hash ^ v) * 16777619u;
    sum += v;
    if (v < lo) lo = v;
    if (v > hi) hi = v;
  }
  LOG_INF(TAG, "selfCheck: OK %dx%d total %lld us (hw %lld, gray %lld) fnv=%08lx min=%u max=%u mean=%u", img.width,
          img.height, (long long)total, (long long)t.decodeUs, (long long)t.convertUs, (unsigned long)hash, lo, hi,
          (unsigned)(px ? sum / px : 0));

#if HWJPEG_HAS_CODEC
  // Layout check: decode once more as raw RGB565 and compare its gray (3 byte orders) with the result above.
  if (info.components == 3 && g_nativeOk[static_cast<size_t>(info.subsampling)] == Tri::Yes) {
    Lock lock;
    if (!lock.ok()) return true;
    size_t cap = 0;
    uint8_t* in = allocDriverMem(len, false, nullptr);
    uint8_t* raw = in ? allocDriverMem(worstOutBytes(info), true, &cap) : nullptr;
    RawResult rr;
    Timing t2;
    if (in && raw) {
      memcpy(in, data, len);
      if (runHw(in, len, info, raw, cap, OutFmt::Rgb565, rr, t2)) {
        const Rgb565Mode modes[3] = {Rgb565Mode::Le, Rgb565Mode::LeSwapRB, Rgb565Mode::Be};
        const char* names[3] = {"LE", "LE-swapRB", "BE"};
        for (int m = 0; m < 3; m++) {
          uint64_t diff = 0;
          for (int y = 0; y < img.height; y++) {
            const uint8_t* s = raw + static_cast<size_t>(y) * rr.stride;
            const uint8_t* g = img.row(y);
            for (int x = 0; x < img.width; x++) {
              const int v = rgb565ToGray(s[2 * x], s[2 * x + 1], modes[m]);
              diff += static_cast<uint64_t>(v > g[x] ? v - g[x] : g[x] - v);
            }
          }
          LOG_INF(TAG, "selfCheck: RGB565 %s vs native Y: mean abs diff x100 = %u%s", names[m],
                  (unsigned)(px ? diff * 100 / px : 0), modes[m] == kRgb565Mode ? " (current)" : "");
        }
        LOG_INF(TAG, "selfCheck: RGB565 hw %lld us", (long long)t2.decodeUs);
      }
    }
    freeBuffer(in);
    freeBuffer(raw);
  }
#endif
  return true;
}

}  // namespace HwJpeg

# HwJpeg: ESP32-S31 hardware JPEG decode with JPEGDEC fallback

Status: written against the headers of the prebuilt S31 libs (IDF 6.1). Not compiled, not tested on a device.

## Driver API used (esp_driver_jpeg, `driver/jpeg_decode.h`)
- `jpeg_decoder_get_info()`: header parse only (cross-check in `probe()`, only for SOF0 files).
- `jpeg_new_decoder_engine()` / `jpeg_del_decoder_engine()`: created and deleted around every decode,
  so no internal RAM is held while idle. `timeout_ms = 3000`, `intr_priority = 0`, `allow_pd = 0`.
- `jpeg_alloc_decoder_mem()` for the input copy (`JPEG_DEC_ALLOC_INPUT_BUFFER`) and the output
  (`JPEG_DEC_ALLOC_OUTPUT_BUFFER`): cache/DMA2D aligned PSRAM. Freed with `free()`.
- `jpeg_decoder_process()` with `JPEG_DECODE_OUT_FORMAT_GRAY/YUV444/YUV422/YUV420/RGB565`.

## Output format choice (cheapest that gives luma)
| JPEG     | first try (bytes/px)       | gray extraction          | fallback |
|----------|----------------------------|--------------------------|----------|
| gray     | GRAY (1)                   | none / row compaction    | RGB565   |
| 4:2:0    | YUV420 `OUYY_EVYY` (1.5)   | bytes 3k+1, 3k+2         | RGB565   |
| 4:2:2    | YUV422 `YVYU` (2)          | even bytes               | RGB565   |
| 4:4:4    | YUV444 (3)                 | bytes 3k                 | RGB565   |

Y from YUV is exact JPEG luma (what JPEGDEC `EIGHT_BIT_GRAYSCALE` gives). If the driver refuses a
native combination and RGB565 then works on the same file, the refusal is remembered until reboot.
Conversion runs in place in the output buffer: result is `width*height` bytes, stride = width.

## Limits
Baseline (SOF0) 8-bit only; 1 or 3 components; Cb/Cr 1x1 with Y 1x1, 2x1 or 2x2; gray needs 1x1.
Progressive, SOF1+, CMYK/YCCK, Adobe RGB, 4:4:0/4:1:1 -> software. Max 8192 px per side and a
12 MB worst-case output buffer. Needs >= 24 KB internal heap and PSRAM for input + output + 512 KB.

## Integration into lib/JpegToBmpConverter
The module lives in `lib/HwJpeg/src/` (a `lib/` library cannot include `src/util/`); PlatformIO's LDF
finds it from the `#include <HwJpeg.h>` in `lib/JpegToBmpConverter`. Wired in `jpegFileToBmpStreamInternal`
(compile switch `JPEG_USE_HW`, default 1), before the JPEGDEC code, roughly as follows:

```cpp
HwJpeg::GrayImage img;
if (HwJpeg::available() && HwJpeg::decodeFileToGray(jpegFile, img)) {
  int outW, outH;  // same size rules as the software path
  if (targetWidth <= 0 || targetHeight <= 0) { outW = img.width; outH = img.height; }
  else if (!calculateBmpOutputSize(img.width, img.height, targetWidth, targetHeight, crop, outW, outH)) return false;
  BmpStreamWriter output; GrayRowScaler scaler;
  if (output.begin(bmpOut, outW, outH, oneBit, originalThresholds, gray8) && scaler.begin(img.width, img.height, output)) {
    bool ok = true;
    for (int y = 0; y < img.height && ok; y++) ok = scaler.writeRow(img.row(y), y);
    if (ok) return true;
  }
  // BMP stream already partly written: return false here (do not fall back into the same Print).
  return false;
}
// otherwise: existing JPEGDEC code unchanged (decodeFileToGray seeks the file back to 0)
```
The 1-bit / 2-bit / gray8 dithering stays inside BmpStreamWriter; GrayRowScaler does the same
box downscaling as the software path. Keep `MAX_IMAGE_WIDTH/HEIGHT` for JPEGDEC only.
CoverCache decodes the same file twice (1-bit, then gray8); a later helper can decode once and
feed two writers from one `GrayImage`.

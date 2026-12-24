#include "WebImage.h"

#include <Arduino.h>
#include <Bitmap.h>
#include <GfxRenderer.h>
#include <GifToBmpConverter.h>
#include <HalStorage.h>
#include <JpegToBmpConverter.h>
#include <Logging.h>
#include <PngToBmpConverter.h>
#include <esp_heap_caps.h>

#include <algorithm>
#include <cstring>
#include <vector>

#include "ProxyClient.h"
#include "WebPageProbe.h"
#include "WebProxy.h"
#include "network/HttpDownloader.h"

namespace WL = WebImageLogic;

namespace {
constexpr const char* TAG = "WIMG";
constexpr size_t MAX_HELPER_BYTES = 2 * 1024 * 1024;  // a dithered PNG is larger than the photo it came from

bool aborted(const std::function<bool()>& f) { return f && f(); }

size_t internalFree() { return heap_caps_get_free_size(MALLOC_CAP_INTERNAL); }

bool ensureCacheDir() {
  if (Storage.exists(WL::CACHE_DIR)) return true;
  return Storage.mkdir(WL::CACHE_DIR);  // creates /.crosspoint too (recursive)
}

// Size of a cached BMP from its header (no pixel data is read).
bool bmpSize(const std::string& path, int& w, int& h) {
  HalFile f;
  if (!Storage.openFileForRead(TAG, path, f)) return false;
  Bitmap bitmap(f);
  if (bitmap.parseHeaders() != BmpReaderError::Ok) return false;
  w = bitmap.getWidth();
  h = bitmap.getHeight();
  f.close();
  return w > 0 && h > 0;
}

void markBad(const std::string& url) {
  HalFile f;
  if (Storage.openFileForWrite(TAG, WL::badPath(url), f)) {
    f.write(reinterpret_cast<const uint8_t*>("x"), 1);
    f.close();
  }
}

// Address without its query, for the log.
std::string logName(const std::string& url) { return url.substr(0, url.find_first_of("?#")); }

// A paired helper is stored and may be asked for this address.
bool helperFor(const std::string& url) {
  if (WebPageProbe::isPrivateUrl(url)) return false;
  for (int i = 0; i < WebProxy::helperCount(); i++)
    if (!WebProxy::helperName(i).empty()) return true;
  return false;
}

// The picture through a helper (it reads WebP and AVIF too) into `raw`. False on any failure.
bool downloadViaHelper(const std::string& url, const std::string& raw, const int width,
                       const std::function<bool()>& shouldAbort) {
  Storage.remove(raw.c_str());
  HalFile out;
  if (!Storage.openFileForWrite(TAG, raw, out)) return false;
  const uint32_t start = millis();
  size_t total = 0;
  std::string err;
  const ProxyClient::Status st = ProxyClient::fetchImage(
      url, width, shouldAbort,
      [&](const uint8_t* d, size_t n) {
        if (total + n > MAX_HELPER_BYTES || out.write(d, n) != n) return false;
        total += n;
        return true;
      },
      err);
  out.close();
  if (st == ProxyClient::Status::Ok && total > 0) {
    LOG_INF(TAG, "helper: %u B in %lu ms: %s", (unsigned)total, (unsigned long)(millis() - start),
            logName(url).c_str());
    return true;
  }
  LOG_INF(TAG, "helper failed (%d %s)", static_cast<int>(st), err.c_str());
  Storage.remove(raw.c_str());
  return false;
}

// Download the original to `raw`. Returns false with `err` set. Retries a failed connection for up to 75 s
// (the same style as the page load: the first minute after a Wi-Fi join is unreliable on some networks),
// but not an HTTP answer: a 4xx/5xx means the picture is not there.
bool download(const std::string& url, const std::string& raw, const int maxTries,
              const std::function<bool()>& shouldAbort, std::string& err) {
  const bool https = url.rfind("https://", 0) == 0;
  const uint32_t start = millis();
  int tries = 0;
  for (;;) {
    if (aborted(shouldAbort)) {
      err = "cancelled";
      return false;
    }
    if (https && (internalFree() < HttpDownloader::MIN_TLS_FREE_HEAP ||
                  heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) < HttpDownloader::MIN_TLS_MAX_ALLOC)) {
      LOG_ERR(TAG, "heap too low for https: free=%u", (unsigned)internalFree());
      err = "memory";
      return false;
    }
    Storage.remove(raw.c_str());
    HalFile out;
    if (!Storage.openFileForWrite(TAG, raw, out)) {
      err = "SD write failed";
      return false;
    }
    size_t total = 0;
    bool tooBig = false, writeFail = false;
    int status = 0;
    bool complete = false;
    HttpDownloader::FetchOptions opt;
    opt.statusOut = &status;
    opt.completeOut = &complete;  // a cut-off picture is a failed try
    opt.shouldAbort = shouldAbort;
    opt.timeoutMs = 12000;
    opt.accept = "image/jpeg,image/png,image/gif;q=0.9,*/*;q=0.1";  // no WebP/AVIF: servers often honour this
    const bool ok = HttpDownloader::fetchUrl(
        url,
        [&](const uint8_t* d, size_t n) {
          if (total + n > WL::MAX_DOWNLOAD_BYTES) {
            tooBig = true;
            return false;
          }
          if (out.write(d, n) != n) {
            writeFail = true;
            return false;
          }
          total += n;
          return true;
        },
        opt);
    out.close();
    if (ok && complete && total > 0 && !tooBig && !writeFail) {
      LOG_INF(TAG, "downloaded %u B in %lu ms: %s", (unsigned)total, (unsigned long)(millis() - start),
              logName(url).c_str());
      return true;
    }
    Storage.remove(raw.c_str());
    if (aborted(shouldAbort)) {
      err = "cancelled";
      return false;
    }
    if (tooBig) {
      err = "image larger than 400 KB";
      return false;
    }
    if (writeFail) {
      err = "SD write failed";
      return false;
    }
    if (status >= 400) {
      err = "HTTP " + std::to_string(status);
      return false;
    }
    if (++tries >= maxTries || millis() - start >= 75000) {
      err = "download failed";
      return false;
    }
    LOG_INF(TAG, "download failed (status %d), retry %d", status, tries);
  }
}

// Proxy path: GET /v1/img returns the finished 1-bit BMP; it is streamed to the same temp file the decoder would
// write, then renamed to the cache path. False on any failure (the caller falls back to the direct path).
bool fetchViaProxy(const std::string& url, const int maxW, const int maxH, WebImage::Prepared& out,
                   const std::function<bool()>& shouldAbort) {
  const std::string finalPath = WL::bmpPath(url, maxW, maxH);
  const std::string tmpPath = finalPath + ".tmp";
  const int w = std::max(1, std::min(maxW, 2048));
  const int h = std::max(1, std::min(maxH, WL::MAX_INLINE_HEIGHT * 2));
  const std::string path = "/v1/img?url=" + WebProxy::urlEncode(url) + "&w=" + std::to_string(w) +
                           "&h=" + std::to_string(h) + "&bpp=1";
  Storage.remove(tmpPath.c_str());
  HalFile dst;
  if (!Storage.openFileForWrite(TAG, tmpPath, dst)) return false;
  const uint32_t t0 = millis();
  size_t total = 0;
  bool writeFail = false;
  int status = 0;
  const bool answered = WebProxy::requestStream(
      path, shouldAbort, 30000,
      [&](const uint8_t* d, size_t n) {
        if (total + n > 4u * 1024 * 1024) return false;
        if (dst.write(d, n) != n) {
          writeFail = true;
          return false;
        }
        total += n;
        return true;
      },
      status);
  dst.flush();
  dst.close();
  if (!answered || status != 200 || writeFail || total < 62) {
    LOG_INF(TAG, "proxy img failed: answered=%d status=%d bytes=%u writeFail=%d after %lu ms: direct", (int)answered,
            status, (unsigned)total, (int)writeFail, (unsigned long)(millis() - t0));
    if (!answered && status == 0 && !aborted(shouldAbort)) WebProxy::markDown();
    Storage.remove(tmpPath.c_str());
    return false;
  }
  int bw = 0, bh = 0;
  if (!bmpSize(tmpPath, bw, bh) || !Storage.replaceFile(tmpPath.c_str(), finalPath.c_str())) {
    LOG_INF(TAG, "proxy img: bad BMP (%u B): direct", (unsigned)total);
    Storage.remove(tmpPath.c_str());
    return false;
  }
  LOG_INF(TAG, "proxy img %dx%d, %u B in %lu ms: %s", bw, bh, (unsigned)total, (unsigned long)(millis() - t0),
          logName(url).c_str());
  out.path = finalPath;
  out.width = bw;
  out.height = bh;
  WebImage::pruneCache();
  return true;
}

bool convert(WL::Format fmt, HalFile& in, HalFile& out, int tw, int th) {
  switch (fmt) {
    case WL::Format::Jpeg:
      return JpegToBmpConverter::jpegFileTo1BitBmpStreamWithSize(in, out, tw, th);
    case WL::Format::Png:
      return PngToBmpConverter::pngFileTo1BitBmpStreamWithSize(in, out, tw, th);
    case WL::Format::Gif:
      return GifToBmpConverter::gifFileTo1BitBmpStreamWithSize(in, out, tw, th);
    default:
      return false;
  }
}

// Turns the downloaded file into the cached BMP and removes it. original: the file is the picture of the site itself,
// so a file that cannot be used is remembered and not fetched again.
bool decodeRaw(const std::string& url, const std::string& raw, const int maxW, const int maxH, const bool original,
               WebImage::Prepared& out) {
  // what is it, and how big
  WL::Format fmt = WL::Format::Unknown;
  int sw = 0, sh = 0;
  {
    HalFile in;
    if (!Storage.openFileForRead(TAG, raw, in)) {
      out.error = "SD read failed";
      return false;
    }
    uint8_t head[16];
    const int n = in.read(head, sizeof(head));
    fmt = WL::sniffFormat(head, n > 0 ? static_cast<size_t>(n) : 0);
    const bool sized = fmt != WL::Format::Unknown && WL::readImageSize(fmt, [&](size_t off, uint8_t* buf, size_t len) {
      return in.seek(off) && in.read(buf, len) == static_cast<int>(len);
    }, sw, sh);
    in.close();
    if (!sized) {
      Storage.remove(raw.c_str());
      if (original) markBad(url);
      out.error = fmt == WL::Format::Unknown ? "unsupported image type" : "unreadable image";
      return false;
    }
  }
  if (sw < WL::MIN_IMAGE_PX || sh < WL::MIN_IMAGE_PX) {
    Storage.remove(raw.c_str());
    if (original) markBad(url);
    out.error = "image too small";
    return false;
  }
  if (sw > WL::MAX_SRC_WIDTH || sh > WL::MAX_SRC_HEIGHT) {
    Storage.remove(raw.c_str());
    if (original) markBad(url);
    out.error = "image too large (max 2048x3072)";
    return false;
  }
  int tw = 0, th = 0;
  if (!WL::computeTarget(sw, sh, maxW, std::min(maxH, WL::MAX_INLINE_HEIGHT * 2), tw, th)) {
    Storage.remove(raw.c_str());
    out.error = "bad size";
    return false;
  }

  // decode to a temporary BMP, then rename: a half written file is never taken for a cached picture
  const std::string finalPath = WL::bmpPath(url, maxW, maxH);
  const std::string tmpPath = finalPath + ".tmp";
  Storage.remove(tmpPath.c_str());
  bool ok = false;
  const uint32_t t0 = millis();
  {
    HalFile in, dst;
    if (Storage.openFileForRead(TAG, raw, in) && Storage.openFileForWrite(TAG, tmpPath, dst)) {
      LOG_INF(TAG, "decode %dx%d -> %dx%d, internal free %u, PSRAM free %u", sw, sh, tw, th, (unsigned)internalFree(),
              (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
      ok = convert(fmt, in, dst, tw, th);
      dst.flush();
      dst.close();
      in.close();
    }
  }
  Storage.remove(raw.c_str());
  if (!ok) {
    Storage.remove(tmpPath.c_str());
    out.error = "decode failed (low memory or unsupported file)";
    return false;
  }
  if (!Storage.replaceFile(tmpPath.c_str(), finalPath.c_str())) {
    Storage.remove(tmpPath.c_str());
    out.error = "SD rename failed";
    return false;
  }
  LOG_INF(TAG, "decoded in %lu ms: %s", (unsigned long)(millis() - t0), finalPath.c_str());
  if (!bmpSize(finalPath, out.width, out.height)) {
    out.error = "decoded file invalid";
    return false;
  }
  out.path = finalPath;
  WebImage::pruneCache();
  return true;
}
}  // namespace

bool WebImage::lookup(const std::string& url, const int maxW, const int maxH, Prepared& out) {
  out = Prepared{};
  const std::string path = WL::bmpPath(url, maxW, maxH);
  if (!Storage.exists(path.c_str())) return false;
  if (!bmpSize(path, out.width, out.height)) {
    Storage.remove(path.c_str());  // truncated by a power loss: drop it
    return false;
  }
  out.path = path;
  out.fromCache = true;
  return true;
}

bool WebImage::prepare(const std::string& url, const int maxW, const int maxH, Prepared& out,
                       const std::function<bool()>& shouldAbort) {
  if (lookup(url, maxW, maxH, out)) return true;
  out = Prepared{};
  if (!ensureCacheDir()) {
    out.error = "SD cache folder failed";
    return false;
  }
  // 0. old-style proxy (when configured and healthy): it downloads, decodes and dithers; we only store the BMP
  if (WebProxy::available()) {
    if (fetchViaProxy(url, maxW, maxH, out, shouldAbort)) return true;
    out = Prepared{};
    if (aborted(shouldAbort)) {
      out.error = "cancelled";
      return false;
    }
  }

  // 1. through a helper; whatever goes wrong there, the site itself is asked once
  const std::string raw = WL::rawPath(url);
  const bool helper = helperFor(url);
  const auto cancelled = [&] {
    if (!aborted(shouldAbort)) return false;
    Storage.remove(raw.c_str());
    out = Prepared{};
    out.error = "cancelled";
    return true;
  };
  if (helper) {
    const bool got = downloadViaHelper(url, raw, maxW, shouldAbort);
    if (cancelled()) return false;
    if (got && decodeRaw(url, raw, maxW, maxH, /*original=*/false, out)) return true;
    if (got) LOG_INF(TAG, "helper picture not usable: %s", out.error.c_str());
    out = Prepared{};
  }

  // 2. the original
  if (Storage.exists(WL::badPath(url).c_str())) {
    out.error = "image not supported";
    return false;
  }
  if (!download(url, raw, helper ? 1 : 8, shouldAbort, out.error)) return false;
  if (cancelled()) return false;
  return decodeRaw(url, raw, maxW, maxH, /*original=*/true, out);
}

bool WebImage::draw(GfxRenderer& renderer, const std::string& bmpPath, const int x, const int y, const int maxW,
                    const int maxH, DrawInfo* info) {
  HalFile file;
  if (!Storage.openFileForRead(TAG, bmpPath, file)) return false;
  Bitmap bitmap(file);
  if (bitmap.parseHeaders() != BmpReaderError::Ok) return false;

  // The bitmap's pixels are physical; fit it in the caller's units as BmpViewerActivity does.
  int w = renderer.bitmapWidth(bitmap);
  int h = renderer.bitmapHeight(bitmap);
  if (w > maxW || h > maxH) {
    const float s = std::min(static_cast<float>(maxW) / w, static_cast<float>(maxH) / h);
    w = std::max(1, static_cast<int>(w * s));
    h = std::max(1, static_cast<int>(h * s));
  }
  const int px = x + (maxW - w) / 2;
  const bool ok = renderer.drawBitmap(bitmap, px, y, w, h, 0, 0);
  file.close();
  if (ok && info) {
    info->x = px;
    info->y = y;
    info->width = w;
    info->height = h;
  }
  return ok;
}

void WebImage::pruneCache(const size_t maxFiles) {
  struct Entry {
    uint32_t mtime;
    std::string name;
    bool raw;
  };
  std::vector<Entry> files;
  {
    HalFile dir = Storage.open(WL::CACHE_DIR);
    if (!dir || !dir.isDirectory()) return;
    for (HalFile f = dir.openNextFile(); f && files.size() < 400; f = dir.openNextFile()) {
      char name[64];
      if (f.isDirectory() || f.getName(name, sizeof(name)) == 0) continue;
      const size_t n = strlen(name);
      const bool bmp = n > 4 && strcmp(name + n - 4, ".bmp") == 0;
      const bool raw = n > 4 && (strcmp(name + n - 4, ".raw") == 0 || strcmp(name + n - 4, ".tmp") == 0);
      if (!bmp && !raw) continue;  // .bad markers are tiny and stay
      files.push_back({f.modificationTime(), name, raw});
    }
  }
  // Leftovers of an interrupted download or decode never survive a prune.
  for (const auto& e : files)
    if (e.raw) Storage.remove((std::string(WL::CACHE_DIR) + "/" + e.name).c_str());
  files.erase(std::remove_if(files.begin(), files.end(), [](const Entry& e) { return e.raw; }), files.end());
  if (files.size() <= maxFiles) return;
  std::sort(files.begin(), files.end(), [](const Entry& a, const Entry& b) { return a.mtime < b.mtime; });
  const size_t drop = files.size() - maxFiles;
  for (size_t i = 0; i < drop; i++) Storage.remove((std::string(WL::CACHE_DIR) + "/" + files[i].name).c_str());
  LOG_INF(TAG, "cache pruned: %u removed", (unsigned)drop);
}

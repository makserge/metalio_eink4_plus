#pragma once
// inkbrowser fork: images in web pages.
//
//   fetch  -> through a helper (ProxyClient::fetchImage: a PNG that fits) when one is available and the address is
//             public; else, or when that fails, the original (max 400 KB, http/https).
//             To SD  /.crosspoint/webimg/<hash>.raw
//   decode -> JPEG/PNG/GIF converter -> 1-bit Atkinson-dithered BMP scaled to fit a box, on SD as
//             /.crosspoint/webimg/<hash>_<w>x<h>.bmp  (the second view is a plain file read)
//   draw   -> Bitmap + GfxRenderer::drawBitmap, the same calls the cover / BmpViewer code uses
//
// The decoder objects (JPEGDEC about 20 KB, PNG about 42 KB, GIF) are 16 KB or more and so land in PSRAM through
// CONFIG_SPIRAM_USE_MALLOC; the row buffers are a few KB. The converters still demand free internal RAM
// (JPEG 52 KB, GIF 32 KB + decoder) before they start: see results/web-images-notes.md.
// Everything here blocks (SD and network); call it from loop()/onEnter(), never from render().
#include <functional>
#include <string>

#include "WebImageCache.h"

class GfxRenderer;

namespace WebImage {

struct Prepared {
  std::string path;   // the cached 1-bit BMP
  int width = 0;      // its pixel size
  int height = 0;
  bool fromCache = false;
  std::string error;  // set when prepare() returns false
};

// True when the picture for this address and box is already on SD (no network). Fills `out`.
bool lookup(const std::string& url, int maxW, int maxH, Prepared& out);

// Make the picture for `url` available as a cached BMP that fits maxW x maxH (never enlarged).
// Uses the cache when it can. `shouldAbort` is polled while waiting for the network and between
// steps; when it returns true the call fails with error "cancelled".
bool prepare(const std::string& url, int maxW, int maxH, Prepared& out,
             const std::function<bool()>& shouldAbort = nullptr);

struct DrawInfo {
  int x = 0, y = 0;  // where the picture was placed (top left)
  int width = 0;     // its size on screen, after fitting
  int height = 0;
};

// Draw a cached BMP (from prepare()/lookup()) inside the box x,y,maxW,maxH. Smaller pictures are centered
// horizontally, larger ones scaled down by drawBitmap. Does not clear the screen or refresh the panel.
bool draw(GfxRenderer& renderer, const std::string& bmpPath, int x, int y, int maxW, int maxH,
          DrawInfo* info = nullptr);

// Keep the cache folder at most `maxFiles` files: the oldest .bmp files go first, then leftover .raw files.
void pruneCache(size_t maxFiles = 60);

}  // namespace WebImage

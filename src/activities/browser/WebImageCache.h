#pragma once
// inkbrowser fork: pure logic for web page images (no Arduino / SD / network includes, so it can be
// compiled and tested on a PC). Used by WebImage.cpp (fetch, decode, cache), WebImageActivity and the
// <img> extraction proposed for WebPageProbe.cpp (see results/patches/web-images-hookup.patch).
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <string>

namespace WebImageLogic {

// ---- limits -----------------------------------------------------------------------------------------
constexpr size_t MAX_DOWNLOAD_BYTES = 400 * 1024;  // raw image file
constexpr int MIN_IMAGE_PX = 48;                   // smaller images are icons / tracking pixels
constexpr int MAX_SRC_WIDTH = 2048;                // the converters refuse more than 2048 x 3072
constexpr int MAX_SRC_HEIGHT = 3072;
constexpr int MAX_INLINE_HEIGHT = 1600;            // cap for the cached bitmap height of an inline image
constexpr size_t MAX_PAGE_IMAGES = 40;             // markers per page
constexpr size_t MAX_ALT_CHARS = 80;               // bytes of alt text kept in a marker

// ---- cache names ------------------------------------------------------------------------------------
inline uint64_t fnv1a64(const std::string& s) {
  uint64_t h = 14695981039346656037ull;
  for (const char c : s) {
    h ^= static_cast<uint8_t>(c);
    h *= 1099511628211ull;
  }
  return h;
}

inline std::string hex16(uint64_t v) {
  static const char* d = "0123456789abcdef";
  std::string s(16, '0');
  for (int i = 15; i >= 0; i--) {
    s[i] = d[v & 0xF];
    v >>= 4;
  }
  return s;
}

constexpr const char* CACHE_DIR = "/.crosspoint/webimg";

// One decoded picture per address and fit box: "<hash>_<w>x<h>.bmp".
inline std::string bmpPath(const std::string& url, int maxW, int maxH) {
  return std::string(CACHE_DIR) + "/" + hex16(fnv1a64(url)) + "_" + std::to_string(maxW) + "x" + std::to_string(maxH) +
         ".bmp";
}
// The downloaded original while it is decoded (deleted afterwards).
inline std::string rawPath(const std::string& url) { return std::string(CACHE_DIR) + "/" + hex16(fnv1a64(url)) + ".raw"; }
// Marker for an address that can never work (unsupported, too small): not fetched again.
inline std::string badPath(const std::string& url) { return std::string(CACHE_DIR) + "/" + hex16(fnv1a64(url)) + ".bad"; }

// ---- format sniffing and size ---------------------------------------------------------------------
enum class Format : uint8_t { Unknown, Jpeg, Png, Gif };

inline Format sniffFormat(const uint8_t* d, size_t n) {
  if (n >= 3 && d[0] == 0xFF && d[1] == 0xD8 && d[2] == 0xFF) return Format::Jpeg;
  if (n >= 8 && memcmp(d, "\x89PNG\r\n\x1a\n", 8) == 0) return Format::Png;
  if (n >= 6 && (memcmp(d, "GIF87a", 6) == 0 || memcmp(d, "GIF89a", 6) == 0)) return Format::Gif;
  return Format::Unknown;
}

// Random access reader: copies n bytes at offset into buf; false when the file is shorter.
using ReadAt = std::function<bool(size_t offset, uint8_t* buf, size_t n)>;

// Pixel size of the picture from its headers. For JPEG it walks the marker segments to the SOF.
inline bool readImageSize(Format f, const ReadAt& rd, int& w, int& h) {
  uint8_t b[10];
  if (f == Format::Png) {  // 8 signature + 4 length + "IHDR" + width + height
    if (!rd(0, b, 8) || !rd(16, b, 8)) return false;
    w = static_cast<int>((uint32_t(b[0]) << 24) | (uint32_t(b[1]) << 16) | (uint32_t(b[2]) << 8) | b[3]);
    h = static_cast<int>((uint32_t(b[4]) << 24) | (uint32_t(b[5]) << 16) | (uint32_t(b[6]) << 8) | b[7]);
    return w > 0 && h > 0;
  }
  if (f == Format::Gif) {  // logical screen size, little endian, after the 6 byte signature
    if (!rd(6, b, 4)) return false;
    w = b[0] | (b[1] << 8);
    h = b[2] | (b[3] << 8);
    return w > 0 && h > 0;
  }
  if (f == Format::Jpeg) {
    size_t off = 2;
    for (int guard = 0; guard < 256; guard++) {
      if (!rd(off, b, 4)) return false;
      if (b[0] != 0xFF) return false;
      const uint8_t m = b[1];
      if (m == 0xFF) {  // fill byte
        off++;
        continue;
      }
      if (m == 0xD8 || m == 0x01 || (m >= 0xD0 && m <= 0xD7)) {  // markers without a length
        off += 2;
        continue;
      }
      if (m == 0xD9 || m == 0xDA) return false;  // end of image / scan data before any frame header
      const size_t len = (size_t(b[2]) << 8) | b[3];
      if (len < 2) return false;
      const bool sof = m >= 0xC0 && m <= 0xCF && m != 0xC4 && m != 0xC8 && m != 0xCC;
      if (sof) {
        if (!rd(off + 5, b, 4)) return false;  // after FF Cn LL LL P: height (2 bytes), width (2 bytes)
        h = (b[0] << 8) | b[1];
        w = (b[2] << 8) | b[3];
        return w > 0 && h > 0;
      }
      off += 2 + len;
    }
  }
  return false;
}

// ---- target size ---------------------------------------------------------------------------------------
// Largest size that fits the box, never enlarged. The converters pick scale = max(tw/sw, th/sh) with crop
// on, so both sides are rounded down: the width then decides and the result is the box fit within a pixel.
inline bool computeTarget(int srcW, int srcH, int maxW, int maxH, int& tw, int& th) {
  if (srcW <= 0 || srcH <= 0 || maxW <= 0 || maxH <= 0) return false;
  double scale = double(maxW) / srcW;
  const double sh = double(maxH) / srcH;
  if (sh < scale) scale = sh;
  if (scale > 1.0) scale = 1.0;
  tw = static_cast<int>(srcW * scale);
  th = static_cast<int>(srcH * scale);
  if (tw < 1) tw = 1;
  if (th < 1) th = 1;
  return true;
}

// ---- <img> extraction ------------------------------------------------------------------------------------
// "120", "120px", " 120 " -> 120; "50%", "auto", "" -> 0 (unknown).
inline int parseDimension(const std::string& v) {
  size_t i = 0;
  while (i < v.size() && v[i] == ' ') i++;
  int n = 0, digits = 0;
  while (i < v.size() && v[i] >= '0' && v[i] <= '9' && digits < 6) {
    n = n * 10 + (v[i] - '0');
    i++;
    digits++;
  }
  if (digits == 0) return 0;
  if (i < v.size() && v[i] == '.') {  // "120.5"
    i++;
    while (i < v.size() && v[i] >= '0' && v[i] <= '9') i++;
  }
  if (i < v.size() && v[i] == '%') return 0;
  return n;
}

inline std::string lower(std::string s) {
  for (auto& c : s)
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
  return s;
}

inline bool containsAny(const std::string& hay, const char* const* words, size_t n) {
  for (size_t i = 0; i < n; i++)
    if (hay.find(words[i]) != std::string::npos) return true;
  return false;
}

// First usable candidate of a srcset ("a.jpg 400w, b.jpg 800w"). Prefers the widest one up to 1000 px.
inline std::string pickFromSrcset(const std::string& srcset) {
  std::string best, first;
  int bestW = -1;
  size_t pos = 0;
  while (pos < srcset.size()) {
    size_t comma = srcset.find(',', pos);
    // a comma inside a URL (rare) is not handled: candidates are split at ", " as browsers do for "w"/"x"
    while (comma != std::string::npos && comma + 1 < srcset.size() && srcset[comma + 1] != ' ' && srcset[comma + 1] != '\n')
      comma = srcset.find(',', comma + 1);
    std::string cand = srcset.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
    pos = comma == std::string::npos ? srcset.size() : comma + 1;
    size_t a = 0;
    while (a < cand.size() && (cand[a] == ' ' || cand[a] == '\n' || cand[a] == '\t')) a++;
    size_t e = a;
    while (e < cand.size() && cand[e] != ' ' && cand[e] != '\n' && cand[e] != '\t') e++;
    if (e == a) continue;
    const std::string url = cand.substr(a, e - a);
    int w = 0;
    size_t d = cand.find_first_of("0123456789", e);
    if (d != std::string::npos && cand.find('w', d) != std::string::npos) w = parseDimension(cand.substr(d));
    if (first.empty()) first = url;
    if (w > 0 && w <= 1000 && w > bestW) {
      bestW = w;
      best = url;
    }
  }
  return best.empty() ? first : best;
}

// Address of the picture to fetch: src, or the lazy-load attributes when src is empty or a data: placeholder.
inline std::string pickSource(const std::string& src, const std::string& dataSrc, const std::string& srcset) {
  auto usable = [](const std::string& s) { return !s.empty() && s.rfind("data:", 0) != 0; };
  if (usable(dataSrc)) return dataSrc;  // lazy loaders keep the real picture here and a placeholder in src
  if (usable(src)) return src;
  return usable(srcset) ? pickFromSrcset(srcset) : std::string();
}

// True when the image is not worth a marker: SVG, data:, tracking pixel, icon, or smaller than 48 px.
// `w`/`h` are the width/height attribute hints (0 = unknown); `style` is the style attribute.
inline bool shouldSkipImage(const std::string& absUrl, int w, int h, const std::string& alt, const std::string& style) {
  if (absUrl.empty() || absUrl.rfind("data:", 0) == 0) return true;
  if (absUrl.rfind("http://", 0) != 0 && absUrl.rfind("https://", 0) != 0) return true;
  if (absUrl.size() > 300) return true;  // keeps the arena small; such addresses are mostly signed trackers
  const std::string u = lower(absUrl);
  const size_t q = u.find_first_of("?#");
  const std::string path = u.substr(0, q);
  auto endsWith = [&](const char* ext) {
    const size_t n = strlen(ext);
    return path.size() >= n && path.compare(path.size() - n, n, ext) == 0;
  };
  if (endsWith(".svg") || endsWith(".svgz") || endsWith(".webp") || endsWith(".avif") || endsWith(".ico")) return true;
  if ((w > 0 && w < MIN_IMAGE_PX) || (h > 0 && h < MIN_IMAGE_PX)) return true;
  const std::string st = lower(style);
  if (st.find("display:none") != std::string::npos || st.find("display: none") != std::string::npos ||
      st.find("visibility:hidden") != std::string::npos || st.find("visibility: hidden") != std::string::npos)
    return true;
  static const char* const kTrack[] = {"pixel",   "beacon",  "1x1",     "spacer.", "blank.gif", "transparent.", "/track",
                                       "tracker", "analytics", "doubleclick", "googleads", "facebook.com/tr", "/ads/",
                                       "adservice", "stat.gif", "clear.gif"};
  if (containsAny(u, kTrack, sizeof(kTrack) / sizeof(kTrack[0]))) return true;
  // Unsized, no alt text and an icon-like name: decoration, not content.
  if (w == 0 && h == 0 && alt.empty()) {
    static const char* const kIcon[] = {"icon", "sprite", "logo", "avatar", "emoji", "badge", "button", "arrow", "bullet"};
    if (containsAny(path, kIcon, sizeof(kIcon) / sizeof(kIcon[0]))) return true;
  }
  return false;
}

// Alt text for a marker or list row: whitespace collapsed, cut at MAX_ALT_CHARS on a UTF-8 boundary.
inline std::string shortAlt(const std::string& altRaw) {
  std::string alt;
  bool space = false;
  for (const char c : altRaw) {
    if (c == ' ' || c == '\n' || c == '\t' || c == '\r') {
      space = true;
      continue;
    }
    if (space && !alt.empty()) alt += ' ';
    space = false;
    alt += c;
  }
  if (alt.size() > MAX_ALT_CHARS) {
    size_t cut = MAX_ALT_CHARS;
    while (cut > 0 && (static_cast<unsigned char>(alt[cut]) & 0xC0) == 0x80) cut--;
    alt.resize(cut);
    alt += "...";
  }
  return alt;
}

// "[image 3: alt text]" or "[image 3]". The result is plain text: the caller escapes it for XHTML
// (Extract::addText does).
inline std::string imageMarker(int number, const std::string& altRaw) {
  const std::string alt = shortAlt(altRaw);
  std::string s = "[image " + std::to_string(number);
  if (!alt.empty()) s += ": " + alt;
  return s + "]";
}

}  // namespace WebImageLogic

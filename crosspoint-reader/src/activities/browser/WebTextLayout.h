#pragma once

// Low-RAM page layout for the web browser's "readable" XHTML (see WebPageProbe).
//
// Input format: a sequence of blocks `<p>text</p>\n`, `<h1>..</h1>\n` ... `<h6>`; list items are
// `<p>\xE2\x80\xA2 text</p>`; text is single-spaced and has only &amp; &lt; &gt; escapes.
// Inline links (optional): `<a href="ABSOLUTE_URL">link text</a>` inside a block. The URL has &amp; &lt; &gt;
// escapes and no '"' (use %22). An anchor never spans blocks (an unclosed one ends with its block). Anchors do not
// nest. No spaces right after the opening or right before the closing tag. These tags are zero width: decode()
// strips them and layoutPage() reports where the link text landed (see LinkTable). The href is passed on as it is, so
// private forms such as "img:3" work too.
//
// Nothing here owns text. A page is laid out on demand from a resume position (Pos) into a small
// vector of Line spans that point into the original text; the caller caches only the 8-byte Pos of
// each page start. No Arduino / GfxRenderer dependency: measuring goes through the Metrics interface,
// so this file can be compiled and tested on a PC.

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace WebText {

enum Face : uint8_t { FACE_BODY = 0, FACE_H_BIG = 1, FACE_H_MID = 2, FACE_H_SMALL = 3, FACE_COUNT = 4 };

class Metrics {
 public:
  virtual ~Metrics() = default;
  // Advance width in pixels of NUL-terminated, already decoded UTF-8 text.
  virtual int textWidth(Face face, const char* utf8) const = 0;
  virtual int spaceWidth(Face face) const = 0;
  virtual int lineHeight(Face face) const = 0;
};

// Resume position. flags: MID = inside a block (off points at the next word, tag is the block tag),
// HANG = the block is a bullet item, continuation lines are indented.
struct Pos {
  static constexpr uint8_t MID = 1;
  static constexpr uint8_t HANG = 2;
  uint32_t off = 0;
  uint8_t flags = 0;
  uint8_t tag = 0;  // 0 = paragraph, 1..6 = h1..h6
  uint32_t link = 0;  // MID only: byte offset of the still open `<a href=...>` tag (0 = not inside a link)
};

// Where link text landed on one page. Rects are relative to the body area (x already includes Line::x).
struct LinkRect {
  uint16_t line;  // index into the page's Line vector
  int16_t x0, x1;
  uint16_t link;  // index into LinkTable::tagOffs
};
struct LinkTable {
  std::vector<LinkRect> rects;    // a link that wraps has several rects
  std::vector<uint32_t> tagOffs;  // per distinct link on the page: byte offset of its `<a href="..">` tag in the text
  void clear() {
    rects.clear();
    tagOffs.clear();
  }
};

// URL of the anchor whose tag starts at `tagOff` (entities decoded). Empty when malformed.
std::string linkUrl(const char* text, size_t size, uint32_t tagOff);

struct Line {
  uint32_t start;  // byte offset of the (still escaped) line text
  uint16_t len;
  int16_t x;
  int16_t y;  // top of the line inside the body area
  uint8_t face;
};

// Longest decoded line (decode() buffers must hold this plus the NUL).
constexpr size_t MAX_LINE_BYTES = 191;

Face faceForTag(uint8_t tag);

// Copies src[0..len) to out replacing &amp; &lt; &gt; and dropping `<a ..>` / `</a>` tags. Always NUL-terminates; out holds cap bytes.
void decode(const char* src, size_t len, char* out, size_t cap);

// Lays out one page of width x height pixels starting at `start`. `lines` is cleared and refilled.
// Returns true when the end of the text was reached on this page (`next` then is not valid),
// false when more follows (`next` is where the following page starts).
// `links` (optional) is cleared and filled with the link rectangles of this page.
bool layoutPage(const char* text, size_t size, const Pos& start, const Metrics& metrics, int width, int height,
                std::vector<Line>& lines, Pos& next, LinkTable* links = nullptr);

}  // namespace WebText

#pragma once

// Low-RAM page layout for the web browser's "readable" XHTML (see WebPageProbe).
//
// Input format: a sequence of blocks `<p>text</p>\n`, `<h1>..</h1>\n` ... `<h6>`; list items are
// `<p>\xE2\x80\xA2 text</p>`; text is single-spaced and has only &amp; &lt; &gt; escapes.
//
// Nothing here owns text. A page is laid out on demand from a resume position (Pos) into a small
// vector of Line spans that point into the original text; the caller caches only the 8-byte Pos of
// each page start. No Arduino / GfxRenderer dependency: measuring goes through the Metrics interface,
// so this file can be compiled and tested on a PC.

#include <cstddef>
#include <cstdint>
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
};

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

// Copies src[0..len) to out replacing &amp; &lt; &gt;. Always NUL-terminates; out holds cap bytes.
void decode(const char* src, size_t len, char* out, size_t cap);

// Lays out one page of width x height pixels starting at `start`. `lines` is cleared and refilled.
// Returns true when the end of the text was reached on this page (`next` then is not valid),
// false when more follows (`next` is where the following page starts).
bool layoutPage(const char* text, size_t size, const Pos& start, const Metrics& metrics, int width, int height,
                std::vector<Line>& lines, Pos& next);

}  // namespace WebText

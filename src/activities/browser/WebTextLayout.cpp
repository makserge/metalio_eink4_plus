#include "WebTextLayout.h"

#include <cstring>

namespace WebText {

namespace {

constexpr size_t WORD_CAP = 160;   // longest source span of one word (longer words are split)
constexpr size_t LINE_SRC_CAP = 180;  // longest source span of one line (keeps decode buffers small)
const char BULLET[] = "\xE2\x80\xA2 ";

// End of the unit (UTF-8 sequence or XML entity) that starts at p; always > p when p < end.
size_t unitEnd(const char* t, size_t p, size_t end) {
  const unsigned char c = static_cast<unsigned char>(t[p]);
  if (c == '&') {
    if (end - p >= 5 && memcmp(t + p, "&amp;", 5) == 0) return p + 5;
    if (end - p >= 4 && (memcmp(t + p, "&lt;", 4) == 0 || memcmp(t + p, "&gt;", 4) == 0)) return p + 4;
    return p + 1;
  }
  const size_t n = c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : c >= 0xC0 ? 2 : 1;
  return (p + n > end) ? end : p + n;
}

int spanWidth(const Metrics& m, Face face, const char* t, size_t p, size_t q) {
  char buf[MAX_LINE_BYTES + 1];
  decode(t + p, q - p, buf, sizeof(buf));
  return m.textWidth(face, buf);
}

}  // namespace

Face faceForTag(const uint8_t tag) {
  if (tag == 0) return FACE_BODY;
  if (tag <= 2) return FACE_H_BIG;
  if (tag == 3) return FACE_H_MID;
  return FACE_H_SMALL;
}

void decode(const char* src, const size_t len, char* out, const size_t cap) {
  size_t o = 0;
  for (size_t i = 0; i < len && o + 1 < cap;) {
    if (src[i] == '&') {
      if (len - i >= 5 && memcmp(src + i, "&amp;", 5) == 0) {
        out[o++] = '&';
        i += 5;
        continue;
      }
      if (len - i >= 4 && memcmp(src + i, "&lt;", 4) == 0) {
        out[o++] = '<';
        i += 4;
        continue;
      }
      if (len - i >= 4 && memcmp(src + i, "&gt;", 4) == 0) {
        out[o++] = '>';
        i += 4;
        continue;
      }
    }
    out[o++] = src[i++];
  }
  // Never end in the middle of a UTF-8 sequence (only possible when cap cut the text).
  if (o > 0 && o + 1 >= cap) {
    size_t k = o;
    while (k > 0 && (static_cast<unsigned char>(out[k - 1]) & 0xC0) == 0x80) k--;
    if (k > 0) {
      const unsigned char lead = static_cast<unsigned char>(out[k - 1]);
      const size_t need = lead >= 0xF0 ? 4 : lead >= 0xE0 ? 3 : lead >= 0xC0 ? 2 : 1;
      if (o - (k - 1) < need) o = k - 1;
    }
  }
  out[o] = '\0';
}

bool layoutPage(const char* t, const size_t size, const Pos& start, const Metrics& m, const int width,
                const int height, std::vector<Line>& lines, Pos& next) {
  lines.clear();
  next = Pos{};
  const int bodyLh = m.lineHeight(FACE_BODY);
  int y = 0;
  size_t i = start.off;
  bool mid = (start.flags & Pos::MID) != 0;
  bool hang = (start.flags & Pos::HANG) != 0;
  uint8_t tag = start.tag;
  bool prevHeading = false;

  while (true) {
    size_t blockOff = i;
    size_t cs;
    if (!mid) {
      while (i < size && (t[i] == '\n' || t[i] == ' ' || t[i] == '\r')) i++;
      if (i >= size) return true;
      blockOff = i;
      tag = 0;
      if (t[i] == '<') {
        size_t j = i + 1;
        if (j + 1 < size && t[j] == 'h' && t[j + 1] >= '1' && t[j + 1] <= '6') tag = static_cast<uint8_t>(t[j + 1] - '0');
        const void* gt = memchr(t + i, '>', size - i);
        cs = gt ? static_cast<size_t>(static_cast<const char*>(gt) - t) + 1 : size;
      } else {
        cs = i;  // stray text outside any tag: treat as a paragraph
      }
    } else {
      cs = i;
    }
    size_t ce = size;
    if (cs < size) {
      const void* lt = memchr(t + cs, '<', size - cs);
      if (lt) ce = static_cast<size_t>(static_cast<const char*>(lt) - t);
    }
    size_t nextBlock = size;
    if (ce < size) {
      const void* gt = memchr(t + ce, '>', size - ce);
      if (gt) nextBlock = static_cast<size_t>(static_cast<const char*>(gt) - t) + 1;
    }

    const Face face = faceForTag(tag);
    const int lh = m.lineHeight(face);
    const int sp = m.spaceWidth(face);
    if (!mid) hang = (ce - cs >= 4 && memcmp(t + cs, BULLET, 4) == 0);
    const int hangW = hang ? m.textWidth(face, BULLET) : 0;

    const size_t headStartLine = lines.size();
    if (!mid && !lines.empty()) {
      int gap = bodyLh / 2;
      if (tag == 1 || tag == 2) gap = bodyLh * 3 / 4;
      else if (tag > 2) gap = bodyLh / 2;
      else if (hang) gap = bodyLh / 4;
      else if (prevHeading) gap = bodyLh / 4;
      if (y + gap + lh > height) {
        next.off = static_cast<uint32_t>(blockOff);
        return false;
      }
      y += gap;
    }

    bool firstLine = !mid;
    bool haveLine = false;
    size_t lineStart = 0, lineEnd = 0;
    int lineW = 0;
    const auto lineX = [&]() { return firstLine ? 0 : hangW; };
    const auto avail = [&]() { return width - lineX(); };
    // Places the pending line; false when the page is full (next then points at the line's first word).
    const auto flush = [&]() -> bool {
      if (!lines.empty() && y + lh > height) {
        next.off = static_cast<uint32_t>(lineStart);
        next.flags = static_cast<uint8_t>(Pos::MID | (hang ? Pos::HANG : 0));
        next.tag = tag;
        return false;
      }
      lines.push_back({static_cast<uint32_t>(lineStart), static_cast<uint16_t>(lineEnd - lineStart),
                       static_cast<int16_t>(lineX()), static_cast<int16_t>(y), static_cast<uint8_t>(face)});
      y += lh;
      firstLine = false;
      haveLine = false;
      return true;
    };

    size_t p = cs;
    while (true) {
      while (p < ce && t[p] == ' ') p++;
      if (p >= ce) break;
      size_t we = p;
      while (we < ce && t[we] != ' ' && we - p < WORD_CAP) we = unitEnd(t, we, ce);
      int w = spanWidth(m, face, t, p, we);
      if (haveLine) {
        if (lineW + sp + w <= avail() && we - lineStart <= LINE_SRC_CAP) {
          lineEnd = we;
          lineW += sp + w;
          p = we;
          continue;
        }
        if (!flush()) return false;
      }
      bool split = false;
      if (w > avail()) {  // unbreakable word wider than the line: cut at the widest fitting unit
        size_t q = p, best = p;
        while (q < we) {
          const size_t q2 = unitEnd(t, q, we);
          if (spanWidth(m, face, t, p, q2) > avail()) break;
          best = q2;
          q = q2;
        }
        if (best == p) best = unitEnd(t, p, we);
        we = best;
        w = spanWidth(m, face, t, p, we);
        split = true;
      }
      lineStart = p;
      lineEnd = we;
      lineW = w;
      haveLine = true;
      p = we;
      if (split && !flush()) return false;
    }
    if (haveLine && !flush()) return false;

    // A heading must not be the last thing on a page: move it to the next page with its text.
    if (!mid && tag > 0 && headStartLine > 0 && y + bodyLh > height) {
      lines.resize(headStartLine);
      next.off = static_cast<uint32_t>(blockOff);
      return false;
    }
    prevHeading = tag > 0;
    mid = false;
    hang = false;
    i = nextBlock;
  }
}

}  // namespace WebText

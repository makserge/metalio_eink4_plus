#include "WebTextLayout.h"

#include <cstring>

namespace WebText {

namespace {

constexpr size_t WORD_CAP = 160;   // longest source span of one word (longer words are split)
constexpr size_t LINE_SRC_CAP = 180;  // longest source span of one line (keeps decode buffers small)
// Hrefs count in Line::len (uint16_t) but not in the visible lengths above, so the raw spans have caps of their own.
constexpr size_t WORD_SPAN_CAP = 30000;
constexpr size_t LINE_SPAN_CAP = 60000;
const char BULLET[] = "\xE2\x80\xA2 ";

// End of the unit (UTF-8 sequence or XML entity) that starts at p; always > p when p < end.
bool isInlineTag(const char* t, size_t p, size_t end) {
  if (t[p] != '<') return false;
  if (end - p >= 3 && t[p + 1] == 'a' && t[p + 2] == ' ') return true;
  return end - p >= 4 && t[p + 1] == '/' && t[p + 2] == 'a' && t[p + 3] == '>';
}

// End of the inline tag at p (after its '>'), or `end` when unterminated.
size_t tagEnd(const char* t, size_t p, size_t end) {
  const void* gt = memchr(t + p, '>', end - p);
  return gt ? static_cast<size_t>(static_cast<const char*>(gt) - t) + 1 : end;
}

size_t unitEnd(const char* t, size_t p, size_t end) {
  const unsigned char c = static_cast<unsigned char>(t[p]);
  if (c == '<') return isInlineTag(t, p, end) ? tagEnd(t, p, end) : p + 1;
  if (c == '&') {
    if (end - p >= 5 && memcmp(t + p, "&amp;", 5) == 0) return p + 5;
    if (end - p >= 4 && (memcmp(t + p, "&lt;", 4) == 0 || memcmp(t + p, "&gt;", 4) == 0)) return p + 4;
    return p + 1;
  }
  const size_t n = c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : c >= 0xC0 ? 2 : 1;
  return (p + n > end) ? end : p + n;
}

// Visible (non-tag) source bytes of [p, q).
size_t visLen(const char* t, size_t p, size_t q) {
  size_t n = 0;
  while (p < q) {
    const size_t e = unitEnd(t, p, q);
    if (!(t[p] == '<' && isInlineTag(t, p, q))) n += e - p;
    p = e;
  }
  return n;
}

// Walks the source of one line, tracks the open link (`open`: tag offset, 0 = none) and appends one rect per
// link run on this line. `lt` may be null (state tracking only).
void addRects(const Metrics& m, Face face, const char* t, size_t s, size_t e, uint32_t& open, size_t lineIdx,
              int xOff, LinkTable* lt) {
  bool any = open != 0;
  for (size_t k = s; !any && k < e; k++) any = (t[k] == '<');
  if (!any) return;
  char buf[MAX_LINE_BYTES + 1];
  size_t o = 0;
  size_t segStart = 0;
  uint32_t cur = open;
  const auto emit = [&](size_t a, size_t b, uint32_t tagOff) {
    if (!lt || b <= a || lt->rects.size() >= 512 || lineIdx > 0xFFFF) return;
    buf[o] = '\0';
    int x0 = 0;
    if (a > 0) {
      const char save = buf[a];
      buf[a] = '\0';
      x0 = m.textWidth(face, buf);
      buf[a] = save;
    }
    const int x1 = m.textWidth(face, buf);  // buf[b..] is cut by the NUL below when b < o
    int xe = x1;
    if (b < o) {
      const char save = buf[b];
      buf[b] = '\0';
      xe = m.textWidth(face, buf);
      buf[b] = save;
    }
    size_t id = 0;
    while (id < lt->tagOffs.size() && lt->tagOffs[id] != tagOff) id++;
    if (id == lt->tagOffs.size()) lt->tagOffs.push_back(tagOff);
    lt->rects.push_back({static_cast<uint16_t>(lineIdx), static_cast<int16_t>(xOff + x0), static_cast<int16_t>(xOff + xe),
                         static_cast<uint16_t>(id)});
  };
  for (size_t i = s; i < e;) {
    if (t[i] == '<' && isInlineTag(t, i, e)) {
      const size_t j = tagEnd(t, i, e);
      if (cur) emit(segStart, o, cur);
      if (t[i + 1] == '/') {
        cur = 0;
      } else {
        cur = static_cast<uint32_t>(i);
        segStart = o;
      }
      i = j;
      continue;
    }
    char c = t[i];
    size_t adv = 1;
    if (c == '&') {
      if (e - i >= 5 && memcmp(t + i, "&amp;", 5) == 0) {
        c = '&';
        adv = 5;
      } else if (e - i >= 4 && memcmp(t + i, "&lt;", 4) == 0) {
        c = '<';
        adv = 4;
      } else if (e - i >= 4 && memcmp(t + i, "&gt;", 4) == 0) {
        c = '>';
        adv = 4;
      }
    }
    if (o + 1 < sizeof(buf)) buf[o++] = c;
    i += adv;
  }
  if (cur) emit(segStart, o, cur);
  open = cur;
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
    if (src[i] == '<' && isInlineTag(src, i, len)) {
      i = tagEnd(src, i, len);
      continue;
    }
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

std::string linkUrl(const char* t, const size_t size, const uint32_t tagOff) {
  static const char kHead[] = "<a href=\"";
  std::string url;
  if (tagOff == 0 || size - tagOff < sizeof(kHead) || memcmp(t + tagOff, kHead, sizeof(kHead) - 1) != 0) return url;
  const size_t end = size;
  for (size_t i = tagOff + sizeof(kHead) - 1; i < end && t[i] != '"' && t[i] != '>';) {
    if (t[i] == '&') {
      if (end - i >= 5 && memcmp(t + i, "&amp;", 5) == 0) {
        url += '&';
        i += 5;
        continue;
      }
      if (end - i >= 4 && memcmp(t + i, "&lt;", 4) == 0) {
        url += '<';
        i += 4;
        continue;
      }
      if (end - i >= 4 && memcmp(t + i, "&gt;", 4) == 0) {
        url += '>';
        i += 4;
        continue;
      }
    }
    url += t[i++];
    if (url.size() > 4096) return std::string();
  }
  return url;
}

bool layoutPage(const char* t, const size_t size, const Pos& start, const Metrics& m, const int width,
                const int height, std::vector<Line>& lines, Pos& next, LinkTable* links) {
  lines.clear();
  if (links) links->clear();
  next = Pos{};
  uint32_t openLink = start.link;  // `<a>` tag open at the current line start (0 = none)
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
      openLink = 0;
      if (t[i] == '<' && !isInlineTag(t, i, size)) {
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
    for (size_t k = cs; k < size; k++) {  // block end = first '<' that is not an inline <a> / </a>
      if (t[k] == '<') {
        if (isInlineTag(t, k, size)) {
          k = tagEnd(t, k, size) - 1;
          continue;
        }
        ce = k;
        break;
      }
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
    size_t lineVis = 0;  // visible source bytes of the pending line
    const auto lineX = [&]() { return firstLine ? 0 : hangW; };
    const auto avail = [&]() { return width - lineX(); };
    // Places the pending line; false when the page is full (next then points at the line's first word).
    const auto flush = [&]() -> bool {
      if (!lines.empty() && y + lh > height) {
        next.off = static_cast<uint32_t>(lineStart);
        next.flags = static_cast<uint8_t>(Pos::MID | (hang ? Pos::HANG : 0));
        next.tag = tag;
        next.link = openLink;
        return false;
      }
      const int fx = lineX();
      lines.push_back({static_cast<uint32_t>(lineStart), static_cast<uint16_t>(lineEnd - lineStart),
                       static_cast<int16_t>(lineX()), static_cast<int16_t>(y), static_cast<uint8_t>(face)});
      addRects(m, face, t, lineStart, lineEnd, openLink, lines.size() - 1, fx, links);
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
      size_t wv = 0;  // visible bytes of the word
      while (we < ce && t[we] != ' ' && wv < WORD_CAP && we - p < WORD_SPAN_CAP) {
        const size_t u = unitEnd(t, we, ce);
        if (!(t[we] == '<' && isInlineTag(t, we, ce))) wv += u - we;
        we = u;
      }
      int w = spanWidth(m, face, t, p, we);
      if (haveLine) {
        if (lineW + sp + w <= avail() && lineVis + 1 + wv <= LINE_SRC_CAP &&
            we - lineStart <= LINE_SPAN_CAP) {
          lineEnd = we;
          lineVis += 1 + wv;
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
          if (visLen(t, p, q2) > MAX_LINE_BYTES - 8) break;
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
      lineVis = visLen(t, p, we);
      lineW = w;
      haveLine = true;
      p = we;
      if (split && !flush()) return false;
    }
    if (haveLine && !flush()) return false;

    // A heading must not be the last thing on a page: move it to the next page with its text.
    if (!mid && tag > 0 && headStartLine > 0 && y + bodyLh > height) {
      lines.resize(headStartLine);
      if (links) {
        while (!links->rects.empty() && links->rects.back().line >= headStartLine) links->rects.pop_back();
      }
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

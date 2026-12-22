#include "BrowserUi.h"

#include <GfxRenderer.h>

#include <algorithm>
#include <cstring>

#include "components/UITheme.h"
#include "fontIds.h"

namespace BrowserUi {

std::string siteName(const char* url) {
  const char* p = std::strstr(url, "://");
  p = p ? p + 3 : url;
  const char* end = p + std::strcspn(p, "/?#");
  for (const char* q = p; q < end; q++)
    if (*q == '@') p = q + 1;
  if (end - p > 4 && std::strncmp(p, "www.", 4) == 0) p += 4;
  return std::string(p, static_cast<size_t>(end - p));
}

bool readableTitle(const char* title) {
  if (std::strncmp(title, "http://", 7) == 0 || std::strncmp(title, "https://", 8) == 0) return false;
  bool useful = false;  // anything but blanks and question marks
  const auto* p = reinterpret_cast<const unsigned char*>(title);
  while (*p) {
    const unsigned char c = *p;
    const int more = c < 0x80                ? 0
                     : c >= 0xC2 && c < 0xE0 ? 1
                     : c >= 0xE0 && c < 0xF0 ? 2
                     : c >= 0xF0 && c < 0xF5 ? 3
                                             : -1;
    if (more < 0) return false;
    for (int i = 1; i <= more; i++)
      if ((p[i] & 0xC0) != 0x80) return false;  // also stops at the end of the text
    if (c == 0xEF && p[1] == 0xBF && p[2] == 0xBD) return false;  // U+FFFD
    if (c > 0x20 && c != '?') useful = true;
    p += more + 1;
  }
  return useful;
}

std::string titleOrSite(const char* title, const char* url) { return readableTitle(title) ? title : siteName(url); }

Rect drawMessage(GfxRenderer& renderer, const char* header, const char* bold, const char* detail, const char* button) {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int w = renderer.getScreenWidth();
  const int h = renderer.getScreenHeight();
  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, w, metrics.headerHeight}, header);

  const int textW = w - 2 * metrics.contentSidePadding;
  int y = h * 2 / 5;
  const std::string line = renderer.truncatedText(UI_12_FONT_ID, bold, textW, EpdFontFamily::BOLD);
  renderer.drawCenteredText(UI_12_FONT_ID, y, line.c_str(), true, EpdFontFamily::BOLD);
  y += renderer.getLineHeight(UI_12_FONT_ID) + 10;
  if (detail && detail[0]) {
    for (const std::string& l : renderer.wrappedText(UI_10_FONT_ID, detail, textW, 2)) {
      renderer.drawCenteredText(UI_10_FONT_ID, y, l.c_str());
      y += renderer.getLineHeight(UI_10_FONT_ID);
    }
  }

  constexpr int BUTTON_W = 200, BUTTON_H = 58;
  const Rect box((w - BUTTON_W) / 2, std::max(y + 24, h * 11 / 20), BUTTON_W, BUTTON_H);
  renderer.drawRoundedRect(box.x, box.y, box.width, box.height, 1, 8, true);
  renderer.drawCenteredText(UI_12_FONT_ID, box.y + (box.height - renderer.getLineHeight(UI_12_FONT_ID)) / 2, button,
                            true, EpdFontFamily::BOLD);
  return box;
}

void drawFooterNote(GfxRenderer& renderer, const char* text) {
  int top, right, bottom, left;
  renderer.getOrientedViewableTRBL(&top, &right, &bottom, &left);
  const int h = renderer.getScreenHeight();
  const int bandTop = h - std::max(UITheme::getInstance().getMetrics().buttonHintsHeight, bottom);
  renderer.fillRect(0, bandTop, renderer.getScreenWidth(), h - bandTop, false);  // a cut last list row ends here
  renderer.drawCenteredText(SMALL_FONT_ID, bandTop + (h - bottom - bandTop - renderer.getLineHeight(SMALL_FONT_ID)) / 2,
                            text);
}

bool hitButton(const Rect& b, const int x, const int y) {
  constexpr int PAD = 10;
  return b.width > 0 && x >= b.x - PAD && x < b.x + b.width + PAD && y >= b.y - PAD && y < b.y + b.height + PAD;
}

}  // namespace BrowserUi

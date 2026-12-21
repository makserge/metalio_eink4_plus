#include "WebTextViewActivity.h"

#include <FontCacheManager.h>
#include <Bitmap.h>
#include <GfxRenderer.h>
#include <HalStorage.h>
#include <I18n.h>
#include <Logging.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>

#include "CrossPointSettings.h"
#include "HapticFeedback.h"
#include "activities/reader/ReaderUtils.h"
#include "components/HeaderBackTapTarget.h"
#include "components/UITheme.h"

namespace {
constexpr size_t SD_FONT_CHUNK = 1536;  // source bytes preloaded per page for SD card fonts
}

// Measures through the GfxRenderer with the four faces of this view.
class WebTextViewActivity::RendererMetrics final : public WebText::Metrics {
 public:
  RendererMetrics(const WebTextViewActivity& owner) : o(owner) {}
  int textWidth(WebText::Face face, const char* utf8) const override {
    return o.renderer.getTextAdvanceX(o.fontFor(face), utf8, o.styleFor(face));
  }
  int spaceWidth(WebText::Face face) const override { return o.renderer.getSpaceWidth(o.fontFor(face), o.styleFor(face)); }
  int lineHeight(WebText::Face face) const override { return o.renderer.getLineHeight(o.fontFor(face), o.compression); }

 private:
  const WebTextViewActivity& o;
};

void WebTextViewActivity::onEnter() {
  Activity::onEnter();
  area = bodyArea();
  compression = SETTINGS.getReaderLineCompression();
  const int body = SETTINGS.getReaderFontId();
  const uint8_t pt = SETTINGS.fontPointSize;
  // Headings: bold, one or two size steps up where the font family has them (the resolver snaps to the
  // nearest available size, so a family with a single size just gives the body font again).
  const int big = SETTINGS.getReaderFontId(static_cast<uint8_t>(std::min(255, pt + 4)));
  const int mid = SETTINGS.getReaderFontId(static_cast<uint8_t>(std::min(255, pt + 2)));
  fonts[WebText::FACE_BODY] = body;
  fonts[WebText::FACE_H_BIG] = big;
  fonts[WebText::FACE_H_MID] = mid;
  fonts[WebText::FACE_H_SMALL] = body;
  starts.clear();
  starts.reserve(32);
  starts.push_back(WebText::Pos{});
  lines.reserve(48);
  fontScratch.reserve(SD_FONT_CHUNK + 1);
  headerW = headerH = 0;
  if (!headerImagePath.empty()) {  // read the BMP header only; the pixels are drawn in render()
    HalFile f;
    if (Storage.openFileForRead("WTV", headerImagePath, f)) {
      Bitmap bmp(f);
      if (bmp.parseHeaders() == BmpReaderError::Ok) {
        int w = renderer.bitmapWidth(bmp);
        int h = renderer.bitmapHeight(bmp);
        if (w > area.width || h > area.height / 3) {  // never take more than a third of the page
          const float s = std::min(static_cast<float>(area.width) / w, static_cast<float>(area.height / 3) / h);
          w = std::max(1, static_cast<int>(w * s));
          h = std::max(1, static_cast<int>(h * s));
        }
        if (w > 0 && h > 0) {
          headerW = w;
          headerH = h;
        }
      }
      f.close();
    }
  }
  layoutFailed = area.width <= 0 || area.height <= 0;
  if (layoutFailed) LOG_ERR("WTV", "Invalid viewport %dx%d", area.width, area.height);
  requestUpdate();
}

WebTextViewActivity::BodyArea WebTextViewActivity::bodyArea() const {
  // Same geometry as DictionaryDefinitionActivity::bodyArea().
  const auto& metrics = UITheme::getInstance().getMetrics();
  const auto orientation = renderer.getOrientation();
  const bool isLandscape = orientation == GfxRenderer::Orientation::LandscapeClockwise ||
                           orientation == GfxRenderer::Orientation::LandscapeCounterClockwise;
  const bool isInverted = orientation == GfxRenderer::Orientation::PortraitInverted;
  const int hintGutterWidth = isLandscape ? metrics.sideButtonHintsWidth : 0;
  int top, right, bottom, left;
  renderer.getOrientedViewableTRBL(&top, &right, &bottom, &left);
  const int contentLeft =
      std::max(left, orientation == GfxRenderer::Orientation::LandscapeClockwise ? hintGutterWidth : 0);
  const int contentRight =
      std::max(right, orientation == GfxRenderer::Orientation::LandscapeCounterClockwise ? hintGutterWidth : 0);
  const int x = contentLeft + metrics.contentSidePadding;
  const int y = std::max(top, isInverted ? metrics.buttonHintsHeight : 0) + metrics.topPadding + metrics.headerHeight +
                metrics.verticalSpacing;
  // One body line is reserved at the bottom for the "Hold the screen" hint.
  const int hintRow = confirmAction ? renderer.getLineHeight(SETTINGS.getReaderFontId(), SETTINGS.getReaderLineCompression()) : 0;
  const int bottomArea = std::max(bottom, metrics.buttonHintsHeight) + metrics.verticalSpacing + hintRow;
  return {x, y, renderer.getScreenWidth() - contentLeft - contentRight - 2 * metrics.contentSidePadding,
          renderer.getScreenHeight() - y - bottomArea};
}

void WebTextViewActivity::prepareSdFonts(const size_t from) {
  bool sd = false;
  for (int f = 0; f < WebText::FACE_COUNT; f++) sd = sd || renderer.isSdCardFont(fonts[f]);
  if (!sd || from >= text.size()) return;
  size_t n = std::min(SD_FONT_CHUNK, text.size() - from);
  while (n > 1 && from + n < text.size() && (static_cast<unsigned char>(text[from + n]) & 0xC0) == 0x80) n--;
  fontScratch.assign(text, from, n);
  for (int f = 0; f < WebText::FACE_COUNT; f++) {
    if (f > 0 && fonts[f] == fonts[f - 1]) continue;
    if (renderer.isSdCardFont(fonts[f])) renderer.ensureSdCardFontReady(fonts[f], fontScratch.c_str(), 0x03);
  }
}

bool WebTextViewActivity::layoutAt(const size_t index) {
  if (index >= starts.size() || layoutFailed) return false;
  prepareSdFonts(starts[index].off);
  RendererMetrics metrics(*this);
  WebText::Pos next;
  const bool reachedEnd =
      WebText::layoutPage(text.c_str(), text.size(), starts[index], metrics, area.width,
                          index == 0 ? area.height - firstPageOffset() : area.height, lines, next,
                          linkHandler ? &pageLinks : nullptr);
  if (index + 1 == starts.size() && !ended) {
    if (reachedEnd) {
      ended = true;
    } else if (next.off <= starts[index].off && next.flags == starts[index].flags) {
      // No progress: cannot happen (a page always takes at least one line), but never loop forever.
      LOG_ERR("WTV", "layout made no progress at %u", static_cast<unsigned>(next.off));
      ended = true;
    } else {
      starts.push_back(next);
    }
  }
  return true;
}

bool WebTextViewActivity::ensurePage(const size_t index) {
  while (starts.size() <= index && !ended) {
    if (!layoutAt(starts.size() - 1)) return false;
  }
  return index < starts.size();
}

void WebTextViewActivity::loop() {
  if (layoutFailed) {
    finish();
    return;
  }
  int sx = 0;
  int sy = 0;
  const bool longPress = confirmAction && mappedInput.wasScreenLongPress(sx, sy);
  const bool headerLongPress = longPress && HeaderBackTapTarget::containsUnpadded(sx, sy);
  if (headerLongPress || mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    finish();
    return;
  }
  if (confirmAction && longPress) {  // touch screens have no Confirm button: hold the text
    haptic_feedback::touchAction(true);
    confirmAction();
    finish();
    return;
  }
  if (confirmAction && mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    confirmAction();
    finish();
    return;
  }

  auto page = std::atomic_ref(currentPage);
  const auto turn = [this, &page](const bool forward) {
    if (forward) {
      bool ok;
      {
        RenderLock lock;  // blocks while a refresh is drawing; may lay out the page after the current one
        ok = ensurePage(static_cast<size_t>(page.load()) + 1);
      }
      if (!ok) return false;
      page++;
    } else {
      if (page.load() <= 0) return false;
      page--;
    }
    if (pageObserver) pageObserver(page.load());
    requestUpdate();
    return true;
  };

  if (addressAction) {  // tap on the header = address line: type a new address
    int hx = 0;
    int hy = 0;
    if (mappedInput.wasScreenTapped(hx, hy) && hy < area.y && !HeaderBackTapTarget::contains(hx, hy)) {
      haptic_feedback::touchAction();
      addressAction();
      finish();
      return;
    }
  }

  if (linkHandler) {  // a tap on inline link text (checked before the page-turn tap zones)
    int tx = 0;
    int ty = 0;
    if (mappedInput.wasScreenTapped(tx, ty) && ty >= area.y) {
      LinkBox hit{};
      bool found;
      {
        RenderLock lock;
        found = hitTestLink(tx, ty, hit);
        if (found) {  // flash: a 2 px frame around the link, shown at once
          const int pad = 3;
          const int x = hit.x0 - pad, y = hit.y0 - pad, w = hit.x1 - hit.x0 + 2 * pad, h = hit.y1 - hit.y0 + 2 * pad;
          renderer.fillRect(x, y, w, 2, true);
          renderer.fillRect(x, y + h - 2, w, 2, true);
          renderer.fillRect(x, y, 2, h, true);
          renderer.fillRect(x + w - 2, y, 2, h, true);
          renderer.displayBuffer();
        }
      }
      if (found) {
        const std::string url = WebText::linkUrl(text.c_str(), text.size(), hit.tagOff);
        if (!url.empty()) {
          haptic_feedback::touchAction();
          linkHandler(url);
          requestUpdate();  // redraws the page without the frame if the handler stayed here
          return;
        }
        requestUpdate();
      }
    }
  }

  if (linkAction && !linkHandler) {  // a tap on a "[n]" marker opens that link (checked before the page-turn tap zones)
    int tx = 0;
    int ty = 0;
    if (mappedInput.wasScreenTapped(tx, ty)) {
      int hit = 0;
      {
        RenderLock lock;
        for (const auto& h : linkHits) {
          if (tx >= h.x0 && tx < h.x1 && ty >= h.y0 && ty < h.y1) {
            hit = h.n;
            break;
          }
        }
      }
      if (hit > 0) {
        haptic_feedback::touchAction();
        linkAction(hit);
        finish();
        return;
      }
    }
  }

  const auto touch = ReaderUtils::detectTouchPageTurn(renderer, mappedInput, false, /*reserveReaderMenuTap=*/false);
  if (touch.prev || touch.next) {
    if (turn(touch.next)) haptic_feedback::touchAction();
    return;
  }
  const auto frontButtons = ReaderUtils::getFrontPageTurnButtons(mappedInput);
  buttonNavigator.onPressAndContinuous({MappedInputManager::Button::PageForward, frontButtons.next},
                                       [&turn] { turn(true); });
  buttonNavigator.onPressAndContinuous({MappedInputManager::Button::PageBack, frontButtons.previous},
                                       [&turn] { turn(false); });

  // Idle: lay out one more page per tick so the page count becomes known. Never blocks a refresh.
  if (!ended) {
    RenderLock lock(RenderLock::Mode::Try);
    if (lock.ownsLock() && !ended) layoutAt(starts.size() - 1);
  }
}

// Screen boxes of the link rects of the page that is about to be drawn (body = the text area of that page).
void WebTextViewActivity::collectLinkBoxes(const BodyArea& body) {
  linkBoxes.clear();
  for (const auto& r : pageLinks.rects) {
    if (r.line >= lines.size() || r.link >= pageLinks.tagOffs.size()) continue;
    const auto& line = lines[r.line];
    const int lineH = renderer.getLineHeight(fontFor(line.face), compression);
    const int y = body.y + line.y;
    linkBoxes.push_back({static_cast<int16_t>(body.x + r.x0), static_cast<int16_t>(y),
                         static_cast<int16_t>(body.x + r.x1), static_cast<int16_t>(y + lineH),
                         pageLinks.tagOffs[r.link]});
  }
}

// Link under a tap: inside a box padded by 8 px, else the nearest box within 24 px.
bool WebTextViewActivity::hitTestLink(const int tx, const int ty, LinkBox& out) const {
  long best = -1;
  for (const auto& b : linkBoxes) {
    const long dx = tx < b.x0 ? b.x0 - tx : (tx >= b.x1 ? tx - b.x1 + 1 : 0);
    const long dy = ty < b.y0 ? b.y0 - ty : (ty >= b.y1 ? ty - b.y1 + 1 : 0);
    if (dx > 24 || dy > 24) continue;
    const long d2 = dx * dx + dy * dy;
    if (d2 > 24L * 24L) continue;
    if (best < 0 || d2 < best) {
      best = d2;
      out = b;
    }
  }
  return best >= 0;
}

// Finds every "[digits]" marker of the lines on this page and keeps its (padded) screen box for taps.
void WebTextViewActivity::collectLinkHits(const BodyArea& body) {
  linkHits.clear();
  if (!linkAction) return;
  char buf[WebText::MAX_LINE_BYTES + 1];
  for (const auto& line : lines) {
    if (line.len == 0) continue;
    WebText::decode(text.c_str() + line.start, line.len, buf, sizeof(buf));
    const int font = fontFor(line.face);
    const auto style = styleFor(line.face);
    const int lineH = renderer.getLineHeight(font, compression);
    for (char* p = buf; *p; p++) {
      if (*p != '[') continue;
      char* q = p + 1;
      int n = 0;
      while (*q >= '0' && *q <= '9' && n < 100000) n = n * 10 + (*q++ - '0');
      if (q == p + 1 || *q != ']' || n <= 0) continue;
      const char saveStart = *p;
      *p = '\0';
      const int x0 = body.x + line.x + renderer.getTextAdvanceX(font, buf, style);
      *p = saveStart;
      const char saveEnd = q[1];
      q[1] = '\0';
      const int x1 = body.x + line.x + renderer.getTextAdvanceX(font, buf, style);
      q[1] = saveEnd;
      const int y = body.y + line.y;
      // Underline the marker, and the link text just before it when that text is on this line.
      int ux0 = x0;
      const char* lt = linkTextOf ? linkTextOf(n) : "";
      const size_t ltLen = lt ? std::strlen(lt) : 0;
      const size_t before = static_cast<size_t>(p - buf);  // bytes of this line before the marker
      if (ltLen > 0 && before > ltLen && p[-1] == ' ' && std::strncmp(p - 1 - ltLen, lt, ltLen) == 0) {
        char* start = p - 1 - ltLen;
        const char saved = *start;
        *start = '\0';
        ux0 = body.x + line.x + renderer.getTextAdvanceX(font, buf, style);
        *start = saved;
      }
      if (linkHits.size() < 64) {
        linkHits.push_back({static_cast<int16_t>(ux0 - 24), static_cast<int16_t>(y - 8),
                            static_cast<int16_t>(x1 + 24), static_cast<int16_t>(y + lineH + 8),
                            static_cast<int16_t>(ux0), static_cast<int16_t>(x1), static_cast<int16_t>(y + lineH + 2),
                            n});
      }
      p = q;
    }
  }
}

void WebTextViewActivity::drawBody(const BodyArea& body) const {
  char buf[WebText::MAX_LINE_BYTES + 1];
  for (const auto& line : lines) {
    if (line.len == 0) continue;
    WebText::decode(text.c_str() + line.start, line.len, buf, sizeof(buf));
    renderer.drawText(fontFor(line.face), body.x + line.x, body.y + line.y, buf, true, styleFor(line.face));
  }
}

void WebTextViewActivity::render(RenderLock&&) {
  int page = std::atomic_ref(currentPage).load();
  if (!ensurePage(static_cast<size_t>(page)) && static_cast<size_t>(page) >= starts.size()) {
    // A restored page index (setInitialPage) past the end of the text: show the last page.
    page = static_cast<int>(starts.size()) - 1;
    std::atomic_ref(currentPage).store(page);
  }
  const size_t index = std::min<size_t>(static_cast<size_t>(page), starts.size() - 1);
  layoutAt(index);
  BodyArea textArea = area;  // page 1 with a picture: text starts below it
  if (index == 0 && headerH > 0) {
    textArea.y += firstPageOffset();
    textArea.height -= firstPageOffset();
  }
  collectLinkHits(textArea);
  collectLinkBoxes(textArea);
  renderer.clearScreen();

  const auto& metrics = UITheme::getInstance().getMetrics();
  const auto orientation = renderer.getOrientation();
  const bool isLandscapeCw = orientation == GfxRenderer::Orientation::LandscapeClockwise;
  const bool isLandscapeCcw = orientation == GfxRenderer::Orientation::LandscapeCounterClockwise;
  const bool isInverted = orientation == GfxRenderer::Orientation::PortraitInverted;
  const int hintGutterWidth = (isLandscapeCw || isLandscapeCcw) ? metrics.sideButtonHintsWidth : 0;
  const int contentX = isLandscapeCw ? hintGutterWidth : 0;
  const int contentWidth = renderer.getScreenWidth() - hintGutterWidth;
  const int contentY = isInverted ? metrics.buttonHintsHeight : 0;

  char counter[24] = {};
  if (ended) {
    if (starts.size() > 1) snprintf(counter, sizeof(counter), "%d/%u", page + 1, static_cast<unsigned>(starts.size()));
  } else {
    snprintf(counter, sizeof(counter), "%d/?", page + 1);
  }
  GUI.drawHeader(renderer, Rect{contentX, contentY + metrics.topPadding, contentWidth, metrics.headerHeight},
                 title.c_str(), counter[0] ? counter : nullptr);

  if (index == 0 && headerH > 0) {  // picture, centered at the top of page 1 (1-bit part of the cached BMP)
    HalFile f;
    if (Storage.openFileForRead("WTV", headerImagePath, f)) {
      Bitmap bmp(f);
      if (bmp.parseHeaders() == BmpReaderError::Ok) {
        renderer.drawBitmap(bmp, area.x + (area.width - headerW) / 2, area.y, headerW, headerH, 0, 0);
      }
      f.close();
    }
  }

  // Two-pass draw inside a prewarm scope (same as the dictionary viewer / reader) so SD font glyphs load in one batch.
  auto* fcm = renderer.getFontCacheManager();
  if (fcm) {
    auto scope = fcm->createPrewarmScope();
    drawBody(textArea);  // scan pass
    scope.endScanAndPrewarm();
    drawBody(textArea);
  } else {
    drawBody(textArea);
  }

  for (const auto& h : linkHits) renderer.drawLine(h.ux0, h.uy, h.ux1, h.uy, true);  // underline the links
  for (const auto& b : linkBoxes) renderer.drawLine(b.x0, b.y1 + 1, b.x1, b.y1 + 1, true);  // inline links

  const bool hasNext = !ended || static_cast<size_t>(page) + 1 < starts.size();
  const auto labels = mappedInput.mapLabels(tr(STR_BACK), confirmAction ? confirmLabel.c_str() : "",
                                            (page > 0 ? "<" : ""), (hasNext ? ">" : ""));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  if (confirmAction) {
    const std::string hint = "Hold the screen: " + confirmLabel;
    const int hintFont = fonts[WebText::FACE_BODY];
    const int hintLineHeight = renderer.getLineHeight(hintFont, compression);
    renderer.drawText(hintFont, area.x, renderer.getScreenHeight() - hintLineHeight - 2, hint.c_str(), true,
                      EpdFontFamily::BOLD);
  }
  renderer.displayBuffer();
}

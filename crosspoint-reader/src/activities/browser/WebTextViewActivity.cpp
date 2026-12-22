#include "WebTextViewActivity.h"

#include <Arduino.h>
#include <Bitmap.h>
#include <FontCacheManager.h>
#include <FreeInkUIIcon.h>
#include <GfxRenderer.h>
#include <HalStorage.h>
#include <I18n.h>
#include <Logging.h>

#include <algorithm>
#include <atomic>
#include <cstdio>

#include "CrossPointSettings.h"
#include "HapticFeedback.h"
#include "activities/reader/ReaderUtils.h"
#include "components/HeaderBackTapTarget.h"
#include "components/UITheme.h"
#include "components/UiAppHelpers.h"
#include "components/icons/opdsIcons.h"
#include "components/icons/readerToolbarIcons.h"
#include "components/icons/search32.h"
#include "fontIds.h"

namespace {
constexpr size_t SD_FONT_CHUNK = 1536;  // source bytes preloaded per page for SD card fonts

// Browser mode, logical units.
constexpr int STATUS_STRIP_BOTTOM = 44;  // no touch target above this line
constexpr int BACK_CELL_W = 64;          // header back button plus its touch padding
constexpr int MENU_CELL_W = 58;
constexpr int ADDRESS_BOX_H = 42;
constexpr int BOTTOM_BAR_H = 52;  // visible part, above the bezel inset
constexpr int BOX_RADIUS = 8;
constexpr int SEARCH_ICON_SIZE = 22;
constexpr int LINK_REACH_PANEL_PX = 24;
constexpr unsigned long PAGE_COUNT_BUDGET_MS = 150;  // per frame, to show "Page 1 of 3" on short pages

bool inside(const Rect& r, const int x, const int y) {
  return x >= r.x && x < r.x + r.width && y >= r.y && y < r.y + r.height;
}

void drawIconIn(const GfxRenderer& renderer, const freeink::Icon& icon, const int cx, const int cy, const int size) {
  auto target = makeUiTarget(renderer);
  target.bitmap(freeink::ui::Rect{static_cast<int16_t>(cx - size / 2), static_cast<int16_t>(cy - size / 2),
                                  static_cast<int16_t>(size), static_cast<int16_t>(size)},
                freeink::ui::bitmapFromIcon(icon), freeink::ui::BitmapMode::Contain);
}

// Outlined box with the search glyph and one line of text.
void drawInputBox(const GfxRenderer& renderer, const Rect& box, const char* label, const bool placeholder) {
  constexpr int PAD = 10;
  renderer.drawRoundedRect(box.x, box.y, box.width, box.height, 1, BOX_RADIUS, true);
  drawIconIn(renderer, icon_search_32, box.x + PAD + SEARCH_ICON_SIZE / 2, box.y + box.height / 2, SEARCH_ICON_SIZE);
  const auto style = placeholder ? EpdFontFamily::REGULAR : EpdFontFamily::BOLD;
  const int textX = box.x + PAD + SEARCH_ICON_SIZE + 8;
  const std::string shown = renderer.truncatedText(UI_12_FONT_ID, label, box.x + box.width - PAD - textX, style);
  renderer.drawText(UI_12_FONT_ID, textX, box.y + (box.height - renderer.getLineHeight(UI_12_FONT_ID)) / 2,
                    shown.c_str(), true, style);
}
}  // namespace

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
  if (hasBottomBar()) layoutBars();
  layoutFailed = area.width <= 0 || area.height - firstPageOffset() <= 0;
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
  const int bottomArea = hasBottomBar() ? bottom + BOTTOM_BAR_H + 8
                                        : std::max(bottom, metrics.buttonHintsHeight) + metrics.verticalSpacing;
  return {x, y, renderer.getScreenWidth() - contentLeft - contentRight - 2 * metrics.contentSidePadding,
          renderer.getScreenHeight() - y - bottomArea};
}

// Touch cells of the bars and the search box. Uses `area`, so bodyArea() comes first.
void WebTextViewActivity::layoutBars() {
  const auto& metrics = UITheme::getInstance().getMetrics();
  int top, right, bottom, left;
  renderer.getOrientedViewableTRBL(&top, &right, &bottom, &left);
  const int x0 = area.x - metrics.contentSidePadding;
  const int x1 = area.x + area.width + metrics.contentSidePadding;
  const int headerBottom = area.y - metrics.verticalSpacing;
  const int cellTop = headerBottom - metrics.topPadding - metrics.headerHeight + STATUS_STRIP_BOTTOM;
  menuCell = Rect(x1 - MENU_CELL_W, cellTop, MENU_CELL_W, headerBottom - cellTop);
  addressCell = Rect(x0 + BACK_CELL_W, cellTop, x1 - x0 - BACK_CELL_W - MENU_CELL_W, headerBottom - cellTop);
  // The cells reach down to the glass edge, over the part hidden by the bezel.
  bottomBar = Rect(x0, renderer.getScreenHeight() - bottom - BOTTOM_BAR_H, x1 - x0, BOTTOM_BAR_H + bottom);
  searchBox = Rect(area.x, area.y + pictureOffset() + 2, area.width, SEARCH_BOX_H);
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
                          browserMode || linkHandler ? &pageLinks : nullptr);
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

bool WebTextViewActivity::turnPage(const bool forward) {
  auto page = std::atomic_ref(currentPage);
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
}

// Opens the link at (or within `reach` of) a tap. True when a link was hit.
bool WebTextViewActivity::openLinkAt(const int tx, const int ty, const int reach) {
  LinkBox hit{};
  {
    RenderLock lock;
    if (!hitTestLink(tx, ty, reach, hit)) return false;
    // flash: a 2 px frame around the link, shown at once
    const int pad = 3;
    const int x = hit.x0 - pad, y = hit.y0 - pad, w = hit.x1 - hit.x0 + 2 * pad, h = hit.y1 - hit.y0 + 2 * pad;
    renderer.fillRect(x, y, w, 2, true);
    renderer.fillRect(x, y + h - 2, w, 2, true);
    renderer.fillRect(x, y, 2, h, true);
    renderer.fillRect(x + w - 2, y, 2, h, true);
    renderer.displayBuffer();
  }
  const std::string url = WebText::linkUrl(text.c_str(), text.size(), hit.tagOff);
  const auto& handler = browserMode ? browser.onLink : linkHandler;
  if (!url.empty() && handler) {
    haptic_feedback::touchAction();
    handler(url);
    if (browserMode) {
      finish();
      return true;
    }
  }
  requestUpdate();  // redraws the page without the frame if the viewer stays
  return true;
}

// Bars first, then the search box and links, so a near link never takes a bar tap; the rest turns pages.
void WebTextViewActivity::handleBrowserTap(const int tx, const int ty) {
  const auto choose = [this](const std::function<void()>& action) {
    if (!action) return;
    haptic_feedback::touchAction();
    action();
    finish();
  };
  if (browserMode && inside(menuCell, tx, ty)) {
    choose(browser.onMenu);
    return;
  }
  if (browserMode && inside(addressCell, tx, ty)) {
    choose(browser.onAddress);
    return;
  }
  if (ty < menuCell.y + menuCell.height) return;  // rest of the header
  if (ty >= bottomBar.y) {
    // Thirds: previous, page number (not a button), next. turnPage() refuses where no chevron is drawn.
    const int third = bottomBar.width / 3;
    const bool prev = tx < bottomBar.x + third;
    const bool next = tx >= bottomBar.x + bottomBar.width - third;
    if ((prev || next) && turnPage(next)) haptic_feedback::touchAction();
    return;
  }
  if (hasSearchBox() && std::atomic_ref(currentPage).load() == 0) {
    constexpr int PAD = 5;
    const Rect touch(searchBox.x - PAD, searchBox.y - PAD, searchBox.width + 2 * PAD, searchBox.height + 2 * PAD);
    if (inside(touch, tx, ty)) {
      choose(browser.onSearch);
      return;
    }
  }
  const int reach = static_cast<int>(LINK_REACH_PANEL_PX / renderer.uiScale() + 0.5f);
  if (openLinkAt(tx, ty, reach)) return;
  if (turnPage(tx >= renderer.getScreenWidth() / 3)) haptic_feedback::touchAction();
}

void WebTextViewActivity::loop() {
  if (layoutFailed) {
    finish();
    return;
  }
  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    finish();
    return;
  }

  if (hasBottomBar()) {  // does not depend on the reader's touch settings
    int tx = 0;
    int ty = 0;
    if (std::atomic_ref(firstDrawDone).load()) {
      if (mappedInput.wasScreenTapped(tx, ty)) {
        handleBrowserTap(tx, ty);
        return;
      }
      const auto dir = mappedInput.wasSwipe();
      if (dir == MappedInputManager::SwipeDir::Left || dir == MappedInputManager::SwipeDir::Right) {
        if (turnPage(dir == MappedInputManager::SwipeDir::Left)) haptic_feedback::touchAction();
        return;
      }
    }
  } else {
    if (linkHandler) {  // a tap on inline link text (checked before the page-turn tap zones)
      int tx = 0;
      int ty = 0;
      if (mappedInput.wasScreenTapped(tx, ty) && ty >= area.y && openLinkAt(tx, ty, 24)) return;
    }
    const auto touch = ReaderUtils::detectTouchPageTurn(renderer, mappedInput, false, /*reserveReaderMenuTap=*/false);
    if (touch.prev || touch.next) {
      if (turnPage(touch.next)) haptic_feedback::touchAction();
      return;
    }
  }
  const auto frontButtons = ReaderUtils::getFrontPageTurnButtons(mappedInput);
  buttonNavigator.onPressAndContinuous({MappedInputManager::Button::PageForward, frontButtons.next},
                                       [this] { turnPage(true); });
  buttonNavigator.onPressAndContinuous({MappedInputManager::Button::PageBack, frontButtons.previous},
                                       [this] { turnPage(false); });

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

// Link under a tap: the nearest box within `reach`.
bool WebTextViewActivity::hitTestLink(const int tx, const int ty, const int reach, LinkBox& out) const {
  long best = -1;
  for (const auto& b : linkBoxes) {
    const long dx = tx < b.x0 ? b.x0 - tx : (tx >= b.x1 ? tx - b.x1 + 1 : 0);
    const long dy = ty < b.y0 ? b.y0 - ty : (ty >= b.y1 ? ty - b.y1 + 1 : 0);
    if (dx > reach || dy > reach) continue;
    const long d2 = dx * dx + dy * dy;
    if (d2 > static_cast<long>(reach) * reach) continue;
    if (best < 0 || d2 < best) {
      best = d2;
      out = b;
    }
  }
  return best >= 0;
}

void WebTextViewActivity::drawTopBar() const {
  // In line with the back arrow (its rect was recorded by drawHeader just before).
  const int cellMid = addressCell.y + addressCell.height / 2;
  const int mid = HeaderBackTapTarget::w > 0 ? HeaderBackTapTarget::y + HeaderBackTapTarget::h / 2 : cellMid;
  const int boxMax = addressCell.y + addressCell.height - ADDRESS_BOX_H - 6;
  const int boxY = std::min(mid - ADDRESS_BOX_H / 2, boxMax);
  drawInputBox(renderer, Rect(addressCell.x, boxY, addressCell.width, ADDRESS_BOX_H), browser.addressText.c_str(),
               browser.addressIsPlaceholder);
  drawIconIn(renderer, icon_reader_more_24, menuCell.x + menuCell.width / 2, boxY + ADDRESS_BOX_H / 2, 28);
}

void WebTextViewActivity::drawBottomBar(const int page) const {
  constexpr int ICON = 32;
  renderer.drawLine(0, bottomBar.y, renderer.getScreenWidth() - 1, bottomBar.y, true);
  const int mid = bottomBar.y + BOTTOM_BAR_H / 2;
  const int third = bottomBar.width / 3;
  const int pages = static_cast<int>(starts.size());  // all pages only when `ended`
  if (page > 0) drawIconIn(renderer, icon_page_prev_32, bottomBar.x + third / 2, mid, ICON);
  if (!ended || page + 1 < pages) {
    drawIconIn(renderer, icon_page_next_32, bottomBar.x + bottomBar.width - third / 2, mid, ICON);
  }
  if (ended && pages <= 1) return;
  char label[32];
  if (ended) {
    snprintf(label, sizeof(label), "Page %d of %d", page + 1, pages);
  } else {
    snprintf(label, sizeof(label), "Page %d", page + 1);
  }
  const int w = renderer.getTextWidth(UI_12_FONT_ID, label);
  renderer.drawText(UI_12_FONT_ID, bottomBar.x + (bottomBar.width - w) / 2,
                    mid - renderer.getLineHeight(UI_12_FONT_ID) / 2, label);
}

void WebTextViewActivity::drawSearchBox() const {
  drawInputBox(renderer, searchBox, browser.searchLabel.c_str(), /*placeholder=*/true);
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
  if (starts.empty()) return;  // a late draw request of the screen below can arrive before onEnter()
  int page = std::atomic_ref(currentPage).load();
  if (!ensurePage(static_cast<size_t>(page)) && static_cast<size_t>(page) >= starts.size()) {
    // A restored page index (setInitialPage) past the end of the text: show the last page.
    page = static_cast<int>(starts.size()) - 1;
    std::atomic_ref(currentPage).store(page);
  }
  const size_t index = std::min<size_t>(static_cast<size_t>(page), starts.size() - 1);
  if (hasBottomBar()) {  // count a short text to its end now, so the bar can say "Page 1 of 3"
    const unsigned long t0 = millis();
    while (!ended && millis() - t0 < PAGE_COUNT_BUDGET_MS) {
      if (!layoutAt(starts.size() - 1)) break;
    }
  }
  layoutAt(index);
  BodyArea textArea = area;  // page 1 with a picture or search box: text starts below it
  if (index == 0 && firstPageOffset() > 0) {
    textArea.y += firstPageOffset();
    textArea.height -= firstPageOffset();
  }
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

  const Rect header{contentX, contentY + metrics.topPadding, contentWidth, metrics.headerHeight};
  if (browserMode) {
    GUI.drawHeader(renderer, header, "");  // empty, not nullptr: keeps the back arrow
    drawTopBar();
    if (index == 0 && hasSearchBox()) drawSearchBox();
  } else {
    char counter[24] = {};
    if (pageBar) {
      // the bar shows the page number
    } else if (ended) {
      if (starts.size() > 1) {
        snprintf(counter, sizeof(counter), "%d/%u", page + 1, static_cast<unsigned>(starts.size()));
      }
    } else {
      snprintf(counter, sizeof(counter), "%d/?", page + 1);
    }
    GUI.drawHeader(renderer, header, title.c_str(), counter[0] ? counter : nullptr);
  }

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

  for (const auto& b : linkBoxes) renderer.drawLine(b.x0, b.y1 + 1, b.x1, b.y1 + 1, true);  // inline links

  if (hasBottomBar()) {
    drawBottomBar(page);
  } else {
    const bool hasNext = !ended || static_cast<size_t>(page) + 1 < starts.size();
    const auto labels = mappedInput.mapLabels(tr(STR_BACK), "", (page > 0 ? "<" : ""), (hasNext ? ">" : ""));
    GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  }
  renderer.displayBuffer();
  std::atomic_ref(firstDrawDone).store(true);
}

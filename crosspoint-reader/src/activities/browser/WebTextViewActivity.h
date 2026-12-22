#pragma once

#include <EpdFontFamily.h>
#include <GfxRenderer.h>

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "WebTextLayout.h"
#include "activities/Activity.h"
#include "components/themes/BaseTheme.h"
#include "util/ButtonNavigator.h"

// Low-RAM paged text view for the web browser (replacement for DictionaryDefinitionActivity there).
// Takes the "readable" XHTML of WebPageProbe, keeps it as one string (PSRAM, owned by this activity)
// and lays out ONE page at a time on demand. Only the 8-byte start position of each page is cached.
// Internal RAM use: a few hundred bytes of line table + 8 bytes per page + the activity object.
class WebTextViewActivity final : public Activity {
 public:
  WebTextViewActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, std::string title, std::string readable,
                      bool htmlDefinition = true)
      : Activity("WebTextView", renderer, mappedInput), title(std::move(title)), text(std::move(readable)) {
    (void)htmlDefinition;  // same signature as DictionaryDefinitionActivity; the input is always the readable XHTML
  }

  // Web browser look: address box and menu dots at the top, page bar at the bottom, optional search box on page 1.
  // The callbacks only record what to do; the viewer closes itself afterwards. They run without the RenderLock.
  struct BrowserConfig {
    std::string addressText;  // site name, page title or the placeholder
    bool addressIsPlaceholder = false;
    std::string searchLabel;  // empty = no search box
    std::function<void()> onAddress, onMenu, onSearch;
    std::function<void(const std::string& href)> onLink;  // href as written in the text (http(s), sd: or img:N)
  };
  // Call before the viewer starts. Without it the viewer looks and works as for RSS articles.
  void setBrowserMode(BrowserConfig config) {
    browser = std::move(config);
    browserMode = true;
  }

  // Only the page bar of the browser look, with its taps (saved pages). Call before the viewer starts.
  void setPageBar() { pageBar = true; }

  // Inline links without the browser look: a tap on link text (`<a href>` spans of the readable XHTML) calls
  // `handler(absoluteUrl)` after a short flash of the link. Unset = links are plain text. The viewer does NOT
  // close itself; the handler decides (usually it opens the page and finishes this activity).
  void setLinkHandler(std::function<void(const std::string& absoluteUrl)> handler) { linkHandler = std::move(handler); }

  // Page to open at (0 = first). Set before the viewer starts; a page past the end shows the last page.
  void setInitialPage(int page) { currentPage = page > 0 ? page : 0; }
  // Runs with the new page index (from 0) after every page turn; the web browser keeps it for NavCache.
  void setPageObserver(std::function<void(int)> observer) { pageObserver = std::move(observer); }
  int pageIndex() const { return currentPage; }
  // Optional picture (cached BMP path) drawn centered above the text of page 1. Set before the viewer starts.
  void setHeaderImage(std::string bmpPath) { headerImagePath = std::move(bmpPath); }

  void onEnter() override;
  void loop() override;
  void render(RenderLock&&) override;

 private:
  struct BodyArea {
    int x, y, width, height;
  };
  class RendererMetrics;

  BodyArea bodyArea() const;
  // All of these need the RenderLock (they touch `starts`, `ended` and `lines`).
  bool layoutAt(size_t index);       // fills `lines` for page `index` (must be <= starts.size()-1)
  bool ensurePage(size_t index);     // extends `starts` until `index` exists; false if the text ends before
  void prepareSdFonts(size_t from);  // preload SD-font glyphs of the next chunk of text (no-op for built-in fonts)
  int fontFor(uint8_t face) const { return fonts[face]; }
  EpdFontFamily::Style styleFor(uint8_t face) const {
    return face == WebText::FACE_BODY ? EpdFontFamily::REGULAR : EpdFontFamily::BOLD;
  }
  void drawBody(const BodyArea& body) const;

  std::string headerImagePath;  // empty = no picture
  int headerW = 0, headerH = 0;  // drawn size of the picture (0 = none); page 1's text starts headerH + margin lower
  // Height taken above the text of page 1: picture, then search box.
  int firstPageOffset() const { return pictureOffset() + (hasSearchBox() ? SEARCH_BOX_H + SEARCH_BOX_GAP : 0); }
  int pictureOffset() const { return headerH > 0 ? headerH + 8 : 0; }
  bool hasSearchBox() const { return browserMode && !browser.searchLabel.empty(); }

  // Browser mode. Sizes are logical units; the touch cells are fixed in onEnter().
  static constexpr int SEARCH_BOX_H = 54;
  static constexpr int SEARCH_BOX_GAP = 16;
  BrowserConfig browser;
  bool browserMode = false;
  bool pageBar = false;  // the bottom bar alone
  bool hasBottomBar() const { return browserMode || pageBar; }
  bool firstDrawDone = false;  // set by the render task; taps before the first frame belong to the old screen
  Rect menuCell, addressCell, bottomBar, searchBox;
  void layoutBars();
  void handleBrowserTap(int tx, int ty);
  bool openLinkAt(int tx, int ty, int reach);
  bool turnPage(bool forward);
  void drawTopBar() const;
  void drawBottomBar(int page) const;
  void drawSearchBox() const;

  std::string title;
  std::string text;  // readable XHTML; never copied
  BodyArea area{};
  int fonts[WebText::FACE_COUNT] = {};
  float compression = 1.0f;

  std::vector<WebText::Pos> starts;  // starts[n] = where page n begins; starts[0] is the text start
  std::vector<WebText::Line> lines;  // layout of the page last laid out (about 25 entries)
  std::string fontScratch;           // reused buffer for SD font preloading
  bool ended = false;                // starts holds every page; starts.size() is the page count
  bool layoutFailed = false;
  int currentPage = 0;

  std::function<void(const std::string&)> linkHandler;
  struct LinkBox {  // unpadded screen box of one link rect on the page last drawn
    int16_t x0, y0, x1, y1;
    uint32_t tagOff;
  };
  std::vector<LinkBox> linkBoxes;
  WebText::LinkTable pageLinks;  // link rects of `lines` (same page)
  void collectLinkBoxes(const BodyArea& body);
  bool hitTestLink(int tx, int ty, int reach, LinkBox& out) const;
  std::function<void(int)> pageObserver;
  ButtonNavigator buttonNavigator;
};

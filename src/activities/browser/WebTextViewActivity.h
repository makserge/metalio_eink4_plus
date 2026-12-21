#pragma once

#include <EpdFontFamily.h>
#include <GfxRenderer.h>

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "WebTextLayout.h"
#include "activities/Activity.h"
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

  // Extra action on hold-the-screen / Confirm (the web browser uses it for "Links"/"Address").
  // The viewer runs `action`, then closes itself.
  void setConfirmAction(std::string label, std::function<void()> action) {
    confirmLabel = std::move(label);
    confirmAction = std::move(action);
  }

  // A tap on a "[n]" link marker in the text runs `action(n)` (n counts from 1), then the viewer closes.
  void setLinkAction(std::function<void(int)> action) { linkAction = std::move(action); }
  // Text of link n (for underlining it); optional.
  void setLinkTextLookup(std::function<const char*(int)> lookup) { linkTextOf = std::move(lookup); }

  // Inline links: a tap on link text of the page (`<a href>` spans of the readable XHTML) calls
  // `handler(absoluteUrl)` after a short flash of the link. Unset = taps behave as before. The viewer does NOT
  // close itself; the handler decides (usually it opens the page and finishes this activity).
  void setLinkHandler(std::function<void(const std::string& absoluteUrl)> handler) { linkHandler = std::move(handler); }

  // A tap on the header (the address line) runs `action`, then the viewer closes.
  void setAddressAction(std::function<void()> action) { addressAction = std::move(action); }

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
  int firstPageOffset() const { return headerH > 0 ? headerH + 8 : 0; }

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

  struct LinkHit {  // screen box of one "[n]" marker on the page last drawn
    int16_t x0, y0, x1, y1;
    int16_t ux0, ux1, uy;  // underline: the link text before the marker (when on the same line) plus the marker
    int n;
  };
  std::function<const char*(int)> linkTextOf;
  void collectLinkHits(const BodyArea& body);
  std::function<void(int)> linkAction;
  std::function<void(const std::string&)> linkHandler;
  struct LinkBox {  // unpadded screen box of one link rect on the page last drawn
    int16_t x0, y0, x1, y1;
    uint32_t tagOff;
  };
  std::vector<LinkBox> linkBoxes;
  WebText::LinkTable pageLinks;  // link rects of `lines` (same page)
  void collectLinkBoxes(const BodyArea& body);
  bool hitTestLink(int tx, int ty, LinkBox& out) const;
  std::function<void()> addressAction;
  std::function<void(int)> pageObserver;
  std::vector<LinkHit> linkHits;

  std::string confirmLabel;
  std::function<void()> confirmAction;
  ButtonNavigator buttonNavigator;
};

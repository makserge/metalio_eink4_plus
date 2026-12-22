#pragma once
// inkbrowser fork: the saved articles of one feed (offline). Newest first, unread ones marked with a dot.
//   Tap: opens the article in WebTextViewActivity (the web browser's low-RAM paged viewer), like
//        WebReadLaterActivity opens saved pages, and marks it read. When RssSync saved the full web page
//        (<hash>.html), it is extracted with WebPageProbe ("sd:" address, lexbor in PSRAM) and shown instead
//        of the feed's own text.
//   Hold (or swipe): Mark read/unread, Mark all read, Delete.
//   Rows of articles with a picture show its thumbnail (CoverCache namespace rss::IMAGE_DIR, filled by
//   RssSync): a blank box first, the 1-bit icon once read from the SD card (outside the render lock). While
//   Wi-Fi is up, missing pictures are queued to the cover worker and filled in when they land.
#include <cstdint>
#include <string>

#include "activities/UiListActivity.h"
#include "components/OptionPopup.h"
#include "network/RssStore.h"

class RssArticleListActivity final : public UiListActivity {
 public:
  RssArticleListActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, uint32_t feedHash,
                         std::string feedTitle);

  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;

 private:
  const uint32_t feedHash;
  const std::string feedTitle;
  rss::RssIndex index;                    // PSRAM
  rss::PsVector<rss::PsString> lines;     // owned row text (2 strings per row), PSRAM
  rss::PsVector<freeink::ui::ListItem> rows;
  OptionPopup popup;
  std::string notice;

  // Thumbnails, one slot per row (UI task only; rows[i].icon is swapped under the render lock).
  enum : uint8_t { THUMB_LOAD = 0, THUMB_SHOWN = 1, THUMB_NONE = 2, THUMB_WAIT = 3 };
  rss::PsVector<uint8_t*> thumbBufs;   // PSRAM 1-bit icons (heap_caps_free), nullptr = blank / none
  rss::PsVector<uint8_t> thumbState;
  bool thumbsPending = false;  // some row is THUMB_LOAD
  bool cacheOpen = false;      // CoverCache serves rss::IMAGE_DIR for this screen
  bool cacheWorker = false;    // ... with its worker (Wi-Fi was up)
  uint32_t thumbGenSeen = 0;
  unsigned long thumbPollMs = 0;
  int thumbVisibleTop = -1;

  int listCount() const override { return static_cast<int>(rows.size()); }
  const char* headerTitle() const override { return feedTitle.c_str(); }
  void buildScreen(UiScreen& screen) override;
  void activateIndex(int index) override;
  void onRowLongPress(int index) override;
#if FREEINK_CAP_TOUCH
  bool canSwipeDelete(int i) const override { return i >= 0 && i < static_cast<int>(index.size()); }
  void swipeDelete(int i) override { onRowLongPress(i); }
#endif
  bool handleCustomInput() override;

  void buildRows();
  void releaseRows();
  void releaseRowsLocked();  // render lock already held (onExit runs under ActivityManager's lock)
  void openImageCache();
  void freeThumbsLocked();  // render lock held
  void loadThumbs();
  void requestVisibleThumbs();
  void openArticle(size_t i);
  void showActions(size_t i);
};

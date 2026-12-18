#pragma once
// inkbrowser fork: the saved articles of one feed (offline). Newest first, unread ones marked with a dot.
//   Tap: opens the article in WebTextViewActivity (the web browser's low-RAM paged viewer), like
//        WebReadLaterActivity opens saved pages, and marks it read. When RssSync saved the full web page
//        (<hash>.html), it is extracted with WebPageProbe ("sd:" address, lexbor in PSRAM) and shown instead
//        of the feed's own text.
//   Hold (or swipe): Mark read/unread, Mark all read, Delete.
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
  void render(RenderLock&&) override;

 private:
  const uint32_t feedHash;
  const std::string feedTitle;
  rss::RssIndex index;                    // PSRAM
  rss::PsVector<rss::PsString> lines;     // owned row text (2 strings per row), PSRAM
  rss::PsVector<freeink::ui::ListItem> rows;
  OptionPopup popup;
  std::string notice;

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
  void openArticle(size_t i);
  void showActions(size_t i);
};

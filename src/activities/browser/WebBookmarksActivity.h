#pragma once
// inkbrowser fork: list of the browser's bookmarks or history. Tap (or Confirm) on an entry finishes
// with a KeyboardResult whose text is the address to open; Back finishes cancelled. Hold an entry
// (or swipe it left) for "Delete"; the history list also offers "Clear all".
#include <vector>

#include "WebBookmarks.h"
#include "activities/UiListActivity.h"
#include "components/OptionPopup.h"

class WebBookmarksActivity final : public UiListActivity {
 public:
  enum class Mode : uint8_t { Bookmarks, History };

  WebBookmarksActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, Mode mode);

  void onEnter() override;
  void render(RenderLock&&) override;

 private:
  const Mode mode;
  WebEntryList list;                              // all entry text lives in one PSRAM block
  std::vector<freeink::ui::ListItem> rowItems_;   // views into `list`; rebuilt only when the list reloads
  OptionPopup popup;

  int listCount() const override { return static_cast<int>(rowItems_.size()); }
  void buildScreen(UiScreen& screen) override;
  void activateIndex(int index) override;
  void onRowLongPress(int index) override;
#if FREEINK_CAP_TOUCH
  bool canSwipeDelete(int index) const override { return index >= 0 && index < listCount(); }
  void swipeDelete(int index) override { onRowLongPress(index); }
#endif
  bool handleCustomInput() override;
  void onBackButton() override;
  const char* headerTitle() const override;

  void reload();
  void showActions(int index);
};

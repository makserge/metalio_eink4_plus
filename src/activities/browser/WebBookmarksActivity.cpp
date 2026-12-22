#include "WebBookmarksActivity.h"

#include <GfxRenderer.h>
#include <Logging.h>

#include <cstring>

#include "BrowserUi.h"
#include "MappedInputManager.h"
#include "activities/RenderLock.h"
#include "components/CatalogScreens.h"
#include "components/UITheme.h"
#include "fontIds.h"

namespace fui = freeink::ui;

static_assert(WebBookmarks::MAX_BOOKMARKS <= 255 && WebBookmarks::MAX_HISTORY <= 255, "entryOfRow is uint8_t");

WebBookmarksActivity::WebBookmarksActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, const Mode mode)
    : UiListActivity("WebBookmarks", renderer, mappedInput, /*wantsTouchLongPress=*/true), mode(mode) {}

const char* WebBookmarksActivity::headerTitle() const { return mode == Mode::Bookmarks ? "Bookmarks" : "History"; }

void WebBookmarksActivity::onEnter() {
  UiListActivity::onEnter();
  reload();
}

// Loads the file into one PSRAM block and builds one row per web page. The rows point into that block and `sites`;
// the lock keeps the render task from drawing rows while they are replaced.
void WebBookmarksActivity::reload() {
  RenderLock lock(*this);
  rowItems_.clear();
  if (mode == Mode::Bookmarks)
    WebBookmarks::loadBookmarks(list);
  else
    WebBookmarks::loadHistory(list);
  entryOfRow.clear();
  sites.clear();
  for (size_t i = 0; i < list.size() && i < 256; i++) {
    if (std::strncmp(list[i].url, "sd:", 3) == 0) continue;
    entryOfRow.push_back(static_cast<uint8_t>(i));
    sites += BrowserUi::siteName(list[i].url);
    sites += '\0';
  }
  rowItems_.reserve(entryOfRow.size());
  const char* site = sites.data();  // `sites` does not change any more
  for (size_t row = 0; row < entryOfRow.size(); row++) {
    const WebEntry& e = list[entryOfRow[row]];
    fui::ListItem item;
    if (BrowserUi::readableTitle(e.title)) {
      item.label = e.title;
      item.subtitle = site;
    } else {
      item.label = site;
    }
    item.actionValue = static_cast<int16_t>(row);  // touch reports this as the row index
    rowItems_.push_back(item);
    site += std::strlen(site) + 1;
  }
  const int count = static_cast<int>(rowItems_.size());
  if (nav.selected >= count) nav.selected = count > 0 ? count - 1 : 0;
}

void WebBookmarksActivity::activateIndex(const int index) {
  if (popup.isActive()) return;
  if (index < 0 || index >= static_cast<int>(entryOfRow.size())) return;
  app.clearTapFlash();  // the row leaves this screen
  nav.selected = index;
  KeyboardResult result;
  result.text = list[entryOfRow[index]].url;
  setResult(ActivityResult(std::move(result)));
  finish();
}

void WebBookmarksActivity::onRowLongPress(const int index) {
  if (popup.isActive()) return;
  if (index < 0 || index >= static_cast<int>(entryOfRow.size())) return;
  app.clearTapFlash();
  nav.selected = index;
  showActions(index);
}

void WebBookmarksActivity::showActions(const int row) {
  const std::string url = list[entryOfRow[row]].url;  // the list may reload before the choice is made
  const char* const bookmarkOptions[] = {"Remove", "Cancel"};
  const char* const historyOptions[] = {"Remove", "Remove all", "Cancel"};
  const bool bm = mode == Mode::Bookmarks;
  popup.show(bm ? "Bookmark" : "History", rowItems_[row].label,
             bm ? bookmarkOptions : historyOptions, bm ? 2 : 3, 0, [this, url](const int choice) {
               if (choice == 0) {
                 if (mode == Mode::Bookmarks)
                   WebBookmarks::removeBookmark(url);
                 else
                   WebBookmarks::removeHistory(url);
               } else if (choice == 1 && mode == Mode::History) {
                 WebBookmarks::clearHistory();
               } else {
                 requestUpdate();
                 return;
               }
               reload();
               nav.follow(listCount());
               requestUpdate(true);
             });
  requestUpdate();
}

bool WebBookmarksActivity::handleCustomInput() {
  return popup.handleInput(mappedInput, [this] { requestUpdate(); });
}

void WebBookmarksActivity::onBackButton() {
  ActivityResult result;
  result.isCancelled = true;
  setResult(std::move(result));
  finish();
}

void WebBookmarksActivity::buildScreen(UiScreen& screen) {
  const auto& metrics = UITheme::getInstance().getMetrics();
  // Content below the header band GUI.drawHeader paints, above the button hints.
  const Rect safe = UITheme::getInstance().getScreenSafeArea(renderer, true, false);
  screen.setContentMarginFromScreen(
      fui::Insets{static_cast<int16_t>(safe.y + metrics.topPadding + metrics.headerHeight),
                  static_cast<int16_t>(renderer.getScreenWidth() - (safe.x + safe.width)),
                  static_cast<int16_t>(renderer.getScreenHeight() - (safe.y + safe.height) + metrics.buttonHintsHeight),
                  static_cast<int16_t>(safe.x)});
  screen.spacer(static_cast<int16_t>(metrics.verticalSpacing));

  if (rowItems_.empty()) {
    catalogCenteredBlock(screen, {{mode == Mode::Bookmarks ? "No bookmarks yet." : "Nothing visited yet."}});
    return;
  }

  fui::ListProps props;
  props.items = rowItems_.data();
  props.count = static_cast<uint16_t>(rowItems_.size());
  props.action = ACTION_ROW;
  props.inputMask = fui::InputTouch | fui::InputLongPress;  // tap opens, hold = actions; buttons stay in loop()
  syncListViewport(screen, props);
#if FREEINK_CAP_TOUCH
  configureSwipeDelete(screen, props);
#endif
  screen.list(props);
}

// On touch boards the button hints are empty; their band tells how to remove an entry.
void WebBookmarksActivity::drawFooter() {
  if (!mappedInput.hasTouch()) {
    UiListActivity::drawFooter();
    return;
  }
  if (!rowItems_.empty()) BrowserUi::drawFooterNote(renderer, "Hold an item for more");
}

void WebBookmarksActivity::render(RenderLock&& lock) {
  if (popup.processRender(renderer, mappedInput)) return;
  UiListActivity::render(std::move(lock));
}

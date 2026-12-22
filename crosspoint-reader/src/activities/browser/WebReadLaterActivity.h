#pragma once
// inkbrowser fork: the "Saved pages" screen of the web browser.
//   First row "Download N waiting pages", only when something waits: downloads them one after the other ("Stop", the
//          back arrow or the home gesture ends it). If Wi-Fi is not connected it opens the Wi-Fi picker first.
//   Next rows: the saved pages with their state and site.
//   Tap a downloaded page: it opens in the text viewer, no network needed. A tapped link opens in the browser; Back
//   returns to the saved page. Tap any other page: download. Hold (or swipe): Download again / Remove / Remove all.
#include <string>
#include <vector>

#include "WebReadLater.h"
#include "activities/UiListActivity.h"
#include "components/OptionPopup.h"

class WebReadLaterActivity final : public UiListActivity {
 public:
  // autoFetch: start fetching on entry when Wi-Fi is up, a book is not open and pages are queued.
  WebReadLaterActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, bool autoFetch = false);

  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;

 private:
  enum class Mode : uint8_t { List, Fetching };
  enum class Phase : uint8_t { Announce, Run };

  const bool autoFetch;
  bool autoFetchPending = false;
  Mode mode = Mode::List;
  WebReadLater::Queue queue;                    // PSRAM
  std::string lines;                            // row texts, each with its '\0' (one block)
  std::vector<freeink::ui::ListItem> rows;      // views into `lines`
  std::vector<int8_t> rowEntry;                 // queue index of a row, or ROW_NOTICE / ROW_DOWNLOAD
  static constexpr int8_t ROW_NOTICE = -1, ROW_DOWNLOAD = -2;
  OptionPopup popup;
  std::string notice;                           // last result, shown as a first row

  // Fetch batch.
  Phase phase = Phase::Announce;
  bool cancelled = false;
  bool goHomeAfter = false;                     // stopped by the home gesture
  int current = -1;                             // queue index being fetched
  int fetchTotal = 0, fetchDone = 0, fetchFailed = 0, netFailures = 0;
  // Ids already tried in this batch. An entry whose new state could not be saved (SD card full) is still
  // Queued on disk and must not be fetched again.
  uint32_t tried[WebReadLater::MAX_ENTRIES] = {};
  size_t triedCount = 0;
  bool wasTried(uint32_t id) const;
  std::string status1, status2, status3;        // text of the download screen

  int listCount() const override { return static_cast<int>(rows.size()); }
  const char* headerTitle() const override { return "Saved pages"; }
  bool preventAutoSleep() override { return mode == Mode::Fetching; }
  void buildScreen(UiScreen& screen) override;
  void activateIndex(int index) override;
  void onRowLongPress(int index) override;
#if FREEINK_CAP_TOUCH
  bool canSwipeDelete(int index) const override { return mode == Mode::List && entryAt(index) >= 0; }
  void swipeDelete(int index) override { onRowLongPress(index); }
#endif
  bool handleCustomInput() override;
  void drawFooter() override;

  int entryAt(int row) const {
    return row >= 0 && row < static_cast<int>(rowEntry.size()) ? rowEntry[row] : ROW_NOTICE;
  }
  void buildListRows();
  void showNotice(std::string text);  // back to the list with this first row
  void releaseRows();
  void setStatus(std::string s1, std::string s2, std::string s3);

  void openEntry(int entry);
  void showActions(int entry);
  void launchWifi();
  void startFetch();
  void runFetchStep();
  void pollStop();  // reads the touch while a download blocks this task
  void finishFetch(const char* problem);  // nullptr = all pages were tried
  static constexpr freeink::ui::ActionId ACTION_STOP = ACTION_USER;
  static void onStopEvent(const freeink::ui::ActionEvent& event, void* user);
};

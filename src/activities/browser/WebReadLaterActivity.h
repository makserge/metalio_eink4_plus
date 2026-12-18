#pragma once
// inkbrowser fork: the "Read later" screen of the web browser.
//   Row 0 ">> Fetch now": downloads every queued page, one after the other (Back cancels). If Wi-Fi is
//          not connected it opens the Wi-Fi picker first.
//   Next rows: the saved addresses, state Queued / Fetched (size) / Failed (reason).
//   Tap a fetched entry: its saved page opens in the same text viewer the browser uses, no network
//   needed. The viewer's "Links" button lists the page's links; tapping a link there adds it to the queue.
//   Tap a failed entry: queue it again. Hold (or swipe) an entry: Fetch again / Delete / Delete all.
// Opened from the browser's link list (see results/patches/web-readlater-hookup.patch) or from a menu.
#include <string>
#include <vector>

#include "WebPageProbe.h"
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
  enum class Mode : uint8_t { List, Fetching, Links };
  enum class Phase : uint8_t { Announce, Run };

  const bool autoFetch;
  bool autoFetchPending = false;
  Mode mode = Mode::List;
  WebReadLater::Queue queue;                    // PSRAM
  std::vector<std::string> lines;               // owned row text (2 strings per row)
  std::vector<freeink::ui::ListItem> rows;
  OptionPopup popup;
  std::string notice;                           // last result, shown in row 0

  // Offline page opened in the viewer (its link list is shown in Mode::Links).
  WebPageStats pageStats;
  bool showLinksAfterViewer = false;

  // Fetch batch.
  Phase phase = Phase::Announce;
  bool cancelled = false;
  int current = -1;                             // queue index being fetched
  int fetchTotal = 0, fetchDone = 0, fetchFailed = 0, netFailures = 0;
  std::string status1, status2, status3;        // text of the fetching screen
  bool wifiStarted = false;                     // this screen opened the Wi-Fi picker: restart on exit

  int listCount() const override { return static_cast<int>(rows.size()); }
  const char* headerTitle() const override;
  bool preventAutoSleep() override { return mode == Mode::Fetching; }
  void buildScreen(UiScreen& screen) override;
  void activateIndex(int index) override;
  void onRowLongPress(int index) override;
#if FREEINK_CAP_TOUCH
  bool canSwipeDelete(int index) const override { return mode == Mode::List && index >= 1 && index <= static_cast<int>(queue.size()); }
  void swipeDelete(int index) override { onRowLongPress(index); }
#endif
  bool handleCustomInput() override;
  void onBackButton() override;

  void addRow(const std::string& label, const std::string& subtitle);
  void finishRows();
  void buildListRows();
  void buildLinkRows();
  void releaseRows();
  void setStatus(std::string s1, std::string s2, std::string s3);

  void openEntry(int entry);
  void showActions(int entry);
  void launchWifi();
  void startFetch();
  void runFetchStep();
  void finishFetch(const std::string& message);
};

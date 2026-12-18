#pragma once
// inkbrowser fork: "News" (RSS / Atom) home screen, modeled on WebReadLaterActivity.
//   Row 0 ">> Sync now": fetches every feed on a background task (core 0) while this screen shows
//          progress (Back = stop). Opens the Wi-Fi picker first when Wi-Fi is down; Wi-Fi that this
//          screen started is switched off when the sync is done.
//   Row 1 ">> Add feed": address entry on the keyboard (RSS or Atom address, "https://" is added).
//   Row 2 ">> Add server" / "Server: <host>": a Fever aggregator (FreshRSS / Miniflux, see network/RssFever.h).
//          Tap = its articles (or the entry keyboards when none is set), hold = Change / Remove / Mark all read.
//          Sync now fetches the server first, then the feeds below.
//   Next rows: the feeds with unread / total counts and the last error. Tap = its articles
//          (RssArticleListActivity, works offline). Hold (or swipe) = Mark all read / Full pages / Remove.
#include <cstdint>
#include <string>
#include <vector>

#include "activities/UiListActivity.h"
#include "components/OptionPopup.h"
#include "network/RssStore.h"
#include "network/RssSync.h"

class RssFeedListActivity final : public UiListActivity {
 public:
  RssFeedListActivity(GfxRenderer& renderer, MappedInputManager& mappedInput);

  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;

 private:
  enum class Mode : uint8_t { List, Syncing };
  static constexpr int SERVER_ROW = 2;
  static constexpr int FIRST_FEED_ROW = 3;

  Mode mode = Mode::List;
  rss::RssStore store;                           // PSRAM
  rss::PsVector<rss::PsString> lines;            // owned row text (2 strings per row), PSRAM
  rss::PsVector<freeink::ui::ListItem> rows;
  rss::PsVector<int16_t> rowStore;                // store index of each feed row, -1 = not a feed row
  OptionPopup popup;
  std::string notice;

  rss::RssSync::Runner runner;
  rss::RssSync::Progress shown;                  // last progress drawn
  unsigned long lastDrawMs = 0;
  bool stopping = false;
  std::string status1, status2, status3;
  bool wifiStarted = false;                      // this screen opened the Wi-Fi picker
  std::string pendingBase, pendingUser;           // server entry in progress (password is never kept here)

  int listCount() const override { return static_cast<int>(rows.size()); }
  const char* headerTitle() const override { return "News"; }
  bool preventAutoSleep() override { return mode == Mode::Syncing; }
  void buildScreen(UiScreen& screen) override;
  void activateIndex(int index) override;
  void onRowLongPress(int index) override;
#if FREEINK_CAP_TOUCH
  bool canSwipeDelete(int index) const override {
    return mode == Mode::List && index >= FIRST_FEED_ROW && index < static_cast<int>(rowStore.size()) &&
           rowStore[static_cast<size_t>(index)] >= 0;
  }
  void swipeDelete(int index) override { onRowLongPress(index); }
#endif
  bool handleCustomInput() override;

  void addRow(const std::string& label, const std::string& subtitle);
  void finishRows();
  void buildRows();
  void releaseRows();
  void releaseRowsLocked();  // render lock already held (onExit runs under ActivityManager's lock)
  void setStatus(std::string s1, std::string s2, std::string s3);

  void openFeed(size_t feed);
  void showActions(size_t feed);
  void addFeed();
  void editServer();        // keyboards: address, user, password (chained)
  void askServerUser();
  void askServerPassword();
  void showServerActions();
  void ensureServerFeed();  // virtual feed of the configured server in the store
  void launchWifi();
  void startSync();
  void pollSync();
  void finishSync();
};

#include "RssFeedListActivity.h"

#include <Arduino.h>
#include <GfxRenderer.h>
#include <Logging.h>
#include <Memory.h>
#include <WiFi.h>

#include <cstring>
#include <variant>

#include "MappedInputManager.h"
#include "RssArticleListActivity.h"
#include "SilentRestart.h"
#include "activities/RenderLock.h"
#include "activities/network/WifiSelectionActivity.h"
#include "activities/util/KeyboardEntryActivity.h"
#include "components/CatalogScreens.h"
#include "components/UITheme.h"

namespace fui = freeink::ui;
using rss::RssFeed;
using rss::RssStore;
namespace RssSync = rss::RssSync;

namespace {
bool wifiUp() { return WiFi.status() == WL_CONNECTED && WiFi.localIP() != IPAddress(0, 0, 0, 0); }

std::string hostOf(const char* url) {
  const char* p = std::strstr(url, "://");
  p = p ? p + 3 : url;
  const char* end = p;
  while (*end && *end != '/' && *end != '?' && *end != '#') end++;
  return std::string(p, static_cast<size_t>(end - p));
}

constexpr unsigned long kRedrawMs = 3000;  // e-ink: progress redraw at most every 3 s
}  // namespace

RssFeedListActivity::RssFeedListActivity(GfxRenderer& renderer, MappedInputManager& mappedInput)
    : UiListActivity("RssFeedList", renderer, mappedInput, /*wantsTouchLongPress=*/true) {}

void RssFeedListActivity::onEnter() {
  UiListActivity::onEnter();
  if (!store.load()) notice = "Feed list damaged - starting empty";
  buildRows();
}

void RssFeedListActivity::onExit() {
  if (runner.running()) runner.abort();
  UiListActivity::onExit();
  rss::RssSync::Results drop;
  if (runner.finished()) runner.collect(drop);  // (the destructor waits for a still running task)
  releaseRows();
  store.release();
  // Same as WebReadLaterActivity: Wi-Fi that this screen started is switched off by a restart (frees the
  // internal RAM Wi-Fi holds). finishSync() already switched the radio off when a sync completed.
  if (wifiStarted && WiFi.getMode() != WIFI_MODE_NULL) {
    WiFi.disconnect(false);
    delay(30);
    silentRestart();
  }
}

// ---- rows ---------------------------------------------------------------------------------------------------

void RssFeedListActivity::addRow(const std::string& label, const std::string& subtitle) {
  lines.emplace_back(label.c_str());
  lines.emplace_back(subtitle.c_str());
}

// Row views point into `lines`; call after the last addRow() so the strings never move.
void RssFeedListActivity::finishRows() {
  rows.clear();
  rows.reserve(lines.size() / 2);
  for (size_t i = 0; i + 1 < lines.size(); i += 2) {
    fui::ListItem item;
    item.label = lines[i].c_str();
    item.subtitle = lines[i + 1].c_str();
    item.actionValue = static_cast<int16_t>(rows.size());
    rows.push_back(item);
  }
  const int count = static_cast<int>(rows.size());
  if (nav.selected >= count) nav.selected = count > 0 ? count - 1 : 0;
}

void RssFeedListActivity::buildRows() {
  RenderLock lock(*this);
  rows.clear();
  lines.clear();
  mode = Mode::List;
  std::string syncInfo = notice;
  if (syncInfo.empty()) {
    if (store.size() == 0)
      syncInfo = "add a feed first";
    else
      syncInfo = std::to_string(store.size()) + " feeds, " + std::to_string(store.unreadTotal()) + " unread" +
                 (wifiUp() ? "" : " - tap to connect Wi-Fi");
  }
  addRow(">> Sync now", syncInfo);
  addRow(">> Add feed", "type the address of an RSS or Atom feed");
  for (size_t i = 0; i < store.size(); i++) {
    const RssFeed& f = store.at(i);
    std::string info = std::to_string(f.unread) + " unread of " + std::to_string(f.total);
    if (!f.error.empty()) info += std::string(" - ") + f.error.c_str();
    if (f.fullPages) info += " - full pages";
    info += " - " + hostOf(f.url.c_str());
    addRow(f.displayTitle(), info);
  }
  finishRows();
}

void RssFeedListActivity::releaseRows() {
  RenderLock lock(*this);
  rows.clear();
  rows.shrink_to_fit();
  lines.clear();
  lines.shrink_to_fit();
}

void RssFeedListActivity::setStatus(std::string s1, std::string s2, std::string s3) {
  RenderLock lock(*this);
  status1 = std::move(s1);
  status2 = std::move(s2);
  status3 = std::move(s3);
}

// ---- actions ----------------------------------------------------------------------------------------------------

void RssFeedListActivity::openFeed(const size_t feed) {
  const RssFeed& f = store.at(feed);
  const uint32_t hash = f.hash;
  auto screen = makeUniqueNoThrow<RssArticleListActivity>(renderer, mappedInput, hash, std::string(f.displayTitle()));
  if (!screen) {
    notice = "Memory error";
    buildRows();
    requestUpdate();
    return;
  }
  releaseRows();
  startActivityForResult(std::move(screen), [this, hash](const ActivityResult&) {
    const int i = store.indexOfHash(hash);
    if (i >= 0) {
      store.refreshCounts(static_cast<size_t>(i));  // read flags changed there
      store.save();
    }
    notice.clear();
    buildRows();
    requestUpdate();
  });
}

void RssFeedListActivity::showActions(const size_t feed) {
  if (popup.isActive() || feed >= store.size()) return;
  app.clearTapFlash();
  const RssFeed& f = store.at(feed);
  const uint32_t hash = f.hash;
  static const char* const kOptionsOff[] = {"Mark all read", "Full pages: turn on", "Remove", "Cancel"};
  static const char* const kOptionsOn[] = {"Mark all read", "Full pages: turn off", "Remove", "Cancel"};
  popup.show("Feed", f.displayTitle(), f.fullPages ? kOptionsOn : kOptionsOff, 4, 0, [this, hash](const int choice) {
    const int i = store.indexOfHash(hash);
    if (i < 0 || choice < 0 || choice > 2) {
      requestUpdate();
      return;
    }
    RssFeed& feed = store.at(static_cast<size_t>(i));
    if (choice == 0) {
      rss::RssIndex index;
      if (index.load(hash)) {
        index.markAllRead();
        index.save();
      }
      feed.unread = 0;
      store.save();
      notice.clear();
    } else if (choice == 1) {
      feed.fullPages = !feed.fullPages;
      store.save();
      notice = feed.fullPages ? "Full web pages will be saved on the next sync" : "Only the feed text will be saved";
    } else {
      store.removeFeed(static_cast<size_t>(i));
      notice = "Feed removed";
    }
    buildRows();
    requestUpdate(true);
  });
  requestUpdate();
}

void RssFeedListActivity::onRowLongPress(const int index) {
  if (mode != Mode::List || index < FIRST_FEED_ROW) return;
  showActions(static_cast<size_t>(index - FIRST_FEED_ROW));
}

void RssFeedListActivity::addFeed() {
  auto keyboard = makeUniqueNoThrow<KeyboardEntryActivity>(renderer, mappedInput, "Feed address", "https://",
                                                          RssStore::MAX_URL_BYTES, InputType::Url);
  if (!keyboard) {
    LOG_ERR("RSS", "OOM: keyboard");
    return;
  }
  releaseRows();
  startActivityForResult(std::move(keyboard), [this](const ActivityResult& result) {
    if (!result.isCancelled) {
      const auto* picked = std::get_if<KeyboardResult>(&result.data);
      const std::string text = picked ? picked->text : std::string();
      switch (store.addFeed(text)) {
        case RssStore::AddResult::Added:
          notice = "Feed added - tap Sync now";
          break;
        case RssStore::AddResult::Exists:
          notice = "This feed is already in the list";
          break;
        case RssStore::AddResult::Full:
          notice = "The list is full (" + std::to_string(RssStore::MAX_FEEDS) + ") - remove a feed first";
          break;
        case RssStore::AddResult::WriteFailed:
          notice = "SD card write failed";
          break;
        default:
          notice = text == "https://" || text.empty() ? std::string() : "Not a web address";
          break;
      }
    }
    buildRows();
    requestUpdate();
  });
}

void RssFeedListActivity::activateIndex(const int index) {
  app.clearTapFlash();
  if (popup.isActive() || mode != Mode::List || index < 0 || index >= static_cast<int>(rows.size())) return;
  notice.clear();
  if (index == 0) {
    startSync();
  } else if (index == 1) {
    addFeed();
  } else {
    openFeed(static_cast<size_t>(index - FIRST_FEED_ROW));
  }
}

// ---- sync -------------------------------------------------------------------------------------------------------

void RssFeedListActivity::launchWifi() {
  auto wifi = makeUniqueNoThrow<WifiSelectionActivity>(renderer, mappedInput);
  if (!wifi) {
    notice = "Memory error";
    buildRows();
    requestUpdate();
    return;
  }
  wifiStarted = true;
  releaseRows();
  startActivityForResult(std::move(wifi), [this](const ActivityResult& result) {
    if (result.isCancelled || !wifiUp()) {
      notice = "Wi-Fi not connected";
      buildRows();
      requestUpdate();
    } else {
      notice.clear();
      startSync();
    }
  });
}

void RssFeedListActivity::startSync() {
  if (store.size() == 0) {
    notice = "Add a feed first";
    buildRows();
    requestUpdate();
    return;
  }
  if (!wifiUp()) {
    launchWifi();
    return;
  }
  RssSync::Options options;  // defaults: 60 s per feed, 40 new articles, 10 pages
  if (!runner.start(RssSync::jobsFrom(store), options, /*core=*/0)) {
    notice = "Cannot start the sync (memory)";
    buildRows();
    requestUpdate();
    return;
  }
  stopping = false;
  shown = RssSync::Progress{};
  lastDrawMs = 0;
  releaseRows();
  setStatus("Syncing news", "", "Waiting for the network can take a minute - Back = stop");
  mode = Mode::Syncing;
  requestUpdate(true);
}

void RssFeedListActivity::pollSync() {
  if (!stopping && mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    stopping = true;
    runner.abort();
    setStatus("Stopping...", status2, "articles saved so far are kept");
    requestUpdate(true);
  }
  if (runner.finished()) {
    finishSync();
    return;
  }
  const RssSync::Progress p = runner.progress();
  const unsigned long now = millis();
  const bool changed = p.feedIndex != shown.feedIndex || p.newArticles != shown.newArticles;
  if (stopping || !changed || now - lastDrawMs < kRedrawMs) return;
  shown = p;
  lastDrawMs = now;
  setStatus("Feed " + std::to_string(p.feedIndex) + " of " + std::to_string(p.feedCount), p.label,
            std::to_string(p.newArticles) + " new articles" +
                (p.failedFeeds ? ", " + std::to_string(p.failedFeeds) + " feeds failed" : std::string()) +
                " - Back = stop");
  requestUpdate();
}

void RssFeedListActivity::finishSync() {
  RssSync::Results results;
  const bool complete = runner.collect(results);
  uint32_t added = 0, failed = 0;
  for (const auto& r : results) {
    added += r.newItems;
    failed += r.ok ? 0 : 1;
  }
  if (!RssSync::applyResults(store, results)) LOG_ERR("RSS", "feeds.json not saved");
  results.clear();
  notice = std::string(complete ? "Synced" : "Stopped") + ": " + std::to_string(added) + " new" +
           (failed ? ", " + std::to_string(failed) + " failed" : std::string());
  // The articles are on the SD card now: the radio is not needed any more. Wi-Fi joined elsewhere (at boot,
  // by the browser) is left alone.
  if (wifiStarted && WiFi.getMode() != WIFI_MODE_NULL) {
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
    LOG_INF("RSS", "sync done, Wi-Fi off");
  }
  buildRows();  // also leaves Mode::Syncing
  requestUpdate(true);
}

// ---- input and drawing -------------------------------------------------------------------------------------------

void RssFeedListActivity::loop() {
  if (mode == Mode::Syncing) {
    pollSync();
    return;
  }
  UiListActivity::loop();
}

bool RssFeedListActivity::handleCustomInput() {
  if (mode == Mode::Syncing) return true;
  return popup.handleInput(mappedInput, [this] { requestUpdate(); });
}

void RssFeedListActivity::buildScreen(UiScreen& screen) {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const Rect safe = UITheme::getInstance().getScreenSafeArea(renderer, true, false);
  screen.setContentMarginFromScreen(
      fui::Insets{static_cast<int16_t>(safe.y + metrics.topPadding + metrics.headerHeight),
                  static_cast<int16_t>(renderer.getScreenWidth() - (safe.x + safe.width)),
                  static_cast<int16_t>(renderer.getScreenHeight() - (safe.y + safe.height) + metrics.buttonHintsHeight),
                  static_cast<int16_t>(safe.x)});
  screen.spacer(static_cast<int16_t>(metrics.verticalSpacing));

  if (mode == Mode::Syncing) {
    catalogCenteredBlock(screen, {{status1.c_str(), true}, {status2.c_str()}, {status3.c_str()}});
    return;
  }
  fui::ListProps props;
  props.items = rows.data();
  props.count = static_cast<uint16_t>(rows.size());
  props.action = ACTION_ROW;
  props.inputMask = fui::InputTouch | fui::InputLongPress;
  syncListViewport(screen, props);
#if FREEINK_CAP_TOUCH
  configureSwipeDelete(screen, props);
#endif
  screen.list(props);
}

void RssFeedListActivity::render(RenderLock&& lock) {
  if (popup.processRender(renderer, mappedInput)) return;
  UiListActivity::render(std::move(lock));
}

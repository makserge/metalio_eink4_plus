#include "WebReadLaterActivity.h"

#include <Arduino.h>
#include <GfxRenderer.h>
#include <Logging.h>
#include <Memory.h>
#include <WiFi.h>

#include <cstring>
#include <ctime>

#include "MappedInputManager.h"
#include "SilentRestart.h"
#include "activities/CatalogActivity.h"  // inkbrowser fork: wifiGrace*() (main.cpp)
#include "activities/RenderLock.h"
#include "activities/network/WifiSelectionActivity.h"
#include "activities/reader/DictionaryDefinitionActivity.h"
#include "components/CatalogScreens.h"
#include "components/UITheme.h"

namespace fui = freeink::ui;
namespace RL = WebReadLater;

namespace {
std::string hostOf(const char* url) {
  const char* p = std::strstr(url, "://");
  p = p ? p + 3 : url;
  const char* end = p;
  while (*end && *end != '/' && *end != '?' && *end != '#') end++;
  return std::string(p, static_cast<size_t>(end - p));
}
}  // namespace

WebReadLaterActivity::WebReadLaterActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, bool autoFetch)
    : UiListActivity("WebReadLater", renderer, mappedInput, /*wantsTouchLongPress=*/true), autoFetch(autoFetch) {}

const char* WebReadLaterActivity::headerTitle() const { return mode == Mode::Links ? "Links" : "Read later"; }

void WebReadLaterActivity::onEnter() {
  UiListActivity::onEnter();
  wifiGraceScreenEnter();  // inkbrowser fork: reuses a live connection; cancels the grace timer
  if (!queue.load()) {
    LOG_ERR("WRL", "OOM: queue");
    notice = "Memory error";
  }
  buildListRows();
  autoFetchPending = autoFetch;
}

void WebReadLaterActivity::onExit() {
  UiListActivity::onExit();
  queue.release();  // free the PSRAM block now
  // inkbrowser fork: no restart on Back. The connection (this screen's or one joined elsewhere) stays up
  // for the Wi-Fi grace period (main.cpp), which switches it off without a restart.
  wifiGraceScreenLeave();
}

// ---- rows -----------------------------------------------------------------------------------------

void WebReadLaterActivity::addRow(const std::string& label, const std::string& subtitle) {
  lines.push_back(label);
  lines.push_back(subtitle);
}

// Row views point into `lines`; call after the last addRow() so the strings never move.
void WebReadLaterActivity::finishRows() {
  rows.clear();
  rows.reserve(lines.size() / 2);
  for (size_t i = 0; i + 1 < lines.size(); i += 2) {
    fui::ListItem item;
    item.label = lines[i].c_str();
    item.subtitle = lines[i + 1].c_str();
    item.actionValue = static_cast<int16_t>(rows.size());  // touch reports this as the row index
    rows.push_back(item);
  }
  const int count = static_cast<int>(rows.size());
  if (nav.selected >= count) nav.selected = count > 0 ? count - 1 : 0;
}

void WebReadLaterActivity::buildListRows() {
  RenderLock lock(*this);
  rows.clear();
  lines.clear();
  mode = Mode::List;
  if (queue.size() > 0) {
    const size_t waiting = queue.countState(RL::State::Queued);
    std::string fetchInfo = notice;
    if (fetchInfo.empty()) {
      if (waiting == 0)
        fetchInfo = "nothing waiting";
      else if (!RL::Fetcher::wifiUp())
        fetchInfo = std::to_string(waiting) + " waiting - tap to connect Wi-Fi";
      else
        fetchInfo = std::to_string(waiting) + " waiting";
    }
    addRow(">> Fetch now", fetchInfo);
    for (size_t i = 0; i < queue.size(); i++) {
      const RL::Entry& e = queue.at(i);
      std::string info;
      switch (e.state) {
        case RL::State::Queued:
          info = "Queued";
          break;
        case RL::State::Fetched:
          info = "Fetched, " + std::to_string((e.bytes + 1023) / 1024) + " KB";
          if (e.saved != 0) {
            const time_t t = static_cast<time_t>(e.saved);
            struct tm tmv;
            char d[16];
            if (localtime_r(&t, &tmv) && std::strftime(d, sizeof(d), "%Y-%m-%d", &tmv) > 0) info += std::string(", ") + d;
          }
          break;
        case RL::State::Failed:
          info = std::string("Failed: ") + (e.error[0] ? e.error : "error") + " (tap to retry)";
          break;
      }
      info += " - " + hostOf(e.url);
      addRow(e.title[0] ? e.title : e.url, info);
    }
    finishRows();
  }
}

void WebReadLaterActivity::buildLinkRows() {
  RenderLock lock(*this);
  rows.clear();
  lines.clear();
  mode = Mode::Links;
  addRow(">> Tap a link to add it to Read later", notice.empty() ? std::string("saved pages are kept on the SD card") : notice);
  for (size_t i = 0; i < pageStats.linkList.size(); i++) {
    addRow("[" + std::to_string(i + 1) + "] " + pageStats.linkList[i].text, pageStats.linkList[i].url);
  }
  finishRows();
}

// A screen left open under another one keeps no row strings in internal RAM.
void WebReadLaterActivity::releaseRows() {
  RenderLock lock(*this);
  rows.clear();
  rows.shrink_to_fit();
  lines.clear();
  lines.shrink_to_fit();
}

void WebReadLaterActivity::setStatus(std::string s1, std::string s2, std::string s3) {
  RenderLock lock(*this);
  status1 = std::move(s1);
  status2 = std::move(s2);
  status3 = std::move(s3);
}

// ---- opening a saved page ---------------------------------------------------------------------------

void WebReadLaterActivity::openEntry(const int entry) {
  RL::Entry& e = queue.at(static_cast<size_t>(entry));
  if (e.state == RL::State::Failed) {
    queue.requeue(static_cast<size_t>(entry));
    notice = "Queued again - tap Fetch now";
    buildListRows();
    requestUpdate();
    return;
  }
  if (e.state == RL::State::Queued) {
    notice = "Not fetched yet - tap Fetch now";
    buildListRows();
    requestUpdate();
    return;
  }
  std::string text;
  if (!RL::loadPage(e.id, pageStats, text)) {
    LOG_ERR("WRL", "page %u cannot be read", (unsigned)e.id);
    queue.requeue(static_cast<size_t>(entry));  // the file is damaged or gone: fetch it again
    notice = "Saved page damaged - queued again";
    buildListRows();
    requestUpdate();
    return;
  }
  const std::string headword = e.title[0] ? e.title : e.url;
  auto viewer = makeUniqueNoThrow<DictionaryDefinitionActivity>(renderer, mappedInput, headword, std::move(text),
                                                               /*htmlDefinition=*/true);
  if (!viewer) {
    LOG_ERR("WRL", "OOM: viewer");
    pageStats = WebPageStats{};
    notice = "Memory error";
    buildListRows();
    requestUpdate();
    return;
  }
  if (!pageStats.linkList.empty()) viewer->setConfirmAction("Links", [this] { showLinksAfterViewer = true; });
  releaseRows();
  startActivityForResult(std::move(viewer), [this](const ActivityResult&) {
    notice.clear();
    if (showLinksAfterViewer) {
      showLinksAfterViewer = false;
      nav.reset();
      buildLinkRows();
    } else {
      pageStats = WebPageStats{};
      buildListRows();
    }
    requestUpdate();
  });
}

void WebReadLaterActivity::showActions(const int entry) {
  if (popup.isActive() || entry < 0 || entry >= static_cast<int>(queue.size())) return;
  app.clearTapFlash();
  const RL::Entry& e = queue.at(static_cast<size_t>(entry));
  const uint32_t id = e.id;
  const bool queued = e.state == RL::State::Queued;
  static const char* const withAgain[] = {"Fetch again", "Delete", "Delete all", "Cancel"};
  static const char* const queuedOnly[] = {"Delete", "Delete all", "Cancel"};
  popup.show("Read later", e.title[0] ? e.title : e.url, queued ? queuedOnly : withAgain, queued ? 3 : 4, 0,
             [this, id, queued](const int choice) {
               const int idx = queue.indexOfId(id);
               // Map the choice to an action: 0 again, 1 delete, 2 delete all, other = cancel.
               const int action = queued ? choice + 1 : choice;
               if (action == 0 && idx >= 0) {
                 queue.requeue(static_cast<size_t>(idx));
                 notice = "Queued again - tap Fetch now";
               } else if (action == 1 && idx >= 0) {
                 queue.remove(static_cast<size_t>(idx));
                 notice.clear();
               } else if (action == 2) {
                 queue.removeAll();
                 notice.clear();
               } else {
                 requestUpdate();
                 return;
               }
               buildListRows();
               requestUpdate(true);
             });
  requestUpdate();
}

void WebReadLaterActivity::onRowLongPress(const int index) {
  if (mode != Mode::List || index < 1) return;
  showActions(index - 1);
}

void WebReadLaterActivity::activateIndex(const int index) {
  app.clearTapFlash();
  if (popup.isActive() || index < 0 || index >= static_cast<int>(rows.size())) return;
  if (mode == Mode::Links) {
    if (index == 0 || static_cast<size_t>(index - 1) >= pageStats.linkList.size()) return;
    const WebLinkRef& link = pageStats.linkList[static_cast<size_t>(index - 1)];
    switch (queue.add(link.text, link.url)) {
      case RL::AddResult::Added:
        notice = std::string("Added: ") + link.text;
        break;
      case RL::AddResult::Exists:
        notice = "Already in Read later";
        break;
      case RL::AddResult::Full:
        notice = "Read later is full (" + std::to_string(RL::MAX_ENTRIES) + ") - delete some first";
        break;
      default:
        notice = "Cannot add this address";
        break;
    }
    buildLinkRows();
    requestUpdate();
    return;
  }
  if (mode != Mode::List) return;
  notice.clear();
  if (index == 0) {
    startFetch();
    return;
  }
  openEntry(index - 1);
}

// ---- fetching ---------------------------------------------------------------------------------------

void WebReadLaterActivity::launchWifi() {
  auto wifi = makeUniqueNoThrow<WifiSelectionActivity>(renderer, mappedInput);
  if (!wifi) {
    notice = "Memory error";
    buildListRows();
    requestUpdate();
    return;
  }
  wifiStarted = true;
  releaseRows();
  startActivityForResult(std::move(wifi), [this](const ActivityResult& result) {
    if (result.isCancelled || !RL::Fetcher::wifiUp()) {
      notice = "Wi-Fi not connected";
      buildListRows();
      requestUpdate();
    } else {
      notice.clear();
      startFetch();
    }
  });
}

void WebReadLaterActivity::startFetch() {
  const size_t waiting = queue.countState(RL::State::Queued);
  if (waiting == 0) {
    notice = "Nothing waiting";
    buildListRows();
    requestUpdate();
    return;
  }
  if (!RL::Fetcher::wifiUp()) {
    launchWifi();
    return;
  }
  if (!RL::Fetcher::allowed()) {  // Wi-Fi is up, so a book must be open somewhere on the stack
    notice = "Close the book first";
    buildListRows();
    requestUpdate();
    return;
  }
  fetchTotal = static_cast<int>(waiting);
  fetchDone = fetchFailed = netFailures = 0;
  cancelled = false;
  phase = Phase::Announce;
  current = -1;
  releaseRows();
  setStatus("Read later", "", "");
  mode = Mode::Fetching;
  requestUpdate(true);
}

void WebReadLaterActivity::finishFetch(const std::string& message) {
  notice = message + " (" + std::to_string(fetchDone) + " fetched" +
           (fetchFailed ? ", " + std::to_string(fetchFailed) + " failed" : std::string()) + ")";
  current = -1;
  buildListRows();  // also leaves Mode::Fetching
  requestUpdate(true);
}

// One page per call. The first call of a page only draws "Fetching k of n" (the screen is rendered by
// another task while this loop is busy); the next call does the blocking download.
void WebReadLaterActivity::runFetchStep() {
  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) cancelled = true;
  if (cancelled) {
    finishFetch("Cancelled");
    return;
  }

  if (phase == Phase::Announce) {
    current = -1;
    for (size_t i = 0; i < queue.size(); i++) {
      if (queue.at(i).state == RL::State::Queued) {
        current = static_cast<int>(i);
        break;
      }
    }
    if (current < 0) {
      finishFetch("Done");
      return;
    }
    const RL::Entry& e = queue.at(static_cast<size_t>(current));
    const bool first = fetchDone + fetchFailed == 0;
    setStatus("Fetching " + std::to_string(fetchDone + fetchFailed + 1) + " of " + std::to_string(fetchTotal),
              e.title[0] ? e.title : hostOf(e.url),
              first ? "Waiting for the network can take a minute - Back = cancel" : "Back = cancel");
    phase = Phase::Run;
    requestUpdate(true);
    return;
  }

  phase = Phase::Announce;
  // Poll the Back button while the fetch waits on the network (this loop is blocked meanwhile).
  unsigned long lastPoll = 0;
  RL::Fetcher::Options options;
  options.shouldAbort = [this, &lastPoll]() {
    const unsigned long now = millis();
    if (!cancelled && now - lastPoll >= 50) {
      lastPoll = now;
      mappedInput.update(true);
      if (mappedInput.wasReleased(MappedInputManager::Button::Back)) cancelled = true;
    }
    return cancelled;
  };
  unsigned long lastShown = 0;
  options.onWait = [this, &lastShown](uint32_t waitedMs) {
    if (waitedMs - lastShown < 10000) return;  // e-ink: redraw only every 10 s
    lastShown = waitedMs;
    std::string s1 = status1, s2 = status2;
    setStatus(s1, s2, "No answer yet, trying again (" + std::to_string(waitedMs / 1000) + " s) - Back = cancel");
    requestUpdate();
  };
  // The network may pass no data for ~45 s after a Wi-Fi join: the first page waits up to 75 s,
  // later pages (the network is known to work) 20 s.
  options.retryWindowMs = fetchDone + fetchFailed == 0 ? 75000 : 20000;

  const RL::Fetcher::Result result = RL::Fetcher::fetchEntry(queue, static_cast<size_t>(current), options);
  switch (result) {
    case RL::Fetcher::Result::Done:
      fetchDone++;
      netFailures = 0;
      break;
    case RL::Fetcher::Result::Failed:
      fetchFailed++;
      break;
    case RL::Fetcher::Result::NetworkFailed:
      fetchFailed++;
      if (++netFailures >= 2) finishFetch("Network not answering");
      break;
    case RL::Fetcher::Result::Cancelled:
      finishFetch("Cancelled");
      break;
    case RL::Fetcher::Result::NoNetwork:
      finishFetch("Wi-Fi not connected");
      break;
    case RL::Fetcher::Result::LowMemory:
      finishFetch("Not enough memory, leave the browser first");
      break;
  }
}

// ---- input and drawing --------------------------------------------------------------------------------

void WebReadLaterActivity::loop() {
  if (mode == Mode::Fetching) {
    runFetchStep();
    return;
  }
  if (autoFetchPending && mode == Mode::List) {
    autoFetchPending = false;
    if (RL::Fetcher::allowed() && queue.countState(RL::State::Queued) > 0) {
      startFetch();
      return;
    }
  }
  UiListActivity::loop();
}

bool WebReadLaterActivity::handleCustomInput() {
  if (mode == Mode::Fetching) return true;
  return popup.handleInput(mappedInput, [this] { requestUpdate(); });
}

void WebReadLaterActivity::onBackButton() {
  if (mode == Mode::Links) {  // back to the list of saved pages
    pageStats = WebPageStats{};
    notice.clear();
    nav.reset();
    buildListRows();
    requestUpdate();
    return;
  }
  finish();
}

void WebReadLaterActivity::buildScreen(UiScreen& screen) {
  const auto& metrics = UITheme::getInstance().getMetrics();
  // Content below the header band GUI.drawHeader paints, above the button hints.
  const Rect safe = UITheme::getInstance().getScreenSafeArea(renderer, true, false);
  screen.setContentMarginFromScreen(
      fui::Insets{static_cast<int16_t>(safe.y + metrics.topPadding + metrics.headerHeight),
                  static_cast<int16_t>(renderer.getScreenWidth() - (safe.x + safe.width)),
                  static_cast<int16_t>(renderer.getScreenHeight() - (safe.y + safe.height) + metrics.buttonHintsHeight),
                  static_cast<int16_t>(safe.x)});
  screen.spacer(static_cast<int16_t>(metrics.verticalSpacing));

  if (mode == Mode::Fetching) {
    catalogCenteredBlock(screen, {{status1.c_str(), true}, {status2.c_str()}, {status3.c_str()}});
    return;
  }
  if (rows.empty()) {
    catalogCenteredBlock(screen, {{"Read later is empty", true},
                                  {"Hold a link in the browser's"},
                                  {"link list to save it for later"}});
    return;
  }
  fui::ListProps props;
  props.items = rows.data();
  props.count = static_cast<uint16_t>(rows.size());
  props.action = ACTION_ROW;
  props.inputMask = fui::InputTouch | fui::InputLongPress;  // tap opens, hold = actions; buttons stay in loop()
  syncListViewport(screen, props);
#if FREEINK_CAP_TOUCH
  if (mode == Mode::List) configureSwipeDelete(screen, props);
#endif
  screen.list(props);
}

void WebReadLaterActivity::render(RenderLock&& lock) {
  if (popup.processRender(renderer, mappedInput)) return;
  UiListActivity::render(std::move(lock));
}

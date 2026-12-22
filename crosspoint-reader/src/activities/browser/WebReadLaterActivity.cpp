#include "WebReadLaterActivity.h"

#include <Arduino.h>
#include <GfxRenderer.h>
#include <Logging.h>
#include <Memory.h>
#include <WiFi.h>

#include <algorithm>
#include <cstring>

#include "BrowserUi.h"
#include "MappedInputManager.h"
#include "WebBrowserActivity.h"
#include "WebTextViewActivity.h"
#include "activities/CatalogActivity.h"  // inkbrowser fork: wifiGrace*() (main.cpp)
#include "activities/RenderLock.h"
#include "activities/network/WifiSelectionActivity.h"
#include "components/CatalogScreens.h"
#include "components/UITheme.h"

namespace fui = freeink::ui;
namespace RL = WebReadLater;

static_assert(RL::MAX_ENTRIES <= 127, "rowEntry is int8_t");

namespace {
constexpr const char* LOW_MEMORY = "The reader is low on memory.";
std::string pages(const int n) { return std::to_string(n) + (n == 1 ? " page" : " pages"); }
}  // namespace

WebReadLaterActivity::WebReadLaterActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, bool autoFetch)
    : UiListActivity("WebReadLater", renderer, mappedInput, /*wantsTouchLongPress=*/true), autoFetch(autoFetch) {}

void WebReadLaterActivity::onEnter() {
  UiListActivity::onEnter();
  app.on(ACTION_STOP, &WebReadLaterActivity::onStopEvent, this);
  wifiGraceScreenEnter();  // inkbrowser fork: reuses a live connection; cancels the grace timer
  if (!queue.load()) {
    LOG_ERR("WRL", "OOM: queue");
    notice = LOW_MEMORY;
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

void WebReadLaterActivity::buildListRows() {
  RenderLock lock(*this);
  rows.clear();
  lines.clear();
  rowEntry.clear();
  mode = Mode::List;

  // Texts first, two per row; the row views follow when `lines` does not move any more.
  const auto add = [this](const int8_t entry, const std::string& label, const std::string& subtitle) {
    rowEntry.push_back(entry);
    lines += label;
    lines += '\0';
    lines += subtitle;
    lines += '\0';
  };
  rowEntry.reserve(queue.size() + 2);
  lines.reserve(256 + queue.size() * 160);
  if (!notice.empty()) add(ROW_NOTICE, notice, "");
  const int waiting = static_cast<int>(queue.countState(RL::State::Queued));
  if (waiting > 0) {
    add(ROW_DOWNLOAD, "Download " + std::to_string(waiting) + (waiting == 1 ? " waiting page" : " waiting pages"),
        RL::Fetcher::wifiUp() ? "" : "Connects to Wi-Fi first");
  }
  for (size_t i = 0; i < queue.size(); i++) {
    const RL::Entry& e = queue.at(i);
    const std::string site = BrowserUi::siteName(e.url);
    add(static_cast<int8_t>(i), BrowserUi::readableTitle(e.title) ? e.title : site,
        e.state == RL::State::Fetched  ? "Ready - " + site
        : e.state == RL::State::Queued ? "Waiting - " + site
                                       : "Could not download - tap to try again");
  }

  rows.reserve(rowEntry.size());
  const char* p = lines.c_str();
  for (size_t i = 0; i < rowEntry.size(); i++) {
    fui::ListItem item;
    item.label = p;
    p += std::strlen(p) + 1;
    if (*p) item.subtitle = p;
    p += std::strlen(p) + 1;
    item.actionValue = static_cast<int16_t>(i);  // touch reports this as the row index
    rows.push_back(item);
  }
  const int count = static_cast<int>(rows.size());
  if (nav.selected >= count) nav.selected = count > 0 ? count - 1 : 0;
}

void WebReadLaterActivity::showNotice(std::string text) {
  notice = std::move(text);
  buildListRows();
  requestUpdate();
}

// A screen left open under another one keeps no row strings in internal RAM.
void WebReadLaterActivity::releaseRows() {
  RenderLock lock(*this);
  rows.clear();
  rows.shrink_to_fit();
  rowEntry.clear();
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
  if (e.state != RL::State::Fetched) {
    if (e.state == RL::State::Failed) queue.requeue(static_cast<size_t>(entry));
    startFetch();
    return;
  }
  WebPageStats stats;
  std::string text;
  if (!RL::loadPage(e.id, stats, text)) {
    LOG_ERR("WRL", "page %u cannot be read", (unsigned)e.id);
    queue.requeue(static_cast<size_t>(entry));  // the file is damaged or gone
    showNotice("This page must be downloaded again.");
    return;
  }
  auto viewer = makeUniqueNoThrow<WebTextViewActivity>(renderer, mappedInput, BrowserUi::titleOrSite(e.title, e.url),
                                                      std::move(text));
  if (!viewer) {
    LOG_ERR("WRL", "OOM: viewer");
    showNotice(LOW_MEMORY);
    return;
  }
  // The browser opens on top of the viewer, so Back returns to the saved page. The handler runs in the viewer's loop().
  viewer->setLinkHandler([this, view = viewer.get()](const std::string& url) {
    if (url.rfind("http://", 0) != 0 && url.rfind("https://", 0) != 0) return;
    auto browser = makeUniqueNoThrow<WebBrowserActivity>(renderer, mappedInput, url);
    if (!browser) {
      LOG_ERR("WRL", "OOM: browser");
      return;
    }
    view->startActivityForResult(std::move(browser), [](const ActivityResult&) {});
  });
  viewer->setPageBar();
  notice.clear();
  releaseRows();
  startActivityForResult(std::move(viewer), [this](const ActivityResult&) {
    // The browser may have saved more pages meanwhile.
    if (!queue.load()) notice = LOW_MEMORY;
    buildListRows();
    requestUpdate();
  });
}

void WebReadLaterActivity::showActions(const int entry) {
  if (popup.isActive() || entry < 0 || entry >= static_cast<int>(queue.size())) return;
  app.clearTapFlash();
  const RL::Entry& e = queue.at(static_cast<size_t>(entry));
  const uint32_t id = e.id;
  const bool queued = e.state == RL::State::Queued;
  static const char* const withAgain[] = {"Download again", "Remove", "Remove all", "Cancel"};
  static const char* const queuedOnly[] = {"Remove", "Remove all", "Cancel"};
  const std::string name = BrowserUi::titleOrSite(e.title, e.url);
  popup.show("Saved pages", name.c_str(), queued ? queuedOnly : withAgain, queued ? 3 : 4, 0,
             [this, id, queued](const int choice) {
               const int idx = queue.indexOfId(id);
               // Map the choice to an action: 0 again, 1 remove, 2 remove all, other = cancel.
               const int action = queued ? choice + 1 : choice;
               if (action == 0 && idx >= 0) {
                 queue.requeue(static_cast<size_t>(idx));
                 notice.clear();
                 startFetch();
                 return;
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
  if (mode == Mode::List) showActions(entryAt(index));
}

void WebReadLaterActivity::activateIndex(const int index) {
  app.clearTapFlash();
  if (popup.isActive() || index < 0 || index >= static_cast<int>(rows.size())) return;
  if (mode != Mode::List) return;
  const int entry = entryAt(index);
  if (entry == ROW_NOTICE) return;
  notice.clear();
  if (entry == ROW_DOWNLOAD) {
    startFetch();
  } else {
    openEntry(entry);
  }
}

// ---- fetching ---------------------------------------------------------------------------------------

void WebReadLaterActivity::launchWifi() {
  auto wifi = makeUniqueNoThrow<WifiSelectionActivity>(renderer, mappedInput);
  if (!wifi) {
    showNotice(LOW_MEMORY);
    return;
  }
  releaseRows();
  startActivityForResult(std::move(wifi), [this](const ActivityResult& result) {
    if (result.isCancelled || !RL::Fetcher::wifiUp()) {
      showNotice("Wi-Fi is not connected.");
    } else {
      notice.clear();
      startFetch();
    }
  });
}

void WebReadLaterActivity::startFetch() {
  const size_t waiting = queue.countState(RL::State::Queued);
  if (waiting == 0) {
    showNotice("");
    return;
  }
  if (!RL::Fetcher::wifiUp()) {
    launchWifi();
    return;
  }
  if (!RL::Fetcher::allowed()) {  // Wi-Fi is up, so a book must be open somewhere on the stack
    showNotice("Close the book first.");
    return;
  }
  fetchTotal = static_cast<int>(waiting);
  fetchDone = fetchFailed = netFailures = 0;
  triedCount = 0;
  cancelled = goHomeAfter = false;
  phase = Phase::Announce;
  current = -1;
  releaseRows();
  setStatus("Downloading...", "", "");
  mode = Mode::Fetching;
  requestUpdate(true);
}

void WebReadLaterActivity::onStopEvent(const fui::ActionEvent&, void* user) {
  static_cast<WebReadLaterActivity*>(user)->cancelled = true;
}

void WebReadLaterActivity::pollStop() {
  if (mappedInput.wasHomeGesture()) goHomeAfter = cancelled = true;
  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) cancelled = true;
  routeTouch(mappedInput);  // the Stop button
}

void WebReadLaterActivity::finishFetch(const char* problem) {
  if (goHomeAfter) {  // the list is not drawn again before Home
    onGoHome();
    return;
  }
  std::string text = problem ? problem : "";
  if (fetchDone > 0) text += (text.empty() ? "" : " ") + pages(fetchDone) + " ready.";
  if (fetchFailed > 0 && !problem) text += (text.empty() ? "" : " ") + pages(fetchFailed) + " could not be downloaded.";
  notice = std::move(text);
  current = -1;
  app.clearTapFlash();
  buildListRows();  // also leaves Mode::Fetching
  requestUpdate(true);
}

bool WebReadLaterActivity::wasTried(const uint32_t id) const {
  return std::find(tried, tried + triedCount, id) != tried + triedCount;
}

// One page per call. The first call of a page only draws "Downloading k of n" (the screen is rendered by
// another task while this loop is busy); the next call does the blocking download.
void WebReadLaterActivity::runFetchStep() {
  pollStop();
  if (cancelled) {
    finishFetch("Stopped.");
    return;
  }

  if (phase == Phase::Announce) {
    current = -1;
    // Pick up links added meanwhile (companion API); they join this batch and the list.
    if (!queue.load()) {
      finishFetch(LOW_MEMORY);
      return;
    }
    size_t untried = 0;
    for (size_t i = 0; i < queue.size(); i++) {
      if (queue.at(i).state != RL::State::Queued || wasTried(queue.at(i).id)) continue;
      if (current < 0) current = static_cast<int>(i);
      untried++;
    }
    if (current < 0 || triedCount >= RL::MAX_ENTRIES) {  // a batch tries at most one queue's worth of pages
      finishFetch(nullptr);
      return;
    }
    const RL::Entry& e = queue.at(static_cast<size_t>(current));
    const bool first = triedCount == 0;
    fetchTotal = static_cast<int>(std::min(triedCount + untried, RL::MAX_ENTRIES));
    tried[triedCount++] = e.id;
    setStatus("Downloading " + std::to_string(triedCount) + " of " + std::to_string(fetchTotal),
              BrowserUi::titleOrSite(e.title, e.url), first ? "This can take a minute." : "");
    phase = Phase::Run;
    requestUpdate(true);
    return;
  }

  phase = Phase::Announce;
  // Poll the touch while the download waits on the network (this loop is blocked meanwhile).
  unsigned long lastPoll = 0;
  RL::Fetcher::Options options;
  options.shouldAbort = [this, &lastPoll]() {
    const unsigned long now = millis();
    if (!cancelled && now - lastPoll >= 50) {
      lastPoll = now;
      mappedInput.update(true);
      pollStop();
    }
    return cancelled;
  };
  unsigned long lastShown = 0;
  options.onWait = [this, &lastShown](uint32_t waitedMs) {
    if (waitedMs - lastShown < 10000) return;  // e-ink: redraw only every 10 s
    lastShown = waitedMs;
    std::string s1 = status1, s2 = status2;
    setStatus(s1, s2, "No answer yet. Trying again.");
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
      if (++netFailures >= 2) finishFetch("The internet is not answering.");
      break;
    case RL::Fetcher::Result::Cancelled:
      finishFetch("Stopped.");
      break;
    case RL::Fetcher::Result::NoNetwork:
      finishFetch("Wi-Fi is not connected.");
      break;
    case RL::Fetcher::Result::LowMemory:
      finishFetch(LOW_MEMORY);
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

// On touch boards the button hints are empty; their band tells how to remove a page.
void WebReadLaterActivity::drawFooter() {
  if (!mappedInput.hasTouch()) {
    UiListActivity::drawFooter();
    return;
  }
  if (mode == Mode::List && queue.size() > 0) BrowserUi::drawFooterNote(renderer, "Hold an item for more");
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
    const auto& theme = screen.theme();
    fui::ButtonProps stop;
    stop.label = "Stop";
    stop.action = ACTION_STOP;
    stop.styles = theme.button;
    stop.styles.normal.border = fui::Paint::solid(fui::Color::Black);
    stop.styles.normal.borderWidth = 1;
    stop.radius = theme.controlRadius;
    const fui::Rect body = screen.body();
    const int16_t btnW = static_cast<int16_t>(body.width / 3);
    const int16_t btnH = std::max<int16_t>(theme.rowHeight, 54);
    screen.button(stop, fui::Rect{static_cast<int16_t>(body.x + (body.width - btnW) / 2),
                                  static_cast<int16_t>(body.y + body.height * 2 / 3), btnW, btnH});
    catalogCenteredBlock(screen, {{status1.c_str(), true}, {status2.c_str()}, {status3.c_str()}});
    return;
  }
  if (rows.empty()) {
    catalogCenteredBlock(screen, {{"No saved pages yet."}});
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

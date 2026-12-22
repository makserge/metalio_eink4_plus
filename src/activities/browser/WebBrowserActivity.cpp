#include "WebBrowserActivity.h"

#include <Arduino.h>
#include <I18n.h>
#include <Logging.h>
#include <WiFi.h>
#include <Memory.h>
#include <esp_heap_caps.h>

#include <new>

#include "MappedInputManager.h"
#include "WebBookmarks.h"
#include "WebBookmarksActivity.h"
#include "WebFormActivity.h"
#include "WebReadLater.h"
#include "WebReadLaterActivity.h"
#include "WebImageActivity.h"
#include "ProxyClient.h"
#include "ProxyPairActivity.h"
#include "WebProxy.h"
#include "WebTextViewActivity.h"
#include "network/ReaderApi.h"
#include "activities/util/KeyboardEntryActivity.h"
#include "components/UITheme.h"
#include "network/HttpDownloader.h"
#include "network/NavCache.h"
#include "network/NavCacheBlob.h"

namespace fui = freeink::ui;

WebBrowserActivity::WebBrowserActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, std::string url,
                                       std::shared_ptr<WebPageRequest> request)
    : CatalogActivity("WebBrowser", renderer, mappedInput, /*wantsTouchLongPress=*/true),
      url(std::move(url)),
      request(std::move(request)) {}

std::string WebBrowserActivity::normalizeAddress(const std::string& address) {
  if (address.rfind("http", 0) == 0 || address.rfind("sd:", 0) == 0) return address;
  return "https://" + address;
}

// Number of open web pages on the activity stack. Leaving a nested page keeps Wi-Fi up: a new
// Wi-Fi join makes the first loads slow or fail (measured 16-32 s, against 0.6 s within one Wi-Fi
// session). Leaving the last page starts the Wi-Fi grace period (CatalogActivity::onExit, main.cpp).
static int openWebPages = 0;
bool WebBrowserActivity::keepWifi = false;

void WebBrowserActivity::onExit() {
  saveViewState();  // the viewer page of this page survives in NavCache (L1, and SD when it is evicted)
  if (--openWebPages > 0 || keepWifi) {
    Activity::onExit();
    leaveWifiScreen();  // balances this page's CatalogActivity::onEnter(); a parent page still holds Wi-Fi
    return;
  }
  openWebPages = 0;
  ReaderApi::shared().stop();  // the companion-app API is only served while the browser is open
  CatalogActivity::onExit();
}

void WebBrowserActivity::onEnter() {
  openWebPages++;
  CatalogActivity::onEnter();
  if (url.rfind("sd:", 0) == 0) {  // local file: no Wi-Fi needed
    startBrowse();
    return;
  }
  // A join started at boot (early join) may still be in progress: wait for it instead of starting a second one.
  if (WiFi.getMode() == WIFI_MODE_STA && WiFi.status() != WL_CONNECTED) {
    for (int i = 0; i < 400 && WiFi.status() != WL_CONNECTED; i++) delay(50);  // up to 20 s
  }
  state = State::CHECK_WIFI;
  statusMessage = tr(STR_CHECKING_WIFI);
  checkAndConnectWifi();
}

void WebBrowserActivity::addRow(const std::string& label, const std::string& value) {
  lines.push_back(label);
  lines.push_back(value);
}

// Row views point into `lines`; call after the last addRow() so the strings never move.
void WebBrowserActivity::finishRows(const bool valueIsSubtitle) {
  rows.clear();
  rows.reserve(lines.size() / 2);
  for (size_t i = 0; i + 1 < lines.size(); i += 2) {
    fui::ListItem item;
    item.label = lines[i].c_str();
    if (valueIsSubtitle)
      item.subtitle = lines[i + 1].c_str();
    else
      item.value = lines[i + 1].c_str();
    item.actionValue = static_cast<int16_t>(rows.size());  // touch reports this as the row index
    rows.push_back(item);
  }
}

void WebBrowserActivity::buildStatRows() {
  lines.clear();
  linksMode = false;
  auto num = [](size_t v) { return std::to_string(v); };
  addRow(">> Read page", stats.title.empty() ? "(no title)" : stats.title);
  addRow(">> Links", num(stats.linkList.size()) + " of " + num(stats.links) +
                         (stats.forms.size() ? ", " + num(stats.forms.size()) + " forms" : std::string()));
  addRow(">> Go to address", "type a new address");
  addRow("Mode", stats.readerInfo.rfind("Lite", 0) == 0 ? ProxyClient::modeLabel() : std::string("Direct"));
  addRow("HTML size", num(stats.htmlBytes) + " B");
  addRow("Load time", num(stats.fetchMs) + " ms");
  addRow("Parse / extract", num(stats.parseMs) + " / " + num(stats.extractMs) + " ms");
  addRow("DOM peak (PSRAM)", num(stats.domPeakBytes / 1024) + " KB");
  addRow("Nodes / elements", num(stats.nodes) + " / " + num(stats.elems));
  addRow("Paragraphs / headings", num(stats.paragraphs) + " / " + num(stats.headings));
  addRow("Readable text", num(stats.readableBytes) + " B");
  addRow("Reader mode", stats.readerInfo.empty() ? std::string("-") : stats.readerInfo);
  if (stats.fromCache) addRow("Loaded from", "cache (no fetch)");
  addRow("Internal free before", num(stats.internalFreeBefore / 1024) + " KB");
  addRow("Internal free after", num(stats.internalFreeAfter / 1024) + " KB");
  addRow("Largest block after", num(stats.internalMaxBlockAfter / 1024) + " KB");
  finishRows(false);
}

void WebBrowserActivity::buildLinkRows() {
  lines.clear();
  linksMode = true;
  addRow(">> Go to address", "type a new address");  // row 0; the links follow from row kMenuRows
  addRow(">> Bookmarks", "saved pages");
  addRow(">> History", "visited pages");
  addRow(">> Add bookmark", bookmarkSaved ? "saved" : (stats.title.empty() ? url : stats.title));
  addRow(">> Read later", "saved pages, fetch for offline");
  addRow(">> Add to read later", readLaterNote.empty() ? "this page (hold a link: that link)" : readLaterNote);
  addRow(">> Proxy", proxyModeText());  // row 6: "Direct" / "Lite (name)"
  addRow(">> Reload", "fetch this page again (skip the cache)");                            // row 7
  for (size_t i = 0; i < stats.forms.size(); i++) {  // after the kMenuRows menu rows: forms, then links, then images
    addRow(">> Form " + std::to_string(i + 1), stats.forms.summary(i));
  }
  for (size_t i = 0; i < stats.linkList.size(); i++) {
    addRow("[" + std::to_string(i + 1) + "] " + stats.linkList[i].text, stats.linkList[i].url);
  }
  // Images follow the links ("[image N]" lines in the text); a tap opens the picture full screen.
  for (size_t i = 0; i < stats.imageList.size(); i++) {
    const std::string alt = stats.imageList[i].alt;
    addRow("[image " + std::to_string(i + 1) + "] " + (alt.empty() ? std::string("(no description)") : alt),
           stats.imageList[i].url);
  }
  finishRows(true);
}

void WebBrowserActivity::retryBrowse() {
  // "Tap to retry": forget the cached "proxy down" answers so the next try really probes the proxy.
  ProxyClient::reset();
  WebProxy::resetHealth();
  startBrowse();
}

void WebBrowserActivity::startBrowse() {
  if (url.rfind("sd:", 0) != 0 && WiFi.status() == WL_CONNECTED && !ReaderApi::shared().running()) {
    const bool apiOk = ReaderApi::shared().begin();  // companion apps can reach the reader while it is browsing
    LOG_INF("WEB", "reader API %s, free=%u", apiOk ? "on" : "FAILED",
            (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
  }
  nav.reset();
  rows.clear();
  lines.clear();
  readable.clear();
  linksMode = false;
  cancelled = false;
  cacheKey.clear();
  viewerPage = 0;

  // NavCache: only plain GETs of http(s) pages. A fresh entry replaces the fetch; a stale one is kept as the
  // fallback when the network fails. A POST is never answered from (or stored in) the cache.
  const bool isPost = request && request->method != "GET";
  const bool cacheable = !isPost && (url.rfind("http://", 0) == 0 || url.rfind("https://", 0) == 0);
  NavCache::Entry staleEntry;
  const bool useCache = !bypassCache;  // "Reload" row: fetch again, never answered from the cache
  bypassCache = false;
  if (cacheable && !useCache && NavCache::init()) {
    NavCache::invalidate(NavCache::Ns::Web, url.c_str());  // the fresh copy is stored after the load
  }
  if (cacheable && useCache && NavCache::init()) {  // init() is idempotent; the first caller's Config wins
    NavCache::Entry hit;
    if (NavCache::get(NavCache::Ns::Web, url.c_str(), hit) != NavCache::Source::Miss) {
      if (!hit.stale && restoreFromCache(hit.payload(), hit.payloadSize(), hit.view.page)) {
        LOG_INF("WEB", "from cache: %s (%u B, page %d)", url.c_str(), (unsigned)hit.payloadSize(), viewerPage);
        hit.reset();
        WebBookmarks::recordVisit(stats.title.empty() ? url : stats.title, url);
        buildStatRows();
        state = State::BROWSING;
        autoOpenViewer = !readable.empty();
        requestUpdate();
        return;
      }
      staleEntry = std::move(hit);
    }
  }

  beginLoading();
  statusMessage = std::string(tr(STR_LOADING)) + " (Back = cancel)";
  requestUpdate(true);
  // Proxy retries (no answer to /info) are shown in the loading status; removed when this load ends.
  struct ProxyProgressScope {
    explicit ProxyProgressScope(std::function<void(const std::string&)> fn) { ProxyClient::setProgressHandler(std::move(fn)); }
    ~ProxyProgressScope() { ProxyClient::setProgressHandler(nullptr); }
  } proxyProgressScope([this](const std::string& msg) {
    statusMessage = msg + " (Back = cancel)";
    requestUpdate(true);
  });

  LOG_INF("WEB", "start load, page depth %d: free=%u max block=%u", openWebPages,
          (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
          (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
  const bool https = url.rfind("https://", 0) == 0;
  if (https && (heap_caps_get_free_size(MALLOC_CAP_INTERNAL) < HttpDownloader::MIN_TLS_FREE_HEAP ||
                heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) < HttpDownloader::MIN_TLS_MAX_ALLOC)) {
    LOG_ERR("WEB", "heap too low for https: free=%u max block=%u (need %u / %u)",
            (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
            (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL), (unsigned)HttpDownloader::MIN_TLS_FREE_HEAP,
            (unsigned)HttpDownloader::MIN_TLS_MAX_ALLOC);
    if (request) request->wipe();
    fail(StrId::STR_MEMORY_ERROR);
    return;
  }

  // Poll the Back button while the fetch waits on the network (main loop is blocked meanwhile).
  unsigned long lastPoll = 0;
  const auto shouldAbort = [this, &lastPoll]() {
    const unsigned long now = millis();
    if (!cancelled && now - lastPoll >= 50) {
      lastPoll = now;
      mappedInput.update(true);
      if (mappedInput.wasReleased(MappedInputManager::Button::Back)) cancelled = true;
    }
    return cancelled;
  };
  // Settle time: the first connection after a Wi-Fi join often gets no answer (see phase1-status.md).
  // Statics reset with each restart, which is also when Wi-Fi is joined again.
  static bool settled = false;
  if (!settled && url.rfind("sd:", 0) != 0) {
    settled = true;
    for (int i = 0; i < 60 && !shouldAbort(); i++) delay(50);
  }
  bool ok = WebPageProbe::run(url, stats, &readable, shouldAbort, request.get());
  // A POST is never repeated automatically (a retry could order or post twice); the person can submit again.
  // The network is often not usable for 20-30 s after a Wi-Fi join (every connect times out), so keep
  // trying for up to 40 s (each attempt takes 7-15 s) instead of showing an error after 15 s.
  const uint32_t retryStart = millis();
  int retries = 0;
  // A refusal from the paired proxy ("Proxy: ...") is shown at once, not retried.
  while (!ok && !cancelled && !isPost && url.rfind("sd:", 0) != 0 && stats.error.rfind("Proxy:", 0) != 0 &&
         retries++ < 8 && millis() - retryStart < 75000) {
    LOG_INF("WEB", "first try failed (%s), retrying once", stats.error.c_str());
    readable.clear();
    ok = WebPageProbe::run(url, stats, &readable, shouldAbort, request.get());
  }
  if (request) request->wipe();  // the form data (maybe a password) is not needed any more
  if (cancelled) {  // Back during loading: leave the page without an error screen
    finish();
    return;
  }
  bool fromStale = false;
  if (!ok && staleEntry.payloadSize() > 0) {  // offline or server down: an older copy beats an error screen
    const std::string error = stats.error;
    readable.clear();
    if (restoreFromCache(staleEntry.payload(), staleEntry.payloadSize(), staleEntry.view.page)) {
      LOG_INF("WEB", "fetch failed (%s): showing the cached copy of %s", error.c_str(), url.c_str());
      ok = fromStale = true;
    } else {
      stats.error = error;
    }
  }
  staleEntry.reset();
  if (!ok) {
    fail(StrId::STR_ERROR_MSG, stats.error);
    return;
  }
  if (isPost) {
    // A form was sent (maybe a login or logout): cached pages may show the old session now. Drop them all.
    if (NavCache::enabled()) NavCache::clearNamespace(NavCache::Ns::Web);
  } else {
    WebBookmarks::recordVisit(stats.title.empty() ? url : stats.title, url);  // history: GET loads only
    if (cacheable && !fromStale) storeInCache();
  }
  buildStatRows();
  state = State::BROWSING;
  autoOpenViewer = !readable.empty();  // opened from loop(): pushing a screen inside onEnter() is not safe
  requestUpdate();
}

bool WebBrowserActivity::restoreFromCache(const uint8_t* payload, const size_t size, const int page) {
  if (!WebPageProbe::unpackFromCache(payload, size, stats, readable)) {
    LOG_ERR("WEB", "cache entry of %s unreadable: dropped", url.c_str());
    NavCache::invalidate(NavCache::Ns::Web, url.c_str());
    return false;
  }
  cacheKey = url;
  viewerPage = page > 0 ? page : 0;
  return true;
}

// After a successful GET: never for failed loads, error statuses, pages that set a cookie (session-bound,
// e.g. right after a login) or pages with a password form (packForCache refuses those).
void WebBrowserActivity::storeInCache() {
  if (!NavCache::enabled()) return;
  if (!stats.ok || stats.httpStatus < 200 || stats.httpStatus >= 300 || stats.setCookie) {
    LOG_DBG("WEB", "not cached: ok=%d http %d cookie=%d", (int)stats.ok, stats.httpStatus, (int)stats.setCookie);
    NavCache::invalidate(NavCache::Ns::Web, url.c_str());  // an older copy is not the current page any more
    return;
  }
  NavCache::BlobWriter w;
  if (!WebPageProbe::packForCache(stats, readable, w)) {
    LOG_DBG("WEB", "not cached: password form or no PSRAM");
    NavCache::invalidate(NavCache::Ns::Web, url.c_str());
    return;
  }
  NavCache::ViewState view;
  view.page = viewerPage;
  NavCache::PutInfo info;
  info.ttlSec = kCacheTtlSec;  // the HTTP layer exposes no ETag / Last-Modified: no validators
  if (NavCache::put(NavCache::Ns::Web, url.c_str(), w.data(), w.size(), view, info)) {
    cacheKey = url;
    LOG_INF("WEB", "cached %s: %u B", url.c_str(), (unsigned)w.size());
  }
}

void WebBrowserActivity::saveViewState() {
  if (cacheKey.empty() || !NavCache::enabled()) return;
  NavCache::ViewState view;
  view.page = viewerPage;
  NavCache::updateView(NavCache::Ns::Web, cacheKey.c_str(), view);
}

void WebBrowserActivity::showTextAgain() {
  rowsReleased = false;
  linksMode = false;
  if (state == State::BROWSING) buildStatRows();
  autoOpenViewer = !readable.empty();
  requestUpdate();
}

void WebBrowserActivity::loop() {
  if (finishPending) {
    finishPending = false;
    finish();
    return;
  }
  if (autoOpenViewer && state == State::BROWSING) {
    autoOpenViewer = false;
    activateIndex(0);  // the first row is "Read page"
    return;
  }
  CatalogActivity::loop();
}

void WebBrowserActivity::releaseRows() {
  rows.clear();
  rows.shrink_to_fit();
  lines.clear();
  lines.shrink_to_fit();
  rowsReleased = true;
}

void WebBrowserActivity::restoreRows() {
  if (!rowsReleased) return;
  rowsReleased = false;
  if (state != State::BROWSING) return;
  if (linksMode)
    buildLinkRows();
  else
    buildStatRows();
}

void WebBrowserActivity::openPage(const std::string& address, std::shared_ptr<WebPageRequest> pageRequest) {
  auto next = makeUniqueNoThrow<WebBrowserActivity>(renderer, mappedInput, address, std::move(pageRequest));
  if (!next) {
    LOG_ERR("WEB", "OOM: next page");
    return;
  }
  LOG_INF("WEB", "open link: %s", address.c_str());  // a POST body is never logged
  saveViewState();
  releaseRows();
  startActivityForResult(std::move(next), [this](const ActivityResult&) { showTextAgain(); });
}

void WebBrowserActivity::openImage(const WebImageRef& image) {
  auto child = makeUniqueNoThrow<WebImageActivity>(renderer, mappedInput, image.url, image.alt);
  if (!child) {
    LOG_ERR("WEB", "OOM: image view");
    return;
  }
  LOG_INF("WEB", "open image: %s", image.url);
  releaseRows();  // the image view needs the internal RAM for TLS and the decoder
  startActivityForResult(std::move(child), [this](const ActivityResult&) {
    rowsReleased = false;
    if (state == State::BROWSING) buildLinkRows();  // back to the list the image was opened from
    requestUpdate();
  });
}

void WebBrowserActivity::openBookmarkList(const bool history) {
  auto child = makeUniqueNoThrow<WebBookmarksActivity>(
      renderer, mappedInput, history ? WebBookmarksActivity::Mode::History : WebBookmarksActivity::Mode::Bookmarks);
  if (!child) {
    LOG_ERR("WEB", "OOM: bookmarks");
    return;
  }
  releaseRows();
  startActivityForResult(std::move(child), [this](const ActivityResult& result) {
    if (!result.isCancelled) {
      const auto* picked = std::get_if<KeyboardResult>(&result.data);
      if (picked && !picked->text.empty()) {
        rowsReleased = false;  // openPage() releases the rows again before the next page opens
        buildStatRows();       // (keeps the page consistent if the new page fails to start)
        openPage(normalizeAddress(picked->text));
        return;
      }
    }
    restoreRows();  // cancelled: back to the link list
    requestUpdate();
  });
}

void WebBrowserActivity::openReadLater() {
  auto child = makeUniqueNoThrow<WebReadLaterActivity>(renderer, mappedInput);
  if (!child) {
    LOG_ERR("WEB", "OOM: read later");
    return;
  }
  releaseRows();
  startActivityForResult(std::move(child), [this](const ActivityResult&) {
    restoreRows();  // back to the link list
    requestUpdate();
  });
}

void WebBrowserActivity::addToReadLater(const std::string& title, const std::string& address) {
  app.clearTapFlash();
  switch (WebReadLater::addToQueue(title, address)) {
    case WebReadLater::AddResult::Added:
      readLaterNote = "added";
      break;
    case WebReadLater::AddResult::Exists:
      readLaterNote = "already saved";
      break;
    case WebReadLater::AddResult::Full:
      readLaterNote = "list is full (delete some)";
      break;
    default:
      readLaterNote = "cannot add this address";
      break;
  }
  LOG_INF("WEB", "read later: %s -> %s", address.c_str(), readLaterNote.c_str());
  buildLinkRows();  // refreshes the note in the "Add to read later" row
  requestUpdate();
}

// Hold a link in the link list: save that link for later.
void WebBrowserActivity::onRowLongPress(const int index) {
  if (state != State::BROWSING || !linksMode || index < kMenuRows) return;
  const size_t formCount = stats.forms.size();
  if (static_cast<size_t>(index - kMenuRows) < formCount) return;
  const size_t i = static_cast<size_t>(index - kMenuRows) - formCount;
  if (i >= stats.linkList.size()) return;
  addToReadLater(stats.linkList[i].text, stats.linkList[i].url);
}

// Mode pill: "Lite (name)" with a paired proxy that is switched on, "Direct" otherwise.
std::string WebBrowserActivity::proxyModeText() {
  if (WebProxy::isLite()) return ProxyClient::modeLabel();
  if (WebProxy::configured() && WebProxy::pairedName().empty()) return "Old proxy " + WebProxy::address();
  return "Direct";
}

// Row ">> Proxy": the "Proxy" screen (find, pair, Lite/Direct, forget). No typing of addresses needed.
void WebBrowserActivity::editProxy() {
  auto screen = makeUniqueNoThrow<ProxyPairActivity>(renderer, mappedInput);
  if (!screen) {
    LOG_ERR("WEB", "OOM: proxy screen");
    return;
  }
  releaseRows();
  startActivityForResult(std::move(screen), [this](const ActivityResult&) {
    rowsReleased = false;
    if (state == State::BROWSING) buildLinkRows();  // back to the list the row was opened from
    requestUpdate();
  });
}

void WebBrowserActivity::addBookmarkForPage() {
  app.clearTapFlash();
  if (WebBookmarks::addBookmark(stats.title.empty() ? url : stats.title, url)) {
    bookmarkSaved = true;
    LOG_INF("WEB", "bookmark added: %s", url.c_str());
  } else {
    LOG_ERR("WEB", "bookmark not saved: %s", url.c_str());
  }
  buildLinkRows();  // refreshes the "Add bookmark" row ("saved")
  requestUpdate();
}

void WebBrowserActivity::openForm(const size_t index) {
  WebForm form;
  if (!stats.forms.get(index, form)) return;
  std::shared_ptr<WebFormSubmission> submission(new (std::nothrow) WebFormSubmission());
  auto screen = makeUniqueNoThrow<WebFormActivity>(renderer, mappedInput, std::move(form), submission);
  if (!submission || !screen) {
    LOG_ERR("WEB", "OOM: form");
    return;
  }
  releaseRows();
  startActivityForResult(std::move(screen), [this, submission](const ActivityResult&) {
    rowsReleased = false;
    if (!submission->valid) {  // Back: the link list again
      buildLinkRows();
      requestUpdate();
      return;
    }
    // Send the form: a GET form is an ordinary address, a POST form carries its body in a WebPageRequest.
    std::shared_ptr<WebPageRequest> pageRequest;
    if (submission->request.post) {
      pageRequest.reset(new (std::nothrow) WebPageRequest());
      if (!pageRequest) {
        submission->wipe();
        buildLinkRows();
        requestUpdate();
        return;
      }
      pageRequest->method = "POST";
      pageRequest->body = std::move(submission->request.body);
      pageRequest->contentType = submission->request.contentType;
    }
    const std::string address = submission->request.url;
    submission->wipe();
    buildLinkRows();
    openPage(address, std::move(pageRequest));
  });
}

void WebBrowserActivity::activateIndex(const int index) {
  app.clearTapFlash();
  if (state != State::BROWSING || index < 0 || index >= static_cast<int>(rows.size())) return;
  int act = index;  // 0 = read page, 1 = links, 2 = go to address
  if (linksMode) {
    if (index == 0) {
      act = 2;  // first row of the link list: type an address
    } else if (index == 1 || index == 2) {
      openBookmarkList(index == 2);
      return;
    } else if (index == 3) {
      addBookmarkForPage();
      return;
    } else if (index == 4) {
      openReadLater();
      return;
    } else if (index == 5) {
      addToReadLater(stats.title.empty() ? url : stats.title, url);
      return;
    } else if (index == 6) {
      editProxy();
      return;
    } else if (index == 7) {
      // Reload: same address, network only. A POST result is never sent again automatically.
      if (request && request->method != "GET") return;
      bypassCache = true;
      rowsReleased = false;
      ProxyClient::reset();
      WebProxy::resetHealth();
      startBrowse();
      return;
    } else {
      const size_t pos = static_cast<size_t>(index - kMenuRows);  // after the menu rows: forms, links, images
      const size_t formCount = stats.forms.size();
      if (pos < formCount) {
        openForm(pos);
      } else {
        const size_t k = pos - formCount;
        if (k < stats.linkList.size())
          openPage(stats.linkList[k].url);
        else if (k - stats.linkList.size() < stats.imageList.size())
          openImage(stats.imageList[k - stats.linkList.size()]);
      }
      return;
    }
  }
  if (act == 0 && readable.empty()) act = 1;  // a page without text (only a form, say): show the list instead
  if (act == 0 && !readable.empty()) {
    // The header is the address line (like a browser's URL bar); tapping it opens the address keyboard.
    auto viewer = makeUniqueNoThrow<WebTextViewActivity>(renderer, mappedInput,
                                                         stats.finalUrl.empty() ? url : stats.finalUrl, readable,
                                                         /*htmlDefinition=*/true);
    if (!viewer) {
      LOG_ERR("WEB", "OOM: viewer");
      return;
    }
    // Always offer the middle button: "Links" opens the link list, whose first row is "Go to address"
    // (a page without links still needs a way to type an address).
    viewer->setConfirmAction(stats.linkList.empty() && stats.imageList.empty() && stats.forms.size() == 0 ? "Address" : "Links",
                             [this] { showLinksAfterViewer = true; });
    viewer->setLinkAction([this](const int n) { tappedLink = n; });
    // Inline links: a tap on the link text opens that page directly (no separate link list).
    viewer->setLinkHandler([this](const std::string& linkUrl) {
      pendingLinkUrl = linkUrl;
      finish();  // closes the text view; the result handler below opens the page
    });
    viewer->setLinkTextLookup([this](const int n) -> const char* {
      return n >= 1 && static_cast<size_t>(n) <= stats.linkList.size() ? stats.linkList[n - 1].text : "";
    });
    viewer->setAddressAction([this] { tappedLink = -1; });
    viewer->setInitialPage(viewerPage);  // back on the page the text was left at (also after a cache restore)
    viewer->setPageObserver([this](const int page) { viewerPage = page; });
    tappedLink = 0;
    pendingLinkUrl.clear();
    releaseRows();
    startActivityForResult(std::move(viewer), [this](const ActivityResult&) {
      saveViewState();
      if (!pendingLinkUrl.empty()) {  // an inline link was tapped
        const std::string target = std::move(pendingLinkUrl);
        pendingLinkUrl.clear();
        rowsReleased = false;  // openPage() releases the rows again before the next page opens
        buildStatRows();
        openPage(target);
        return;
      }
      if (tappedLink < 0) {  // header tapped: go straight to the address keyboard
        tappedLink = 0;
        nav.reset();
        rowsReleased = false;
        buildLinkRows();
        activateIndex(0);
      } else if (tappedLink > 0) {
        const int n = tappedLink;
        tappedLink = 0;
        nav.reset();
        rowsReleased = false;
        buildLinkRows();
        const int idx = kMenuRows + static_cast<int>(stats.forms.size()) + n - 1;
        if (n <= static_cast<int>(stats.linkList.size()) && idx < static_cast<int>(rows.size())) {
          activateIndex(idx);  // open the tapped link
        }
      } else if (showLinksAfterViewer) {
        nav.reset();
        rowsReleased = false;
        buildLinkRows();  // jump straight to the link list
      } else {
        rowsReleased = false;
        finishPending = true;  // Back from the page text leaves the page
      }
      showLinksAfterViewer = false;
      requestUpdate();
    });
  } else if (act == 1 && (!stats.linkList.empty() || stats.forms.size() > 0)) {
    nav.reset();
    buildLinkRows();
    requestUpdate();
  } else if (act == 2) {
    auto keyboard = makeUniqueNoThrow<KeyboardEntryActivity>(renderer, mappedInput, "Address", url.rfind("sd:", 0) == 0 ? "https://" : url,
                                                            static_cast<size_t>(200), InputType::Url);
    if (!keyboard) {
      LOG_ERR("WEB", "OOM: keyboard");
      return;
    }
    releaseRows();
    startActivityForResult(std::move(keyboard), [this](const ActivityResult& result) {
      if (!result.isCancelled) {
        const std::string text = std::get<KeyboardResult>(result.data).text;
        if (!text.empty() && text != "https://" && text != "http://") {
          rowsReleased = false;  // openPage() releases the rows again before the next page opens
          buildStatRows();       // (keeps the page consistent if the new page fails to start)
          openPage(normalizeAddress(text));
          return;
        }
      }
      showTextAgain();
    });
  }
}

void WebBrowserActivity::onBackButton() {
  if (state == State::BROWSING && linksMode) {  // links list -> back to the page text
    nav.reset();
    showTextAgain();
    return;
  }
  finish();
}

void WebBrowserActivity::buildScreen(UiScreen& screen) {
  screenHeader(screen, linksMode ? "Links" : "Web test");
  if (buildStatusScreen(screen)) return;
  fui::ListProps props;
  props.items = rows.data();
  props.count = static_cast<uint16_t>(rows.size());
  props.action = ACTION_ROW;
  props.inputMask = fui::InputTouch | fui::InputLongPress;  // hold a link: add it to Read later
  props.valueInset = 8;
  syncListViewport(screen, props);
  screen.list(props);
}

void WebBrowserActivity::drawFooter() {
  const auto labels = state == State::ERROR ? mappedInput.mapLabels(tr(STR_BACK), tr(STR_RETRY), "", "")
                      : state == State::BROWSING
                          ? mappedInput.mapLabels(tr(STR_BACK), tr(STR_OPEN), tr(STR_DIR_UP), tr(STR_DIR_DOWN))
                          : mappedInput.mapLabels(tr(STR_BACK), "", "", "");
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
}

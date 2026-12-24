#include "OpdsBookBrowserActivity.h"

#include <Arduino.h>
#include <esp_heap_caps.h>
#include <FontCacheManager.h>
#include <FreeInkUIIcon.h>
#include <GfxRenderer.h>
#include <HalStorage.h>
#include <I18n.h>
#include <LcpLicense.h>
#include <LibraryBuilder.h>
#include <Logging.h>
#include <Memory.h>
#include <OpdsFeedParser.h>
#include <OpdsPublicationDoc.h>
#include <OpdsSearchTemplate.h>
#include <ResumableFetch.h>
#include <StreamingJsonParser.h>
#include <Util.h>
#include <WolfsslCrypto.h>

#include <algorithm>
#include <cstring>
#include <iterator>

#include "BookKey.h"
#include "CrossPointSettings.h"
#include "LcpPassphraseStore.h"
#include "MappedInputManager.h"
#include "OpdsTokenStore.h"
#include "activities/util/DetailsActivity.h"
#include "activities/util/KeyboardEntryActivity.h"
#include "components/UITheme.h"
#include "components/icons/opdsIcons.h"
#include "fontIds.h"
#include "network/CoverCache.h"
#include "network/HttpDownloader.h"
#include "network/LcpDevice.h"
#include "network/NavCache.h"
#include "network/NavCacheBlob.h"
#include "util/BookCacheUtils.h"
#include "util/ExtMem.h"
#include "util/OpdsFeedError.h"
#include "util/OpdsFilename.h"
#include "util/UrlUtils.h"

namespace fui = freeink::ui;

namespace {
// Staging path for the "Server Filename" format (one download runs at a time).
constexpr char OPDS_STAGING_DIR[] = "/.crosspoint/tmp";
constexpr char OPDS_STAGING_FILE[] = "/.crosspoint/tmp/opds-download.epub";

constexpr unsigned long GO_HOME_MS = 1000;
// Holding Confirm this long on the feed list reloads the feed from the server (refreshFeed()).
constexpr unsigned long REFRESH_HOLD_MS = 1000;
// ACTION_PAGE values: which pagination link a tab follows.
constexpr int16_t PAGE_FIRST = 0;
constexpr int16_t PAGE_PREV = 1;
constexpr int16_t PAGE_NEXT = 2;
constexpr int16_t PAGE_LAST = 3;

// Accept-Language from the reader's UI language, so servers that localize the
// catalog (e.g. Lirtuel) return it translated. Primary subtag plus an English
// fallback; derived from the exposed LANGUAGE_CODES table (e.g. "FR" -> "fr").
std::string uiAcceptLanguage() {
  const char* code = LANGUAGE_CODES[static_cast<int>(SETTINGS.language)];
  std::string lang;
  for (const char* p = code; *p && *p != '_'; ++p) {
    lang += (*p >= 'A' && *p <= 'Z') ? static_cast<char>(*p + 32) : *p;
  }
  if (lang.empty() || lang == "en") return "en";
  return lang + ",en;q=0.8";
}

// Tells a dead server from a catalog that wants a password; both are a bare
// "failed" to the fetch itself. Read right after a failed fetch.
StrId feedFailureMessage() {
  switch (classifyFeedFailure(HttpDownloader::lastStatus(), HttpDownloader::lastAnswerRedirected())) {
    case OpdsFeedError::Unreachable:
      return StrId::STR_FEED_UNREACHABLE;
    case OpdsFeedError::Unauthorized:
      return StrId::STR_FEED_UNAUTHORIZED;
    case OpdsFeedError::Redirected:
      return StrId::STR_FEED_REDIRECTED;
    case OpdsFeedError::ServerError:
      return StrId::STR_FEED_SERVER_ERROR;
    case OpdsFeedError::Other:
      break;
  }
  return StrId::STR_FETCH_FEED_FAILED;
}

// inkbrowser fork (CoverCache): list thumbnail box. The cache keys covers by (url, w, h).
constexpr uint16_t COVER_W = 48;
constexpr uint16_t COVER_H = 64;
// Blank icon of the cover size (no ink): book rows keep their layout while their cover loads.
const uint8_t COVER_BLANK[((COVER_W + 7) / 8) * COVER_H] = {};
// Temp file of the details page cover (the only cover file this activity may delete).
constexpr const char* DETAIL_COVER_TMP = "/.crosspoint/opds_cover";

fui::BitmapRef coverBitmap(const uint8_t* data, const uint16_t w, const uint16_t h, const bool progmem) {
  fui::BitmapRef ref;
  ref.data = data;
  ref.width = w;
  ref.height = h;
  ref.format = fui::BitmapFormat::BW1;  // set bit = ink (readBw1 with inkIsOne = true)
  ref.progmem = progmem;
  return ref;
}

// inkbrowser fork (NavCache): parsed-feed payload. Bump the version when the layout changes.
// 2: entries carry thumbHref (version-1 payloads are rejected by applyCachedFeed() and refetched).
constexpr uint8_t FEED_BLOB_VERSION = 2;
constexpr uint32_t FEED_CACHE_TTL_SEC = 600;
constexpr uint32_t FEED_CACHE_MAX_ENTRIES = 256;  // sanity bound when reading a payload back

void writeFeedEntry(NavCache::BlobWriter& w, const OpdsEntry& e) {
  w.u8(e.type == OpdsEntryType::BOOK ? 1 : 0);
  w.u8(static_cast<uint8_t>((e.purchase ? 1 : 0) | (e.indirect ? 2 : 0) | (e.lcpLicense ? 4 : 0)));
  w.str(e.title);
  w.str(e.author);
  w.str(e.href);
  w.str(e.id);
  w.str(e.heading);
  w.str(e.detail);
  w.str(e.selfHref);
  w.str(e.description);
  w.str(e.coverHref);
  w.str(e.thumbHref);
}

bool readFeedEntry(NavCache::BlobReader& r, OpdsEntry& e) {
  const uint8_t type = r.u8();
  const uint8_t flags = r.u8();
  if (!r.ok() || type > 1) return false;
  e.type = type == 1 ? OpdsEntryType::BOOK : OpdsEntryType::NAVIGATION;
  e.purchase = (flags & 1) != 0;
  e.indirect = (flags & 2) != 0;
  e.lcpLicense = (flags & 4) != 0;
  return r.str(e.title) && r.str(e.author) && r.str(e.href) && r.str(e.id) && r.str(e.heading) && r.str(e.detail) &&
         r.str(e.selfHref) && r.str(e.description) && r.str(e.coverHref) && r.str(e.thumbHref);
}

// List rows use the feed's thumbnail rendition when it offers one, else the cover.
const std::string& listCoverHref(const OpdsEntry& e) { return e.thumbHref.empty() ? e.coverHref : e.thumbHref; }
}  // namespace

OpdsBookBrowserActivity::OpdsBookBrowserActivity(GfxRenderer& renderer, MappedInputManager& mappedInput,
                                                 OpdsServer server)
    : CatalogActivity("OpdsBookBrowser", renderer, mappedInput, /*wantsTouchLongPress=*/true),
      server(std::move(server)) {}

void OpdsBookBrowserActivity::onEnter() {
  CatalogActivity::onEnter();
  app.on(ACTION_PAGE, &OpdsBookBrowserActivity::onPageEvent, this);

  // Configure the OPDS client for this server, restore any persisted token, and
  // reset the per-session auth latches. Accept-Language localizes the catalog
  // (both request header and language-map title resolution).
  const std::string normalizedServerUrl = server.url.empty() ? std::string() : UrlUtils::ensureProtocol(server.url);
  opdsClient.setServer(normalizedServerUrl, server.username, server.password, server.activeCustomHeaders());
  {
    const OpdsTokens t = OPDS_TOKENS.get(tokenKey());
    opdsClient.setTokens(t.accessToken, t.refreshToken, t.refreshUrl);
  }
  opdsClient.resetAuthState();
  opdsClient.setAcceptLanguage(uiAcceptLanguage());
  opdsClient.onStatus(&OpdsBookBrowserActivity::onClientStatus, this);

  // inkbrowser fork: back-navigation feed cache (idempotent, shared with other activities; never
  // deinitialized here) and the cover thumbnail worker with the catalog's own credentials.
  NavCache::init();
  CoverCache::begin();
  updateCoverAuth();
  coverGenSeen = CoverCache::generation();

  state = State::CHECK_WIFI;
  statusMessage = tr(STR_CHECKING_WIFI);
  checkAndConnectWifi();
}

void OpdsBookBrowserActivity::onExit() {
  CoverCache::cancelAll();
  CoverCache::end();  // stops the worker, saves the index, wipes the credentials
  releaseEntries();
  navigationHistory.clear();
  removeDetailCoverTemp();
  CatalogActivity::onExit();
}

void OpdsBookBrowserActivity::loop() {
  CatalogActivity::loop();
  // New covers landed on the SD card: load their icons and repaint, at most about once per second.
  if (state != State::BROWSING || coverUrls.empty()) return;
  const uint32_t gen = CoverCache::generation();
  if (gen == coverGenSeen) return;
  const unsigned long now = millis();
  if (now - coverRefreshMs < 1000) return;
  coverGenSeen = gen;
  coverRefreshMs = now;
  if (refreshCoverIcons()) requestUpdate();
}

// Cover requests carry the same credentials the client negotiated, for the catalog's own origin only.
void OpdsBookBrowserActivity::updateCoverAuth() {
  const std::string serverUrl = server.url.empty() ? std::string() : UrlUtils::ensureProtocol(server.url);
  CoverCache::Auth auth;
  if (!serverUrl.empty()) {
    freeink::opds::HttpAuth httpAuth = opdsClient.downloadAuth(serverUrl);
    auth.origin = freeink::fetchOrigin(serverUrl);
    auth.username = std::move(httpAuth.username);
    auth.password = std::move(httpAuth.password);
    auth.bearer = std::move(httpAuth.bearer);
    auth.headers = std::move(httpAuth.headers);
  }
  CoverCache::setAuth(auth);
}

// Deletes the details page's temp cover only, never a file of the cover cache.
void OpdsBookBrowserActivity::removeDetailCoverTemp() {
  if (detailCoverPath.empty()) return;
  if (detailCoverPath.rfind(DETAIL_COVER_TMP, 0) == 0 && Storage.exists(detailCoverPath.c_str())) {
    Storage.remove(detailCoverPath.c_str());
  }
  detailCoverPath.clear();
}

void OpdsBookBrowserActivity::freeCoverIcons() {
  for (uint8_t* p : coverBufs) {
    if (p) heap_caps_free(p);
  }
  std::vector<uint8_t*>().swap(coverBufs);
}

// Loads the icons of covers that reached the cache since the rows were built. SD reads happen
// outside the render lock; only the pointer swap into rowItems runs under it.
bool OpdsBookBrowserActivity::refreshCoverIcons() {
  struct Loaded {
    size_t index;
    uint8_t* data;
    uint16_t w, h;
  };
  std::vector<Loaded> loaded;
  const size_t n = std::min(coverUrls.size(), std::min(coverBufs.size(), rowItems.size()));
  for (size_t i = 0; i < n; i++) {
    if (coverUrls[i].empty() || coverBufs[i]) continue;
    std::string path;
    if (!CoverCache::lookup(coverUrls[i], COVER_W, COVER_H, path)) continue;
    uint8_t* bits = nullptr;
    uint16_t w = 0, h = 0;
    if (!CoverCache::readBw1(path, &bits, &w, &h, true)) {
      CoverCache::invalidate(coverUrls[i], COVER_W, COVER_H);
      continue;
    }
    loaded.push_back({i, bits, w, h});
  }
  if (loaded.empty()) return false;
  RenderLock lock;
  for (const Loaded& l : loaded) {
    coverBufs[l.index] = l.data;
    rowItems[l.index].icon = coverBitmap(l.data, l.w, l.h, false);
  }
  return true;
}

// Queues every book cover of the current feed (Background); the rows on screen are raised by
// buildBrowsingScreen() through setVisible().
void OpdsBookBrowserActivity::requestCovers() {
  for (size_t i = 0; i < coverUrls.size() && i < coverBufs.size(); i++) {
    if (!coverUrls[i].empty() && !coverBufs[i]) {
      CoverCache::request(coverUrls[i], COVER_W, COVER_H, CoverCache::Priority::Background);
    }
  }
}

// Key of a feed in the NavCache: the feed URL plus the account, so two accounts on one server do not
// share cached shelves (\x1f cannot appear in either field).
std::string OpdsBookBrowserActivity::feedCacheKey(const std::string& url) const {
  return server.username.empty() ? url : url + '\x1f' + server.username;
}

// Saves the selection of the feed on screen, so Back (or closing a details page) returns to it.
void OpdsBookBrowserActivity::rememberFeedView() {
  if (entries.empty() || server.url.empty()) return;
  NavCache::ViewState view;
  view.selected = nav.selected.load();
  view.scroll = nav.top;
  NavCache::updateView(NavCache::Ns::Opds, feedCacheKey(UrlUtils::buildUrl(server.url, currentPath)).c_str(), view);
}

void OpdsBookBrowserActivity::retryBrowse() {
  bypassFeedCache = true;  // explicit refresh: revalidate over the network
  startBrowse();
}

// Refresh while browsing: drop the cached copy of the feed on screen and fetch it again from the
// network, keeping the selected row (fetchFeed() restores it when it still exists). Navigation history
// and the search term stay as they are: the same feed is reloaded in place. Without Wi-Fi the fetch
// fails into the error screen, whose Retry offers the Wi-Fi picker (CatalogActivity).
void OpdsBookBrowserActivity::refreshFeed() {
  if (state != State::BROWSING || server.url.empty()) return;
  app.clearTapFlash();
  NavCache::invalidate(NavCache::Ns::Opds, feedCacheKey(UrlUtils::buildUrl(server.url, currentPath)).c_str());
  refreshSelection = nav.selected.load();
  LOG_INF("OPDS", "feed refresh requested");
  retryBrowse();  // sets bypassFeedCache, releases the rows under the lock, fetches again
}

void OpdsBookBrowserActivity::onRowLongPress(int) { refreshFeed(); }

// Rebuilds the feed from a NavCache payload (see storeFeedInCache()). Everything is parsed into locals
// first, so a damaged payload leaves the current state untouched (returns false).
bool OpdsBookBrowserActivity::applyCachedFeed(const uint8_t* data, const size_t size, const int selected) {
  if (!data || size == 0) return false;
  NavCache::BlobReader r(data, size);
  if (r.u8() != FEED_BLOB_VERSION) return false;
  std::string title, tmpl, descUrl, nextHref, prevHref, firstHref, lastHref;
  r.str(title);
  r.str(tmpl);
  r.str(descUrl);
  r.str(nextHref);
  r.str(prevHref);
  r.str(firstHref);
  r.str(lastHref);
  const int32_t current = r.i32();
  const int32_t total = r.i32();
  const uint32_t count = r.u32();
  if (!r.ok() || count == 0 || count > FEED_CACHE_MAX_ENTRIES) return false;
  std::vector<OpdsEntry> loaded;
  loaded.reserve(count);
  for (uint32_t i = 0; i < count; i++) {
    OpdsEntry e;
    if (!readFeedEntry(r, e)) return false;
    loaded.push_back(std::move(e));
  }
  if (!r.ok() || !r.atEnd()) return false;

  CoverCache::cancelAll();
  RenderLock lock;
  searchTemplate = std::move(tmpl);
  searchDescriptionUrl = std::move(descUrl);
  searchTemplateBase = "";  // the stored template is the feed-inline one
  feedTitle = std::move(title);
  pageNextHref = std::move(nextHref);
  pagePrevHref = std::move(prevHref);
  pageFirstHref = std::move(firstHref);
  pageLastHref = std::move(lastHref);
  pageCurrent = current;
  pageTotal = total;
  nav.reset(selected >= 0 && selected < static_cast<int>(loaded.size()) ? selected : 0);
  truncationNotice.clear();  // not stored in the cache blob
  entries = std::move(loaded);
  rebuildRowItems();
  state = State::BROWSING;
  lock.unlock();
  requestUpdate();
  requestCovers();
  return true;
}

// Stores the feed just fetched (state as fetchFeed() left it) for back navigation. No validators:
// HttpDownloader does not expose ETag / Last-Modified, so the entry only carries a TTL.
void OpdsBookBrowserActivity::storeFeedInCache(const std::string& key) {
  if (entries.empty()) return;
  NavCache::BlobWriter w;
  w.u8(FEED_BLOB_VERSION);
  w.str(feedTitle);
  w.str(searchTemplate);
  w.str(searchDescriptionUrl);
  w.str(pageNextHref);
  w.str(pagePrevHref);
  w.str(pageFirstHref);
  w.str(pageLastHref);
  w.i32(pageCurrent);
  w.i32(pageTotal);
  w.u32(static_cast<uint32_t>(entries.size()));
  for (const auto& e : entries) writeFeedEntry(w, e);
  if (!w.ok()) return;
  NavCache::ViewState view;
  NavCache::PutInfo info;
  info.ttlSec = FEED_CACHE_TTL_SEC;
  NavCache::put(NavCache::Ns::Opds, key.c_str(), w.data(), w.size(), view, info);
}

void OpdsBookBrowserActivity::activateIndex(const int index) {
  app.clearTapFlash();
  const auto& entry = entries[index];
  entry.type == OpdsEntryType::BOOK ? openPublicationDetail(entry) : navigateToEntry(entry);
}

bool OpdsBookBrowserActivity::handleCustomInput() {
  // Holding Confirm reloads the feed from the server (touch: hold a row, onRowLongPress). Fires at the
  // threshold; wasLongPressed() swallows the release, so the selected row is not opened as well.
  if (state == State::BROWSING && mappedInput.wasLongPressed(MappedInputManager::Button::Confirm, REFRESH_HOLD_MS)) {
    refreshFeed();
    return true;
  }
  if (state == State::BROWSING &&
      (!pageNextHref.empty() || !pagePrevHref.empty() || !pageFirstHref.empty() || !pageLastHref.empty())) {
    // On a paginated feed the side buttons belong to feed pages exclusively.
    // NavNext/NavPrevious resolve to the side buttons too, so every side
    // press/hold pass is swallowed here or the shared list nav would also
    // step the selection under the same physical button.
    if (mappedInput.wasReleased(MappedInputManager::Button::PageForward)) {
      if (!pageNextHref.empty()) followPageLink(pageNextHref);
      return true;
    }
    if (mappedInput.wasReleased(MappedInputManager::Button::PageBack)) {
      if (!pagePrevHref.empty()) followPageLink(pagePrevHref);
      return true;
    }
    if (mappedInput.isPressed(MappedInputManager::Button::PageForward) ||
        mappedInput.isPressed(MappedInputManager::Button::PageBack)) {
      return true;
    }
  }
  return CatalogActivity::handleCustomInput();
}

void OpdsBookBrowserActivity::onPageEvent(const fui::ActionEvent& event, void* user) {
  auto* self = static_cast<OpdsBookBrowserActivity*>(user);
  if (self->state != State::BROWSING) return;
  self->app.clearTapFlash();
  const std::string* href = nullptr;
  switch (event.value) {
    case PAGE_FIRST:
      href = &self->pageFirstHref;
      break;
    case PAGE_PREV:
      href = &self->pagePrevHref;
      break;
    case PAGE_NEXT:
      href = &self->pageNextHref;
      break;
    case PAGE_LAST:
      href = &self->pageLastHref;
      break;
    default:
      return;
  }
  if (href && !href->empty()) self->followPageLink(*href);
}

// Follow a pagination link. isPaginationHref() keeps the search-term header
// across page turns; navigateToEntry() does the history push and fetch.
void OpdsBookBrowserActivity::followPageLink(const std::string& href) {
  OpdsEntry entry;
  entry.type = OpdsEntryType::NAVIGATION;
  entry.href = href;
  navigateToEntry(entry);
}

void OpdsBookBrowserActivity::setSearchQuery(const std::string& query) {
  searchQuery = query;
  headerSearchTitle = query.empty() ? std::string() : "“" + query + "”";
}

// An active search replaces the server name with the quoted query, like the
// library view, so the reader can see what produced the current list. With
// no search, a navigated feed's own title beats the server name.
const char* OpdsBookBrowserActivity::browserTitle() const {
  return !headerSearchTitle.empty() ? headerSearchTitle.c_str()
         : !feedTitle.empty()       ? feedTitle.c_str()
         : server.name.empty()      ? tr(STR_OPDS_BROWSER)
                                    : server.name.c_str();
}

void OpdsBookBrowserActivity::buildScreen(UiScreen& screen) {
  screenHeader(screen, browserTitle());
  if (buildStatusScreen(screen, /*boldError=*/false, /*showDownloadTotal=*/true)) return;
  buildBrowsingScreen(screen);
}

// Bottom pagination bar: arrow-icon tabs following the feed's first/prev/next/
// last links. Prev and Next always show when the feed is paginated (the
// unavailable direction is disabled); First/Last appear only when advertised.
void OpdsBookBrowserActivity::buildPaginationBar(UiScreen& screen) {
  // Backward arrows on the left, forward arrows on the right, "Page N of M"
  // between them when the feed reports its pagination.
  fui::TabItem left[2], right[2];
  int lc = 0, rc = 0;
  const auto addTab = [](fui::TabItem* tabs, int& count, const freeink::Icon& icon, const int16_t value,
                         const std::string& href) {
    tabs[count].icon = fui::bitmapFromIcon(icon);
    tabs[count].value = value;
    tabs[count].enabled = !href.empty();
    ++count;
  };
  if (!pageFirstHref.empty()) addTab(left, lc, icon_page_first_32, PAGE_FIRST, pageFirstHref);
  addTab(left, lc, icon_page_prev_32, PAGE_PREV, pagePrevHref);
  addTab(right, rc, icon_page_next_32, PAGE_NEXT, pageNextHref);
  if (!pageLastHref.empty()) addTab(right, rc, icon_page_last_32, PAGE_LAST, pageLastHref);

  const auto& metrics = UITheme::getInstance().getMetrics();
  const fui::Rect band = screen.takeBottom(static_cast<int16_t>(metrics.tabBarHeight));
  // Full-width band with a top rule, matching the tab chrome elsewhere.
  const fui::Rect frameRect = screen.frame().screen();
  const fui::Rect barRect{frameRect.x, band.y, frameRect.width, band.height};
  screen.target().fill(fui::Rect{barRect.x, barRect.y, barRect.width, 1}, fui::Paint::solid(fui::Color::Black));

  const auto side = static_cast<int16_t>(metrics.contentSidePadding);
  const int16_t zoneW = static_cast<int16_t>((barRect.width - 2 * side) / 3);
  const int16_t slotY = static_cast<int16_t>(barRect.y + 1);
  const int16_t slotH = static_cast<int16_t>(barRect.height - 1);
  fui::TabBarProps props;
  props.action = ACTION_PAGE;
  props.inputMask = fui::InputTouch;
  props.iconSize = 32;
  props.tabs = left;
  props.count = static_cast<uint16_t>(lc);
  fui::tabBar(screen.frame(), fui::Rect{static_cast<int16_t>(barRect.x + side), slotY, zoneW, slotH}, props);
  props.tabs = right;
  props.count = static_cast<uint16_t>(rc);
  fui::tabBar(screen.frame(), fui::Rect{static_cast<int16_t>(barRect.right() - side - zoneW), slotY, zoneW, slotH},
              props);

  if (pageCurrent > 0 && pageTotal > 0) {
    char pageText[32];
    snprintf(pageText, sizeof(pageText), "%d/%d", pageCurrent, pageTotal);
    fui::TextStyle centered = screen.theme().smallText;
    centered.align = fui::TextAlign::Center;
    const int16_t lh = screen.target().lineHeight(centered.font);
    screen.target().text(fui::Rect{static_cast<int16_t>(barRect.x + side + zoneW),
                                   static_cast<int16_t>(slotY + (slotH - lh) / 2), zoneW, lh},
                         pageText, centered);
  }
}

void OpdsBookBrowserActivity::buildBrowsingScreen(UiScreen& screen) {
  // Reserve the pagination band before the list claims the remaining height.
  if (!pageNextHref.empty() || !pagePrevHref.empty() || !pageFirstHref.empty() || !pageLastHref.empty()) {
    buildPaginationBar(screen);
  }
  buildTruncationNotice(screen);

  if (entries.empty()) {
    screen.centeredText(tr(STR_NO_ENTRIES), screen.theme().bodyText);
    return;
  }

  // rowItems is built whenever entries changes (see rebuildRowItems(), called
  // from fetchFeed()/releaseEntries()) and reused here on every repaint.
  fui::ListProps props = makeListProps();
  props.items = rowItems.data();
  props.count = static_cast<uint16_t>(rowItems.size());
  props.action = ACTION_ROW;
  props.inputMask = fui::InputTouch | fui::InputLongPress;  // hold a row: refresh the feed; buttons stay in loop()
  props.valueInset = 8;              // air between the nav chevron and the row edge
  props.iconSize = static_cast<int16_t>(COVER_H);  // cover thumbnails (book rows only carry an icon)
  syncListViewport(screen, props);
  screen.list(props);

  // inkbrowser fork: the rows on screen get their covers first. Only when the viewport moved.
  if (!coverUrls.empty()) {
    const int count = static_cast<int>(rowItems.size());
    const int top = nav.top;
    const int rows = nav.pageRowsFor(count) + 1;  // plus the partly visible next row
    if (top != coverVisibleTop || rows != coverVisibleRows) {
      coverVisibleTop = top;
      coverVisibleRows = rows;
      std::vector<std::string> visible;
      for (int i = top < 0 ? 0 : top; i < top + rows && i < static_cast<int>(coverUrls.size()) &&
                                      i < static_cast<int>(coverBufs.size());
           i++) {
        if (!coverUrls[i].empty() && !coverBufs[i]) visible.push_back(coverUrls[i]);
      }
      if (!visible.empty()) CoverCache::setVisible(visible, COVER_W, COVER_H);
    }
  }
}

void OpdsBookBrowserActivity::buildTruncationNotice(UiScreen& screen) {
  char countText[80];
  const char* message = truncationNotice.text(countText, sizeof(countText), tr(STR_OPDS_FEED_ENTRY_LIMIT_FORMAT),
                                              tr(STR_OPDS_FEED_ITEMS_TRUNCATED));
  if (!message) return;
  const auto& metrics = UITheme::getInstance().getMetrics();
  // Menu font slots can point to SD fonts that allocate scratch memory on every draw.
#ifdef OMIT_FONTS
  constexpr int noticeFont = NOTOSANS_14_FONT_ID;
#else
  constexpr int noticeFont = NOTOSANS_12_FONT_ID;
#endif
  const int lineHeight = renderer.getLineHeight(noticeFont);
  const fui::Rect band = screen.takeBottom(static_cast<int16_t>(lineHeight + metrics.verticalSpacing));
  int textWidth = renderer.getTextWidth(noticeFont, message);
  if (textWidth > band.width) {
    constexpr char ellipsis[] = "\xE2\x80\xA6";
    size_t end = std::min(strlen(message), sizeof(countText) - sizeof(ellipsis));
    while ((message[end] & 0xC0) == 0x80) --end;
    memmove(countText, message, end);
    for (;;) {
      memcpy(countText + end, ellipsis, sizeof(ellipsis));
      textWidth = renderer.getTextWidth(noticeFont, countText);
      if (textWidth <= band.width) break;
      if (end == 0) return;
      do {
        --end;
      } while ((countText[end] & 0xC0) == 0x80);
    }
    message = countText;
  }
  renderer.drawText(noticeFont, band.x + (band.width - textWidth) / 2, band.y + metrics.verticalSpacing / 2, message);
}

void OpdsBookBrowserActivity::drawFooter() {
  MappedInputManager::Labels labels;
  switch (state) {
    case State::BROWSING: {
      const char* confirmLabel = tr(STR_OPEN);
      if (!entries.empty() && nav.selected >= 0 && nav.selected < static_cast<int>(entries.size()) &&
          entries[nav.selected].type == OpdsEntryType::BOOK) {
        confirmLabel = entries[nav.selected].purchase ? tr(STR_OPDS_BUY) : tr(STR_DOWNLOAD);
      }
      const char* searchLabel = (hasSearch() && nav.selected == 0) ? tr(STR_SEARCH) : tr(STR_DIR_UP);
      labels = mappedInput.mapLabels(tr(STR_BACK), confirmLabel, searchLabel, tr(STR_DIR_DOWN));
      break;
    }
    case State::DOWNLOADING:
      labels = mappedInput.mapLabels(tr(STR_CANCEL), "", "", "");
      break;
    case State::ERROR:
      labels = mappedInput.mapLabels(tr(STR_BACK), tr(STR_RETRY), "", "");
      break;
    default:
      labels = mappedInput.mapLabels(tr(STR_BACK), "", "", "");
      break;
  }
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
}

void OpdsBookBrowserActivity::startBrowse() {
  {
    RenderLock lock;
    releaseEntries();  // harmless when already empty
  }
  nav.reset();
  beginLoading();
  fetchFeed(currentPath);
}

void OpdsBookBrowserActivity::downloadFinished(bool) {
  // Reload the released catalog (entries were freed for the TLS session).
  startBrowse();
}

void OpdsBookBrowserActivity::fetchFeed(const std::string& path) {
  // Row a refresh wants re-selected (one-shot; -1 = top of the new feed).
  const int keepSelection = refreshSelection;
  refreshSelection = -1;
  if (server.url.empty()) {
    fail(StrId::STR_NO_SERVER_URL);
    return;
  }

  const std::string url = UrlUtils::buildUrl(server.url, path);
  // inkbrowser fork: while a feed loads, allocations of 320 bytes and more go to PSRAM (extmem::kMinSafeThreshold);
  // otherwise the boot limit set in setup() applies (extmem::kBootThreshold, 512). The parser and the TLS session
  // make thousands of small allocations that otherwise fragment the ~50 KB of internal RAM left with Wi-Fi on,
  // until no 17 KB block is left for a TLS record and the connection dies. The limit is global (all tasks): it must
  // not go below the floor (EPDiy's ISR line buffer) and must go back to the boot value, not the sdkconfig 4096.
  struct PsramPreferred {
    PsramPreferred() { heap_caps_malloc_extmem_enable(extmem::kMinSafeThreshold); }
    ~PsramPreferred() { heap_caps_malloc_extmem_enable(extmem::kBootThreshold); }
  } psramPreferred;

  // inkbrowser fork (NavCache): a cached copy of this feed is shown at once, even when stale
  // (stale-while-revalidate without blocking: Retry bypasses the cache). The PSRAM preference above
  // also covers the entry strings rebuilt here.
  const std::string cacheKey = feedCacheKey(url);
  const bool useFeedCache = !bypassFeedCache;
  bypassFeedCache = false;
  if (useFeedCache) {
    NavCache::Entry cached;
    if (NavCache::get(NavCache::Ns::Opds, cacheKey.c_str(), cached) != NavCache::Source::Miss) {
      if (applyCachedFeed(cached.payload(), cached.payloadSize(), cached.view.selected)) {
        if (cached.stale) LOG_INF("OPDS", "feed from cache (stale)");
        return;
      }
      LOG_ERR("OPDS", "cached feed unreadable: dropped");
      NavCache::invalidate(NavCache::Ns::Opds, cacheKey.c_str());
    }
  }

  OpdsFeedParser parser;
  // The first requests after a Wi-Fi join stall or end early (see phase1-status.md), which shows
  // up as a failed fetch or a truncated feed. Try again a few times before giving up.
  auto status = freeink::opds::OpdsClient::FetchStatus::FetchFailed;
  bool cancelled = false;
  bool goHome = false;
  {
    CoverCachePause coverPause;  // the cover worker closes its TLS session while the feed loads
    status = opdsClient.fetchFeed(url, parser);
    for (int retry = 0; retry < 3 && (status == freeink::opds::OpdsClient::FetchStatus::ParseFailed ||
                                      status == freeink::opds::OpdsClient::FetchStatus::FetchFailed);
         retry++) {
      LOG_INF("OPDS", "feed failed (%d), retry %d", static_cast<int>(status), retry + 1);
      for (int i = 0; i < 60 && !cancelled; i++) {  // 3 s pause; Back or Home cancels
        delay(50);
        mappedInput.update(true);  // nothing else samples input while this blocks
        goHome = mappedInput.wasHomeGesture();
        cancelled = goHome || mappedInput.wasReleased(MappedInputManager::Button::Back);
      }
      if (cancelled) break;
      parser.reset();
      status = opdsClient.fetchFeed(url, parser);
    }
  }
  // Never cache a feed that needed an auth handshake (token/login requests, possibly POSTs) or that
  // was answered by another origin after a redirect.
  const bool authHandshake = opdsClient.tokensDirty();
  const bool redirected = HttpDownloader::lastAnswerRedirected();
  // The token state may have changed (renewed, or cleared on failure); persist
  // only when an auth handshake actually ran.
  if (authHandshake) {
    persistTokens();
    updateCoverAuth();  // covers use the renewed credentials
  }
  if (goHome) {
    onGoHome();
    return;
  }
  if (status != freeink::opds::OpdsClient::FetchStatus::Ok) {
    switch (status) {
      case freeink::opds::OpdsClient::FetchStatus::CredentialsMissing:
        fail(StrId::STR_SET_CREDENTIALS_FIRST);
        break;
      case freeink::opds::OpdsClient::FetchStatus::AuthFailed:
        fail(HttpDownloader::lastAnswerRedirected() ? StrId::STR_FEED_REDIRECTED : StrId::STR_OPDS_AUTH_FAILED);
        break;
      case freeink::opds::OpdsClient::FetchStatus::ParseFailed:
        fail(StrId::STR_PARSE_FEED_FAILED);
        break;
      default:
        fail(feedFailureMessage());
        break;
    }
    return;
  }

  // Everything the render task reads (header, pagination bar, entries, rows, state) changes under
  // the lock: a repaint that started before beginLoading() may still be drawing the old feed.
  RenderLock lock;
  searchTemplate = parser.getSearchTemplate();
  searchDescriptionUrl = parser.getSearchDescriptionUrl();
  searchTemplateBase = "";  // feed-inline template resolves against the feed URL
  feedTitle = parser.getFeedTitle();

  const auto& nextUrl = parser.getNextPageUrl();
  const auto& prevUrl = parser.getPrevPageUrl();
  pageNextHref = nextUrl;
  pagePrevHref = prevUrl;
  // First/Last rows only when they reach further than Previous/Next.
  pageFirstHref = (!parser.getFirstPageUrl().empty() && !prevUrl.empty() && parser.getFirstPageUrl() != prevUrl)
                      ? parser.getFirstPageUrl()
                      : "";
  pageLastHref = (!parser.getLastPageUrl().empty() && !nextUrl.empty() && parser.getLastPageUrl() != nextUrl)
                     ? parser.getLastPageUrl()
                     : "";
  pageCurrent = parser.currentPage();
  pageTotal = parser.pageCount();
  // Reset the selection before the swap: the render task reads the selected
  // entry under only an empty() guard, and the new feed can be shorter than
  // the old selection.
  nav.reset();
  CoverCache::cancelAll();  // covers of the previous feed are not wanted any more
  entries = parser.takeEntries();
  truncationNotice = {parser.truncated(), entries.size(), parser.truncatedEntryTotal()};

  // Pagination is a bottom tab bar (buildPaginationBar), not list rows.
  auto facetRows = parser.takeFacetEntries();
  entries.reserve(entries.size() + facetRows.size());
  // Facet groups (sort orders, filters) come after the catalog content, each
  // under its own section heading.
  entries.insert(entries.end(), std::make_move_iterator(facetRows.begin()), std::make_move_iterator(facetRows.end()));

  // Standard OPDS user collections (loans, reading list, history), advertised
  // as feed-level links, become navigation rows under a "My Account" heading
  // so they are reachable without pasting a URL. Authentication kicks in when
  // one is opened. Only surfaced on the catalog root (no navigation history),
  // since the same links repeat on every feed.
  if (navigationHistory.empty()) {
    struct UserLink {
      const std::string& href;
      const char* label;  // tr()'d value; runtime StrId can't go through the macro
    };
    const UserLink userLinks[] = {
        {parser.getShelfUrl(), tr(STR_OPDS_SHELF)},
        {parser.getWishlistUrl(), tr(STR_OPDS_WISHLIST)},
        {parser.getHistoryUrl(), tr(STR_OPDS_HISTORY)},
    };
    bool firstUserLink = true;
    for (const auto& link : userLinks) {
      if (link.href.empty() || entries.size() >= OpdsLimits::MAX_ENTRIES) continue;
      OpdsEntry entry;
      entry.type = OpdsEntryType::NAVIGATION;
      entry.title = link.label;
      entry.href = link.href;
      if (firstUserLink) {
        entry.heading = tr(STR_OPDS_MY_ACCOUNT);
        firstUserLink = false;
      }
      entries.push_back(std::move(entry));
    }
  }
  if (truncationNotice.truncated) {
    LOG_INF("OPDS", "Feed truncated to fit memory");
  }

  // A refresh keeps the selected row when the reloaded feed still has it (entries are final here and
  // the render lock is held, so selection and rows change together).
  if (keepSelection > 0 && keepSelection < static_cast<int>(entries.size())) nav.reset(keepSelection);

  // Rows first: the render task reads rowItems once the state is BROWSING.
  rebuildRowItems();
  state = entries.empty() ? State::ERROR : State::BROWSING;
  if (entries.empty()) errorMessage = tr(STR_NO_ENTRIES);
  lock.unlock();
  requestUpdate();
  requestCovers();
  if (!authHandshake && !redirected) storeFeedInCache(cacheKey);
}

// Derives rowItems from entries. Called whenever entries changes
// (fetchFeed()/releaseEntries()) so buildBrowsingScreen() reuses the cached
// rows on every repaint instead of rebuilding them per render.
void OpdsBookBrowserActivity::rebuildRowItems() {
  rowItems.clear();
  rowItems.reserve(entries.size());
  // inkbrowser fork (CoverCache): resolved cover URL and icon buffer per row. Covers already in the
  // cache are loaded here; the others show a blank box until loop() picks them up.
  const fui::BitmapRef blank = coverBitmap(COVER_BLANK, COVER_W, COVER_H, true);
  freeCoverIcons();
  coverUrls.clear();
  coverUrls.reserve(entries.size());
  coverBufs.assign(entries.size(), nullptr);
  coverVisibleTop = -1;
  coverVisibleRows = -1;
  coverGenSeen = CoverCache::generation();
  const std::string feedUrl = UrlUtils::buildUrl(server.url, currentPath);
  for (const auto& entry : entries) {
    fui::ListItem item;
    // A group's "see all" self link carries no title of its own; the UI
    // supplies the label (the group name is the section heading above it).
    item.label = entry.id == OPDS_SEE_ALL_ID ? tr(STR_OPDS_SEE_ALL) : entry.title.c_str();
    if (!entry.heading.empty()) item.sectionHeading = entry.heading.c_str();
    if (entry.type == OpdsEntryType::BOOK && !entry.author.empty()) item.subtitle = entry.author.c_str();
    if (entry.type == OpdsEntryType::NAVIGATION) item.value = entry.detail.empty() ? ">" : entry.detail.c_str();
    // Purchases show their price in the value column.
    if (entry.type == OpdsEntryType::BOOK && entry.purchase && !entry.detail.empty()) item.value = entry.detail.c_str();
    item.actionValue = static_cast<int16_t>(rowItems.size());
    std::string coverUrl;
    const std::string& rowCoverHref = listCoverHref(entry);  // thumbnail rendition when the feed has one
    if (entry.type == OpdsEntryType::BOOK && !rowCoverHref.empty()) {
      coverUrl = UrlUtils::buildUrl(feedUrl, rowCoverHref);
      // data: URIs and other schemes are not fetched by the cover worker.
      if (coverUrl.rfind("http://", 0) != 0 && coverUrl.rfind("https://", 0) != 0) coverUrl.clear();
    }
    if (!coverUrl.empty()) {
      item.icon = blank;
      std::string path;
      uint8_t* bits = nullptr;
      uint16_t w = 0, h = 0;
      if (CoverCache::lookup(coverUrl, COVER_W, COVER_H, path)) {
        if (CoverCache::readBw1(path, &bits, &w, &h, true)) {
          coverBufs[rowItems.size()] = bits;
          item.icon = coverBitmap(bits, w, h, false);
        } else {
          CoverCache::invalidate(coverUrl, COVER_W, COVER_H);  // unreadable file: fetch it again
        }
      }
    }
    coverUrls.push_back(std::move(coverUrl));
    rowItems.push_back(item);
  }
}

// Callers outside onExit() (which already runs under the render lock) take the lock first: a
// repaint queued before this (e.g. by the press that opened a book) may still be drawing these rows.
void OpdsBookBrowserActivity::releaseEntries() {
  // The app's interaction table holds row indices (and hit rects) for the old
  // entries; stop routing touches against it until the next render.
  closeRouting();
  truncationNotice.clear();
  std::vector<OpdsEntry>().swap(entries);
  std::vector<fui::ListItem>().swap(rowItems);
  // inkbrowser fork: the icon buffers go with the rows that point at them; queued covers of these
  // rows are not wanted any more.
  freeCoverIcons();
  std::vector<std::string>().swap(coverUrls);
  coverVisibleTop = -1;
  coverVisibleRows = -1;
  CoverCache::cancelAll();
}

void OpdsBookBrowserActivity::navigateToEntry(const OpdsEntry& entry) {
  rememberFeedView();  // Back restores this selection from the NavCache
  navigationHistory.push_back(currentPath);
  searchQueryHistory.push_back(searchQuery);
  // Following a results page (first/previous/next/last) stays within the
  // same search; any other navigation leaves it.
  if (!isPaginationHref(entry.href)) setSearchQuery("");
  // Resolve to a full URL so sub-sub-navigation retains parent path context
  const std::string feedUrl = UrlUtils::buildUrl(server.url, currentPath);
  currentPath = UrlUtils::buildUrl(feedUrl, entry.href);

  startBrowse();
}

void OpdsBookBrowserActivity::navigateBack() {
  if (navigationHistory.empty() || mappedInput.getHeldTime() >= GO_HOME_MS) {
    onGoHome();
    return;
  }
  currentPath = navigationHistory.back();
  navigationHistory.pop_back();
  if (!searchQueryHistory.empty()) {
    setSearchQuery(searchQueryHistory.back());
    searchQueryHistory.pop_back();
  }
  startBrowse();
}

void OpdsBookBrowserActivity::onBackButton() { navigateBack(); }

// SD destination from the configured download folder + filename format.
std::string OpdsBookBrowserActivity::downloadDestination(const OpdsEntry& book) const {
  // opdsDownloadFolder is already a null-terminated char[64]; use it directly —
  // no std::string copy. exists()/mkdir() take const char*.
  const char* folder = SETTINGS.opdsDownloadFolder;  // "" => SD root
  bool haveFolder = folder[0] != '\0';
  if (haveFolder && !Storage.exists(folder) && !Storage.mkdir(folder)) {
    // exists()-guard first: mkdir's return-on-existing is unconfirmed, and every
    // existing caller checks exists() before mkdir. On real failure, fall back
    // to SD root so the download is never lost.
    LOG_ERR("OPDS", "mkdir failed for %s, using SD root", folder);
    haveFolder = false;
  }
  // Titles are unbounded (a fixed char[] would truncate). Cold path (a
  // multi-second download follows), so one reserve'd owning string is right.
  std::string filename;
  filename.reserve(96);
  if (haveFolder) filename += folder;
  filename += '/';
  filename += opdsBookFilename(book.author, book.title, static_cast<OpdsFilenameFormat>(SETTINGS.opdsFilenameFormat));
  return filename;
}

// A purchase link (or any misbehaving endpoint) can answer 200 with an HTML
// page; a real EPUB is a ZIP container. Check the magic before accepting the
// file, then register it with the caches. False = rejected (fail() called).
bool OpdsBookBrowserActivity::verifyAndRegisterEpub(const std::string& filename) {
  uint8_t magic[4] = {0};
  {
    HalFile check;
    if (Storage.openFileForRead("OPDS", filename.c_str(), check)) {
      check.read(magic, sizeof(magic));
    }
    if (check.isOpen()) check.close();  // close before any remove() on the same path
  }
  if (!(magic[0] == 'P' && magic[1] == 'K' && magic[2] == 3 && magic[3] == 4)) {
    LOG_ERR("OPDS", "Downloaded file is not an EPUB (magic %02x%02x%02x%02x)", magic[0], magic[1], magic[2], magic[3]);
    Storage.remove(filename.c_str());
    fail(StrId::STR_OPDS_NOT_A_BOOK);
    return false;
  }
  clearBookCache(filename);
  library::markLibraryIndexDirty();
  return true;
}

void OpdsBookBrowserActivity::downloadBook(const OpdsEntry& book) {
  CoverCachePause coverPause;  // the cover worker gives the TLS heap to the download
  if (book.lcpLicense) {
    downloadLcpBook(book);
    return;
  }
  beginDownload(book.title);

  // Build full download URL relative to the current feed, not the root server URL
  const std::string feedUrl = UrlUtils::buildUrl(server.url, currentPath);
  std::string downloadUrl = UrlUtils::buildUrl(feedUrl, book.href);

  // Indirect acquisition (OPDS 2.0 5.3): the link points at a publication
  // document, not the EPUB. The client fetches it and resolves the real
  // download link. Library loans behind this are usually LCP-encrypted, which
  // the reader can't open; the post-download EPUB check reports that cleanly.
  if (book.indirect) {
    std::string resolved;
    bool resolvedEpub = false;
    if (!opdsClient.resolveIndirect(downloadUrl, resolved, resolvedEpub)) {
      fail(StrId::STR_OPDS_NOT_A_BOOK);
      return;
    }
    downloadUrl = resolved;
  }
  std::string filename = downloadDestination(book);
  // The server's file name is known only once the response arrives, so stage
  // the book in a hidden folder and move it into place afterwards.
  const bool serverFilename =
      static_cast<OpdsFilenameFormat>(SETTINGS.opdsFilenameFormat) == OpdsFilenameFormat::ServerFilename &&
      Storage.ensureDirectoryExists(OPDS_STAGING_DIR);
  const std::string downloadPath = serverFilename ? std::string(OPDS_STAGING_FILE) : filename;
  LOG_DBG("OPDS", "Downloading: %s -> %s", downloadUrl.c_str(), downloadPath.c_str());

  // The selected book data is now copied into the download URL, filename, and
  // status line. Reclaim the catalog while TLS owns its record buffers; reload
  // the current feed when the transfer finishes.
  {
    RenderLock lock;
    releaseEntries();
  }

  HttpDownloader::DownloadError result;
  for (int attempt = 0; attempt < 2; ++attempt) {
    {
      const freeink::opds::HttpAuth dlAuth = opdsClient.downloadAuth(downloadUrl);
      std::vector<HttpDownloader::Header> headers = dlAuth.headers;
      if (!dlAuth.bearer.empty()) headers.push_back({"Authorization", "Bearer " + dlAuth.bearer});
      result = downloadFile(downloadUrl, downloadPath, dlAuth.username, dlAuth.password, headers);
    }
    if (attempt != 0 || result != HttpDownloader::UNAUTHORIZED || HttpDownloader::lastStatus() != 401 ||
        HttpDownloader::lastAnswerRedirected() ||
        freeink::fetchOrigin(downloadUrl) !=
            freeink::fetchOrigin(server.url.empty() ? std::string() : UrlUtils::ensureProtocol(server.url)) ||
        cancelDownload)
      break;
    std::string title;
    {
      RenderLock lock;
      title = std::move(statusMessage);
    }
    const bool authenticated = opdsClient.authenticateDownload(downloadUrl);
    {
      RenderLock lock;
      statusMessage = std::move(title);
    }
    if (opdsClient.tokensDirty()) persistTokens();
    if (cancelDownload) {
      result = HttpDownloader::ABORTED;
      break;
    }
    if (!authenticated) break;
  }

  if (result == HttpDownloader::OK && serverFilename) {
    const std::string name = opdsServerFilename(HttpDownloader::lastContentDisposition(), downloadUrl);
    if (!name.empty()) filename.replace(filename.rfind('/') + 1, std::string::npos, name);
    if (!Storage.replaceFile(downloadPath.c_str(), filename.c_str())) {
      LOG_ERR("OPDS", "Failed to move download to %s", filename.c_str());
      Storage.remove(downloadPath.c_str());
      result = HttpDownloader::FILE_ERROR;
    }
  }
  if (result == HttpDownloader::OK && !verifyAndRegisterEpub(filename)) return;
  finishDownload(result);
}

// LCP acquisition: the href is a small license document (.lcpl), not the
// book. Fetch it with the catalog's credentials, have the fulfillment
// service embed it into the encrypted EPUB, then ask for the passphrase and
// store the unwrapped content key as the book's device-wrapped .key sidecar.
// From there the standard protected-read path opens it; the reader itself
// carries no LCP knowledge.
void OpdsBookBrowserActivity::downloadLcpBook(const OpdsEntry& book) {
  CoverCachePause coverPause;
  beginDownload(book.title);

  const std::string feedUrl = UrlUtils::buildUrl(server.url, currentPath);
  const std::string licenseUrl = UrlUtils::buildUrl(feedUrl, book.href);

  // The license fetch uses the catalog's own credentials; the fulfillment
  // service only ever sees the license document itself.
  std::string licenseText;
  {
    int status = 0;
    HttpDownloader::FetchOptions options;
    const freeink::opds::HttpAuth auth = opdsClient.downloadAuth(licenseUrl);
    options.username = auth.username;
    options.password = auth.password;
    options.bearer = auth.bearer;
    options.headers = auth.headers;
    options.statusOut = &status;
    constexpr size_t MAX_LICENSE_BYTES = 256 * 1024;
    const bool ok = HttpDownloader::fetchUrl(
        licenseUrl,
        [&licenseText](const uint8_t* data, size_t len) {
          if (licenseText.size() + len > MAX_LICENSE_BYTES) return false;
          licenseText.append(reinterpret_cast<const char*>(data), len);
          return true;
        },
        options);
    if (!ok || licenseText.empty()) {
      LOG_ERR("OPDS", "LCP license fetch failed (status %d)", status);
      fail(StrId::STR_FETCH_FEED_FAILED);
      return;
    }
  }

  freeink::content::LcpLicense license;
  if (!freeink::content::parseLcpLicense(licenseText.data(), licenseText.size(), &license)) {
    fail(StrId::STR_OPDS_NOT_A_BOOK);
    return;
  }
  // No profile gate here: key derivation is entirely server-side (the
  // /unlock endpoint answers 422 for profiles it cannot serve), so this
  // firmware works unchanged when the service gains the production profile.

  const std::string filename = downloadDestination(book);
  LOG_DBG("OPDS", "LCP fulfill: %s -> %s", licenseUrl.c_str(), filename.c_str());

  // Reclaim the catalog while TLS owns its record buffers, as for a plain
  // download; downloadFile() gates the heap and pumps cancel input.
  {
    RenderLock lock;
    releaseEntries();
  }
  const auto result = downloadFile(freeink::content::LCP_FULFILL_URL, filename, "", "", {}, &licenseText,
                                   "application/vnd.readium.lcp.license.v1.0+json");
  if (result != HttpDownloader::OK) {
    finishDownload(result);
    return;
  }
  if (!verifyAndRegisterEpub(filename)) return;

  pendingLcpLicense = std::move(license);
  pendingLcpLicenseText = std::move(licenseText);
  pendingLcpPath = filename;
  startLcpUnlock();
}

// One /unlock round trip with an already-derived user-key hash. Terminal
// failures (unsupported profile, network, key store) call fail() themselves.
OpdsBookBrowserActivity::LcpUnlock OpdsBookBrowserActivity::requestLcpUnlock(const std::string& userKeyHex) {
  statusMessage = tr(STR_LOADING);
  requestUpdate(true);

  std::string deviceId;
  bool notEnrollable = false;
  if (!lcpdevice::ensureEnrolled(deviceId, notEnrollable)) {
    fail(notEnrollable ? StrId::STR_LCP_OFFICIAL_BUILD : StrId::STR_DOWNLOAD_FAILED);
    return LcpUnlock::Failed;
  }

  // Up to two attempts: a 401 means the registry no longer knows this device
  // (revoked or reset), so re-enroll fresh once and retry.
  for (int attempt = 0; attempt < 2; ++attempt) {
    std::string request;
    request.reserve(pendingLcpLicenseText.size() + 160);
    request += "{\"device_id\":\"";
    request += deviceId;
    request += "\",\"user_key\":\"";
    request += userKeyHex;
    request += "\",\"license\":";
    request += pendingLcpLicenseText;  // verbatim: it parsed as JSON at download time
    request += '}';

    std::string response;
    int status = 0;
    const bool ok = HttpDownloader::postForm(freeink::content::LCP_UNLOCK_URL, request, response, &status);
    if (status == 401 && attempt == 0) {
      lcpdevice::forget();
      if (!lcpdevice::ensureEnrolled(deviceId, notEnrollable)) break;
      continue;
    }
    if (status == 403) return LcpUnlock::WrongPassphrase;
    if (status == 422) {
      fail(StrId::STR_LCP_UNSUPPORTED);
      return LcpUnlock::Failed;
    }
    LcpWrappedKey wrapped;
    int64_t expiresAt = 0;
    uint8_t contentKey[32];
    if (!ok || !parseUnlockResponse(response, &wrapped, &expiresAt) ||
        !lcpdevice::unwrapContentKey(wrapped.epk, wrapped.iv, wrapped.ct, wrapped.tag, contentKey)) {
      LOG_ERR("OPDS", "LCP unlock failed (status %d)", status);
      break;
    }
    if (!bookkey::write(pendingLcpPath, contentKey, sizeof(contentKey), expiresAt)) break;
    return LcpUnlock::Ok;
  }
  fail(StrId::STR_DOWNLOAD_FAILED);
  return LcpUnlock::Failed;
}

// Entry point after fulfillment: a hash saved for this provider skips the
// prompt entirely; only a stale one (403) falls through to the keyboard.
void OpdsBookBrowserActivity::startLcpUnlock() {
  if (!pendingLcpLicense.provider.empty()) {
    const std::string saved = LCP_PASSPHRASES.get(pendingLcpLicense.provider);
    if (!saved.empty()) {
      switch (requestLcpUnlock(saved)) {
        case LcpUnlock::Ok:
          downloadFinished(false);
          return;
        case LcpUnlock::Failed:
          return;
        case LcpUnlock::WrongPassphrase:
          break;  // the library changed the passphrase: ask the reader
      }
    }
  }
  promptLcpPassphrase(/*retry=*/false);
}

void OpdsBookBrowserActivity::promptLcpPassphrase(const bool retry) {
  state = State::AUTH;
  statusMessage = tr(STR_LCP_PASSPHRASE);
  requestUpdate();
  // The license's hint is the prompt the provider wrote for this passphrase.
  const char* title = retry                             ? tr(STR_LCP_WRONG_PASSPHRASE)
                      : !pendingLcpLicense.hint.empty() ? pendingLcpLicense.hint.c_str()
                                                        : tr(STR_LCP_PASSPHRASE);
  auto keyboard = makeUniqueNoThrow<KeyboardEntryActivity>(renderer, mappedInput, title);
  if (!keyboard) {
    fail(StrId::STR_MEMORY_ERROR);
    return;
  }
  startActivityForResult(std::move(keyboard), [this](const ActivityResult& result) {
    if (result.isCancelled) {
      // Keep the book: without its key the reader shows the DRM message, and
      // re-downloading the title re-offers the passphrase prompt.
      downloadFinished(false);
      return;
    }
    const std::string pass = std::get<KeyboardResult>(result.data).text;
    // The device only hashes the passphrase; profile key derivation (and the
    // production profile's confidential transform, once certified) lives in
    // the LCP service. The hash travels over TLS to our own endpoint — the
    // same material LCP license servers receive at provisioning time.
    freeink::content::WolfsslCrypto crypto;
    uint8_t userKey[32];
    freeink::content::lcpUserKey(crypto, pass.data(), pass.size(), userKey);
    char userKeyHex[65];
    for (int i = 0; i < 32; i++) snprintf(userKeyHex + i * 2, 3, "%02x", userKey[i]);

    switch (requestLcpUnlock(userKeyHex)) {
      case LcpUnlock::Ok:
        // Remember the working hash per provider so the next borrow from
        // this library skips the prompt. Best-effort: on failure the reader
        // just types it again next time.
        if (!pendingLcpLicense.provider.empty()) LCP_PASSPHRASES.put(pendingLcpLicense.provider, userKeyHex);
        downloadFinished(false);
        return;
      case LcpUnlock::WrongPassphrase:
        promptLcpPassphrase(/*retry=*/true);
        return;
      case LcpUnlock::Failed:
        return;
    }
  });
}

// {content_key: {epk, iv, ct, tag}, expires: <epoch seconds>} from /unlock;
// the key stays wrapped here and is opened by lcpdevice::unwrapContentKey.
bool OpdsBookBrowserActivity::parseUnlockResponse(const std::string& response, LcpWrappedKey* wrapped,
                                                  int64_t* expiresAt) {
  struct Ctx {
    char pending[16] = {0};
    LcpWrappedKey* out = nullptr;
    int64_t expires = 0;
  } ctx;
  ctx.out = wrapped;
  JsonCallbacks callbacks = {};
  callbacks.ctx = &ctx;
  callbacks.onKey = [](void* ud, const char* key, size_t len) {
    auto& c = *static_cast<Ctx*>(ud);
    const size_t n = len < sizeof(c.pending) - 1 ? len : sizeof(c.pending) - 1;
    memcpy(c.pending, key, n);
    c.pending[n] = '\0';
  };
  callbacks.onString = [](void* ud, const char* value, size_t len) {
    const auto& c = *static_cast<const Ctx*>(ud);
    const size_t n = len < 128 ? len : 128;
    if (strcmp(c.pending, "epk") == 0) c.out->epk.assign(value, n);
    if (strcmp(c.pending, "iv") == 0) c.out->iv.assign(value, n);
    if (strcmp(c.pending, "ct") == 0) c.out->ct.assign(value, n);
    if (strcmp(c.pending, "tag") == 0) c.out->tag.assign(value, n);
  };
  callbacks.onNumber = [](void* ud, const char* value, size_t) {
    auto& c = *static_cast<Ctx*>(ud);
    if (strcmp(c.pending, "expires") == 0) c.expires = strtoll(value, nullptr, 10);
  };
  callbacks.onBool = [](void*, bool) {};
  callbacks.onNull = [](void*) {};
  callbacks.onObjectStart = [](void*) {};
  callbacks.onObjectEnd = [](void*) {};
  callbacks.onArrayStart = [](void*) {};
  callbacks.onArrayEnd = [](void*) {};
  StreamingJsonParser parser(callbacks);
  parser.feed(response.data(), response.size());
  if (parser.hasError() || wrapped->epk.empty() || wrapped->iv.empty() || wrapped->ct.empty() || wrapped->tag.empty()) {
    return false;
  }
  *expiresAt = ctx.expires > 0 ? ctx.expires : 0;
  return true;
}

// Open the publication detail page: fetch the publication's self-document for
// full metadata + availability, then show it with an acquire button. The
// catalog list and SD font caches are released first (rebuilt on Back) to keep
// the most heap free for the TLS fetch, exactly like a download.
void OpdsBookBrowserActivity::openPublicationDetail(const OpdsEntry& entry) {
  CoverCachePause coverPause;  // publication document and cover fetch below
  rememberFeedView();          // closing the page rebuilds the list from the cache at this row
  detailBook = entry;
  OpdsPublication publication;

  const std::string feedUrl = UrlUtils::buildUrl(server.url, currentPath);
  const bool haveSelf = !entry.selfHref.empty();
  const std::string docUrl = UrlUtils::buildUrl(feedUrl, haveSelf ? entry.selfHref : entry.href);

  beginLoading();

  {
    RenderLock lock;  // the loading repaint may still be drawing with these caches
    releaseEntries();
    if (auto* fcm = renderer.getFontCacheManager()) fcm->releaseSdFontCaches();
  }

  if (haveSelf) {
    opdsClient.fetchPublication(docUrl, publication);
  }

  if (!publication.valid) {
    // No self link, or the fetch/parse failed: show what the list row had.
    publication = {};
    publication.title = detailBook.title;
    publication.author = detailBook.author;
    if (!detailBook.href.empty()) publication.acquisitionHref = UrlUtils::buildUrl(feedUrl, detailBook.href);
    publication.indirect = detailBook.indirect;
    publication.purchase = detailBook.purchase;
    if (detailBook.purchase) publication.price = detailBook.detail;
    publication.valid = !detailBook.title.empty();
  }
  // Feed-inline fallbacks: without a publication self document (OPDS 1.x, or
  // OPDS 2.0 servers like Mayberry that inline everything) the feed entry is
  // the only source for the description and cover. Also fills gaps when a
  // document exists but omits one of them.
  if (publication.description.empty()) publication.description = detailBook.description;
  if (publication.coverHref.empty() && !detailBook.coverHref.empty()) {
    publication.coverHref = UrlUtils::buildUrl(feedUrl, detailBook.coverHref);
  }

  // Resolve the acquisition to an absolute URL against the document it came
  // from; downloadBook() resolves against the feed, so an absolute URL is used
  // verbatim.
  if (!publication.acquisitionHref.empty()) {
    detailBook.href = UrlUtils::buildUrl(docUrl, publication.acquisitionHref);
    detailBook.indirect = publication.indirect;
    detailBook.purchase = publication.purchase;
  }

  // Fetch the cover art (best-effort) while entries and font caches are still
  // released, so the TLS transfer has maximum heap. Resolved against the
  // document the cover href came from.
  loadDetailCover(haveSelf ? docUrl : feedUrl, publication.coverHref);

  DetailsSpec spec;
  spec.header = browserTitle();
  spec.title = std::move(publication.title);
  spec.author = std::move(publication.author);
  spec.showCover = true;
  spec.coverPath = detailCoverPath;
  fillDetailInfo(publication, spec);
  spec.descriptionHeading = tr(STR_OPDS_ABOUT_BOOK);
  spec.description = std::move(publication.description);
  spec.descriptionHtml = true;  // publication documents may carry markup; plain text parses as-is
  spec.actionLabel = acquireLabel(publication.availability);

  auto details = makeUniqueNoThrow<DetailsActivity>(renderer, mappedInput, std::move(spec));
  if (!details) {
    LOG_ERR("OPDS", "OOM: publication details");
    startBrowse();
    return;
  }
  startActivityForResult(std::move(details), [this](const ActivityResult& result) {
    removeDetailCoverTemp();
    if (result.isCancelled) {
      startBrowse();  // entries were released for heap; rebuild the catalog we came from
    } else {
      downloadBook(detailBook);
    }
  });
}

// Downloads the publication's cover art to an SD temp file for the detail page.
// A cover is optional chrome: any failure just leaves the placeholder, never
// blocks the page.
void OpdsBookBrowserActivity::loadDetailCover(const std::string& docUrl, const std::string& coverHref) {
  removeDetailCoverTemp();
  if (coverHref.empty()) return;

  const std::string url = UrlUtils::buildUrl(docUrl, coverHref);
  // inkbrowser fork: a CoverCache file is NOT used here. The cache holds list-size (48x64) 1-bit/gray
  // .bmp thumbnails, while DetailsActivity decodes only .jpg/.png/.gif (ImageDecoderFactory picks by
  // extension) at the page's cover box size; a cached path would draw nothing. The lookup only logs.
  {
    std::string cachedPath;
    if (CoverCache::lookup(url, COVER_W, COVER_H, cachedPath)) {
      LOG_DBG("OPDS", "cover cached as list thumbnail (%s); details page fetches its own", cachedPath.c_str());
    }
  }
  // The decoder factory picks JPEG vs PNG by file extension; name the temp to
  // match. Default to JPEG (the common case, and content-negotiated URLs with
  // no extension).
  std::string lower;
  lower.reserve(url.size());
  for (const char c : url) lower += static_cast<char>((c >= 'A' && c <= 'Z') ? c + 32 : c);
  const bool isPng = lower.find(".png") != std::string::npos;
  std::string tmp = "/.crosspoint/opds_cover";
  tmp += isPng ? ".png" : ".jpg";

  if (ESP.getFreeHeap() < HttpDownloader::MIN_TLS_FREE_HEAP) {
    LOG_INF("OPDS", "Skipping cover: low heap");
    return;
  }
  const freeink::opds::HttpAuth auth = opdsClient.downloadAuth(url);
  std::vector<HttpDownloader::Header> headers = auth.headers;
  if (!auth.bearer.empty()) headers.push_back({"Authorization", "Bearer " + auth.bearer});
  const auto result = HttpDownloader::downloadToFile(url, tmp, nullptr, nullptr, auth.username, auth.password, headers);
  if (result != HttpDownloader::OK) {
    LOG_ERR("OPDS", "Cover download failed: %d", static_cast<int>(result));
    if (Storage.exists(tmp.c_str())) Storage.remove(tmp.c_str());
    return;
  }
  detailCoverPath = std::move(tmp);
}

// Formats the availability and metadata lines of the details page.
void OpdsBookBrowserActivity::fillDetailInfo(const OpdsPublication& publication, DetailsSpec& spec) {
  const OpdsAvailability& av = publication.availability;
  if (av.present()) {
    const char* stateStr = av.state == "available"     ? tr(STR_OPDS_AVAILABLE)
                           : av.state == "ready"       ? tr(STR_OPDS_READY)
                           : av.state == "reserved"    ? tr(STR_OPDS_RESERVED)
                           : av.state == "unavailable" ? tr(STR_OPDS_UNAVAILABLE)
                                                       : nullptr;
    if (stateStr) spec.status = stateStr;
    if (av.copiesTotal >= 0) {
      char b[64];
      snprintf(b, sizeof(b), tr(STR_OPDS_COPIES), av.copiesAvailable < 0 ? 0 : av.copiesAvailable, av.copiesTotal);
      spec.copies = b;
    }
    // The reader's own queue position is more useful than the raw holds count.
    if (av.holdsPosition >= 0) {
      char b[48];
      snprintf(b, sizeof(b), tr(STR_OPDS_HOLD_POSITION), av.holdsPosition);
      spec.holds = b;
    } else if (av.holdsTotal >= 0) {
      char b[48];
      snprintf(b, sizeof(b), tr(STR_OPDS_HOLDS), av.holdsTotal);
      spec.holds = b;
    }
  }

  if (!publication.purchase && !publication.price.empty()) {
    spec.metadata = publication.price;
  } else if (!publication.publisher.empty()) {
    spec.metadata = publication.publisher;
  }
}

const char* OpdsBookBrowserActivity::acquireLabel(const OpdsAvailability& av) const {
  if (detailBook.purchase) return tr(STR_OPDS_BUY);
  if (!detailBook.indirect) return tr(STR_DOWNLOAD);
  // Borrowable (library loan): offer to place a hold when no copy is free.
  const bool noCopies = av.state == "unavailable" || (av.copiesAvailable == 0 && av.copiesTotal > 0);
  return noCopies ? tr(STR_OPDS_PLACE_HOLD) : tr(STR_OPDS_BORROW);
}

// Login can take several seconds (TLS handshakes across the catalog and its
// SSO); reflect the client's phase in the status line so the screen isn't
// frozen on the previous message.
void OpdsBookBrowserActivity::onClientStatus(void* ctx, const freeink::opds::ClientPhase phase) {
  auto* self = static_cast<OpdsBookBrowserActivity*>(ctx);
  {
    RenderLock lock;
    self->statusMessage = phase == freeink::opds::ClientPhase::SigningIn ? tr(STR_OPDS_SIGNING_IN) : tr(STR_LOADING);
  }
  self->requestUpdate(true);
}

bool OpdsBookBrowserActivity::persistTokens() {
  OpdsTokens tokens;
  tokens.accessToken = opdsClient.accessToken();
  tokens.refreshToken = opdsClient.refreshToken();
  tokens.refreshUrl = opdsClient.refreshUrl();
  const bool persisted = OPDS_TOKENS.put(tokenKey(), tokens);
  if (!persisted) {
    // Best-effort cache: on failure the reader just re-authenticates next
    // session. Report it so the caller can detect it, rather than swallowing it.
    LOG_ERR("OPDS", "Failed to persist OPDS tokens for %s", server.url.c_str());
  }
  return persisted;
}

// Resolves the search template lazily: OPDS 1.x servers such as calibre-web,
// COPS and Kavita publish it in a separate OpenSearch description document
// instead of inlining it in the feed.
bool OpdsBookBrowserActivity::ensureSearchTemplate() {
  if (!searchTemplate.empty()) return true;
  if (searchDescriptionUrl.empty()) return false;

  const std::string feedUrl = UrlUtils::buildUrl(server.url, currentPath);
  const std::string descUrl = UrlUtils::buildUrl(feedUrl, searchDescriptionUrl);
  std::string tmpl;
  if (!opdsClient.fetchSearchTemplate(descUrl, tmpl)) return false;
  searchTemplate = std::move(tmpl);
  searchTemplateBase = descUrl;  // relative templates resolve against the description doc
  return true;
}

void OpdsBookBrowserActivity::performSearch(const std::string& query) {
  if (query.empty()) {
    state = State::BROWSING;
    requestUpdate();
    return;
  }

  CoverCachePause coverPause;  // OpenSearch description fetch and the results feed
  rememberFeedView();
  beginLoading();

  if (!ensureSearchTemplate()) {
    fail(StrId::STR_FETCH_FEED_FAILED);
    return;
  }

  // Expand the template first: buildUrl percent-encodes braces, so a raw
  // template must never pass through URL resolution.
  const std::string expanded = expandOpdsSearchTemplate(searchTemplate, opdsPercentEncode(query));
  const std::string base =
      searchTemplateBase.empty() ? UrlUtils::buildUrl(server.url, currentPath) : searchTemplateBase;
  const std::string url = UrlUtils::buildUrl(base, expanded);

  navigationHistory.push_back(currentPath);
  searchQueryHistory.push_back(searchQuery);
  setSearchQuery(query);
  currentPath = url;

  startBrowse();
}

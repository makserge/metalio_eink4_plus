#include "WebBrowserActivity.h"

#include <Arduino.h>
#include <I18n.h>
#include <Logging.h>
#include <WiFi.h>
#include <Memory.h>
#include <esp_heap_caps.h>

#include <algorithm>
#include <cstdlib>
#include <new>

#include "BrowserUi.h"
#include "MappedInputManager.h"
#include "ProxyClient.h"
#include "ProxyPairActivity.h"
#include "StreamBrowserActivity.h"
#include "WebBookmarks.h"
#include "WebBookmarksActivity.h"
#include "WebCookies.h"
#include "WebFormActivity.h"
#include "WebImageActivity.h"
#include "WebProxy.h"
#include "WebReadLater.h"
#include "WebReadLaterActivity.h"
#include "WebStartPage.h"
#include "WebTextViewActivity.h"
#include "activities/util/ConfirmationActivity.h"
#include "activities/util/KeyboardEntryActivity.h"
#include "components/UITheme.h"
#include "network/NavCache.h"
#include "network/NavCacheBlob.h"
#include "network/ReaderApi.h"

namespace fui = freeink::ui;

namespace {
constexpr uint32_t kNoAnswerWindowMs = 75000;  // see startBrowse()
constexpr int kBusyRetries = 2;
constexpr size_t kMaxAddressBytes = 1000;
constexpr size_t kMaxFormRows = 3;
constexpr size_t kLittleText = 400;  // bytes of text; a page with less is mostly its form

std::string trim(const std::string& s) {
  size_t a = 0, b = s.size();
  while (a < b && static_cast<unsigned char>(s[a]) <= 0x20) a++;
  while (b > a && static_cast<unsigned char>(s[b - 1]) <= 0x20) b--;
  return s.substr(a, b - a);
}

std::string lowerAscii(std::string s) {
  for (char& c : s)
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
  return s;
}

bool isHttp(const std::string& s) { return s.rfind("http://", 0) == 0 || s.rfind("https://", 0) == 0; }

// "https://www.example.org/a?b" -> "example.org"; "" when it is not a web address.
std::string siteName(const std::string& address) {
  return isHttp(address) ? BrowserUi::siteName(lowerAscii(address).c_str()) : std::string();
}

// For the log: the query part can hold what a person typed.
std::string logUrl(const std::string& address) { return address.substr(0, address.find_first_of("?#")); }

// The label written in the page, or "" when it is only the raw field name or too short to help.
std::string readableLabel(const WebFormField& f) {
  if (f.label == f.name) return "";
  int letters = 0;
  for (const char ch : f.label) {
    const auto c = static_cast<unsigned char>(ch);
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c >= 0xC0) letters++;  // >= 0xC0: start of a UTF-8 letter
  }
  return letters < 3 ? std::string() : f.label;
}

bool isVisibleField(const WebFormField& f) { return f.type != WebFieldType::Hidden && f.type != WebFieldType::Submit; }

// The only visible field of a plain search form, else -1.
int directField(const WebForm& form) {
  if (form.post) return -1;
  int found = -1;
  for (size_t i = 0; i < form.fields.size(); i++) {
    const WebFormField& f = form.fields[i];
    if (!isVisibleField(f)) continue;
    const bool textLike =
        f.type == WebFieldType::Text || f.type == WebFieldType::Search || f.type == WebFieldType::Textarea;
    if (found >= 0 || !textLike || f.name.empty()) return -1;
    found = static_cast<int>(i);
  }
  return found;
}

// What the form asks for, "" = nothing to fill in or press.
std::string describeForm(const WebForm& form) {
  std::string text;
  int named = 0;
  bool fields = false, buttons = false;
  for (const auto& f : form.fields) {
    if (!isVisibleField(f)) {
      buttons = buttons || f.type == WebFieldType::Submit;
      continue;
    }
    fields = true;
    const std::string label = readableLabel(f);
    if (label.empty() || named >= 2) continue;
    text += (named++ ? ", " : "") + label;
  }
  if (fields) return text.empty() ? "Type into this page" : text;
  if (!buttons) return "";
  for (const auto& f : form.fields) {  // only buttons, e.g. "Accept all" / "Reject all"
    const std::string& label = f.label.empty() ? f.value : f.label;
    if (f.type != WebFieldType::Submit || label.empty() || named >= 2) continue;
    text += (named++ ? ", " : "") + label;
  }
  return text.empty() ? "Press a button of this page" : text;
}

std::string helperStatusText() {
  std::string text;
  const int n = WebProxy::helperCount();
  for (int i = 0; i < n; i++) {
    const std::string type = WebProxy::helperType(i);
    std::string name = type == "ha" ? "Home Assistant" : type == "android" ? "Phone" : WebProxy::helperName(i);
    if (name.empty()) name = "Helper";
    if (!text.empty()) text += "; ";
    text += name + (ProxyClient::isDown(i)      ? ", not answering"
                    : ProxyClient::needsCode(i) ? ", connect it again"
                                                : ", connected");
  }
  return text.empty() ? "Not set up" : text;
}

// The best of the stored helpers, as far as known from their last answers.
enum class HelperState : uint8_t { None, Down, NeedsCode, Ready };
HelperState helperState() {
  const int n = WebProxy::helperCount();
  HelperState best = n > 0 ? HelperState::Down : HelperState::None;
  for (int i = 0; i < n; i++) {
    if (ProxyClient::isDown(i)) continue;
    if (!ProxyClient::needsCode(i)) return HelperState::Ready;
    best = HelperState::NeedsCode;
  }
  return best;
}

// Text bytes outside the tags, counted up to `limit`.
size_t textBytes(const std::string& xhtml, const size_t limit) {
  size_t n = 0;
  bool tag = false;
  for (size_t i = 0; i < xhtml.size() && n < limit; i++) {
    const char c = xhtml[i];
    if (c == '<') tag = true;
    if (!tag && static_cast<unsigned char>(c) > 0x20) n++;
    if (c == '>') tag = false;
  }
  return n;
}

// A guess from the address and the title. The helpers leave out sign-in forms without telling.
bool isSignInPage(const std::string& address, const std::string& title) {
  std::string path = lowerAscii(logUrl(address));
  while (!path.empty() && path.back() == '/') path.pop_back();
  std::string last = path.substr(path.rfind('/') + 1);
  last = last.substr(0, last.find('.'));  // "login.php", and also the host "login.example.org"
  static const char* const kNames[] = {"login", "log-in", "logon", "signin", "sign-in", "sign_in", "anmelden"};
  for (const char* name : kNames)
    if (last == name) return true;
  const std::string t = lowerAscii(title.substr(0, 16));
  static const char* const kTitles[] = {"log in", "login", "sign in", "sign-in", "anmelden"};
  for (const char* start : kTitles)
    if (t.rfind(start, 0) == 0) return true;
  return false;
}

bool isBookmarked(const std::string& address) {
  std::string key;  // the same cleaning as WebBookmarks does before it stores an address
  for (const char c : address)
    if (static_cast<unsigned char>(c) > 0x20) key.push_back(c);
  if (key.size() > WebBookmarks::MAX_URL_BYTES) return false;  // never stored
  WebEntryList list;
  if (!WebBookmarks::loadBookmarks(list)) return false;
  return std::any_of(list.all().begin(), list.all().end(), [&key](const WebEntry& e) { return key == e.url; });
}
}  // namespace

WebBrowserActivity::WebBrowserActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, std::string url,
                                       std::shared_ptr<WebPageRequest> request)
    : CatalogActivity("WebBrowser", renderer, mappedInput),
      url(std::move(url)),
      site(siteName(this->url)),
      request(std::move(request)) {}

std::string WebBrowserActivity::normalizeAddress(const std::string& address) {
  const std::string text = trim(address);
  if (text.empty() || text.rfind("sd:", 0) == 0) return text;
  if (text.find_first_of(" \t\r\n") == std::string::npos) {
    const size_t p = text.find("://");
    if (p != std::string::npos) {
      const std::string scheme = lowerAscii(text.substr(0, p));
      if (scheme == "http" || scheme == "https") return scheme + text.substr(p);
    }
    const std::string host = text.substr(0, text.find_first_of("/?#"));
    const size_t dot = text.find('.', 1);
    const bool hasDot = dot != std::string::npos && dot + 1 < text.size();
    const size_t colon = host.rfind(':');
    const bool hasPort = colon != std::string::npos && colon > 0 && colon + 1 < host.size() &&
                         host.find_first_not_of("0123456789", colon + 1) == std::string::npos;
    if ((hasDot || hasPort || lowerAscii(host) == "localhost") && host.find('@') == std::string::npos) {
      // Devices at home rarely have a certificate.
      return (WebPageProbe::isPrivateUrl("http://" + text) ? "http://" : "https://") + text;
    }
  }
  std::string search = "https://www.google.com/search?q=";
  WebFormCodec::appendUrlEncoded(search, text);
  return search;
}

// Number of open web pages on the activity stack. Leaving a nested page keeps Wi-Fi up: a new
// Wi-Fi join makes the first loads slow or fail (measured 16-32 s, against 0.6 s within one Wi-Fi
// session). Leaving the last page starts the Wi-Fi grace period (CatalogActivity::onExit, main.cpp).
static int openWebPages = 0;
// Pages beyond this depth do not keep their text while another page is on top of them.
static constexpr int kMaxKeptPages = 8;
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
  app.on(ACTION_BUTTON, &WebBrowserActivity::onButtonEvent, this);
  // A join started at boot (early join) may still be in progress: wait for it instead of starting a second one.
  if (!isLocal() && WiFi.getMode() == WIFI_MODE_STA && WiFi.status() != WL_CONNECTED) {
    loadStartMs = 0;
    showLoading("Connecting to Wi-Fi...");
    drawNow();
    for (int i = 0; i < 400 && WiFi.status() != WL_CONNECTED && !pollCancel(); i++) delay(50);  // up to 20 s
    if (cancelled) {
      stopLoading();
      return;
    }
  }
  connect();
}

// ---- loading -------------------------------------------------------------------------------------------------

void WebBrowserActivity::connect() {
  if (isLocal() || wifiConnected()) {
    startBrowse();
    return;
  }
  setErrorTexts(WebError::Memory, 0);  // launchWifiSelection() shows the error screen when it runs out of memory
  launchWifiSelection();
}

void WebBrowserActivity::wifiSelectionCancelled() { showError(WebError::Network); }

void WebBrowserActivity::retryBrowse() {
  // Forget the "helper is down" answers so the next try really asks the helpers.
  ProxyClient::reset();
  WebProxy::resetHealth();
  connect();
}

void WebBrowserActivity::showLoading(const char* line) {
  {
    RenderLock lock;
    state = State::LOADING;
    menuOpen = false;
    statusLine = line;
  }
  closeRouting();  // the buttons of the previous screen are gone
}

// Draws while the main loop is blocked.
void WebBrowserActivity::drawNow() {
  drawPending = true;
  requestUpdate(true);
}

// From here on render() draws nothing, so this screen never flashes before the next one. Waits for a requested draw:
// it would otherwise run on the next screen before that one is set up.
void WebBrowserActivity::endLoading() {
  {
    RenderLock lock;
    state = State::BROWSING;
    menuOpen = false;
  }
  for (int i = 0; i < 400 && drawPending; i++) delay(5);
}

bool WebBrowserActivity::pollCancel() {
  const unsigned long now = millis();
  if (cancelled || now - lastPollMs < 50) return cancelled;
  lastPollMs = now;
  mappedInput.update(true);
  if (mappedInput.wasHomeGesture()) {
    cancelled = goHomeAfterCancel = true;
  } else if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    cancelled = true;
  } else {
    routeTouch(mappedInput);  // the "Stop" button: onButtonEvent()
  }
  if (!cancelled && loadStartMs != 0) {  // tell a waiting person that something happens; at most two redraws
    const unsigned long waited = now - loadStartMs;
    const char* line = statusLine;
    if (waited >= (helperExpected ? 15000u : 5000u))
      line = "Still working...";
    else if (helperExpected && waited >= 3000)
      line = "Making the page lighter...";
    if (line != statusLine) {
      statusLine = line;
      drawNow();
    }
  }
  return cancelled;
}

void WebBrowserActivity::leave() {
  bypassCache = false;
  if (hasPage) {
    openViewer();
    return;
  }
  if (leavesToStartPage()) {
    if (auto start = makeUniqueNoThrow<WebBrowserActivity>(renderer, mappedInput, WebStartPage::local())) {
      start->setEntryPage();
      activityManager.replaceActivity(std::move(start));
      return;
    }
    LOG_ERR("WEB", "OOM: start page");
  }
  finish();
}

void WebBrowserActivity::stopLoading() {
  endLoading();
  if (request) request->wipe();
  if (goHomeAfterCancel)
    onGoHome();
  else
    leave();
}

void WebBrowserActivity::startBrowse() {
  const bool post = isPost();
  if (post && postSent) {  // a form is never sent twice
    leave();
    return;
  }
  if (!isLocal() && WiFi.status() == WL_CONNECTED && !ReaderApi::shared().running()) {
    const bool apiOk = ReaderApi::shared().begin();  // companion apps can reach the reader while it is browsing
    LOG_INF("WEB", "reader API %s, free=%u", apiOk ? "on" : "FAILED",
            (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
  }
  cancelled = goHomeAfterCancel = false;

  // NavCache: only plain GETs of http(s) pages. A fresh entry replaces the fetch; a stale one is kept as the
  // fallback when the network fails. A POST is never answered from (or stored in) the cache.
  const bool cacheable = !post && isHttp(url);
  const bool useCache = !bypassCache;  // "Reload": fetch again; the stored copy is replaced after the load
  NavCache::Entry staleEntry;
  if (cacheable && useCache && NavCache::init()) {  // init() is idempotent; the first caller's Config wins
    NavCache::Entry hit;
    if (NavCache::get(NavCache::Ns::Web, url.c_str(), hit) != NavCache::Source::Miss) {
      if (!hit.stale && restoreFromCache(hit.payload(), hit.payloadSize(), hit.view.page)) {
        LOG_INF("WEB", "from cache: %s (%u B, page %d)", logUrl(url).c_str(), (unsigned)hit.payloadSize(), viewerPage);
        hit.reset();
        WebBookmarks::recordVisit(stats.title.empty() ? site : stats.title, url);
        openViewer();
        return;
      }
      staleEntry = std::move(hit);
    }
  }

  showLoading(nullptr);
  loadStartMs = std::max(1ul, static_cast<unsigned long>(millis()));
  helperExpected = !post && isHttp(url) && WebProxy::helperCount() > 0 && !WebPageProbe::isPrivateUrl(url);
  if (!isLocal()) drawNow();  // a local file opens at once, without a loading screen

  LOG_INF("WEB", "start load, page depth %d: free=%u max block=%u", openWebPages,
          (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
          (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));

  // Settle time: the first connection after a Wi-Fi join often gets no answer (see phase1-status.md).
  // Statics reset with each restart, which is also when Wi-Fi is joined again.
  static bool settled = false;
  if (!settled && !isLocal()) {
    settled = true;
    for (int i = 0; i < 60 && !pollCancel(); i++) delay(50);
  }

  // Loaded into fresh objects: a stopped or failed reload keeps the page that is already here.
  WebPageStats fresh;
  std::string text;
  const auto load = [&]() {
    return WebPageProbe::run(url, fresh, &text, [this] { return pollCancel(); }, request.get(), WebPageProbe::Via::Auto,
                             /*inlineActions=*/true);
  };
  bool ok = false;
  if (!cancelled) {
    postSent = post;
    ok = load();
  }
  // Without a helper: the network is often not usable for 20-45 s after a Wi-Fi join (every connect times out), so
  // "no answer" is tried again for a while; a busy server gets two more tries. Everything else is final. With a
  // helper run() has made its direct attempt already. A POST is never repeated (it could order or post twice).
  int busyRetries = 0;
  while (!ok && !cancelled && cacheable && !helperExpected && fresh.errorKind == WebError::Network && wifiConnected()) {
    if (fresh.httpStatus == 0 ? millis() - loadStartMs >= kNoAnswerWindowMs : busyRetries++ >= kBusyRetries) break;
    LOG_INF("WEB", "load failed (%s), trying again", fresh.error.c_str());
    for (int i = 0; i < 30 && !pollCancel(); i++) delay(50);
    if (!cancelled) ok = load();
  }
  if (request) request->wipe();  // the form data (maybe a password) is not needed any more
  if (cancelled) {
    LOG_INF("WEB", "load stopped");
    stopLoading();
    return;
  }
  if (!ok) {
    LOG_ERR("WEB", "%s: %s (kind %d, http %d)", logUrl(url).c_str(), fresh.error.c_str(),
            static_cast<int>(fresh.errorKind), fresh.httpStatus);
    // Offline or server down: an older copy beats an error screen.
    const bool siteAnswered = fresh.errorKind == WebError::NotFound || fresh.errorKind == WebError::RobotCheck;
    if (!siteAnswered && staleEntry.payloadSize() > 0 &&
        restoreFromCache(staleEntry.payload(), staleEntry.payloadSize(), staleEntry.view.page)) {
      LOG_INF("WEB", "showing the stored copy");
      staleEntry.reset();
      openViewer();
      return;
    }
    showError(fresh.errorKind, fresh.httpStatus, fresh.viaHelper);
    return;
  }
  bypassCache = false;
  staleEntry.reset();
  adoptPage(std::move(fresh), std::move(text), 0);
  if (post) {
    // A form was sent (maybe a login or logout): cached pages may show the old session now. Drop them all.
    if (NavCache::enabled()) NavCache::clearNamespace(NavCache::Ns::Web);
  } else if (cacheable) {
    WebBookmarks::recordVisit(stats.title.empty() ? site : stats.title, url);  // history: web pages only
    storeInCache();
  }
  openViewer();
}

void WebBrowserActivity::adoptPage(WebPageStats&& newStats, std::string&& newText, const int page) {
  stats = std::move(newStats);
  readable = std::move(newText);
  viewerPage = page > 0 ? page : 0;
  cacheKey.clear();
  saveNote = nullptr;
  hasPage = true;
  findSearchForm();
}

bool WebBrowserActivity::restoreFromCache(const uint8_t* payload, const size_t size, const int page) {
  WebPageStats cached;
  std::string text;
  if (!WebPageProbe::unpackFromCache(payload, size, cached, text)) {
    LOG_ERR("WEB", "cache entry of %s unreadable: dropped", logUrl(url).c_str());
    NavCache::invalidate(NavCache::Ns::Web, url.c_str());
    return false;
  }
  adoptPage(std::move(cached), std::move(text), page);
  cacheKey = url;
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
    LOG_DBG("WEB", "not cached: private form or no PSRAM");
    NavCache::invalidate(NavCache::Ns::Web, url.c_str());
    return;
  }
  NavCache::ViewState view;
  view.page = viewerPage;
  NavCache::PutInfo info;
  info.ttlSec = kCacheTtlSec;  // the HTTP layer exposes no ETag / Last-Modified: no validators
  if (NavCache::put(NavCache::Ns::Web, url.c_str(), w.data(), w.size(), view, info)) {
    cacheKey = url;
    LOG_INF("WEB", "cached %s: %u B", logUrl(url).c_str(), (unsigned)w.size());
  }
}

void WebBrowserActivity::saveViewState() {
  if (cacheKey.empty() || !NavCache::enabled()) return;
  NavCache::ViewState view;
  view.page = viewerPage;
  NavCache::updateView(NavCache::Ns::Web, cacheKey.c_str(), view);
}

// ---- error screen --------------------------------------------------------------------------------------------

bool WebBrowserActivity::canShowFullPage() const {
  if (isPost() || !isHttp(url) || WebPageProbe::isPrivateUrl(url)) return false;
  for (int i = 0; i < WebProxy::helperCount(); i++)
    if (!WebProxy::helperType(i).empty()) return true;  // an old-style proxy has no live view
  return false;
}

void WebBrowserActivity::setErrorTexts(const WebError kind, const int httpStatus, const bool viaHelper) {
  std::string text, hint;
  ErrorButton button = ErrorButton::GoBack;
  const bool fullPage = canShowFullPage();
  // A helper cannot open files of the reader or pages of the home network.
  const bool helperMayOpen = !isPost() && isHttp(url) && !WebPageProbe::isPrivateUrl(url);
  // The page did not work without a helper: the way to one.
  const auto offerHelper = [&]() {
    if (!helperMayOpen) return;
    switch (helperState()) {
      case HelperState::None:
        hint = "A helper may be able to open it.";
        button = ErrorButton::SetUpHelper;
        break;
      case HelperState::NeedsCode:
        hint = "Your helper must be connected again.";
        button = ErrorButton::SetUpHelper;
        break;
      case HelperState::Down:
        hint = "Your helper is not answering.";
        button = ErrorButton::Retry;
        break;
      case HelperState::Ready:
        if (fullPage) button = ErrorButton::FullPage;
        break;
    }
  };
  switch (kind) {
    case WebError::Network:
      button = ErrorButton::Retry;
      if (!isLocal() && !wifiConnected()) {
        text = "Wi-Fi is not connected.";
      } else if (httpStatus == 429 || httpStatus == 503) {  // trying again rarely helps
        text = "This site is busy or blocks the reader.";
        offerHelper();
      } else {
        text = "The site did not answer.";
      }
      break;
    case WebError::NotFound:
      text = "This page does not exist.";
      break;
    case WebError::TooBig:
      text = "This page is too big for the reader.";
      offerHelper();
      if (helperMayOpen && helperState() == HelperState::Down) {
        text = "This page is too big and your helper is not answering.";
        hint.clear();
      }
      break;
    case WebError::HelperAuth:
      text = "Your helper must be connected again.";
      button = ErrorButton::SetUpHelper;
      break;
    case WebError::Memory:
      text = "The reader is low on memory.";
      break;
    case WebError::Form:
      text = "This form could not be sent.";
      break;
    case WebError::RobotCheck: {
      std::string name = site.empty() ? std::string("This site") : site;
      if (name[0] >= 'a' && name[0] <= 'z') name[0] = static_cast<char>(name[0] - ('a' - 'A'));
      text = name + " wants to check that you are a person.";
      if (fullPage) button = ErrorButton::FullPage;
      const int phone = WebProxy::helperIndexOf("android");
      const int ha = WebProxy::helperIndexOf("ha");  // Home Assistant is asked first: the phone helps only without it
      if (phone >= 0 && ProxyClient::isDown(phone) && (ha < 0 || ProxyClient::isDown(ha)))
        hint = "Or switch on the E-Ink Proxy app on your phone.";
      break;
    }
    case WebError::NoText:
      text = "This page has no text to read.";
      if (!viaHelper) {
        offerHelper();
      } else if (fullPage) {
        button = ErrorButton::FullPage;
        if (isSignInPage(url, "")) hint = "To sign in, tap Show full page.";
      }
      break;
    default:
      if (httpStatus == 401 || httpStatus == 403 || httpStatus == 451) {
        text = "This site does not let the reader in.";
        offerHelper();
      } else {
        text = "The site sent something the reader cannot show.";
        button = ErrorButton::Retry;
      }
      break;
  }
  if (postSent) button = ErrorButton::GoBack;  // the form data is gone, and it must not be sent twice
  const bool toStartPage = leavesToStartPage();

  RenderLock lock;
  shownError = kind;
  errorText = std::move(text);
  errorHint = std::move(hint);
  errorButton = button;
  errorButtonLabel = button == ErrorButton::Retry         ? "Try again"
                     : button == ErrorButton::SetUpHelper ? "Set up helper"
                     : button == ErrorButton::FullPage    ? "Show full page"
                     : toStartPage                        ? "Start page"
                                                          : "Go back";
}

void WebBrowserActivity::showError(const WebError kind, const int httpStatus, const bool viaHelper) {
  setErrorTexts(kind, httpStatus, viaHelper);
  {
    RenderLock lock;
    state = State::ERROR;
    menuOpen = false;
  }
  closeRouting();
  requestUpdate();
}

void WebBrowserActivity::outOfMemory(const char* what) {
  LOG_ERR("WEB", "OOM: %s", what);
  showError(WebError::Memory);
}

void WebBrowserActivity::pressErrorButton() {
  switch (errorButton) {
    case ErrorButton::Retry:
      retryBrowse();
      break;
    case ErrorButton::SetUpHelper:
      openHelperScreen();
      break;
    case ErrorButton::FullPage:
      openFullPage();
      break;
    default:
      leave();
      break;
  }
}

void WebBrowserActivity::onButtonEvent(const fui::ActionEvent&, void* user) {
  auto* self = static_cast<WebBrowserActivity*>(user);
  self->app.clearTapFlash();
  if (self->state == State::LOADING)
    self->cancelled = true;
  else if (self->state == State::ERROR)
    self->buttonPressed = true;
}

// ---- page view -----------------------------------------------------------------------------------------------

// The search box stands for the first form that is nothing but one text field.
void WebBrowserActivity::findSearchForm() {
  searchForm = searchField = -1;
  searchLabel.clear();
  for (size_t i = 0; i < stats.forms.size(); i++) {
    WebForm form;
    if (!stats.forms.get(i, form)) continue;
    const int field = directField(form);
    if (field < 0) continue;
    searchForm = static_cast<int>(i);
    searchField = field;
    searchLabel = readableLabel(form.fields[field]);
    if (searchLabel.empty()) searchLabel = "Search " + (site.empty() ? siteName(form.action) : site);
    return;
  }
}

// Tells about a form, which the text itself does not show. Not part of `readable`: that is stored in the cache.
const char* WebBrowserActivity::pageNote() const {
  bool canFillIn = false;
  for (size_t i = 0; i < stats.forms.size(); i++) {
    WebForm form;
    if (static_cast<int>(i) == searchForm || !stats.forms.get(i, form)) continue;
    canFillIn = canFillIn || form.hasPassword() ||
                (!describeForm(form).empty() && textBytes(readable, kLittleText) < kLittleText);
  }
  if (canFillIn) return "This page has a form. Open the menu at the top right to fill it in.";
  if (stats.viaHelper && canShowFullPage() && isSignInPage(url, stats.title))
    return "To sign in, open the menu at the top right and tap Show full page.";
  return nullptr;
}

void WebBrowserActivity::openViewer() {
  endLoading();
  if (!hasPage) {
    finish();
    return;
  }
  // A page without text comes here only when it has a form.
  std::string text = !readable.empty() ? readable
                     : searchForm >= 0 ? std::string("<p>This page has no text to read.</p>")
                                       : std::string("<p>This page is a form. Open the menu at the top right and tap "
                                                     "Fill in form.</p>");
  if (!readable.empty()) {
    if (const char* note = pageNote()) text.insert(0, std::string("<p>") + note + "</p>\n");
  }
  auto viewer = makeUniqueNoThrow<WebTextViewActivity>(renderer, mappedInput, stats.title, std::move(text));
  if (!viewer) {
    hasPage = false;  // "Go back" must not come here again
    outOfMemory("viewer");
    return;
  }
  WebTextViewActivity::BrowserConfig config;
  if (isLocal()) {
    config.addressIsPlaceholder = url == kDefaultStartPage;
    config.addressText = config.addressIsPlaceholder ? "Search or type address"
                         : stats.title.empty()       ? "Saved page"
                                                     : stats.title;
  } else {
    config.addressText = siteName(stats.finalUrl);
    if (config.addressText.empty()) config.addressText = site;
  }
  config.searchLabel = searchLabel;
  config.onAddress = [this] { choice = Choice::Address; };
  config.onMenu = [this] { choice = Choice::Menu; };
  config.onSearch = [this] { choice = Choice::Search; };
  config.onLink = [this](const std::string& href) {
    choice = Choice::Link;
    chosenLink = href;
  };
  viewer->setBrowserMode(std::move(config));
  viewer->setInitialPage(viewerPage);  // back on the page the text was left at (also after a cache restore)
  viewer->setPageObserver([this](const int page) { viewerPage = page; });
  choice = Choice::None;
  startActivityForResult(std::move(viewer), [this](const ActivityResult&) {
    saveViewState();
    // Every branch opens the next screen right here, so this screen is not drawn in between.
    switch (choice) {
      case Choice::Address:
        askAddress();
        break;
      case Choice::Menu:
        showMenu();
        break;
      case Choice::Search:
        askSearch();
        break;
      case Choice::Link: {
        const std::string href = std::move(chosenLink);
        chosenLink.clear();
        openLink(href);
        break;
      }
      default:
        finish();  // Back
        break;
    }
  });
}

void WebBrowserActivity::openLink(const std::string& href) {
  if (href.rfind("img:", 0) == 0) {  // exactly "img:<digits>"
    const std::string digits = href.substr(4);
    if (!digits.empty() && digits.size() <= 4 && digits.find_first_not_of("0123456789") == std::string::npos) {
      const size_t i = static_cast<size_t>(atoi(digits.c_str()));
      if (i < stats.imageList.size()) {
        openImage(stats.imageList[i]);
        return;
      }
    }
  } else if (isHttp(href) || (isLocal() && href.rfind("sd:/", 0) == 0)) {  // a web page may not open files
    openPage(href);
    return;
  }
  LOG_ERR("WEB", "link not opened");
  openViewer();
}

void WebBrowserActivity::openPage(const std::string& address, std::shared_ptr<WebPageRequest> pageRequest) {
  auto next = makeUniqueNoThrow<WebBrowserActivity>(renderer, mappedInput, address, std::move(pageRequest));
  if (!next) {
    outOfMemory("next page");
    return;
  }
  LOG_INF("WEB", "open link: %s", logUrl(address).c_str());
  saveViewState();
  // The answer to a form cannot be loaded again, so it stays.
  if (openWebPages >= kMaxKeptPages && hasPage && !isPost()) releasePage();
  startActivityForResult(std::move(next), [this](const ActivityResult&) {
    if (released) {
      released = false;
      restorePending = true;  // loaded from loop(), from the cache when it still has the page
    } else {
      openViewer();
    }
  });
}

void WebBrowserActivity::releasePage() {
  RenderLock lock;
  stats = WebPageStats{};
  std::string().swap(readable);
  hasPage = false;
  released = true;
}

void WebBrowserActivity::openImage(const WebImageRef& image) {
  auto child = makeUniqueNoThrow<WebImageActivity>(renderer, mappedInput, image.url, image.alt);
  if (!child) {
    outOfMemory("image view");
    return;
  }
  LOG_INF("WEB", "open image: %s", logUrl(image.url).c_str());
  startActivityForResult(std::move(child), [this](const ActivityResult&) { openViewer(); });
}

void WebBrowserActivity::openFullPage() {
  auto child = makeUniqueNoThrow<StreamBrowserActivity>(renderer, mappedInput, url);
  if (!child) {
    outOfMemory("full page view");
    return;
  }
  const bool fromError = state == State::ERROR;
  startActivityForResult(std::move(child), [this, fromError](const ActivityResult&) {
    if (fromError && shownError == WebError::RobotCheck)
      retryBrowse();  // the check may be passed now: load the page once more
    else
      leave();
  });
}

void WebBrowserActivity::openHelperScreen() {
  auto child = makeUniqueNoThrow<ProxyPairActivity>(renderer, mappedInput);
  if (!child) {
    outOfMemory("helper screen");
    return;
  }
  const bool fromError = state == State::ERROR;
  startActivityForResult(std::move(child), [this, fromError](const ActivityResult&) {
    if (!fromError)
      showMenu();
    else if (helperState() != HelperState::None && helperState() != HelperState::NeedsCode)
      retryBrowse();
    // else: the error screen again (drawn by the activity manager)
  });
}

void WebBrowserActivity::askAddress() {
  // The normal text keyboard: the address keyboard has no space key.
  auto keyboard = makeUniqueNoThrow<KeyboardEntryActivity>(renderer, mappedInput, "Search or type address", "",
                                                           kMaxAddressBytes);
  if (!keyboard) {
    outOfMemory("keyboard");
    return;
  }
  // Visited pages are offered while typing. The list lives as long as the result handler, so as long as the keyboard.
  std::shared_ptr<WebEntryList> history(new (std::nothrow) WebEntryList());
  if (history && WebBookmarks::loadHistory(*history)) {
    std::vector<KeyboardEntryActivity::Suggestion> entries;
    entries.reserve(history->size());
    for (const WebEntry& e : history->all()) entries.push_back({e.url, BrowserUi::readableTitle(e.title) ? e.title : ""});
    keyboard->setSuggestions(std::move(entries));
  }
  startActivityForResult(std::move(keyboard), [this, history](const ActivityResult& result) {
    const auto* typed = std::get_if<KeyboardResult>(&result.data);
    const std::string address = result.isCancelled || !typed ? std::string() : normalizeAddress(typed->text);
    if (address.empty())
      openViewer();
    else
      openPage(address);
  });
}

void WebBrowserActivity::askSearch() {
  WebForm form;
  if (searchForm < 0 || !stats.forms.get(searchForm, form) || searchField >= static_cast<int>(form.fields.size())) {
    openViewer();
    return;
  }
  auto keyboard = makeUniqueNoThrow<KeyboardEntryActivity>(renderer, mappedInput, searchLabel,
                                                           form.fields[searchField].value, form.limitFor(searchField));
  if (!keyboard) {
    outOfMemory("keyboard");
    return;
  }
  startActivityForResult(std::move(keyboard), [this](const ActivityResult& result) {
    const auto* typed = std::get_if<KeyboardResult>(&result.data);
    const std::string text = result.isCancelled || !typed ? std::string() : trim(typed->text);
    if (text.empty())
      openViewer();
    else
      sendSearch(text);
  });
}

void WebBrowserActivity::sendSearch(const std::string& text) {
  WebForm form;
  if (!stats.forms.get(searchForm, form) || searchField >= static_cast<int>(form.fields.size())) {
    openViewer();
    return;
  }
  form.fields[searchField].value = text;
  int button = -1;  // like Enter in a browser: the first button counts as pressed
  for (size_t i = 0; i < form.fields.size() && button < 0; i++)
    if (form.fields[i].type == WebFieldType::Submit) button = static_cast<int>(i);
  WebFormRequest query;
  std::string error;
  if (!form.buildRequest(button, query, error)) {
    LOG_ERR("WEB", "search not sent: %s", error.c_str());
    showError(WebError::Form);
    return;
  }
  openPage(query.url);
}

void WebBrowserActivity::openForm(const size_t index) {
  WebForm form;
  if (!stats.forms.get(index, form)) {
    openViewer();
    return;
  }
  std::shared_ptr<WebFormSubmission> submission(new (std::nothrow) WebFormSubmission());
  auto screen = makeUniqueNoThrow<WebFormActivity>(renderer, mappedInput, std::move(form), submission);
  if (!submission || !screen) {
    outOfMemory("form");
    return;
  }
  startActivityForResult(std::move(screen), [this, submission](const ActivityResult&) {
    if (!submission->valid) {
      openViewer();
      return;
    }
    // Send the form: a GET form is an ordinary address, a POST form carries its body in a WebPageRequest.
    std::shared_ptr<WebPageRequest> pageRequest;
    if (submission->request.post) {
      pageRequest.reset(new (std::nothrow) WebPageRequest());
      if (!pageRequest) {
        submission->wipe();
        outOfMemory("form data");
        return;
      }
      pageRequest->method = "POST";
      pageRequest->body = std::move(submission->request.body);
      pageRequest->contentType = submission->request.contentType;
    }
    const std::string address = submission->request.url;
    submission->wipe();
    openPage(address, std::move(pageRequest));
  });
}

// ---- menu ----------------------------------------------------------------------------------------------------

std::string WebBrowserActivity::pageAddress() const {
  if (!isHttp(url)) return "";
  if (!isPost()) return url;
  // The answer to a form has an address of its own only after a redirect.
  return stats.finalUrl != url && isHttp(stats.finalUrl) ? stats.finalUrl : "";
}

void WebBrowserActivity::showMenu() {
  std::vector<MenuRow> rows;
  const auto add = [&rows](const MenuAction action, std::string label, std::string subtitle, const char* value = nullptr,
                           const int arg = 0) {
    rows.push_back(MenuRow{action, arg, std::move(label), std::move(subtitle), value});
  };
  const std::string address = pageAddress();
  size_t waiting = 0;
  bool saved = false;
  {
    WebReadLater::Queue queue;
    if (queue.load()) {
      waiting = queue.countState(WebReadLater::State::Queued);
      saved = !address.empty() && queue.indexOfUrl(address.c_str()) >= 0;
    }
  }
  if (!address.empty()) {
    if (isBookmarked(address))
      add(MenuAction::Bookmark, "Remove bookmark", "This page is in Bookmarks", "Saved");
    else
      add(MenuAction::Bookmark, "Add bookmark", "Keep this page in Bookmarks",
          address.size() > WebBookmarks::MAX_URL_BYTES ? tr(STR_WEB_ADDRESS_TOO_LONG) : nullptr);
    add(MenuAction::SaveForLater, "Save for later", "Read this page without Wi-Fi",
        saveNote ? saveNote : (saved ? "Saved" : nullptr));
  }
  add(MenuAction::Bookmarks, "Bookmarks", "Your kept pages");
  add(MenuAction::History, "History", "Pages you opened");
  add(MenuAction::SavedPages, "Saved pages",
      waiting > 0 ? std::to_string(waiting) + " waiting to download" : std::string("Read without Wi-Fi"));
  if (!isLocal() && !isPost()) add(MenuAction::Reload, "Reload", "Get this page again");
  if (canShowFullPage()) add(MenuAction::FullPage, "Show full page", "Live picture of the real page");
  size_t formRows = 0;
  for (size_t i = 0; i < stats.forms.size() && formRows < kMaxFormRows; i++) {
    WebForm form;
    if (static_cast<int>(i) == searchForm || !stats.forms.get(i, form)) continue;
    std::string what = describeForm(form);
    if (what.empty()) continue;
    add(MenuAction::Form, "Fill in form", std::move(what), nullptr, static_cast<int>(i));
    formRows++;
  }
  add(MenuAction::Helper, "Helper for big pages", helperStatusText());
  add(MenuAction::ClearData, tr(STR_WEB_CLEAR_DATA), tr(STR_WEB_CLEAR_DATA_HINT));
  if (url != kDefaultStartPage) add(MenuAction::StartPage, "Start page", "Begin again");

  RenderLock lock;
  if (!menuOpen) nav.reset();
  menuRows = std::move(rows);
  menuItems.clear();
  menuItems.reserve(menuRows.size());
  for (const MenuRow& row : menuRows) {
    fui::ListItem item;
    item.label = row.label.c_str();
    item.subtitle = row.subtitle.c_str();
    item.value = row.value;
    item.actionValue = static_cast<int16_t>(menuItems.size());  // touch reports this as the row index
    menuItems.push_back(item);
  }
  state = State::BROWSING;
  menuOpen = true;
  requestUpdate();
}

// Before a child screen opens: the rows need not stay in internal RAM.
void WebBrowserActivity::closeMenu() {
  RenderLock lock;
  menuOpen = false;
  menuItems.clear();
  menuItems.shrink_to_fit();
  menuRows.clear();
  menuRows.shrink_to_fit();
}

void WebBrowserActivity::activateIndex(const int index) {
  app.clearTapFlash();
  if (state != State::BROWSING || !menuOpen || index < 0 || index >= static_cast<int>(menuRows.size())) return;
  const MenuAction action = menuRows[index].action;
  const int arg = menuRows[index].arg;
  if (action == MenuAction::Bookmark) {  // these two stay in the menu
    toggleBookmark();
    return;
  }
  if (action == MenuAction::SaveForLater) {
    saveForLater();
    return;
  }
  closeMenu();
  switch (action) {
    case MenuAction::Bookmarks:
    case MenuAction::History:
      openBookmarkList(action == MenuAction::History);
      break;
    case MenuAction::SavedPages:
      openSavedPages();
      break;
    case MenuAction::Reload:
      reloadPending = true;
      break;
    case MenuAction::FullPage:
      openFullPage();
      break;
    case MenuAction::Form:
      openForm(static_cast<size_t>(arg));
      break;
    case MenuAction::Helper:
      openHelperScreen();
      break;
    case MenuAction::ClearData:
      confirmClearData();
      break;
    default:
      activityManager.goToWebBrowser();  // replaces all open pages, which frees their memory
      break;
  }
}

void WebBrowserActivity::toggleBookmark() {
  const std::string address = pageAddress();
  const std::string name = siteName(address);
  const bool ok = isBookmarked(address) ? WebBookmarks::removeBookmark(address)
                                        : WebBookmarks::addBookmark(stats.title.empty() ? name : stats.title, address);
  if (!ok) LOG_ERR("WEB", "bookmark not changed: %s", logUrl(address).c_str());
  showMenu();
}

void WebBrowserActivity::saveForLater() {
  const std::string address = pageAddress();
  switch (WebReadLater::addToQueue(stats.title.empty() ? siteName(address) : stats.title, address)) {
    case WebReadLater::AddResult::Added:
      saveNote = "Saved";
      break;
    case WebReadLater::AddResult::Exists:
      saveNote = "Already saved";
      break;
    case WebReadLater::AddResult::Full:
      saveNote = "List is full";
      break;
    default:
      saveNote = "Not possible";
      break;
  }
  LOG_INF("WEB", "save for later: %s -> %s", logUrl(address).c_str(), saveNote);
  showMenu();
}

void WebBrowserActivity::openBookmarkList(const bool history) {
  auto child = makeUniqueNoThrow<WebBookmarksActivity>(
      renderer, mappedInput, history ? WebBookmarksActivity::Mode::History : WebBookmarksActivity::Mode::Bookmarks);
  if (!child) {
    outOfMemory("bookmarks");
    return;
  }
  startActivityForResult(std::move(child), [this](const ActivityResult& result) {
    const auto* picked = std::get_if<KeyboardResult>(&result.data);
    if (!result.isCancelled && picked && !picked->text.empty())
      openPage(normalizeAddress(picked->text));
    else
      showMenu();
  });
}

void WebBrowserActivity::confirmClearData() {
  auto child = makeUniqueNoThrow<ConfirmationActivity>(renderer, mappedInput, tr(STR_WEB_CLEAR_DATA),
                                                       tr(STR_WEB_CLEAR_DATA_CONFIRM));
  if (!child) {
    outOfMemory("confirmation");
    return;
  }
  startActivityForResult(std::move(child), [this](const ActivityResult& result) {
    if (result.isCancelled) {
      showMenu();
      return;
    }
    WebCookies::jar().clear();
    bool ok = WebCookies::jar().save();  // removes the file: nothing persistent is left
    ok = WebBookmarks::clearHistory() && ok;
    if (NavCache::init()) NavCache::clearNamespace(NavCache::Ns::Web);
    if (!ok) {
      LOG_ERR("WEB", "browsing data not fully cleared");
      showMenu();
      return;
    }
    cacheKey.clear();
    activityManager.goToWebBrowser();  // closes the open pages, which may show a signed-in session
  });
}

void WebBrowserActivity::openSavedPages() {
  auto child = makeUniqueNoThrow<WebReadLaterActivity>(renderer, mappedInput);
  if (!child) {
    outOfMemory("saved pages");
    return;
  }
  startActivityForResult(std::move(child), [this](const ActivityResult& result) {
    saveNote = nullptr;  // the page may have been removed from the list
    const auto* picked = std::get_if<KeyboardResult>(&result.data);
    if (!result.isCancelled && picked && !picked->text.empty())  // an address to open, like the bookmark list
      openPage(normalizeAddress(picked->text));
    else
      showMenu();
  });
}

// ---- screen --------------------------------------------------------------------------------------------------

void WebBrowserActivity::loop() {
  if (reloadPending) {
    reloadPending = false;
    bypassCache = true;
    retryBrowse();
    return;
  }
  if (restorePending) {
    restorePending = false;
    connect();
    return;
  }
  if (state == State::BROWSING && !menuOpen) {  // nothing to show here: not expected, the page view is on top
    openViewer();
    return;
  }
  CatalogActivity::loop();
}

bool WebBrowserActivity::handleCustomInput() {
  if (state != State::ERROR) return CatalogActivity::handleCustomInput();
  if (mappedInput.wasReleased(MappedInputManager::Button::Back))
    leave();
  else if (mappedInput.wasReleased(MappedInputManager::Button::Confirm))
    pressErrorButton();
  else
    routeTouch(mappedInput);  // only the button acts, not the whole screen
  // Not from inside the event: a retry blocks and routes touches itself (the "Stop" button).
  if (buttonPressed) {
    buttonPressed = false;
    pressErrorButton();
  }
  return true;
}

void WebBrowserActivity::onBackButton() { leave(); }

void WebBrowserActivity::render(RenderLock&& lock) {
  drawPending = false;
  if (state == State::BROWSING && !menuOpen) return;  // between two screens: keep what is on the glass
  CatalogActivity::render(std::move(lock));
}

// Centered block: bold heading, up to two lines of text, one button.
void WebBrowserActivity::buildMessage(UiScreen& screen, const char* heading, const char* line, const char* hint,
                                      const char* button) {
  const auto& theme = screen.theme();
  fui::TextStyle plain = theme.bodyText;
  plain.align = fui::TextAlign::Center;
  plain.maxLines = 3;
  fui::TextStyle bold = plain;
  bold.bold = true;
  const auto pad = static_cast<int16_t>(UITheme::getInstance().getMetrics().contentSidePadding);
  const auto width = static_cast<int16_t>(screen.body().width - 2 * pad);
  const int16_t gap = theme.spaceMd;
  const auto heightOf = [&](const char* text, const fui::TextStyle& style) {
    const int16_t h = fui::measureWrappedText(screen.target(), text, style, width).height;
    return std::max(h, screen.target().lineHeight(style.font));  // an empty line keeps its place
  };
  const int16_t headingH = heightOf(heading, bold);
  const int16_t lineH = heightOf(line, plain);
  const int16_t hintH = hint[0] ? heightOf(hint, plain) : static_cast<int16_t>(0);
  const int16_t buttonH = std::max<int16_t>(theme.rowHeight, 52);
  const int blockH = headingH + lineH + (hintH ? hintH + gap : 0) + buttonH + 4 * gap;
  const fui::Rect body = screen.body();
  if (body.height > blockH) screen.spacer(static_cast<int16_t>((body.height - blockH) / 2));
  const fui::Insets sides{0, pad, 0, pad};
  screen.target().text(screen.takeTop(headingH, gap).inset(sides), heading, bold);
  screen.target().text(screen.takeTop(lineH, gap).inset(sides), line, plain);
  if (hintH) screen.target().text(screen.takeTop(hintH, gap).inset(sides), hint, plain);
  screen.spacer(static_cast<int16_t>(2 * gap));

  const fui::Rect row = screen.takeTop(buttonH);
  const auto buttonW = static_cast<int16_t>(row.width / 2);
  fui::ButtonProps props;
  props.label = button;
  props.action = ACTION_BUTTON;
  props.styles = theme.button;
  props.styles.normal.border = fui::Paint::solid(fui::Color::Black);
  props.styles.normal.borderWidth = 1;
  props.radius = theme.controlRadius;
  props.hitPadding = fui::Insets{10, 10, 10, 10};
  screen.button(props,
                fui::Rect{static_cast<int16_t>(row.x + (row.width - buttonW) / 2), row.y, buttonW, buttonH});
}

void WebBrowserActivity::buildScreen(UiScreen& screen) {
  if (state == State::BROWSING) {
    screenHeader(screen, "Menu");
    fui::ListProps props = makeListProps();
    props.items = menuItems.data();
    props.count = static_cast<uint16_t>(menuItems.size());
    props.action = ACTION_ROW;
    props.valueInset = 8;
    syncListViewport(screen, props);
    screen.list(props);
    return;
  }
  const char* name = site.empty() ? "Browser" : site.c_str();
  screenHeader(screen, name);
  if (state == State::ERROR) {
    buildMessage(screen, "Can't open this page", errorText.c_str(), errorHint.c_str(), errorButtonLabel);
    return;
  }
  const std::string heading = std::string("Opening ") + (site.empty() ? "page" : name);
  const char* line = statusLine;
  buildMessage(screen, heading.c_str(), line ? line : "", "", "Stop");
}

void WebBrowserActivity::drawFooter() {
  const auto labels = state == State::ERROR ? mappedInput.mapLabels(tr(STR_BACK), errorButtonLabel, "", "")
                      : state == State::BROWSING
                          ? mappedInput.mapLabels(tr(STR_BACK), tr(STR_OPEN), tr(STR_DIR_UP), tr(STR_DIR_DOWN))
                          : mappedInput.mapLabels(tr(STR_BACK), "", "", "");
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
}

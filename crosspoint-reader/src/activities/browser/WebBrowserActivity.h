#pragma once
// inkbrowser fork: one web page. Loads an address, then shows it in the page view (WebTextViewActivity), which
// opens directly on top of this screen. This screen itself only draws "Opening ...", the error screen and the menu.
// A link opens the next page as a new WebBrowserActivity on top of this one.
// Address forms: https://..., http://..., or sd:/web/page.html (file on SD).
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "WebPageProbe.h"
#include "activities/CatalogActivity.h"

class WebBrowserActivity final : public CatalogActivity {
 public:
  // `request` (optional): a submitted form to send instead of a GET; wiped after the load.
  WebBrowserActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, std::string url,
                     std::shared_ptr<WebPageRequest> request = nullptr);

  // The first page of the browser itself (not one opened from an article or a saved page): when it cannot be loaded,
  // leaving it opens the local start page, so the address box and the menu can always be reached.
  void setEntryPage() { entryPage = true; }

  // Typed text -> address: "example.com" -> "https://example.com", http(s):// and sd: stay as they are, everything
  // that does not look like an address becomes a Google search.
  static std::string normalizeAddress(const std::string& address);
  // Local start page: opened when the first page of the browser cannot be loaded.
  static constexpr const char* kDefaultStartPage = "sd:/start.html";

  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&& lock) override;

  // Test switch (serial CMD:KEEPWIFI 1): leaving the browser keeps Wi-Fi joined instead of restarting.
  static bool keepWifi;

 private:
  static constexpr freeink::ui::ActionId ACTION_BUTTON = ACTION_USER + 2;  // "Stop", or the button of the error screen

  const std::string url;
  const std::string site;                   // "example.org"; "" for files on the SD card
  std::shared_ptr<WebPageRequest> request;  // POST of a submitted form (first load only)
  bool entryPage = false;
  bool postSent = false;                    // it was sent: never load this page again

  // The page shown. Replaced only by a successful load, so a stopped reload returns to it.
  bool hasPage = false;
  WebPageStats stats;
  std::string readable;  // extracted XHTML for the viewer
  int searchForm = -1;   // the form behind the search box, -1 = none
  int searchField = -1;
  std::string searchLabel;
  const char* saveNote = nullptr;  // result of "Save for later" (value of its row)

  int listCount() const override {
    return state == State::BROWSING && menuOpen ? static_cast<int>(menuItems.size()) : 0;
  }
  bool hasSearch() const override { return false; }
  void performSearch(const std::string&) override {}
  void downloadFinished(bool) override {}
  void wifiSelectionCancelled() override;
  void activateIndex(int index) override;
  void startBrowse() override;
  void retryBrowse() override;
  void onBackButton() override;
  bool handleCustomInput() override;
  void buildScreen(UiScreen& screen) override;
  void drawFooter() override;
  void buildMessage(UiScreen& screen, const char* heading, const char* line, const char* hint, const char* button);

  // Loading. The main loop is blocked meanwhile; pollCancel() reads the touch screen.
  bool cancelled = false;
  bool goHomeAfterCancel = false;
  bool bypassCache = false;       // set by "Reload": the cache is not consulted until a load succeeds or the user leaves
  bool helperExpected = false;    // the page goes through a helper (only for the status line)
  unsigned long loadStartMs = 0;  // 0 = still waiting for Wi-Fi
  unsigned long lastPollMs = 0;
  std::atomic<const char*> statusLine{nullptr};  // second line, string literals only
  std::atomic<bool> drawPending{false};          // an immediate draw was requested and has not started
  void connect();  // startBrowse(), after the Wi-Fi screen when needed
  void showLoading(const char* line);
  void drawNow();
  bool pollCancel();
  void endLoading();
  void stopLoading();
  void leave();  // back to the page of this screen, or to the previous screen when there is none
  bool leavesToStartPage() const { return entryPage && !hasPage && url != kDefaultStartPage; }
  void adoptPage(WebPageStats&& newStats, std::string&& newText, int page);

  // Error screen: a reason and one button.
  enum class ErrorButton : uint8_t { Retry, GoBack, SetUpHelper, FullPage };
  WebError shownError = WebError::None;
  std::string errorText, errorHint;
  const char* errorButtonLabel = "";
  ErrorButton errorButton = ErrorButton::GoBack;
  void setErrorTexts(WebError kind, int httpStatus, bool viaHelper = false);
  void showError(WebError kind, int httpStatus = 0, bool viaHelper = false);
  void outOfMemory(const char* what);
  void pressErrorButton();
  bool buttonPressed = false;   // set by onButtonEvent(), done after the touch routing returned

  // Page view and what was tapped there (recorded by its callbacks, done after it closed).
  enum class Choice : uint8_t { None, Address, Menu, Search, Link };
  Choice choice = Choice::None;
  std::string chosenLink;
  void openViewer();
  void openLink(const std::string& href);
  void openPage(const std::string& address, std::shared_ptr<WebPageRequest> request = nullptr);
  void openImage(const WebImageRef& image);
  void openFullPage();  // live view of the helper
  void openHelperScreen();
  void askAddress();
  void askSearch();
  void sendSearch(const std::string& text);
  void openForm(size_t index);  // a submit opens the answer as a new page
  void openBookmarkList(bool history);
  void openSavedPages();
  void confirmClearData();  // cookies, history and cached pages
  void releasePage();       // drops the page data of a deep level; loop() loads it again on the way back
  bool restorePending = false;
  bool released = false;

  // Menu.
  enum class MenuAction : uint8_t {
    Bookmark,
    SaveForLater,
    Bookmarks,
    History,
    SavedPages,
    Reload,
    FullPage,
    Form,
    Helper,
    ClearData,
    StartPage
  };
  struct MenuRow {
    MenuAction action;
    int arg;  // Form: index of the form
    std::string label, subtitle;
    const char* value;  // string literal or nullptr
  };
  bool menuOpen = false;
  bool reloadPending = false;  // "Reload" was tapped: done from loop()
  std::vector<MenuRow> menuRows;
  std::vector<freeink::ui::ListItem> menuItems;  // views into menuRows
  void showMenu();
  void closeMenu();
  void toggleBookmark();
  void saveForLater();

  bool isLocal() const { return url.rfind("sd:", 0) == 0; }
  bool isPost() const { return request && request->method != "GET"; }
  std::string pageAddress() const;  // address for bookmarks and the like; "" when the page has none
  bool canShowFullPage() const;
  void findSearchForm();
  const char* pageNote() const;  // sentence shown above the text, or nullptr

  static void onButtonEvent(const freeink::ui::ActionEvent&, void* user);

  // NavCache (Ns::Web): a GET page is stored after its load and restored instead of fetched when it is opened
  // again within the TTL (or offered when the network fails). The text viewer's page index is kept with it.
  static constexpr uint32_t kCacheTtlSec = 15 * 60;
  std::string cacheKey;  // the url when this page is in the cache (stored or restored), else ""
  int viewerPage = 0;    // last page shown in the text viewer
  bool restoreFromCache(const uint8_t* payload, size_t size, int page);
  void storeInCache();
  void saveViewState();  // NavCache::updateView() with viewerPage
};

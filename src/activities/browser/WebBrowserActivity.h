#pragma once
// inkbrowser fork, phase 1: test browser screen. Loads one address (an OPDS
// server entry named "web"), parses it with Lexbor, shows the measurements and
// opens the readable text in the paged viewer (first row). The second row lists
// the page's links; picking one opens that page on top of this one.
// Address forms: https://..., http://..., or sd:/web/page.html (file on SD).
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

  // "example.com" -> "https://example.com"; http(s):// and sd: stay as they are.
  static std::string normalizeAddress(const std::string& address);
  // The "web" entry always starts here (Hacker News); the server url of that entry is ignored.
  static constexpr const char* kDefaultStartPage = "https://news.ycombinator.com";

  void onEnter() override;
  void onExit() override;
  void loop() override;

  // Test switch (serial CMD:KEEPWIFI 1): leaving the browser keeps Wi-Fi joined instead of restarting.
  static bool keepWifi;

 private:
  std::string url;
  std::shared_ptr<WebPageRequest> request;  // POST of a submitted form (first load only)
  WebPageStats stats;
  std::string readable;                 // extracted XHTML for the viewer
  bool linksMode = false;               // true: the list shows the page's links
  bool cancelled = false;               // Back pressed while loading
  bool showLinksAfterViewer = false;    // Confirm ("Links") pressed in the text viewer
  int tappedLink = 0;                   // link number [n] tapped inside the text viewer (0 = none)
  bool autoOpenViewer = false;          // a freshly loaded page opens its text at once
  bool finishPending = false;           // Back from the text: leave this page (done from loop())
  void showTextAgain();                 // back to this page's text (after a child screen closed)
  std::vector<std::string> lines;       // owned row text (2 strings per row)
  std::vector<freeink::ui::ListItem> rows;

  int listCount() const override { return state == State::BROWSING ? static_cast<int>(rows.size()) : 0; }
  bool hasSearch() const override { return false; }
  void performSearch(const std::string&) override {}
  void downloadFinished(bool) override {}
  void activateIndex(int index) override;
  void startBrowse() override;
  void onBackButton() override;
  void buildScreen(UiScreen& screen) override;
  void drawFooter() override;
  void addRow(const std::string& label, const std::string& value);
  void buildStatRows();
  void buildLinkRows();
  void finishRows(bool valueIsSubtitle);
  void openPage(const std::string& address, std::shared_ptr<WebPageRequest> request = nullptr);
  void openForm(size_t index);  // list screen of the page's form `index`; a submit opens the answer as a new page
  // Images: rows after the page's links in the link list ("[image N] alt"); one opens the picture full screen.
  void openImage(const WebImageRef& image);
  // Bookmarks / history (WebBookmarks, WebBookmarksActivity). Menu rows of the link list: row 0 "Go to
  // address", 1 "Bookmarks", 2 "History", 3 "Add bookmark", 4 "Read later", 5 "Add to read later";
  // the page's links follow from row kMenuRows. Hold a link row: add that link to Read later.
  // Row 6 is "Proxy" (editProxy()), so the links follow from row 7.
  static constexpr int kMenuRows = 7;
  void editProxy();
  std::string readLaterNote;  // result of the last "add to read later" (shown in its row)
  void openReadLater();
  void addToReadLater(const std::string& title, const std::string& address);
  void onRowLongPress(int index) override;
  bool bookmarkSaved = false;  // this page was added as bookmark (shown in the "Add bookmark" row)
  void openBookmarkList(bool history);
  void addBookmarkForPage();
  // A page left open under another screen keeps no row strings in internal RAM: the rows are
  // dropped while the child screen is open and rebuilt when it closes.
  bool rowsReleased = false;
  void releaseRows();
  void restoreRows();
};

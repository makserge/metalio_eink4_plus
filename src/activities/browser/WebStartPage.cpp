#include "WebStartPage.h"

#include <HalStorage.h>

#include <cstring>

#include "WebBookmarks.h"

namespace {
std::string trim(const std::string& s) {
  size_t a = 0, b = s.size();
  while (a < b && static_cast<unsigned char>(s[a]) <= 0x20) a++;
  while (b > a && static_cast<unsigned char>(s[b - 1]) <= 0x20) b--;
  return s.substr(a, b - a);
}
}  // namespace

namespace WebStartPage {

std::string setting() {
  std::string text;
  if (Storage.exists(PATH) && Storage.readFileToString("WSP", PATH, 512, text)) {
    const size_t nl = text.find('\n');
    text = trim(nl == std::string::npos ? text : text.substr(0, nl));
    if (!text.empty()) return text;
  }
  return kDefault;
}

bool save(const std::string& value) {
  std::string v = trim(value);
  if (v.empty() || v == kDefault) {
    if (Storage.exists(PATH)) Storage.remove(PATH);
    return true;
  }
  if (v != "last" && v.rfind("http://", 0) != 0 && v.rfind("https://", 0) != 0 && v.rfind("sd:", 0) != 0) v = "https://" + v;
  Storage.mkdir("/.crosspoint");
  return Storage.writeFile(PATH, String((v + "\n").c_str()));
}

// The local start page: a search box and a few links. Created once; the user may edit or replace it
// (any HTML; links are tapped directly). Written only when the file is missing.
static void ensureStartFile() {
  if (Storage.exists(kStartFile)) return;
  static const char kHtml[] =
      "<!DOCTYPE html><html><head><meta charset=\"utf-8\"><title>Start</title></head><body>\n"
      "<h1>Start</h1>\n"
      "<form action=\"https://www.google.com/search\" method=\"get\">\n"
      "<p>Search: <input type=\"text\" name=\"q\"> <input type=\"submit\" value=\"Go\"></p>\n"
      "</form>\n"
      "<h2>Links</h2>\n"
      "<p><a href=\"https://www.google.com\">Google</a></p>\n"
      "<p><a href=\"https://en.wikipedia.org\">Wikipedia</a></p>\n"
      "<p><a href=\"https://www.bbc.com/news\">BBC News</a></p>\n"
      "<p><a href=\"https://duckduckgo.com/html\">DuckDuckGo</a></p>\n"
      "<p>Edit this page: the file /start.html on the SD card. Change the start page in Settings, Network, Web start page.</p>\n"
      "</body></html>\n";
  Storage.writeFile(kStartFile, String(kHtml));
}

std::string resolve() {
  const std::string chosen = setting();
  if (chosen == kDefault) ensureStartFile();
  if (chosen != "last") return chosen;
  WebEntryList history;
  if (WebBookmarks::loadHistory(history)) {
    for (const WebEntry& e : history.all()) {
      if (e.url[0] != '\0' && std::strncmp(e.url, "sd:", 3) != 0) return e.url;  // offline copies are not start pages
    }
  }
  return kDefault;
}

}  // namespace WebStartPage

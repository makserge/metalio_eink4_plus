#include "WebStartPage.h"

#include <HalStorage.h>
#include <Logging.h>

#include <cstring>

#include "WebBookmarks.h"
#include "network/RssCommon.h"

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

// True for the start page that older versions wrote (614 bytes): it is replaced. Any other content belongs to the user.
static bool isOldDefault() {
  std::string text;
  if (!Storage.readFileToString("WSP", kStartFile, 1024, text) || text.size() != 614) return false;
  return rss::fnv1a32(text.data(), text.size()) == 0x3607748eu;
}

// The local start page: one search form and one link. Written when the file is missing or still the old default; the
// user may edit or replace it (any HTML).
static void ensureStartFile() {
  if (Storage.exists(kStartFile) && !isOldDefault()) return;
  static const char kHtml[] =
      "<!DOCTYPE html><html><head><meta charset=\"utf-8\"><title>Start</title></head><body>\n"
      "<form action=\"https://www.google.com/search\" method=\"get\">\n"
      "<input type=\"text\" name=\"q\" placeholder=\"Search Google\"> <input type=\"submit\" value=\"Search\">\n"
      "</form>\n"
      "<p><a href=\"https://www.google.com\">Google</a></p>\n"
      "</body></html>\n";
  static const char kTmp[] = "/start.html.tmp";
  // Temp file first: a power cut leaves the old page or none (then it is written again), never half a page.
  if (!Storage.writeFile(kTmp, String(kHtml)) || !Storage.replaceFile(kTmp, kStartFile)) {
    LOG_ERR("WSP", "cannot write the start page");
    Storage.remove(kTmp);
  }
}

std::string local() {
  ensureStartFile();
  return kDefault;
}

std::string resolve() {
  const std::string chosen = setting();
  if (chosen == kDefault) return local();
  if (chosen != "last") return chosen;
  WebEntryList history;
  if (WebBookmarks::loadHistory(history)) {
    for (const WebEntry& e : history.all()) {
      if (e.url[0] != '\0' && std::strncmp(e.url, "sd:", 3) != 0) return e.url;  // offline copies are not start pages
    }
  }
  return local();
}

}  // namespace WebStartPage

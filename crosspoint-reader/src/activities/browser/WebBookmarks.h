#pragma once
// inkbrowser fork: bookmarks and history of the web browser, kept on the SD card as two line files
// ("<address>\t<title>\n" per entry, newest first). Nothing is held between calls: a list is loaded
// into ONE PSRAM block when needed (entries point into it, no per-entry strings in internal RAM)
// and freed with the list object.
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

struct WebEntry {
  const char* title = "";  // may be empty
  const char* url = "";
};

// A loaded file. Entries stay valid until the list is cleared, reloaded or destroyed.
class WebEntryList {
 public:
  bool load(const char* path);  // false (and an empty list) when the file is missing or cannot be read completely
  void clear();
  size_t size() const { return entries.size(); }
  const WebEntry& operator[](size_t i) const { return entries[i]; }
  const std::vector<WebEntry>& all() const { return entries; }

 private:
  struct Free {
    void operator()(char* p) const;
  };
  std::unique_ptr<char, Free> arena;  // PSRAM; text of all entries, '\0'-separated
  std::vector<WebEntry> entries;
};

namespace WebBookmarks {
constexpr size_t MAX_BOOKMARKS = 100;
constexpr size_t MAX_HISTORY = 50;
constexpr size_t MAX_TITLE_BYTES = 100;
constexpr size_t MAX_URL_BYTES = 1024;  // a longer address is refused: cut, it would be another address
constexpr const char* BOOKMARKS_PATH = "/.crosspoint/web-bookmarks.txt";
constexpr const char* HISTORY_PATH = "/.crosspoint/web-history.txt";

bool loadBookmarks(WebEntryList& out);
bool loadHistory(WebEntryList& out);

// Adds (or moves to the top) a bookmark; the oldest one falls off beyond MAX_BOOKMARKS.
bool addBookmark(const std::string& title, const std::string& url);
bool removeBookmark(const std::string& url);

// Records a successfully loaded page: newest first, one entry per address, MAX_HISTORY entries.
bool recordVisit(const std::string& title, const std::string& url);
bool removeHistory(const std::string& url);
bool clearHistory();
}  // namespace WebBookmarks

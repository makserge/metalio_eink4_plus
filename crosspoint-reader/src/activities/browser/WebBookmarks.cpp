#include "WebBookmarks.h"

#include <HalStorage.h>
#include <Logging.h>
#include <esp_heap_caps.h>

#include <cstring>

namespace {
constexpr size_t MAX_FILE_BYTES = 128 * 1024;  // 100 entries of the maximum length stay below this

// Appends s to out: control characters (tab, newline, ...) become spaces so a line stays one line,
// the text is cut at maxBytes on a UTF-8 character boundary.
void appendClean(std::string& out, const char* s, size_t maxBytes) {
  size_t n = std::strlen(s);
  if (n > maxBytes) {
    n = maxBytes;
    while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) n--;  // do not cut inside a character
  }
  for (size_t i = 0; i < n; i++) out.push_back(static_cast<unsigned char>(s[i]) < 0x20 ? ' ' : s[i]);
}

std::string cleanTitle(const std::string& s) {
  std::string out;
  appendClean(out, s.c_str(), WebBookmarks::MAX_TITLE_BYTES);
  while (!out.empty() && out.back() == ' ') out.pop_back();
  return out;
}

std::string cleanUrl(const std::string& s) {
  std::string out;
  for (char c : s) {  // an address never contains blanks or control characters; drop them
    if (static_cast<unsigned char>(c) > 0x20) out.push_back(c);
  }
  if (out.size() > WebBookmarks::MAX_URL_BYTES) out.clear();
  return out;
}

// Rewrites `path`: the new entry first (when addUrl is not empty), then the old entries without
// the new address and without dropUrl, at most maxEntries in all. With no entries left the file is removed.
bool rewrite(const char* path, size_t maxEntries, const std::string& addTitle, const std::string& addUrl,
             const std::string& dropUrl) {
  WebEntryList old;
  // A missing file is an empty list; a file that cannot be read is left as it is.
  if (Storage.exists(path) && !old.load(path)) {
    LOG_ERR("WBM", "not changed, cannot read: %s", path);
    return false;
  }

  const std::string tmpPath = std::string(path) + ".tmp";
  Storage.mkdir("/.crosspoint");
  if (Storage.exists(tmpPath.c_str())) Storage.remove(tmpPath.c_str());

  size_t written = 0;
  std::string line;
  line.reserve(WebBookmarks::MAX_URL_BYTES + WebBookmarks::MAX_TITLE_BYTES + 4);
  HalFile file;
  bool open = false;
  bool ok = true;
  const auto put = [&](const char* url, const char* title) {
    if (written >= maxEntries || !ok) return;
    if (!open) {
      open = Storage.openFileForWrite("WBM", tmpPath, file);
      if (!open) {
        ok = false;
        return;
      }
    }
    line.assign(url);
    line.push_back('\t');
    line.append(title);
    line.push_back('\n');
    if (file.write(line.data(), line.size()) != line.size()) ok = false;
    written++;
  };

  if (!addUrl.empty()) put(addUrl.c_str(), addTitle.c_str());
  for (size_t i = 0; i < old.size(); i++) {
    const WebEntry& e = old[i];
    if (!addUrl.empty() && addUrl == e.url) continue;
    if (!dropUrl.empty() && dropUrl == e.url) continue;
    put(e.url, e.title);
  }

  if (open) file.close();
  if (!ok) {
    LOG_ERR("WBM", "write failed: %s", path);
    if (Storage.exists(tmpPath.c_str())) Storage.remove(tmpPath.c_str());
    return false;
  }
  if (written == 0) {  // nothing left: remove the file
    if (Storage.exists(path)) Storage.remove(path);
    return true;
  }
  if (!Storage.replaceFile(tmpPath.c_str(), path)) {
    LOG_ERR("WBM", "replace failed: %s", path);
    return false;
  }
  return true;
}
}  // namespace

void WebEntryList::Free::operator()(char* p) const { heap_caps_free(p); }

void WebEntryList::clear() {
  entries.clear();
  entries.shrink_to_fit();
  arena.reset();
}

bool WebEntryList::load(const char* path) {
  clear();
  if (!Storage.exists(path)) return false;
  HalFile file;
  if (!Storage.openFileForRead("WBM", path, file)) return false;
  const size_t size = file.size();
  if (size == 0) return true;
  if (size > MAX_FILE_BYTES) {
    LOG_ERR("WBM", "file too large (%u): %s", static_cast<unsigned>(size), path);
    return false;
  }
  char* buf = static_cast<char*>(heap_caps_malloc(size + 1, MALLOC_CAP_SPIRAM));
  if (!buf) buf = static_cast<char*>(heap_caps_malloc(size + 1, MALLOC_CAP_8BIT));
  if (!buf) {
    LOG_ERR("WBM", "out of memory for %u bytes", static_cast<unsigned>(size));
    return false;
  }
  arena.reset(buf);
  size_t got = 0;
  while (got < size) {
    const int n = file.read(buf + got, size - got);
    if (n <= 0) break;
    got += static_cast<size_t>(n);
  }
  if (got != size) {
    LOG_ERR("WBM", "short read: %s", path);
    clear();
    return false;
  }
  buf[got] = '\0';

  // Split in place: "url\ttitle\n" -> "url\0title\0".
  size_t lines = 0;
  for (size_t i = 0; i < got; i++) lines += buf[i] == '\n';
  entries.reserve(lines + 1);
  char* p = buf;
  char* const end = buf + got;
  while (p < end) {
    char* eol = static_cast<char*>(std::memchr(p, '\n', static_cast<size_t>(end - p)));
    if (!eol) eol = end;
    *eol = '\0';  // for eol == end this is the terminator written above
    if (eol > p && eol[-1] == '\r') eol[-1] = '\0';
    char* tab = static_cast<char*>(std::strchr(p, '\t'));
    WebEntry e;
    e.url = p;
    if (tab) {
      *tab = '\0';
      e.title = tab + 1;
    } else {
      e.title = eol;  // points at a '\0': empty title
    }
    if (e.url[0] != '\0') entries.push_back(e);
    p = eol + 1;
  }
  return true;
}

namespace WebBookmarks {
bool loadBookmarks(WebEntryList& out) { return out.load(BOOKMARKS_PATH); }
bool loadHistory(WebEntryList& out) { return out.load(HISTORY_PATH); }

bool addBookmark(const std::string& title, const std::string& url) {
  const std::string u = cleanUrl(url);
  if (u.empty()) return false;
  return rewrite(BOOKMARKS_PATH, MAX_BOOKMARKS, cleanTitle(title), u, "");
}

bool removeBookmark(const std::string& url) { return rewrite(BOOKMARKS_PATH, MAX_BOOKMARKS, "", "", cleanUrl(url)); }

bool recordVisit(const std::string& title, const std::string& url) {
  const std::string u = cleanUrl(url);
  if (u.empty()) return false;
  return rewrite(HISTORY_PATH, MAX_HISTORY, cleanTitle(title), u, "");
}

bool removeHistory(const std::string& url) { return rewrite(HISTORY_PATH, MAX_HISTORY, "", "", cleanUrl(url)); }

bool clearHistory() {
  if (Storage.exists(HISTORY_PATH)) return Storage.remove(HISTORY_PATH);
  return true;
}
}  // namespace WebBookmarks

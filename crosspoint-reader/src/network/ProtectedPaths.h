#pragma once

#include <string.h>
#include <strings.h>

#include <string>

// Files no web request (file manager, WebDAV, plugin endpoints) or plugin
// manifest may read or write. The web server has no authentication.
namespace protectedpaths {

// Prefix match, so temp/backup siblings are covered too. The first four mirror
// the getFilePath() of the credential stores; their passwords are only
// obfuscated with a device key, so the files must stay on the device.
inline constexpr const char* SENSITIVE_FILES[] = {
    "/.crosspoint/wifi.json", "/.crosspoint/opds.json", "/.crosspoint/koreader.json", "/.crosspoint/opds_tokens.json",
    "/.crosspoint/rss_server.json",
    // The web browser's data: helpers, cookies, bookmarks, history, start page,
    // read-later queue, saved pages (web-offline) and images (webimg).
    // Rule: a new browser data file must have a path starting with /.crosspoint/web.
    "/.crosspoint/web", "/.crosspoint/lite-page.tmp", "/.crosspoint/stream-frame.png"};

// Folders protected with everything in them: cached pages, feeds and catalogs,
// which may come from logged-in sites.
inline constexpr const char* SENSITIVE_DIRS[] = {"/cache/nav"};

// SdFat also opens a name by its generated 8.3 alias (".crosspoint" is
// CROSSP~1), which no spelling check can map back to the long name.
inline bool isShortAlias(const char* first, const char* last) {
  const char* tilde = static_cast<const char*>(memchr(first, '~', static_cast<size_t>(last - first)));
  if (!tilde || tilde + 1 >= last || tilde[1] < '0' || tilde[1] > '9') return false;
  const char* dot = static_cast<const char*>(memchr(first, '.', static_cast<size_t>(last - first)));
  const size_t base = static_cast<size_t>((dot ? dot : last) - first);
  const size_t ext = dot ? static_cast<size_t>(last - dot - 1) : 0;
  return base <= 8 && ext <= 3;
}

// The path SdFat would open ("//", "/./" and ".." would otherwise dodge the
// match while still opening the same file). False for an 8.3 alias that could
// name a protected file.
inline bool canonicalize(const char* path, std::string& canon) {
  canon.clear();
  canon.reserve(strlen(path) + 1);
  int depth = 0;
  for (const char* seg = path; *seg;) {
    while (*seg == '/') seg++;
    const char* end = strchr(seg, '/');
    const size_t len = end ? static_cast<size_t>(end - seg) : strlen(seg);
    if (len == 2 && seg[0] == '.' && seg[1] == '.') {
      const size_t slash = canon.rfind('/');
      canon.erase(slash == std::string::npos ? 0 : slash);
      if (depth > 0) depth--;
    } else {
      // SdFat skips leading spaces and drops trailing dots and spaces when it
      // opens a name, so compare the name it would actually open.
      const char* first = seg;
      const char* last = seg + len;
      while (first < last && *first == ' ') first++;
      while (last > first && (last[-1] == '.' || last[-1] == ' ')) last--;
      // The stores sit two levels deep; an alias further down cannot reach one.
      if (depth < 2 && isShortAlias(first, last)) return false;
      if (first < last) {
        canon += '/';
        canon.append(first, static_cast<size_t>(last - first));
        depth++;
      }
    }
    seg += len;
  }
  return true;
}

inline bool isSensitivePath(const char* path) {
  std::string canon;
  if (!canonicalize(path, canon)) return true;
  // FAT names are case-insensitive.
  for (const char* file : SENSITIVE_FILES) {
    if (strncasecmp(canon.c_str(), file, strlen(file)) == 0) return true;
  }
  for (const char* dir : SENSITIVE_DIRS) {
    const size_t len = strlen(dir);
    if (strncasecmp(canon.c_str(), dir, len) == 0 && (canon.size() == len || canon[len] == '/')) return true;
  }
  return false;
}

// True for a folder that holds a protected one, so moving it would carry the
// protected files to an open path ("/cache").
inline bool holdsSensitivePath(const char* path) {
  std::string canon;
  if (!canonicalize(path, canon)) return true;
  canon += '/';
  for (const char* dir : SENSITIVE_DIRS) {
    if (strncasecmp(dir, canon.c_str(), canon.size()) == 0) return true;
  }
  for (const char* file : SENSITIVE_FILES) {
    if (strncasecmp(file, canon.c_str(), canon.size()) == 0) return true;
  }
  return false;
}

// A plugin-supplied path (web request or device.json): absolute, no parent
// refs, not a credential store.
inline bool isPluginPath(const std::string& p) {
  return p.size() > 1 && p[0] == '/' && p.find("..") == std::string::npos && !isSensitivePath(p.c_str());
}

}  // namespace protectedpaths

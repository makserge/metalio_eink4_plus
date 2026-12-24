#pragma once

#include <HiddenItems.h>
#include <string.h>
#include <strings.h>

#include <string>
#include <string_view>

// Files no web request (file manager, WebDAV, plugin endpoints) or plugin
// manifest may read or write. The web server has no authentication.
namespace protectedpaths {

// Prefix match, so temp/backup siblings are covered too. The .json files
// mirror the getFilePath() of the credential stores; their passwords are only
// obfuscated with a device key, so the files must stay on the device.
inline constexpr const char* SENSITIVE_FILES[] = {
    "/.crosspoint/wifi.json", "/.crosspoint/opds.json", "/.crosspoint/koreader.json", "/.crosspoint/opds_tokens.json",
    "/.crosspoint/rss_server.json",
    // LCP passphrase hashes and the device key.
    "/.crosspoint/lcp_",
    // The web browser's data: helpers, cookies, bookmarks, history, start page,
    // read-later queue, saved pages (web-offline) and images (webimg).
    // Rule: a new browser data file must have a path starting with /.crosspoint/web.
    "/.crosspoint/web", "/.crosspoint/lite-page.tmp", "/.crosspoint/stream-frame.png"};

// Folders protected with everything in them: cached pages, feeds and catalogs,
// which may come from logged-in sites.
inline constexpr const char* SENSITIVE_DIRS[] = {"/cache/nav"};

// The name SdFat opens for a path segment: it skips leading spaces and drops
// trailing dots and spaces.
inline std::string_view openedName(const std::string_view segment) {
  const size_t first = segment.find_first_not_of(' ');
  const size_t last = segment.find_last_not_of(". ");
  return last == std::string_view::npos ? std::string_view{} : segment.substr(first, last - first + 1);
}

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
      const std::string_view name = openedName({seg, len});
      if (!name.empty()) {
        // The stores sit two levels deep; an alias further down cannot reach one.
        if (depth < 2 && isShortAlias(name.data(), name.data() + name.size())) return false;
        canon += '/';
        canon.append(name);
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

// A dotfile or a system folder, by the name SdFat would open. Plugin routes and the
// file manager's upload and delete permit dotfiles, so they do not use this.
inline bool isProtectedName(const std::string_view name) {
  const size_t first = name.find_first_not_of(' ');
  return (first != std::string_view::npos && name[first] == '.') || FsHelpers::isHiddenItem(openedName(name));
}

// A credential store, or any path with a protected name in it.
inline bool isProtectedPath(const char* path) {
  if (isSensitivePath(path)) return true;
  for (const char* seg = path; *seg;) {
    const size_t len = strcspn(seg, "/");
    if (isProtectedName({seg, len})) return true;
    seg += len;
    if (*seg == '/') seg++;
  }
  return false;
}

// A plugin-supplied path (web request or device.json): absolute, no parent
// refs, not a credential store.
inline bool isPluginPath(const std::string& p) {
  return p.size() > 1 && p[0] == '/' && p.find("..") == std::string::npos && !isSensitivePath(p.c_str());
}

}  // namespace protectedpaths

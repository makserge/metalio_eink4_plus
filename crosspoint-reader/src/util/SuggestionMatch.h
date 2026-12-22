#pragma once
// inkbrowser fork: which saved entries fit the typed text of the address line. No Arduino code, so it can be tested on
// the host.
#include <cstddef>
#include <cstring>

namespace SuggestionMatch {

inline char lower(const char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; }

inline bool startsWith(const char* s, const char* prefix) {
  for (; *prefix; s++, prefix++)
    if (lower(*s) != lower(*prefix)) return false;
  return true;
}

inline bool contains(const char* s, const char* part) {
  for (; *s; s++)
    if (startsWith(s, part)) return true;
  return !*part;
}

// The address as a person types it: without "https://" and "www.".
inline const char* shortAddress(const char* url) {
  if (startsWith(url, "https://")) url += 8;
  else if (startsWith(url, "http://")) url += 7;
  if (startsWith(url, "www.")) url += 4;
  return url;
}

// 2 = the address begins with the text, 1 = the address or the title contains it, 0 = no match. An empty text fits
// every entry. Only ASCII letters ignore case.
inline int rank(const char* url, const char* title, const char* typed) {
  if (!*typed) return 1;
  const char* text = shortAddress(typed);
  if (*text && startsWith(shortAddress(url), text)) return 2;
  return contains(url, typed) || contains(title, typed) ? 1 : 0;
}

// The same page for the reader of a list: "https://www.a.de/" and "http://a.de" look alike.
inline bool sameAddress(const char* a, const char* b) {
  a = shortAddress(a);
  b = shortAddress(b);
  size_t n = strlen(a), k = strlen(b);
  if (n && a[n - 1] == '/') n--;
  if (k && b[k - 1] == '/') k--;
  return n == k && memcmp(a, b, n) == 0;
}

}  // namespace SuggestionMatch

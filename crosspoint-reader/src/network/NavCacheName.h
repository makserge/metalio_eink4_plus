#pragma once
// inkbrowser fork: which SD files are NavCache's own. Its folders are shared (/cache/nav/rss also holds the
// News reader's feeds.json), so cleanup must not touch anything else.
#include <cstring>

namespace NavCache {

// "<16 lower-case hex>.bin" or ".tmp".
inline bool isOwnFileName(const char* name) {
  if (std::strlen(name) != 20 || (std::strcmp(name + 16, ".bin") != 0 && std::strcmp(name + 16, ".tmp") != 0))
    return false;
  for (int i = 0; i < 16; i++) {
    const char c = name[i];
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
  }
  return true;
}

}  // namespace NavCache

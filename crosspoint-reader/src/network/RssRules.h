#pragma once
// inkbrowser fork: small pure rules of the RSS / Fever sync (host-testable, see test/rss_rules).
#include <cstddef>
#include <cstdint>

namespace rss {

// True when an unknown feed item would be dropped by RssIndex::trim() right after it was saved, so fetching
// it again on every sync is pointless. `position`: 0-based place in the feed (feeds list newest first; used
// for undated items, which would otherwise count as brand new). `key`: the item's sort key (published, else
// now). `cutoffKey`: sort key of the last article that fits, only read when indexSize >= maxItems.
inline bool beyondIndexLimit(const uint32_t published, const size_t position, const size_t indexSize,
                             const uint32_t key, const uint32_t cutoffKey, const size_t maxItems) {
  if (published == 0 && position >= maxItems) return true;
  return indexSize >= maxItems && key <= cutoffKey;
}

// Fever articles: RssArticle::extSent means "the server has been told it is read". A difference between the
// two flags is a mark still to be sent (read && !sent: as=read; !read && sent: as=unread).
inline bool readMarkPending(const bool read, const bool sent) { return read != sent; }

}  // namespace rss

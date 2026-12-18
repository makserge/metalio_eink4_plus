#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

/**
 * Type of OPDS entry.
 */
enum class OpdsEntryType {
  NAVIGATION,  // Link to another catalog
  BOOK         // Downloadable book
};

/**
 * Represents an entry from an OPDS feed (either a navigation link or a book).
 * Shared between the OPDS 1.x (Atom) and OPDS 2.0 (JSON) parsers.
 */
struct OpdsEntry {
  OpdsEntryType type = OpdsEntryType::NAVIGATION;
  std::string title;
  std::string author;  // Only for books
  std::string href;    // Navigation URL or epub download URL
  std::string id;
  // Section heading drawn above this row (group or facet-group title).
  std::string heading;
  // Right-column annotation (a facet's publication count, or a price).
  std::string detail;
  // The chosen acquisition is a purchase (rel buy): the UI labels the action
  // accordingly, and the download is verified to actually be a book.
  bool purchase = false;
  // The acquisition is indirect (type application/opds-publication+json): href
  // points at a publication document that must be fetched to find the real
  // download link, rather than at the EPUB itself. See OPDS 2.0 5.3.
  bool indirect = false;
  // Publication "self" link (application/opds-publication+json): fetched to
  // build the detail page. Empty when the feed offers none.
  std::string selfHref;
  // Feed-inline description (Atom summary/content), tags stripped and capped
  // at MAX_DESCRIPTION_CHARS. OPDS 1.x has no per-publication document, so
  // this is the detail page's only description source there.
  std::string description;
  // The chosen acquisition href is an LCP license document (.lcpl,
  // application/vnd.readium.lcp.license.v1.0+json): download the license,
  // then fulfill it into an EPUB through the LCP fulfillment service.
  bool lcpLicense = false;
  // Feed-inline cover art href (OPDS 2.0 `images`, OPDS 1.x image rel links);
  // the detail page's cover source when the publication has no self document.
  // OPDS 2.0: the largest decodable image (see opdsImageDecodable()).
  // OPDS 1.x: the first decodable rel .../image link (a thumbnail when none).
  std::string coverHref;
  // Feed-inline list thumbnail href: a smaller decodable rendition for list
  // rows, so they do not download the full-size cover. OPDS 2.0: the smallest
  // image at least OpdsLimits::THUMB_MIN_WIDTH px wide, else the largest below
  // it (only images that state a width or height qualify). OPDS 1.x: the first
  // decodable rel .../image/thumbnail link. Empty when the publication offers
  // a single image or the thumbnail equals coverHref: callers fall back to
  // coverHref.
  std::string thumbHref;
};

// Entry id marking a group's "see all" link; the UI supplies the label.
inline constexpr const char* OPDS_SEE_ALL_ID = "opds:group-self";

/**
 * Preference rank of an acquisition link relation, covering both the OPDS 1.x
 * URI forms and the OPDS 2.0 short names. Higher ranks are preferred when a
 * publication offers several acquisition links. `buy` (rank 0) is a last
 * resort: attempted with the user's credentials and verified after download.
 * -1 means unusable: not an acquisition rel, or `sample`/`preview` (not the
 * full book).
 */
inline int opdsAcquisitionRank(const char* rel) {
  if (strstr(rel, "opds-spec.org/acquisition") != nullptr) {
    if (strstr(rel, "/open-access") != nullptr) return 3;
    if (strstr(rel, "/sample") != nullptr) return -1;
    if (strstr(rel, "/buy") != nullptr) return 0;
    if (strstr(rel, "/borrow") != nullptr || strstr(rel, "/subscribe") != nullptr) return 1;
    return 2;  // bare http://opds-spec.org/acquisition
  }
  if (strcmp(rel, "download") == 0 || strcmp(rel, "open-access") == 0) return 3;
  if (strcmp(rel, "acquisition") == 0) return 2;
  if (strcmp(rel, "borrow") == 0 || strcmp(rel, "subscribe") == 0) return 1;
  if (strcmp(rel, "buy") == 0) return 0;
  return -1;  // preview/sample, or not an acquisition rel
}

namespace OpdsImageDetail {
inline char lowerAscii(const char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + 32) : c; }
// Case-insensitive: the first `len` chars of `s` end with `suffix` (lowercase).
inline bool endsWithNoCase(const char* s, const size_t len, const char* suffix) {
  const size_t n = strlen(suffix);
  if (len < n) return false;
  for (size_t i = 0; i < n; ++i) {
    if (lowerAscii(s[len - n + i]) != suffix[i]) return false;
  }
  return true;
}
}  // namespace OpdsImageDetail

/**
 * Whether the device can decode a feed image: only JPEG, PNG and GIF. A stated
 * media type decides (parameters such as ";q=1" are ignored, case-insensitive);
 * without one the image is accepted unless the href path (before '?' / '#')
 * ends in .webp, .avif or .svg. Either argument may be null.
 */
inline bool opdsImageDecodable(const char* type, const char* href) {
  using OpdsImageDetail::lowerAscii;
  if (type && type[0] != '\0') {
    size_t n = 0;
    while (type[n] != '\0' && type[n] != ';' && type[n] != ' ') ++n;
    static const char* const kDecodable[] = {"image/jpeg", "image/jpg", "image/png", "image/gif"};
    for (const char* ok : kDecodable) {
      if (strlen(ok) != n) continue;
      size_t i = 0;
      while (i < n && lowerAscii(type[i]) == ok[i]) ++i;
      if (i == n) return true;
    }
    return false;
  }
  if (!href) return true;
  size_t len = 0;
  while (href[len] != '\0' && href[len] != '?' && href[len] != '#') ++len;
  return !(OpdsImageDetail::endsWithNoCase(href, len, ".webp") || OpdsImageDetail::endsWithNoCase(href, len, ".avif") ||
           OpdsImageDetail::endsWithNoCase(href, len, ".svg"));
}

// Shared memory bounds for both feed parsers.
namespace OpdsLimits {
constexpr size_t ENTRY_STORAGE_CAPACITY = 64;
constexpr size_t MAX_ENTRIES = ENTRY_STORAGE_CAPACITY - 2;
constexpr size_t MAX_TITLE_CHARS = 160;
constexpr size_t MAX_AUTHOR_CHARS = 120;
constexpr size_t MAX_ID_CHARS = 128;
constexpr size_t MAX_HREF_CHARS = 768;
constexpr size_t MAX_SEARCH_TEMPLATE_CHARS = 768;
constexpr size_t MAX_PAGE_URL_CHARS = 768;
constexpr size_t MAX_FACET_ENTRIES = 24;
// Per-entry description cap: enough for the detail page's visible lines while
// bounding worst-case feed RAM (MAX_ENTRIES * this).
constexpr size_t MAX_DESCRIPTION_CHARS = 500;
// Smallest image width (px) preferred for OpdsEntry::thumbHref: about twice the
// list's cover box, so the downscaled thumbnail stays sharp.
constexpr int32_t THUMB_MIN_WIDTH = 96;

// A parser is created once the response is flowing, when TLS has split the heap.
// These size a vector to the largest free block instead of reserving the full
// capacity, which aborts when it does not fit. Callers stop appending at
// capacity(), so parsing never reallocates.
//
// Reserves up to ENTRY_STORAGE_CAPACITY entries and returns the entry limit,
// keeping the MAX_ENTRIES margin; 0 when not even a few rows fit.
size_t reserveFeedEntries(std::vector<OpdsEntry>& entries);
// Reserves up to MAX_FACET_ENTRIES facet rows (possibly none).
void reserveFacetEntries(std::vector<OpdsEntry>& facets);

// How many entries (at most `cap`) a reserve can take given the largest free
// block of internal DRAM and of PSRAM (0 where malloc never uses PSRAM).
// With CONFIG_SPIRAM_USE_MALLOC, heap_caps_malloc_default() falls back to any
// capable heap when its preferred one fails, so the reserve can land in either
// block whatever its size relative to CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL.
// `headroomBytes` is kept back from each block; the entries' strings are small
// allocations that prefer internal DRAM, so on the PSRAM block it is only margin.
inline size_t entriesFitting(const size_t cap, const size_t internalBlock, const size_t psramBlock,
                             const size_t headroomBytes) {
  const auto inBlock = [&](const size_t block) {
    return std::min(cap, block > headroomBytes ? (block - headroomBytes) / sizeof(OpdsEntry) : size_t{0});
  };
  return std::max(inBlock(internalBlock), inBlock(psramBlock));
}
}  // namespace OpdsLimits

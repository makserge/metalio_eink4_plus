#pragma once

#include <Print.h>

#include <memory>
#include <string>

class BookMetadataCache;

// Glue between Fb2Book and the Epub reader pipeline (same idea as Txt::buildTxtCache for TXT).
// An FB2 book is shown as a fake EPUB: one spine item "section_<i>.html" per FB2 reading section, a flat TOC,
// and the section HTML made on the fly by Fb2ToHtml.
namespace Fb2Epub {

// Builds (or loads) the FB2 cache and writes the Epub spine/TOC/book.bin into `cachePath`, then reloads
// `bookMetadataCache` from disk. `cachePath` is the Epub cache folder of the book.
bool build(const std::string& filepath, const std::string& cachePath,
           std::unique_ptr<BookMetadataCache>& bookMetadataCache);

// True when the already loaded Epub cache still matches the FB2 cache (same section count and size).
// Loads (and rebuilds if stale) the FB2 cache, so it can take a while.
bool cacheMatches(const std::string& filepath, const std::string& cachePath, const BookMetadataCache& cache);

// Streams spine item `href` ("section_<i>.html") as XHTML.
bool streamItem(const std::string& filepath, const std::string& cachePath, const std::string& href, Print& out);

// Size in bytes of spine item `href` (approximate, body bytes).
bool itemSize(const std::string& filepath, const std::string& cachePath, const std::string& href, size_t* size);

// Decoded cover image of the book ("" when none), loading the FB2 cache when needed.
std::string coverImagePath(const std::string& filepath, const std::string& cachePath);

// Removes the FB2 cache folder.
bool clearCache(const std::string& filepath, const std::string& cachePath);

}  // namespace Fb2Epub

#include "Fb2/Fb2Epub.h"

#include <Epub/BookMetadataCache.h>
#include <FsHelpers.h>
#include <HalStorage.h>
#include <Logging.h>
#include <Memory.h>
#include <Utf8.h>

#include <cstdio>
#include <cstdlib>
#include <vector>

#include "Fb2/Fb2Book.h"
#include "Fb2/Fb2ToHtml.h"

namespace {

constexpr const char* kTag = "FB2E";

std::string cacheDirOf(const std::string& cachePath) { return FsHelpers::extractFolderPath(cachePath); }

std::string sectionHref(size_t i) { return "section_" + std::to_string(i) + ".html"; }

// "section_<i>.html" -> i
bool parseHref(const std::string& href, size_t& index) {
  unsigned long v = 0;
  char tail = 0;
  if (std::sscanf(href.c_str(), "section_%lu.htm%c", &v, &tail) != 2 || tail != 'l') return false;
  index = v;
  return true;
}

bool loadBook(Fb2Book& book) {
  if (!book.load()) {
    LOG_ERR(kTag, "Could not load FB2: %s", book.getPath().c_str());
    return false;
  }
  return book.sectionCount() > 0;
}

uint32_t totalSize(const Fb2Book& book) {
  uint32_t sum = 0;
  for (size_t i = 0; i < book.sectionCount(); i++) sum += book.sectionSize(i);
  return sum;
}

}  // namespace

namespace Fb2Epub {

bool build(const std::string& filepath, const std::string& cachePath,
           std::unique_ptr<BookMetadataCache>& bookMetadataCache) {
  Fb2Book book(filepath, cacheDirOf(cachePath));
  if (!loadBook(book)) return false;

  if (!Storage.exists(cachePath.c_str())) {
    Storage.mkdir(cachePath.c_str());
  } else {
    Storage.removeDir((cachePath + "/html").c_str());
    Storage.removeDir((cachePath + "/sections").c_str());
  }

  if (!bookMetadataCache->beginWrite() || !bookMetadataCache->beginContentOpfPass()) {
    LOG_ERR(kTag, "Could not begin writing cache");
    return false;
  }

  const size_t count = book.sectionCount();
  std::vector<uint32_t> sizes;
  sizes.reserve(count);
  for (size_t i = 0; i < count; i++) {
    bookMetadataCache->createSpineEntry(sectionHref(i));
    sizes.push_back(book.sectionSize(i));
  }

  if (!bookMetadataCache->endContentOpfPass() || !bookMetadataCache->beginTocPass()) {
    LOG_ERR(kTag, "Could not write spine pass");
    return false;
  }

  for (size_t i = 0; i < count; i++) {
    std::string title = book.sectionTitle(i);
    if (title.empty()) title = "Section " + std::to_string(i + 1);
    bookMetadataCache->createTocEntry(title, sectionHref(i), "", 0);
  }

  if (!bookMetadataCache->endTocPass() || !bookMetadataCache->endWrite()) {
    LOG_ERR(kTag, "Could not end toc pass");
    return false;
  }

  const fb2::Metadata& meta = book.metadata();
  BookMetadataCache::BookMetadata bookMetadata;
  bookMetadata.title = utf8ComposeNfc(book.title());
  bookMetadata.author = utf8ComposeNfc(meta.author);
  bookMetadata.language = meta.lang.empty() ? "en" : meta.lang;
  bookMetadata.coverItemHref = book.coverImagePath();

  if (!bookMetadataCache->buildBookBin(filepath, bookMetadata, &sizes)) {
    LOG_ERR(kTag, "Could not build book.bin");
    return false;
  }
  bookMetadataCache->cleanupTmpFiles();

  bookMetadataCache = makeUniqueNoThrow<BookMetadataCache>(cachePath);
  if (!bookMetadataCache || !bookMetadataCache->load()) {
    LOG_ERR(kTag, "Failed to reload cache after build");
    return false;
  }
  return true;
}

bool cacheMatches(const std::string& filepath, const std::string& cachePath, const BookMetadataCache& cache) {
  Fb2Book book(filepath, cacheDirOf(cachePath));
  if (!loadBook(book)) return false;
  const int count = cache.getSpineCount();
  if (count <= 0 || static_cast<size_t>(count) != book.sectionCount()) return false;
  return cache.getCumulativeSize(count - 1) == totalSize(book);
}

bool streamItem(const std::string& filepath, const std::string& cachePath, const std::string& href, Print& out) {
  size_t index = 0;
  if (!parseHref(href, index)) return false;
  Fb2Book book(filepath, cacheDirOf(cachePath));
  if (!loadBook(book) || index >= book.sectionCount()) return false;
  return Fb2ToHtml::streamSection(book, index, out);
}

bool itemSize(const std::string& filepath, const std::string& cachePath, const std::string& href, size_t* size) {
  size_t index = 0;
  if (!parseHref(href, index)) return false;
  Fb2Book book(filepath, cacheDirOf(cachePath));
  if (!loadBook(book) || index >= book.sectionCount()) return false;
  if (size) *size = book.sectionSize(index);
  return true;
}

std::string coverImagePath(const std::string& filepath, const std::string& cachePath) {
  Fb2Book book(filepath, cacheDirOf(cachePath));
  if (!loadBook(book)) return std::string();
  return book.coverImagePath();
}

bool clearCache(const std::string& filepath, const std::string& cachePath) {
  return Fb2Book(filepath, cacheDirOf(cachePath)).clearCache();
}

}  // namespace Fb2Epub

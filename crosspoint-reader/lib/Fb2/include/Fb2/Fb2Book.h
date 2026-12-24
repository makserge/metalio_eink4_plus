#pragma once

#include <HalStorage.h>

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "Fb2/Fb2Types.h"

/**
 * FictionBook 2 reader (.fb2 and .fb2.zip), streaming and low RAM.
 *
 * The first load() makes ONE streaming pass over the book (expat, 2 KB buffers, never the whole book in RAM) and
 * writes a normalized UTF-8 cache into `cachePath`:
 *   meta.bin   metadata, section table (commit marker: written last)
 *   toc.bin    table of contents, titles read lazily
 *   body.bin   paragraph records of all reading sections, in book order
 *   cover.jpg / cover.png   decoded cover (only when the book declares one)
 * Later opens only read meta.bin. Section text is read record by record from body.bin.
 *
 * "Reading section" = what the reader treats as a chapter: the top level <section> of each <body>
 * (or the sections one level down when the whole book sits in a single wrapper section). The notes body
 * (<body name="notes">) becomes one last section. The TOC lists ALL nested sections.
 *
 * Usage:
 *   Fb2Book book(path, "/.crosspoint");
 *   if (!book.load()) return;
 *   auto reader = book.openSection(0);
 *   fb2::Paragraph p;
 *   while (reader && reader->next(p)) layout(p);
 */
class Fb2Book {
 public:
  // Sequential reader of the paragraph records of one reading section. Holds one open file handle.
  class SectionReader {
   public:
    // Next paragraph; false at the end of the section (or on a read error).
    bool next(fb2::Paragraph& out);
    // Absolute offset (in the body stream) of the NEXT record. Save it as a bookmark / page start.
    uint32_t position() const { return pos_; }
    // Jump to an absolute offset obtained from position() or TocEntry::offset. Must lie inside the section.
    bool seek(uint32_t offset);
    // Section bounds as absolute offsets.
    uint32_t begin() const { return begin_; }
    uint32_t end() const { return end_; }

   private:
    friend class Fb2Book;
    HalFile file_;
    uint32_t begin_ = 0;
    uint32_t end_ = 0;
    uint32_t pos_ = 0;
  };

  // `cacheDir` is the parent folder for book caches (same as Epub's); the book gets "<cacheDir>/fb2_<hash>".
  Fb2Book(std::string filepath, const std::string& cacheDir);

  // Path ends in .fb2 or .fb2.zip (case-insensitive).
  static bool isFb2(std::string_view path);

  // Open the book: use the cache when valid, otherwise build it (can take seconds for big books, see
  // setProgressCallback). Returns false if the file is unreadable or has no text.
  bool load();
  // Delete the whole cache folder of this book.
  bool clearCache() const;

  // Called now and then during the first build with the percent (0..100) of the source read so far.
  // Return false from it to abort the build.
  void setProgressCallback(bool (*cb)(int percent, void* ctx), void* ctx) {
    progressCb_ = cb;
    progressCtx_ = ctx;
  }

  const fb2::Metadata& metadata() const { return meta_; }
  const std::string& getPath() const { return filepath_; }
  const std::string& getCachePath() const { return cachePath_; }
  // The title for display: metadata title, or the file name when the book has none.
  std::string title() const;

  size_t sectionCount() const { return sectionStart_.size(); }
  // Title of reading section i (plain text, may be empty).
  std::string sectionTitle(size_t i) const;
  // Size of section i in body bytes (rough progress measure).
  uint32_t sectionSize(size_t i) const;
  uint32_t bodySize() const { return bodySize_; }
  std::unique_ptr<SectionReader> openSection(size_t i) const;
  // Section that contains absolute body offset `offset`.
  size_t sectionForOffset(uint32_t offset) const;

  size_t tocCount() const { return tocCount_; }
  bool tocEntry(size_t i, fb2::TocEntry& out) const;

  // Cover as decoded from the book ("" when none). JPEG or PNG; convert with
  // CoverToBmpConverter::coverFileToBmpFile(path, bmpPath, thumbHeight, ...) like the other formats.
  std::string coverImagePath() const;
  std::string coverBmpPath() const { return cachePath_ + "/cover.bmp"; }
  std::string thumbBmpPath(int height) const { return cachePath_ + "/thumb_" + std::to_string(height) + ".bmp"; }

 private:
  bool loadMeta();
  bool saveMeta(uint32_t sourceSize) const;
  bool build();
  uint32_t sourceSize() const;
  std::string readTocTitle(size_t tocIndex) const;

  std::string filepath_;
  std::string cachePath_;
  fb2::Metadata meta_;
  bool coverIsPng_ = false;
  bool loaded_ = false;

  // One entry per reading section: start offset in body.bin (the end is the next start / bodySize_) and the
  // index of its toc entry (gives the title).
  std::vector<uint32_t> sectionStart_;
  std::vector<uint16_t> sectionToc_;
  size_t tocCount_ = 0;
  uint32_t tocPoolOffset_ = 0;
  uint32_t bodySize_ = 0;
  uint32_t metaSourceSize_ = 0;

  bool (*progressCb_)(int, void*) = nullptr;
  void* progressCtx_ = nullptr;
};

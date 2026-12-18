#include "Fb2/Fb2Book.h"

#include <HalStorage.h>
#include <Logging.h>

#include <algorithm>
#include <cstring>
#include <functional>
#include <new>

#include "Fb2Format.h"

namespace {

constexpr const char* kTag = "FB2";

bool endsWithNoCase(std::string_view s, std::string_view suffix) {
  if (s.size() < suffix.size()) return false;
  const size_t off = s.size() - suffix.size();
  for (size_t i = 0; i < suffix.size(); i++) {
    char a = s[off + i];
    char b = suffix[i];
    if (a >= 'A' && a <= 'Z') a = static_cast<char>(a + 32);
    if (b >= 'A' && b <= 'Z') b = static_cast<char>(b + 32);
    if (a != b) return false;
  }
  return true;
}

// Sequential little endian reader for meta.bin.
struct MetaIn {
  HalFile f;
  bool ok = true;

  uint8_t u8() {
    uint8_t b = 0;
    if (f.read(&b, 1) != 1) ok = false;
    return b;
  }
  uint16_t u16() {
    uint8_t b[2] = {0, 0};
    if (f.read(b, 2) != 2) ok = false;
    return fb2::getU16(b);
  }
  uint32_t u32() {
    uint8_t b[4] = {0, 0, 0, 0};
    if (f.read(b, 4) != 4) ok = false;
    return fb2::getU32(b);
  }
  std::string str() {
    const uint16_t n = u16();
    std::string s;
    if (!ok || n == 0) return s;
    s.resize(n);
    if (f.read(&s[0], n) != n) {
      ok = false;
      s.clear();
    }
    return s;
  }
};

void appendU16(std::string& out, uint16_t v) {
  uint8_t b[2];
  fb2::putU16(b, v);
  out.append(reinterpret_cast<const char*>(b), 2);
}
void appendU32(std::string& out, uint32_t v) {
  uint8_t b[4];
  fb2::putU32(b, v);
  out.append(reinterpret_cast<const char*>(b), 4);
}
void appendStr(std::string& out, const std::string& s) {
  const size_t n = std::min<size_t>(s.size(), 0xFFFF);
  appendU16(out, static_cast<uint16_t>(n));
  out.append(s, 0, n);
}

bool writeWholeFile(const std::string& path, const std::string& data) {
  HalFile f;
  if (!Storage.openFileForWrite(kTag, path, f)) return false;
  const bool ok = data.empty() || f.write(data.data(), data.size()) == data.size();
  f.close();
  return ok;
}

}  // namespace

// ---------------------------------------------------------------------------------------------------------------
// SectionReader

bool Fb2Book::SectionReader::seek(uint32_t offset) {
  if (offset < begin_ || offset > end_) return false;
  if (!file_.seek(offset)) return false;
  pos_ = offset;
  return true;
}

bool Fb2Book::SectionReader::next(fb2::Paragraph& out) {
  if (!file_ || pos_ + fb2::kRecordHeaderSize > end_) return false;
  uint8_t hdr[fb2::kRecordHeaderSize];
  if (file_.read(hdr, sizeof(hdr)) != static_cast<int>(sizeof(hdr))) return false;
  const uint16_t len = fb2::getU16(hdr + 2);
  if (hdr[0] > static_cast<uint8_t>(fb2::Block::EmptyLine) || pos_ + fb2::kRecordHeaderSize + len > end_) {
    LOG_ERR(kTag, "Corrupt body record at %lu", static_cast<unsigned long>(pos_));
    return false;
  }
  out.block = static_cast<fb2::Block>(hdr[0]);
  out.indent = hdr[1] & 0x03;
  out.continuation = (hdr[1] & 0x80) != 0;
  out.text.clear();
  if (len > 0) {
    out.text.resize(len);
    if (file_.read(&out.text[0], len) != static_cast<int>(len)) {
      out.text.clear();
      return false;
    }
  }
  pos_ += static_cast<uint32_t>(fb2::kRecordHeaderSize) + len;
  return true;
}

// ---------------------------------------------------------------------------------------------------------------
// Fb2Book

Fb2Book::Fb2Book(std::string filepath, const std::string& cacheDir) : filepath_(std::move(filepath)) {
  cachePath_ = cacheDir + "/fb2_" + std::to_string(std::hash<std::string>{}(filepath_));
}

bool Fb2Book::isFb2(std::string_view path) { return endsWithNoCase(path, ".fb2") || endsWithNoCase(path, ".fb2.zip"); }

uint32_t Fb2Book::sourceSize() const {
  HalFile f;
  if (!Storage.openFileForRead(kTag, filepath_, f)) return 0;
  const uint32_t n = static_cast<uint32_t>(f.size());
  f.close();
  return n;
}

bool Fb2Book::clearCache() const {
  if (!Storage.exists(cachePath_.c_str())) return true;
  return Storage.removeDir(cachePath_.c_str());
}

bool Fb2Book::load() {
  loaded_ = false;
  const uint32_t srcSize = sourceSize();
  if (srcSize == 0) {
    LOG_ERR(kTag, "Cannot read %s", filepath_.c_str());
    return false;
  }
  if (loadMeta()) {
    // meta.bin stores the source size: a replaced file invalidates the cache.
    if (metaSourceSize_ == srcSize) {
      loaded_ = true;
      return true;
    }
    LOG_DBG(kTag, "Source changed, rebuilding cache");
  }
  if (!build()) {
    clearCache();
    return false;
  }
  loaded_ = true;
  return true;
}

bool Fb2Book::loadMeta() {
  MetaIn in;
  if (!Storage.openFileForRead(kTag, cachePath_ + "/meta.bin", in.f)) return false;
  if (in.u32() != fb2::kMetaMagic || in.u8() != fb2::kMetaVersion || !in.ok) return false;
  const uint8_t flags = in.u8();
  metaSourceSize_ = in.u32();
  bodySize_ = in.u32();
  const uint16_t nSections = in.u16();
  tocCount_ = in.u16();
  tocPoolOffset_ = in.u32();
  fb2::Metadata m;
  m.title = in.str();
  m.author = in.str();
  m.annotation = in.str();
  m.lang = in.str();
  m.series = in.str();
  m.seriesIndex = in.str();
  m.coverId = in.str();
  m.hasCover = (flags & 1) != 0;
  coverIsPng_ = (flags & 2) != 0;
  std::vector<uint32_t> starts(nSections);
  std::vector<uint16_t> tocs(nSections);
  for (auto& v : starts) v = in.u32();
  for (auto& v : tocs) v = in.u16();
  if (!in.ok || nSections == 0) return false;
  meta_ = std::move(m);
  sectionStart_ = std::move(starts);
  sectionToc_ = std::move(tocs);
  return true;
}

bool Fb2Book::saveMeta(uint32_t srcSize) const {
  std::string out;
  appendU32(out, fb2::kMetaMagic);
  out.push_back(static_cast<char>(fb2::kMetaVersion));
  out.push_back(static_cast<char>((meta_.hasCover ? 1 : 0) | (coverIsPng_ ? 2 : 0)));
  appendU32(out, srcSize);
  appendU32(out, bodySize_);
  appendU16(out, static_cast<uint16_t>(sectionStart_.size()));
  appendU16(out, static_cast<uint16_t>(tocCount_));
  appendU32(out, tocPoolOffset_);
  appendStr(out, meta_.title);
  appendStr(out, meta_.author);
  appendStr(out, meta_.annotation);
  appendStr(out, meta_.lang);
  appendStr(out, meta_.series);
  appendStr(out, meta_.seriesIndex);
  appendStr(out, meta_.coverId);
  for (uint32_t v : sectionStart_) appendU32(out, v);
  for (uint16_t v : sectionToc_) appendU16(out, v);
  // Written under a temp name and renamed: meta.bin only exists when the whole cache is complete.
  const std::string tmp = cachePath_ + "/meta.tmp";
  if (!writeWholeFile(tmp, out)) return false;
  return Storage.rename(tmp.c_str(), (cachePath_ + "/meta.bin").c_str());
}

bool Fb2Book::build() {
  const uint32_t srcSize = sourceSize();
  fb2::BuildResult res;
  LOG_DBG(kTag, "Building FB2 cache for %s", filepath_.c_str());
  if (!fb2::buildFb2(filepath_, cachePath_, res, progressCb_, progressCtx_)) return false;

  // toc.bin: fixed records, then the string pool.
  {
    HalFile f;
    if (!Storage.openFileForWrite(kTag, cachePath_ + "/toc.bin", f)) return false;
    std::string recs;
    recs.reserve(res.toc.size() * fb2::kTocRecordSize);
    uint32_t poolPos = 0;
    for (const auto& t : res.toc) {
      uint8_t r[fb2::kTocRecordSize] = {0};
      fb2::putU32(r, t.offset);
      fb2::putU32(r + 4, poolPos);
      fb2::putU16(r + 8, static_cast<uint16_t>(t.title.size()));
      r[10] = t.depth;
      recs.append(reinterpret_cast<const char*>(r), sizeof(r));
      poolPos += static_cast<uint32_t>(t.title.size());
    }
    bool ok = recs.empty() || f.write(recs.data(), recs.size()) == recs.size();
    for (const auto& t : res.toc) {
      if (!ok) break;
      if (!t.title.empty()) ok = f.write(t.title.data(), t.title.size()) == t.title.size();
    }
    f.close();
    if (!ok) {
      LOG_ERR(kTag, "Write error on toc.bin");
      return false;
    }
  }

  meta_ = std::move(res.meta);
  coverIsPng_ = res.coverIsPng;
  sectionStart_ = std::move(res.sectionStart);
  sectionToc_ = std::move(res.sectionToc);
  bodySize_ = res.bodySize;
  tocCount_ = res.toc.size();
  tocPoolOffset_ = static_cast<uint32_t>(res.toc.size() * fb2::kTocRecordSize);
  if (res.truncated) LOG_ERR(kTag, "Book is damaged, only the part before the XML error is available");
  if (!saveMeta(srcSize)) {
    LOG_ERR(kTag, "Write error on meta.bin");
    return false;
  }
  metaSourceSize_ = srcSize;
  return true;
}

std::string Fb2Book::title() const {
  if (!meta_.title.empty()) return meta_.title;
  size_t slash = filepath_.find_last_of('/');
  std::string name = slash == std::string::npos ? filepath_ : filepath_.substr(slash + 1);
  if (endsWithNoCase(name, ".zip")) name.resize(name.size() - 4);
  if (endsWithNoCase(name, ".fb2")) name.resize(name.size() - 4);
  return name;
}

std::string Fb2Book::readTocTitle(size_t tocIndex) const {
  std::string title;
  if (tocIndex >= tocCount_) return title;
  HalFile f;
  if (!Storage.openFileForRead(kTag, cachePath_ + "/toc.bin", f)) return title;
  uint8_t r[fb2::kTocRecordSize];
  if (!f.seek(tocIndex * fb2::kTocRecordSize) || f.read(r, sizeof(r)) != static_cast<int>(sizeof(r))) return title;
  const uint32_t poolOff = fb2::getU32(r + 4);
  const uint16_t len = fb2::getU16(r + 8);
  if (len > 0 && f.seek(tocPoolOffset_ + poolOff)) {
    title.resize(len);
    if (f.read(&title[0], len) != static_cast<int>(len)) title.clear();
  }
  f.close();
  return title;
}

std::string Fb2Book::sectionTitle(size_t i) const {
  if (i >= sectionToc_.size()) return std::string();
  return readTocTitle(sectionToc_[i]);
}

uint32_t Fb2Book::sectionSize(size_t i) const {
  if (i >= sectionStart_.size()) return 0;
  const uint32_t end = i + 1 < sectionStart_.size() ? sectionStart_[i + 1] : bodySize_;
  return end - sectionStart_[i];
}

size_t Fb2Book::sectionForOffset(uint32_t offset) const {
  if (sectionStart_.empty()) return 0;
  const auto it = std::upper_bound(sectionStart_.begin(), sectionStart_.end(), offset);
  return it == sectionStart_.begin() ? 0 : static_cast<size_t>(it - sectionStart_.begin()) - 1;
}

std::unique_ptr<Fb2Book::SectionReader> Fb2Book::openSection(size_t i) const {
  if (!loaded_ || i >= sectionStart_.size()) return nullptr;
  std::unique_ptr<SectionReader> r(new (std::nothrow) SectionReader());
  if (!r) return nullptr;
  if (!Storage.openFileForRead(kTag, cachePath_ + "/body.bin", r->file_)) return nullptr;
  r->begin_ = sectionStart_[i];
  r->end_ = r->begin_ + sectionSize(i);
  if (!r->file_.seek(r->begin_)) return nullptr;
  r->pos_ = r->begin_;
  return r;
}

bool Fb2Book::tocEntry(size_t i, fb2::TocEntry& out) const {
  if (i >= tocCount_) return false;
  HalFile f;
  if (!Storage.openFileForRead(kTag, cachePath_ + "/toc.bin", f)) return false;
  uint8_t r[fb2::kTocRecordSize];
  if (!f.seek(i * fb2::kTocRecordSize) || f.read(r, sizeof(r)) != static_cast<int>(sizeof(r))) return false;
  f.close();
  out.offset = fb2::getU32(r);
  out.depth = r[10];
  out.title = readTocTitle(i);
  out.section = static_cast<uint16_t>(sectionForOffset(out.offset));
  return true;
}

std::string Fb2Book::coverImagePath() const {
  if (!meta_.hasCover) return std::string();
  return cachePath_ + (coverIsPng_ ? "/cover.png" : "/cover.jpg");
}

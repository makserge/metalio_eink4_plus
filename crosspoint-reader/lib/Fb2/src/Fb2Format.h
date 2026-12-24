#pragma once

// Internal: on-disk cache format shared by Fb2Book (reader) and Fb2Parser (writer). Not a public header.
//
// body.bin   sequence of paragraph records, all little endian:
//              u8  block          fb2::Block
//              u8  flags          bits 0-1 indent (0..3), bit 7 continuation
//              u16 length         text bytes that follow (<= kMaxRecordText)
//              ... text           UTF-8 with inline markers (see Fb2Types.h)
// toc.bin    count * 12 byte records followed by a string pool:
//              u32 offset         absolute body.bin offset of the section start
//              u32 titleOffset    offset inside the pool
//              u16 titleLen
//              u8  depth
//              u8  reserved
// meta.bin   see Fb2Book.cpp (saveMeta/loadMeta)

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "Fb2/Fb2Types.h"

namespace fb2 {

constexpr uint32_t kMetaMagic = 0x4D324246;  // "FB2M"
constexpr uint8_t kMetaVersion = 1;
constexpr size_t kRecordHeaderSize = 4;
constexpr size_t kMaxRecordText = 16000;  // hard limit for one record text (fits u16)
constexpr size_t kTocRecordSize = 12;
constexpr size_t kMaxTocEntries = 4000;  // keeps toc indices in u16 and the build RAM bounded
constexpr size_t kMaxTitleBytes = 120;   // titles are cut to this many bytes (UTF-8 safe)
constexpr size_t kMaxAnnotationBytes = 4000;
constexpr size_t kMaxAuthorBytes = 512;  // all <author> names together

inline void putU16(uint8_t* p, uint16_t v) {
  p[0] = static_cast<uint8_t>(v);
  p[1] = static_cast<uint8_t>(v >> 8);
}
inline void putU32(uint8_t* p, uint32_t v) {
  p[0] = static_cast<uint8_t>(v);
  p[1] = static_cast<uint8_t>(v >> 8);
  p[2] = static_cast<uint8_t>(v >> 16);
  p[3] = static_cast<uint8_t>(v >> 24);
}
inline uint16_t getU16(const uint8_t* p) { return static_cast<uint16_t>(p[0] | (p[1] << 8)); }
inline uint32_t getU32(const uint8_t* p) {
  return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) | (static_cast<uint32_t>(p[2]) << 16) |
         (static_cast<uint32_t>(p[3]) << 24);
}

// Cut `s` to at most `maxBytes` without splitting a UTF-8 sequence.
inline void truncateUtf8(std::string& s, size_t maxBytes) {
  if (s.size() <= maxBytes) return;
  size_t n = maxBytes;
  while (n > 0 && (static_cast<uint8_t>(s[n]) & 0xC0) == 0x80) n--;
  s.resize(n);
}

struct TocItem {
  std::string title;
  uint32_t offset = 0;
  uint8_t depth = 0;
};

// Everything the parser learned in its single pass (body.bin and the cover are already on disk).
struct BuildResult {
  Metadata meta;
  bool coverIsPng = false;
  bool truncated = false;  // XML error after some text: the part before it was kept
  std::vector<TocItem> toc;
  std::vector<uint32_t> sectionStart;  // reading sections, ascending, non-empty ones only
  std::vector<uint16_t> sectionToc;    // toc index of each reading section (its title)
  uint32_t bodySize = 0;
};

// Run the streaming pass over a .fb2 / .fb2.zip. Writes <cachePath>/body.bin and the cover image.
// `progress` may be null; it gets 0..100 and returns false to abort.
bool buildFb2(const std::string& sourcePath, const std::string& cachePath, BuildResult& out,
              bool (*progress)(int, void*), void* ctx);

}  // namespace fb2

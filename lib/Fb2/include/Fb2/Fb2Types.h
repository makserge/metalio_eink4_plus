#pragma once

#include <cstdint>
#include <string>
#include <vector>

// Plain data types of the FB2 library. No Arduino or storage dependency.

namespace fb2 {

// Block style of one paragraph record. The renderer maps these to fonts / indents / alignment.
enum class Block : uint8_t {
  Paragraph = 0,  // normal body text (first-line indent is the renderer's choice)
  Title = 1,      // section / body title line. `indent` = heading level 0..3 (0 = top level section)
  Subtitle = 2,   // <subtitle> and titles inside poems / cites (usually centered or bold)
  Epigraph = 3,   // text inside <epigraph> (indented, usually italic)
  Cite = 4,       // text inside <cite> (indented)
  Verse = 5,      // one <v> line of a poem (indented, no first-line indent)
  TextAuthor = 6, // <text-author> (usually right aligned / italic)
  Annotation = 7, // <annotation> paragraph inside a section
  EmptyLine = 8,  // <empty-line/>, text is empty
};

// Inline style markers inside Fb2Paragraph::text. The parser guarantees that normal text never
// contains bytes < 0x20 (whitespace is collapsed to single spaces), so the markers are unambiguous.
constexpr char kBoldOn = 0x01;
constexpr char kBoldOff = 0x02;
constexpr char kItalicOn = 0x03;
constexpr char kItalicOff = 0x04;

// One styled piece of paragraph text (see Paragraph::runs()).
struct Run {
  std::string text;
  bool bold = false;
  bool italic = false;
};

struct Paragraph {
  Block block = Block::Paragraph;
  uint8_t indent = 0;         // nesting level 0..3 (poem + cite + epigraph); heading level for Title
  bool continuation = false;  // true when this is the 2nd+ piece of a very long paragraph (no first-line indent)
  std::string text;           // UTF-8, with inline markers kBoldOn.. (see above)

  // Text without inline markers.
  std::string plainText() const;
  // Split text into styled runs (markers removed). Empty runs are not returned.
  std::vector<Run> runs() const;
};

struct Metadata {
  std::string title;       // <book-title>
  std::string author;      // all authors of title-info: "First Middle Last; First2 Last2"
  std::string annotation;  // <annotation> of title-info as plain text, paragraphs separated by '\n' (max ~4 KB)
  std::string lang;        // <lang>, e.g. "ru"
  std::string series;      // first <sequence name=...>
  std::string seriesIndex; // its number attribute, may be empty
  std::string coverId;     // id of the cover <binary> (without '#'), empty if none declared
  bool hasCover = false;   // the cover binary was found and decoded into the cache folder
};

struct TocEntry {
  std::string title;    // plain text, may be empty (untitled section)
  uint8_t depth = 0;    // 0 = top level section of a body, 1 = its subsection, ...
  uint32_t offset = 0;  // absolute offset in the body stream, valid for SectionReader::seek()
  uint16_t section = 0; // index of the reading section (see Fb2Book::sectionCount) that contains this entry
};

}  // namespace fb2

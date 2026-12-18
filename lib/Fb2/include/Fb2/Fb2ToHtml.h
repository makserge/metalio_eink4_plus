#pragma once

#include <Print.h>

#include <cstddef>

#include "Fb2/Fb2Book.h"

// Streams one reading section of an Fb2Book as small XHTML, so the existing Epub chapter pipeline
// (ChapterHtmlSlimParser, pagination, fonts, progress) can lay it out unchanged, the same way TxtToHtml does for
// .txt files. Output is a complete document (<html><body>...</body></html>), UTF-8, well-formed XML:
//   Title        -> <h1> (level 0), <h2> (level 1), <h3> (deeper)
//   Subtitle     -> <h4>
//   Paragraph    -> <p>
//   Epigraph/Cite/Annotation/Verse -> <blockquote><p>...</p></blockquote> (verse lines: <p> inside blockquote)
//   TextAuthor   -> <p><i>...</i></p> inside a blockquote when indented
//   EmptyLine    -> <p>&#160;</p>
//   bold / italic runs -> <b> / <i>
// Only a handful of plain tags, no attributes and no CSS, so no assumptions about the CSS parser.
class Fb2ToHtml {
 public:
  // Writes section `index` to `out`. Returns false when the section cannot be read.
  static bool streamSection(const Fb2Book& book, size_t index, Print& out);
};

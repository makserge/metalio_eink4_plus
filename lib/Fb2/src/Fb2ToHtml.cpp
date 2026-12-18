#include "Fb2/Fb2ToHtml.h"

#include <cstring>
#include <string>

namespace {

void writeStr(Print& out, const char* s) { out.write(reinterpret_cast<const uint8_t*>(s), std::strlen(s)); }

void writeEscaped(Print& out, const std::string& text) {
  size_t runStart = 0;
  for (size_t i = 0; i < text.size(); i++) {
    const char* repl = nullptr;
    switch (text[i]) {
      case '&':
        repl = "&amp;";
        break;
      case '<':
        repl = "&lt;";
        break;
      case '>':
        repl = "&gt;";
        break;
      default:
        break;
    }
    if (!repl) continue;
    if (i > runStart) out.write(reinterpret_cast<const uint8_t*>(text.data()) + runStart, i - runStart);
    writeStr(out, repl);
    runStart = i + 1;
  }
  if (text.size() > runStart) {
    out.write(reinterpret_cast<const uint8_t*>(text.data()) + runStart, text.size() - runStart);
  }
}

void writeRuns(Print& out, const fb2::Paragraph& p, bool allItalic) {
  for (const auto& run : p.runs()) {
    const bool bold = run.bold;
    const bool italic = run.italic || allItalic;
    if (bold) writeStr(out, "<b>");
    if (italic) writeStr(out, "<i>");
    writeEscaped(out, run.text);
    if (italic) writeStr(out, "</i>");
    if (bold) writeStr(out, "</b>");
  }
}

}  // namespace

bool Fb2ToHtml::streamSection(const Fb2Book& book, size_t index, Print& out) {
  auto reader = book.openSection(index);
  if (!reader) return false;

  writeStr(out, "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<html xmlns=\"http://www.w3.org/1999/xhtml\"><head><title>");
  writeEscaped(out, book.title());
  writeStr(out, "</title></head><body>\n");

  fb2::Paragraph p;
  while (reader->next(p)) {
    switch (p.block) {
      case fb2::Block::Title: {
        const char* open = p.indent == 0 ? "<h1>" : p.indent == 1 ? "<h2>" : "<h3>";
        const char* close = p.indent == 0 ? "</h1>\n" : p.indent == 1 ? "</h2>\n" : "</h3>\n";
        writeStr(out, open);
        writeEscaped(out, p.plainText());
        writeStr(out, close);
        break;
      }
      case fb2::Block::Subtitle:
        writeStr(out, "<h4>");
        writeEscaped(out, p.plainText());
        writeStr(out, "</h4>\n");
        break;
      case fb2::Block::Paragraph:
        writeStr(out, "<p>");
        writeRuns(out, p, false);
        writeStr(out, "</p>\n");
        break;
      case fb2::Block::Epigraph:
      case fb2::Block::Cite:
      case fb2::Block::Annotation:
        writeStr(out, "<blockquote><p>");
        writeRuns(out, p, p.block != fb2::Block::Cite);
        writeStr(out, "</p></blockquote>\n");
        break;
      case fb2::Block::Verse:
        writeStr(out, "<blockquote><p>");
        writeRuns(out, p, false);
        writeStr(out, "</p></blockquote>\n");
        break;
      case fb2::Block::TextAuthor:
        writeStr(out, p.indent > 0 ? "<blockquote><p><i>" : "<p><i>");
        writeEscaped(out, p.plainText());
        writeStr(out, p.indent > 0 ? "</i></p></blockquote>\n" : "</i></p>\n");
        break;
      case fb2::Block::EmptyLine:
        writeStr(out, "<p>&#160;</p>\n");
        break;
    }
  }
  writeStr(out, "</body></html>\n");
  return true;
}

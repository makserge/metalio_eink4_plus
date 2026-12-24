// Single streaming pass over a FictionBook 2 file (expat). Writes the normalized paragraph stream
// (body.bin) and the decoded cover to the cache folder and collects metadata, toc and section table in RAM.
//
// RAM while building: expat (~10-15 KB), a 1 KB read chunk, 512 B writer buffers, the paragraph being collected
// (<= 16 KB), and one entry per section of the CURRENT body (title <= 120 B) plus the toc entries so far.

#include <HalStorage.h>
#include <Logging.h>
#include <Print.h>
#include <Utf8.h>
#include <XmlParserUtils.h>
#include <ZipFile.h>
#include <expat.h>

#include <Epub/htmlEntities.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <new>
#include <string>
#include <string_view>
#include <vector>

#include "Fb2Encoding.h"
#include "Fb2Format.h"

namespace fb2 {
namespace {

constexpr size_t kReadChunk = 1024;
constexpr size_t kSoftSplitBytes = 6000;   // split a very long paragraph at the next space after this
constexpr size_t kHardSplitBytes = 12000;  // ... or at the next code point start after this (no spaces: CJK)
constexpr size_t kMaxStackDepth = 96;
constexpr size_t kMaxCoverBytes = 6u * 1024u * 1024u;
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

// ---------------------------------------------------------------------------------------------------------------
// Buffered file writer that also counts the bytes written (the count is the offset of the next record).
class BufWriter {
 public:
  bool open(const std::string& path) {
    len_ = 0;
    total_ = 0;
    ok_ = Storage.openFileForWrite(kTag, path, file_);
    return ok_;
  }
  void write(const void* data, size_t n) {
    const uint8_t* p = static_cast<const uint8_t*>(data);
    while (n > 0 && ok_) {
      const size_t room = sizeof(buf_) - len_;
      const size_t c = n < room ? n : room;
      std::memcpy(buf_ + len_, p, c);
      len_ += c;
      total_ += static_cast<uint32_t>(c);
      p += c;
      n -= c;
      if (len_ == sizeof(buf_)) flush();
    }
  }
  void flush() {
    if (len_ > 0 && ok_) {
      if (file_.write(buf_, len_) != len_) ok_ = false;
    }
    len_ = 0;
  }
  bool close() {
    flush();
    file_.close();
    return ok_;
  }
  bool ok() const { return ok_; }
  uint32_t total() const { return total_; }

 private:
  HalFile file_;
  uint8_t buf_[512];
  size_t len_ = 0;
  uint32_t total_ = 0;
  bool ok_ = false;
};

// Collects normalized text: whitespace runs become one space, leading/trailing space is dropped, control
// bytes are dropped. Inline style markers (bytes 1..4) are added with marker(). Text past `cap` bytes is dropped,
// so a crafted book cannot grow the string until an allocation fails.
struct TextAcc {
  explicit TextAcc(size_t maxBytes) : cap(maxBytes) {}

  const size_t cap;
  std::string s;
  bool pendingSpace = false;
  bool visible = false;
  bool full = false;

  void clear() {
    s.clear();
    pendingSpace = false;
    visible = false;
    full = false;
  }
  void put(unsigned char c) {
    if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
      if (visible) pendingSpace = true;
      return;
    }
    if (c < 0x20) return;
    // Stop only before a lead byte, so a UTF-8 sequence is never cut in half.
    if (full || (s.size() >= cap && (c & 0xC0) != 0x80)) {
      full = true;
      return;
    }
    if (pendingSpace) {
      s.push_back(' ');
      pendingSpace = false;
    }
    s.push_back(static_cast<char>(c));
    visible = true;
  }
  // The space before an opening marker stays outside the styled run.
  void marker(char m, bool opening) {
    if (s.size() >= cap) return;
    if (opening && pendingSpace && visible) {
      s.push_back(' ');
      pendingSpace = false;
    }
    s.push_back(m);
  }
};

enum El : uint8_t {
  E_Other,
  E_Description,
  E_TitleInfo,
  E_Author,
  E_First,
  E_Middle,
  E_Last,
  E_Nick,
  E_BookTitle,
  E_Lang,
  E_Annotation,
  E_Coverpage,
  E_Image,
  E_Sequence,
  E_Body,
  E_Section,
  E_Title,
  E_Epigraph,
  E_Poem,
  E_Stanza,
  E_V,
  E_Cite,
  E_P,
  E_Subtitle,
  E_TextAuthor,
  E_EmptyLine,
  E_Table,
  E_Tr,
  E_Td,
  E_Emphasis,
  E_Strong,
  E_Binary,
};

El classify(const char* n) {
  switch (n[0]) {
    case 'a':
      if (!std::strcmp(n, "author")) return E_Author;
      if (!std::strcmp(n, "annotation")) return E_Annotation;
      break;
    case 'b':
      if (!std::strcmp(n, "body")) return E_Body;
      if (!std::strcmp(n, "book-title")) return E_BookTitle;
      if (!std::strcmp(n, "binary")) return E_Binary;
      break;
    case 'c':
      if (!std::strcmp(n, "cite")) return E_Cite;
      if (!std::strcmp(n, "coverpage")) return E_Coverpage;
      break;
    case 'd':
      if (!std::strcmp(n, "description")) return E_Description;
      break;
    case 'e':
      if (!std::strcmp(n, "emphasis")) return E_Emphasis;
      if (!std::strcmp(n, "epigraph")) return E_Epigraph;
      if (!std::strcmp(n, "empty-line")) return E_EmptyLine;
      break;
    case 'f':
      if (!std::strcmp(n, "first-name")) return E_First;
      break;
    case 'i':
      if (!std::strcmp(n, "image")) return E_Image;
      break;
    case 'l':
      if (!std::strcmp(n, "last-name")) return E_Last;
      if (!std::strcmp(n, "lang")) return E_Lang;
      break;
    case 'm':
      if (!std::strcmp(n, "middle-name")) return E_Middle;
      break;
    case 'n':
      if (!std::strcmp(n, "nickname")) return E_Nick;
      break;
    case 'p':
      if (n[1] == '\0') return E_P;
      if (!std::strcmp(n, "poem")) return E_Poem;
      break;
    case 's':
      if (!std::strcmp(n, "section")) return E_Section;
      if (!std::strcmp(n, "subtitle")) return E_Subtitle;
      if (!std::strcmp(n, "stanza")) return E_Stanza;
      if (!std::strcmp(n, "sequence")) return E_Sequence;
      if (!std::strcmp(n, "strong")) return E_Strong;
      break;
    case 't':
      if (!std::strcmp(n, "title")) return E_Title;
      if (!std::strcmp(n, "title-info")) return E_TitleInfo;
      if (!std::strcmp(n, "text-author")) return E_TextAuthor;
      if (!std::strcmp(n, "table")) return E_Table;
      if (!std::strcmp(n, "tr")) return E_Tr;
      if (!std::strcmp(n, "td")) return E_Td;
      if (!std::strcmp(n, "th")) return E_Td;
      break;
    case 'v':
      if (n[1] == '\0') return E_V;
      break;
    default:
      break;
  }
  return E_Other;
}

enum class Cap : uint8_t { None, First, Middle, Last, Nick, BookTitle, Lang, AnnotationP };

// One <section> of the body that is being read (children of the current body only).
struct Sec {
  uint32_t start = 0;
  uint8_t depth = 1;  // 1 = top level in its body
  bool direct = false;  // has its own paragraphs (not only a title and subsections)
  uint16_t children = 0;
  int parent = -1;
  std::string title;
};

// ---------------------------------------------------------------------------------------------------------------
class Parser {
 public:
  Parser(const std::string& cachePath, BuildResult& result, bool (*progress)(int, void*), void* progressCtx)
      : cachePath_(cachePath), res_(result), progress_(progress), progressCtx_(progressCtx) {}
  ~Parser() { destroyXmlParser(parser_); }

  bool run(const std::string& sourcePath);

  // Feed raw source bytes (after zip inflation). Returns false on a fatal XML error or abort.
  bool feed(const uint8_t* data, size_t len);

 private:
  // ---- driver
  bool start();
  bool finishInput();
  bool finish();
  bool parseBytes(const char* data, size_t len, bool final);
  void reportProgress();

  // ---- expat callbacks
  static void XMLCALL onStart(void* ud, const XML_Char* name, const XML_Char** atts);
  static void XMLCALL onEnd(void* ud, const XML_Char* name);
  static void XMLCALL onText(void* ud, const XML_Char* s, int len);
  void startElement(const char* name, const char** atts);
  void endElement();
  void characters(const char* s, int len);

  // ---- body blocks
  void beginBlock(Block b, uint8_t indent, bool continuation = false);
  void flushBlock();
  void splitBlock();
  void writeRecord(Block b, uint8_t indent, bool continuation, const std::string& text);
  uint8_t contextIndent() const;
  void addTitleText(const std::string& marked);
  void markDirect(Block b);
  void finalizeBody();

  // ---- cover
  void startCover();
  void feedBase64(const char* s, int len);
  void emitByte(uint8_t b);
  void finishCover();

  // ---- helpers
  static const char* attr(const char** atts, const char* local);
  static const char* hrefAttr(const char** atts);
  void fail() {
    if (parser_) XML_StopParser(parser_, XML_FALSE);
    failed_ = true;
  }

  const std::string& cachePath_;
  BuildResult& res_;
  bool (*progress_)(int, void*);
  void* progressCtx_;

  XML_Parser parser_ = nullptr;
  bool failed_ = false;
  bool aborted_ = false;
  bool xmlError_ = false;
  uint64_t fed_ = 0;
  uint64_t total_ = 0;
  uint64_t lastProgress_ = 0;

  // entity filter (see feed())
  bool filterOn_ = true;
  bool firstFeed_ = true;
  char ent_[16];
  size_t entLen_ = 0;

  // element stack and counters
  std::vector<El> st_;
  int titleInfo_ = 0;
  int annDesc_ = 0;
  int bodyDepth_ = 0;
  int annBody_ = 0;
  int epigraph_ = 0;
  int poem_ = 0;
  int cite_ = 0;
  int boldDepth_ = 0;
  int italicDepth_ = 0;
  int titleKind_ = 0;  // 0 none, 1 section/body title, 2 inner title (poem..)
  int titleTarget_ = -2;  // index in secs_, -1 body title, -2 none

  // description capture
  Cap cap_ = Cap::None;
  TextAcc capAcc_{kMaxAnnotationBytes};
  std::string authorParts_[4];
  bool seriesDone_ = false;

  // body state
  BufWriter body_;
  bool blockOpen_ = false;
  Block curBlock_ = Block::Paragraph;
  uint8_t curIndent_ = 0;
  bool curCont_ = false;
  TextAcc acc_{kMaxRecordText};
  bool bodyNotes_ = false;
  uint32_t bodyStart_ = 0;
  std::string bodyTitle_;
  std::vector<Sec> secs_;
  std::vector<int> secStack_;  // index into secs_, -1 when not tracked
  std::vector<uint32_t> unitStart_;
  std::vector<uint16_t> unitToc_;

  // cover
  bool coverActive_ = false;
  bool coverDone_ = false;
  BufWriter coverOut_;
  uint32_t b64acc_ = 0;
  int b64n_ = 0;
  bool b64end_ = false;
  uint8_t coverHead_[4] = {0, 0, 0, 0};
  uint32_t coverBytes_ = 0;
};

const char* Parser::attr(const char** atts, const char* local) {
  if (!atts) return nullptr;
  for (; atts[0]; atts += 2) {
    if (std::strcmp(xmlLocalName(atts[0]), local) == 0) return atts[1];
  }
  return nullptr;
}
const char* Parser::hrefAttr(const char** atts) { return attr(atts, "href"); }

// ---------------------------------------------------------------------------------------------------------------
// Driver

bool Parser::start() {
  parser_ = XML_ParserCreate(nullptr);
  if (!parser_) {
    LOG_ERR(kTag, "Could not allocate XML parser");
    return false;
  }
  XML_SetUserData(parser_, this);
  XML_SetElementHandler(parser_, onStart, onEnd);
  XML_SetCharacterDataHandler(parser_, onText);
  XML_SetUnknownEncodingHandler(parser_, fb2UnknownEncoding, nullptr);

  st_.reserve(32);
  Storage.removeDir(cachePath_.c_str());
  Storage.mkdir(cachePath_.c_str());
  if (!body_.open(cachePath_ + "/body.bin")) {
    LOG_ERR(kTag, "Could not create body.bin");
    return false;
  }
  return true;
}

bool Parser::parseBytes(const char* data, size_t len, bool final) {
  if (failed_) return false;
  if (XML_Parse(parser_, data, static_cast<int>(len), final ? 1 : 0) == XML_STATUS_ERROR) {
    if (failed_ && !xmlError_) return false;  // we stopped the parser ourselves
    xmlError_ = true;
    failed_ = true;
    LOG_ERR(kTag, "XML error at line %lu: %s", static_cast<unsigned long>(XML_GetCurrentLineNumber(parser_)),
            XML_ErrorString(XML_GetErrorCode(parser_)));
    return false;
  }
  return true;
}

// The XML parser stops at an HTML entity such as &nbsp; that FB2 does not declare (there is no DOCTYPE), so
// unknown named entities are rewritten to numeric references before expat sees them. Numeric references do not
// depend on the file's charset. Skipped for UTF-16 (first byte 0xFE/0xFF/0x00).
bool Parser::feed(const uint8_t* d, size_t n) {
  if (failed_) return false;
  if (firstFeed_) {
    firstFeed_ = false;
    filterOn_ = !(n > 0 && (d[0] == 0xFE || d[0] == 0xFF || d[0] == 0x00));
  }
  fed_ += n;
  reportProgress();
  if (aborted_) return false;
  if (!filterOn_) return parseBytes(reinterpret_cast<const char*>(d), n, false);

  char out[512];
  size_t o = 0;
  const size_t cap = sizeof(out) - 24;
  auto flushOut = [&]() -> bool {
    if (o == 0) return true;
    const bool ok = parseBytes(out, o, false);
    o = 0;
    return ok;
  };

  for (size_t i = 0; i < n; i++) {
    const uint8_t c = d[i];
    if (entLen_ > 0) {
      if (c == ';') {
        ent_[entLen_++] = ';';
        const char* name = ent_ + 1;
        const size_t nameLen = entLen_ - 2;
        const bool keep = name[0] == '#' || (nameLen == 2 && !std::memcmp(name, "lt", 2)) ||
                          (nameLen == 2 && !std::memcmp(name, "gt", 2)) ||
                          (nameLen == 3 && !std::memcmp(name, "amp", 3)) ||
                          (nameLen == 4 && !std::memcmp(name, "quot", 4)) ||
                          (nameLen == 4 && !std::memcmp(name, "apos", 4));
        if (keep) {
          std::memcpy(out + o, ent_, entLen_);
          o += entLen_;
        } else if (const char* utf8 = lookupHtmlEntity(ent_, entLen_)) {
          const unsigned char* p = reinterpret_cast<const unsigned char*>(utf8);
          const uint32_t cp = utf8NextCodepoint(&p);
          o += static_cast<size_t>(std::snprintf(out + o, 16, "&#%lu;", static_cast<unsigned long>(cp)));
        }  // unknown entity: dropped
        entLen_ = 0;
      } else if (((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '#') &&
                 entLen_ < sizeof(ent_) - 2) {
        ent_[entLen_++] = static_cast<char>(c);
      } else {
        // Not an entity after all: emit what we held back, then handle c normally.
        std::memcpy(out + o, ent_, entLen_);
        o += entLen_;
        entLen_ = 0;
        if (c == '&') {
          ent_[0] = '&';
          entLen_ = 1;
        } else {
          out[o++] = static_cast<char>(c);
        }
      }
    } else if (c == '&') {
      ent_[0] = '&';
      entLen_ = 1;
    } else {
      out[o++] = static_cast<char>(c);
    }
    if (o >= cap && !flushOut()) return false;
  }
  return flushOut();
}

bool Parser::finishInput() {
  if (failed_) return false;
  if (entLen_ > 0 && filterOn_) {  // dangling "&..." at EOF: let expat report it
    const bool ok = parseBytes(ent_, entLen_, false);
    entLen_ = 0;
    if (!ok) return false;
  }
  return parseBytes("", 0, true);
}

void Parser::reportProgress() {
  if (!progress_ || total_ == 0) return;
  if (fed_ - lastProgress_ < 32768 && fed_ < total_) return;
  lastProgress_ = fed_;
  const int pct = static_cast<int>(std::min<uint64_t>(100, fed_ * 100 / total_));
  if (!progress_(pct, progressCtx_)) {
    aborted_ = true;
    fail();
  }
}

class XmlSink : public Print {
 public:
  explicit XmlSink(Parser& p) : parser_(p) {}
  size_t write(uint8_t b) override { return write(&b, 1); }
  size_t write(const uint8_t* buf, size_t size) override { return parser_.feed(buf, size) ? size : 0; }
  using Print::write;

 private:
  Parser& parser_;
};

bool Parser::run(const std::string& sourcePath) {
  if (!start()) return false;

  bool inputOk = false;
  if (endsWithNoCase(sourcePath, ".zip")) {
    ZipFile zip(sourcePath);
    std::string entry;
    zip.enumerateFilePaths([&entry](std::string_view p) {
      if (entry.empty() && endsWithNoCase(p, ".fb2")) entry.assign(p.data(), p.size());
    });
    if (entry.empty()) {
      LOG_ERR(kTag, "No .fb2 entry in %s", sourcePath.c_str());
      return false;
    }
    size_t inflated = 0;
    if (zip.getInflatedFileSize(entry.c_str(), &inflated)) total_ = inflated;
    XmlSink sink(*this);
    inputOk = zip.readFileToStream(entry.c_str(), sink, kReadChunk) && !failed_;
  } else {
    HalFile f;
    if (!Storage.openFileForRead(kTag, sourcePath, f)) {
      LOG_ERR(kTag, "Cannot open %s", sourcePath.c_str());
      return false;
    }
    total_ = f.size();
    std::unique_ptr<uint8_t[]> buf(new (std::nothrow) uint8_t[kReadChunk]);
    if (!buf) return false;
    inputOk = true;
    while (f.available() > 0) {
      const int n = f.read(buf.get(), kReadChunk);
      if (n <= 0) {
        inputOk = false;
        break;
      }
      if (!feed(buf.get(), static_cast<size_t>(n))) {
        inputOk = false;
        break;
      }
    }
    f.close();
  }
  if (inputOk) inputOk = finishInput();
  if (aborted_) return false;
  if (!inputOk && !xmlError_) return false;  // read / storage error: nothing to salvage
  return finish();
}

bool Parser::finish() {
  // XML error in the middle of the book: keep what we have as long as there is text.
  if (xmlError_) {
    res_.truncated = true;
    if (coverActive_) finishCover();
  }
  if (bodyDepth_ > 0) {
    flushBlock();
    finalizeBody();
    bodyDepth_ = 0;
  }
  res_.bodySize = body_.total();
  if (!body_.close()) {
    LOG_ERR(kTag, "Write error on body.bin");
    return false;
  }
  if (unitStart_.empty()) {
    LOG_ERR(kTag, "No readable text found");
    return false;
  }
  // Keep non-empty units only (an empty section has the same start as the next one).
  for (size_t i = 0; i < unitStart_.size(); i++) {
    const uint32_t end = i + 1 < unitStart_.size() ? unitStart_[i + 1] : res_.bodySize;
    if (unitStart_[i] < end) {
      res_.sectionStart.push_back(unitStart_[i]);
      res_.sectionToc.push_back(unitToc_[i]);
    }
  }
  if (res_.sectionStart.empty()) {
    LOG_ERR(kTag, "No readable text found");
    return false;
  }
  return true;
}

// ---------------------------------------------------------------------------------------------------------------
// expat callbacks

void XMLCALL Parser::onStart(void* ud, const XML_Char* name, const XML_Char** atts) {
  static_cast<Parser*>(ud)->startElement(xmlLocalName(name), atts);
}
void XMLCALL Parser::onEnd(void* ud, const XML_Char*) { static_cast<Parser*>(ud)->endElement(); }
void XMLCALL Parser::onText(void* ud, const XML_Char* s, int len) { static_cast<Parser*>(ud)->characters(s, len); }

uint8_t Parser::contextIndent() const {
  int i = 0;
  if (epigraph_ > 0) i++;
  if (cite_ > 0) i++;
  if (poem_ > 0) i++;
  return static_cast<uint8_t>(i > 3 ? 3 : i);
}

void Parser::startElement(const char* name, const char** atts) {
  if (failed_) return;
  if (st_.size() >= kMaxStackDepth) {
    LOG_ERR(kTag, "XML nesting too deep");
    fail();
    return;
  }
  const El e = classify(name);
  const El parent = st_.empty() ? E_Other : st_.back();
  st_.push_back(e);

  switch (e) {
    case E_TitleInfo:
      titleInfo_++;
      break;
    case E_Author:
      for (auto& p : authorParts_) p.clear();
      break;
    case E_First:
    case E_Middle:
    case E_Last:
    case E_Nick:
      if (titleInfo_ > 0 && parent == E_Author) {
        cap_ = e == E_First ? Cap::First : e == E_Middle ? Cap::Middle : e == E_Last ? Cap::Last : Cap::Nick;
        capAcc_.clear();
      }
      break;
    case E_BookTitle:
      if (titleInfo_ > 0 && parent == E_TitleInfo) {
        cap_ = Cap::BookTitle;
        capAcc_.clear();
      }
      break;
    case E_Lang:
      if (titleInfo_ > 0 && parent == E_TitleInfo) {
        cap_ = Cap::Lang;
        capAcc_.clear();
      }
      break;
    case E_Annotation:
      if (titleInfo_ > 0 && bodyDepth_ == 0) {
        annDesc_++;
      } else if (bodyDepth_ > 0) {
        flushBlock();
        annBody_++;
      }
      break;
    case E_Image:
      if (titleInfo_ > 0 && parent == E_Coverpage && res_.meta.coverId.empty()) {
        if (const char* href = hrefAttr(atts)) {
          res_.meta.coverId = (href[0] == '#') ? href + 1 : href;
        }
      }
      break;
    case E_Sequence:
      if (titleInfo_ > 0 && !seriesDone_) {
        if (const char* n = attr(atts, "name")) res_.meta.series.assign(n, strnlen(n, kMaxAuthorBytes));
        if (const char* num = attr(atts, "number")) res_.meta.seriesIndex.assign(num, strnlen(num, kMaxTitleBytes));
        truncateUtf8(res_.meta.series, kMaxTitleBytes);
        seriesDone_ = true;
      }
      break;
    case E_Binary:
      if (!coverDone_ && !res_.meta.coverId.empty()) {
        const char* id = attr(atts, "id");
        if (id && res_.meta.coverId == id) startCover();
      }
      break;
    case E_Body: {
      if (bodyDepth_ > 0) break;  // nested body: not valid FB2, treated as plain content
      bodyDepth_++;
      bodyStart_ = body_.total();
      const char* n = attr(atts, "name");
      bodyNotes_ = n && std::strcmp(n, "notes") == 0;
      bodyTitle_.clear();
      secs_.clear();
      secStack_.clear();
      break;
    }
    case E_Section:
      if (bodyDepth_ == 0) break;
      flushBlock();
      if (!bodyNotes_) {
        const int parentIdx = secStack_.empty() ? -1 : secStack_.back();
        if (res_.toc.size() + secs_.size() < kMaxTocEntries) {
          Sec s;
          s.start = body_.total();
          s.depth = static_cast<uint8_t>(secStack_.size() + 1 > 255 ? 255 : secStack_.size() + 1);
          s.parent = parentIdx;
          if (parentIdx >= 0) secs_[static_cast<size_t>(parentIdx)].children++;
          secs_.push_back(std::move(s));
          secStack_.push_back(static_cast<int>(secs_.size()) - 1);
        } else {
          secStack_.push_back(-1);  // too many sections: its text just belongs to the enclosing one
        }
      }
      break;
    case E_Title:
      if (bodyDepth_ == 0) break;
      flushBlock();
      if (parent == E_Section || parent == E_Body) {
        titleKind_ = 1;
        if (parent == E_Body) {
          titleTarget_ = -1;
        } else if (!bodyNotes_ && !secStack_.empty() && secStack_.back() >= 0) {
          titleTarget_ = secStack_.back();
        } else {
          titleTarget_ = -2;
        }
      } else {
        titleKind_ = 2;
        titleTarget_ = -2;
      }
      break;
    case E_Epigraph:
      if (bodyDepth_ == 0) break;
      flushBlock();
      epigraph_++;
      break;
    case E_Poem:
      if (bodyDepth_ == 0) break;
      flushBlock();
      poem_++;
      break;
    case E_Cite:
      if (bodyDepth_ == 0) break;
      flushBlock();
      cite_++;
      break;
    case E_Stanza:
      if (bodyDepth_ == 0) break;
      flushBlock();
      break;
    case E_P:
      if (annDesc_ > 0 && bodyDepth_ == 0) {
        cap_ = Cap::AnnotationP;
        capAcc_.clear();
      } else if (bodyDepth_ > 0) {
        if (titleKind_ == 1) {
          const int lvl = static_cast<int>(secStack_.size()) - 1;
          beginBlock(Block::Title, static_cast<uint8_t>(lvl < 0 ? 0 : lvl > 3 ? 3 : lvl));
        } else if (titleKind_ == 2) {
          beginBlock(Block::Subtitle, contextIndent());
        } else if (annBody_ > 0) {
          beginBlock(Block::Annotation, contextIndent());
        } else if (epigraph_ > 0) {
          beginBlock(Block::Epigraph, contextIndent());
        } else if (cite_ > 0) {
          beginBlock(Block::Cite, contextIndent());
        } else {
          beginBlock(Block::Paragraph, contextIndent());
        }
      }
      break;
    case E_V:
      if (bodyDepth_ > 0) beginBlock(Block::Verse, contextIndent());
      break;
    case E_Subtitle:
      if (bodyDepth_ > 0) beginBlock(Block::Subtitle, contextIndent());
      break;
    case E_TextAuthor:
      if (bodyDepth_ > 0) beginBlock(Block::TextAuthor, contextIndent());
      break;
    case E_EmptyLine:
      if (bodyDepth_ > 0) {
        flushBlock();
        writeRecord(Block::EmptyLine, 0, false, std::string());
      }
      break;
    case E_Table:
      if (bodyDepth_ > 0) flushBlock();
      break;
    case E_Tr:
      if (bodyDepth_ > 0) beginBlock(Block::Paragraph, contextIndent());
      break;
    case E_Td:
      if (bodyDepth_ > 0 && blockOpen_ && acc_.visible && acc_.s.size() < acc_.cap) {
        acc_.pendingSpace = false;
        acc_.s += " | ";
      }
      break;
    case E_Emphasis:
      if (++italicDepth_ == 1 && blockOpen_) acc_.marker(kItalicOn, true);
      break;
    case E_Strong:
      if (++boldDepth_ == 1 && blockOpen_) acc_.marker(kBoldOn, true);
      break;
    default:
      break;
  }
}

void Parser::endElement() {
  if (failed_ || st_.empty()) return;
  const El e = st_.back();
  st_.pop_back();

  switch (e) {
    case E_TitleInfo:
      titleInfo_--;
      break;
    case E_Author:
      if (titleInfo_ > 0) {
        std::string who;
        for (int k = 0; k < 3; k++) {  // first, middle, last
          if (authorParts_[k].empty()) continue;
          if (!who.empty()) who += ' ';
          who += authorParts_[k];
        }
        if (who.empty()) who = authorParts_[3];  // nickname
        if (!who.empty() && res_.meta.author.size() < kMaxAuthorBytes) {
          if (!res_.meta.author.empty()) res_.meta.author += "; ";
          res_.meta.author += who;
          truncateUtf8(res_.meta.author, kMaxAuthorBytes);
        }
      }
      break;
    case E_First:
    case E_Middle:
    case E_Last:
    case E_Nick:
      if (cap_ == Cap::First || cap_ == Cap::Middle || cap_ == Cap::Last || cap_ == Cap::Nick) {
        const int k = cap_ == Cap::First ? 0 : cap_ == Cap::Middle ? 1 : cap_ == Cap::Last ? 2 : 3;
        authorParts_[k] = capAcc_.s;
        cap_ = Cap::None;
      }
      break;
    case E_BookTitle:
      if (cap_ == Cap::BookTitle) {
        if (res_.meta.title.empty()) res_.meta.title = capAcc_.s;
        truncateUtf8(res_.meta.title, kMaxTitleBytes);
        cap_ = Cap::None;
      }
      break;
    case E_Lang:
      if (cap_ == Cap::Lang) {
        if (res_.meta.lang.empty()) res_.meta.lang = capAcc_.s;
        cap_ = Cap::None;
      }
      break;
    case E_Annotation:
      if (annDesc_ > 0 && bodyDepth_ == 0) {
        annDesc_--;
      } else if (annBody_ > 0) {
        flushBlock();
        annBody_--;
      }
      break;
    case E_P:
      if (cap_ == Cap::AnnotationP) {
        if (capAcc_.visible && res_.meta.annotation.size() < kMaxAnnotationBytes) {
          res_.meta.annotation += capAcc_.s;
          res_.meta.annotation += '\n';
        }
        cap_ = Cap::None;
      } else if (bodyDepth_ > 0) {
        flushBlock();
      }
      break;
    case E_V:
    case E_Subtitle:
    case E_TextAuthor:
    case E_Tr:
      if (bodyDepth_ > 0) flushBlock();
      break;
    case E_Title:
      if (bodyDepth_ > 0) {
        flushBlock();
        titleKind_ = 0;
        titleTarget_ = -2;
      }
      break;
    case E_Epigraph:
      if (bodyDepth_ > 0) {
        flushBlock();
        if (epigraph_ > 0) epigraph_--;
      }
      break;
    case E_Poem:
      if (bodyDepth_ > 0) {
        flushBlock();
        if (poem_ > 0) poem_--;
      }
      break;
    case E_Cite:
      if (bodyDepth_ > 0) {
        flushBlock();
        if (cite_ > 0) cite_--;
      }
      break;
    case E_Stanza:
      if (bodyDepth_ > 0) {
        flushBlock();
        writeRecord(Block::EmptyLine, 0, false, std::string());  // gap between stanzas
      }
      break;
    case E_Table:
      if (bodyDepth_ > 0) flushBlock();
      break;
    case E_Emphasis:
      if (italicDepth_ > 0 && --italicDepth_ == 0 && blockOpen_) acc_.marker(kItalicOff, false);
      break;
    case E_Strong:
      if (boldDepth_ > 0 && --boldDepth_ == 0 && blockOpen_) acc_.marker(kBoldOff, false);
      break;
    case E_Section:
      if (bodyDepth_ > 0) {
        flushBlock();
        if (!bodyNotes_ && !secStack_.empty()) secStack_.pop_back();
      }
      break;
    case E_Body:
      if (bodyDepth_ == 1) {
        flushBlock();
        finalizeBody();
        bodyDepth_ = 0;
        titleKind_ = 0;
        epigraph_ = poem_ = cite_ = annBody_ = 0;
        boldDepth_ = italicDepth_ = 0;
      }
      break;
    case E_Binary:
      if (coverActive_) finishCover();
      break;
    default:
      break;
  }
}

void Parser::characters(const char* s, int len) {
  if (failed_ || len <= 0) return;
  if (coverActive_) {
    feedBase64(s, len);
    return;
  }
  if (cap_ != Cap::None) {
    for (int i = 0; i < len; i++) capAcc_.put(static_cast<unsigned char>(s[i]));
    return;
  }
  if (bodyDepth_ == 0) return;

  if (!blockOpen_) {
    bool any = false;
    for (int i = 0; i < len && !any; i++) {
      const unsigned char c = static_cast<unsigned char>(s[i]);
      any = c > ' ';
    }
    if (!any) return;
    // Stray text outside <p> (non-standard files): give it a block of the matching kind.
    if (titleKind_ == 1) {
      beginBlock(Block::Title, 0);
    } else if (titleKind_ == 2) {
      beginBlock(Block::Subtitle, contextIndent());
    } else {
      beginBlock(annBody_ > 0 ? Block::Annotation : Block::Paragraph, contextIndent());
    }
  }

  for (int i = 0; i < len; i++) {
    const unsigned char c = static_cast<unsigned char>(s[i]);
    const bool ws = c == ' ' || c == '\t' || c == '\n' || c == '\r';
    // Very long paragraphs are cut into records of bounded size.
    if (ws ? (acc_.visible && acc_.s.size() >= kSoftSplitBytes)
           : (acc_.s.size() >= kHardSplitBytes && (c & 0xC0) != 0x80 && c >= 0x20)) {
      splitBlock();
    }
    acc_.put(c);
  }
}

// ---------------------------------------------------------------------------------------------------------------
// Blocks

void Parser::beginBlock(Block b, uint8_t indent, bool continuation) {
  flushBlock();
  blockOpen_ = true;
  curBlock_ = b;
  curIndent_ = indent;
  curCont_ = continuation;
  acc_.clear();
  if (boldDepth_ > 0) acc_.s.push_back(kBoldOn);
  if (italicDepth_ > 0) acc_.s.push_back(kItalicOn);
}

void Parser::splitBlock() {
  const Block b = curBlock_;
  const uint8_t ind = curIndent_;
  flushBlock();
  beginBlock(b, ind, true);
}

void Parser::markDirect(Block b) {
  if (b != Block::Paragraph && b != Block::Verse && b != Block::Cite && b != Block::Subtitle) return;
  if (bodyNotes_ || secStack_.empty() || secStack_.back() < 0) return;
  secs_[static_cast<size_t>(secStack_.back())].direct = true;
}

void Parser::writeRecord(Block b, uint8_t indent, bool continuation, const std::string& text) {
  const size_t n = text.size() > kMaxRecordText ? kMaxRecordText : text.size();
  uint8_t hdr[kRecordHeaderSize];
  hdr[0] = static_cast<uint8_t>(b);
  hdr[1] = static_cast<uint8_t>((indent & 0x03) | (continuation ? 0x80 : 0));
  putU16(hdr + 2, static_cast<uint16_t>(n));
  body_.write(hdr, sizeof(hdr));
  if (n > 0) body_.write(text.data(), n);
  markDirect(b);
  if (!body_.ok()) fail();
}

void Parser::addTitleText(const std::string& marked) {
  std::string plain;
  plain.reserve(marked.size());
  for (char c : marked) {
    if (static_cast<unsigned char>(c) >= 0x20) plain.push_back(c);
  }
  std::string* target = nullptr;
  if (titleTarget_ == -1) {
    target = &bodyTitle_;
  } else if (titleTarget_ >= 0 && static_cast<size_t>(titleTarget_) < secs_.size()) {
    target = &secs_[static_cast<size_t>(titleTarget_)].title;
  }
  if (!target || target->size() >= kMaxTitleBytes) return;
  if (!target->empty()) target->push_back(' ');
  target->append(plain);
  truncateUtf8(*target, kMaxTitleBytes);
}

void Parser::flushBlock() {
  if (!blockOpen_) return;
  blockOpen_ = false;
  if (acc_.visible) {
    if (boldDepth_ > 0) acc_.s.push_back(kBoldOff);
    if (italicDepth_ > 0) acc_.s.push_back(kItalicOff);
    if (curBlock_ == Block::Title && titleKind_ == 1) addTitleText(acc_.s);
    writeRecord(curBlock_, curIndent_, curCont_, acc_.s);
  }
  acc_.clear();
}

// Called at </body>. Turns the sections seen in this body into toc entries and reading sections.
void Parser::finalizeBody() {
  const uint32_t bodyEnd = body_.total();
  auto addToc = [&](const std::string& title, uint32_t off, uint8_t depth) -> uint16_t {
    TocItem t;
    t.title = title;
    t.offset = off;
    t.depth = depth;
    res_.toc.push_back(std::move(t));
    return static_cast<uint16_t>(res_.toc.size() - 1);
  };

  if (bodyEnd <= bodyStart_) {  // nothing readable in this body
    secs_.clear();
    secStack_.clear();
    return;
  }

  if (bodyNotes_) {
    std::string t = bodyTitle_.empty() ? std::string("Notes") : bodyTitle_;
    const uint16_t ti = addToc(t, bodyStart_, 0);
    unitStart_.push_back(bodyStart_);
    unitToc_.push_back(ti);
  } else if (secs_.empty()) {
    // Text directly in <body>: one reading section.
    std::string t = !bodyTitle_.empty() ? bodyTitle_ : res_.meta.title;
    const uint16_t ti = addToc(t, bodyStart_, 0);
    unitStart_.push_back(bodyStart_);
    unitToc_.push_back(ti);
  } else {
    const size_t tocBase = res_.toc.size();
    for (const Sec& s : secs_) addToc(s.title, s.start, static_cast<uint8_t>(s.depth - 1));

    // Reading sections: normally the top level sections. If the whole body is ONE wrapper section that
    // holds only subsections, use the subsections instead.
    std::vector<size_t> tops;
    for (size_t i = 0; i < secs_.size(); i++) {
      if (secs_[i].depth == 1) tops.push_back(i);
    }
    std::vector<size_t> units;
    if (tops.size() == 1 && !secs_[tops[0]].direct && secs_[tops[0]].children >= 2) {
      for (size_t i = 0; i < secs_.size(); i++) {
        if (secs_[i].parent == static_cast<int>(tops[0])) units.push_back(i);
      }
    } else {
      units = tops;
    }
    for (size_t k = 0; k < units.size(); k++) {
      // The first reading section also owns whatever precedes it (body title, epigraphs, wrapper title).
      unitStart_.push_back(k == 0 ? bodyStart_ : secs_[units[k]].start);
      unitToc_.push_back(static_cast<uint16_t>(tocBase + units[k]));
    }
  }
  secs_.clear();
  secStack_.clear();
}

// ---------------------------------------------------------------------------------------------------------------
// Cover (base64 <binary>, decoded straight to the SD card)

void Parser::startCover() {
  if (!coverOut_.open(cachePath_ + "/cover.tmp")) return;
  coverActive_ = true;
  b64acc_ = 0;
  b64n_ = 0;
  b64end_ = false;
  coverBytes_ = 0;
  std::memset(coverHead_, 0, sizeof(coverHead_));
}

void Parser::emitByte(uint8_t b) {
  if (coverBytes_ < sizeof(coverHead_)) coverHead_[coverBytes_] = b;
  coverBytes_++;
  if (coverBytes_ > kMaxCoverBytes) return;  // oversized: keep counting, finishCover() drops it
  coverOut_.write(&b, 1);
}

void Parser::feedBase64(const char* s, int len) {
  for (int i = 0; i < len && !b64end_; i++) {
    const char c = s[i];
    int v;
    if (c >= 'A' && c <= 'Z') {
      v = c - 'A';
    } else if (c >= 'a' && c <= 'z') {
      v = c - 'a' + 26;
    } else if (c >= '0' && c <= '9') {
      v = c - '0' + 52;
    } else if (c == '+' || c == '-') {
      v = 62;
    } else if (c == '/' || c == '_') {
      v = 63;
    } else if (c == '=') {
      b64end_ = true;
      break;
    } else {
      continue;  // whitespace and anything else
    }
    b64acc_ = (b64acc_ << 6) | static_cast<uint32_t>(v);
    if (++b64n_ == 4) {
      emitByte(static_cast<uint8_t>(b64acc_ >> 16));
      emitByte(static_cast<uint8_t>(b64acc_ >> 8));
      emitByte(static_cast<uint8_t>(b64acc_));
      b64acc_ = 0;
      b64n_ = 0;
    }
  }
}

void Parser::finishCover() {
  coverActive_ = false;
  coverDone_ = true;
  // Partial group at the end (padding '=' or missing padding).
  if (b64n_ == 2) {
    emitByte(static_cast<uint8_t>(b64acc_ >> 4));
  } else if (b64n_ == 3) {
    emitByte(static_cast<uint8_t>(b64acc_ >> 10));
    emitByte(static_cast<uint8_t>(b64acc_ >> 2));
  }
  b64n_ = 0;
  const bool ok = coverOut_.close();
  const std::string tmp = cachePath_ + "/cover.tmp";
  const bool jpg = coverHead_[0] == 0xFF && coverHead_[1] == 0xD8;
  const bool png = coverHead_[0] == 0x89 && coverHead_[1] == 0x50 && coverHead_[2] == 0x4E && coverHead_[3] == 0x47;
  if (!ok || coverBytes_ < 64 || coverBytes_ > kMaxCoverBytes || (!jpg && !png)) {
    LOG_ERR(kTag, "Cover ignored (%lu bytes, jpg=%d png=%d)", static_cast<unsigned long>(coverBytes_), jpg, png);
    Storage.remove(tmp.c_str());
    return;
  }
  const std::string dest = cachePath_ + (png ? "/cover.png" : "/cover.jpg");
  if (Storage.rename(tmp.c_str(), dest.c_str())) {
    res_.meta.hasCover = true;
    res_.coverIsPng = png;
  } else {
    Storage.remove(tmp.c_str());
  }
}

}  // namespace

bool buildFb2(const std::string& sourcePath, const std::string& cachePath, BuildResult& out,
              bool (*progress)(int, void*), void* ctx) {
  out = BuildResult();
  Parser parser(cachePath, out, progress, ctx);
  return parser.run(sourcePath);
}

}  // namespace fb2

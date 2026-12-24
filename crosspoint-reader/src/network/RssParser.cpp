#include "RssParser.h"

#include <Logging.h>

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "Fb2Encoding.h"

namespace rss {

namespace {

// ---- expat memory in PSRAM ------------------------------------------------------------------------------
void* psMalloc(size_t n) {
  void* p = heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  return p ? p : heap_caps_malloc(n, MALLOC_CAP_8BIT);
}
void* psRealloc(void* p, size_t n) {
  void* q = heap_caps_realloc(p, n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  return q ? q : heap_caps_realloc(p, n, MALLOC_CAP_8BIT);
}
void psFree(void* p) { heap_caps_free(p); }
const XML_Memory_Handling_Suite kPsramSuite = {psMalloc, psRealloc, psFree};

// ---- names -----------------------------------------------------------------------------------------------
// Expat runs without namespace processing (like the OPDS parser), so names arrive as written ("dc:date").
// Feed vocabularies are matched by their usual prefixes; media:title, media:content etc. must NOT match.
bool is(const char* name, const char* expected) { return std::strcmp(name, expected) == 0; }
bool isAtom(const char* name, const char* local) {
  if (is(name, local)) return true;
  return std::strncmp(name, "atom:", 5) == 0 && is(name + 5, local);
}
const char* attr(const char** atts, const char* name) {
  for (int i = 0; atts && atts[i]; i += 2) {
    if (std::strcmp(atts[i], name) == 0) return atts[i + 1];
  }
  return nullptr;
}
const char* localName(const char* name) {
  const char* c = std::strchr(name, ':');
  return c ? c + 1 : name;
}

template <typename Str>
void appendBounded(Str& s, const char* d, size_t n, size_t cap) {
  if (s.size() >= cap) return;
  const size_t room = cap - s.size();
  s.append(d, n < room ? n : room);
}

template <typename Str>
void trim(Str& s) {
  size_t a = 0, b = s.size();
  while (a < b && static_cast<unsigned char>(s[a]) <= 0x20) a++;
  while (b > a && static_cast<unsigned char>(s[b - 1]) <= 0x20) b--;
  if (a > 0 || b < s.size()) s = s.substr(a, b - a);
}

// width="1" / height="0": a tracking pixel, not a picture.
bool tinyDimension(const char* v) {
  if (!v) return false;
  while (*v == ' ') v++;
  if (*v < '0' || *v > '9') return false;
  return std::atoi(v) <= 2;
}

bool isImageType(const char* type) { return type && std::strncmp(type, "image/", 6) == 0; }

}  // namespace

// ---- RssItem ---------------------------------------------------------------------------------------------

void RssItem::reset() {
  title.clear();
  link.clear();
  id.clear();
  dateText.clear();
  published = 0;
  summary.clear();
  content.clear();
  summaryKind = BodyKind::Html;
  contentKind = BodyKind::Html;
  image.clear();
  imageRank = 0;
}

uint32_t RssItem::identityHash() const {
  if (!id.empty()) return fnv1a32(id.data(), id.size());
  if (!link.empty()) return fnv1a32(link.data(), link.size());
  uint32_t h = fnv1a32(title.data(), title.size());
  return fnv1a32(dateText.data(), dateText.size(), h);
}

// ---- RssParser -------------------------------------------------------------------------------------------

RssParser::RssParser(ItemCallback onItem, const size_t maxItems) : onItem_(std::move(onItem)), maxItems_(maxItems) {
  item_.summary.setLimit(MAX_SUMMARY_BYTES);
  item_.content.setLimit(MAX_CONTENT_BYTES);
  parser_ = XML_ParserCreate_MM(nullptr, &kPsramSuite, nullptr);
  if (!parser_) {
    failed_ = true;
    error_ = "out of memory";
    LOG_ERR("RSS", "expat: out of memory");
    return;
  }
  XML_SetUserData(parser_, this);
  XML_SetElementHandler(parser_, onStart, onEnd);
  XML_SetCharacterDataHandler(parser_, onText);
  XML_SetSkippedEntityHandler(parser_, onSkippedEntity);
  XML_SetUnknownEncodingHandler(parser_, fb2::fb2UnknownEncoding, nullptr);  // cp1251, KOI8-R, cp1252
}

RssParser::~RssParser() {
  if (parser_) {
    XML_SetElementHandler(parser_, nullptr, nullptr);
    XML_SetCharacterDataHandler(parser_, nullptr);
    XML_ParserFree(parser_);
    parser_ = nullptr;
  }
}

bool RssParser::write(const uint8_t* data, size_t len) {
  if (failed_ || stopped_ || !parser_) return false;
  constexpr size_t kChunk = 1024;
  while (len > 0) {
    const size_t n = len < kChunk ? len : kChunk;
    void* buf = XML_GetBuffer(parser_, static_cast<int>(n));
    if (!buf) {
      failed_ = true;
      error_ = "out of memory";
      return false;
    }
    std::memcpy(buf, data, n);
    if (XML_ParseBuffer(parser_, static_cast<int>(n), XML_FALSE) == XML_STATUS_ERROR) {
      if (stopped_) return false;  // stopped on purpose (XML_ERROR_ABORTED)
      failed_ = true;
      error_ = XML_ErrorString(XML_GetErrorCode(parser_));
      LOG_INF("RSS", "XML error at line %lu: %s (%u items so far)", (unsigned long)XML_GetCurrentLineNumber(parser_),
              error_, (unsigned)items_);
      return false;
    }
    data += n;
    len -= n;
  }
  return true;
}

bool RssParser::finish() {
  if (!failed_ && !stopped_ && parser_) {
    if (XML_ParseBuffer(parser_, 0, XML_TRUE) == XML_STATUS_ERROR && !stopped_) {
      failed_ = true;
      error_ = XML_ErrorString(XML_GetErrorCode(parser_));
    }
  }
  if (format_ == FeedFormat::Unknown) {
    if (!failed_) error_ = sawRoot_ ? "not a feed" : "empty answer";
    return false;
  }
  return stopped_ || !failed_ || items_ > 0;
}

void RssParser::stop() {
  if (stopped_) return;
  stopped_ = true;
  if (parser_) XML_StopParser(parser_, XML_FALSE);
}

void XMLCALL RssParser::onStart(void* user, const XML_Char* name, const XML_Char** atts) {
  static_cast<RssParser*>(user)->start(name, atts);
}
void XMLCALL RssParser::onEnd(void* user, const XML_Char* name) { static_cast<RssParser*>(user)->end(name); }
void XMLCALL RssParser::onText(void* user, const XML_Char* s, int len) {
  if (len > 0) static_cast<RssParser*>(user)->text(s, static_cast<size_t>(len));
}
// Only reached for documents with a DTD; a common HTML entity in a feed without one is a well-formedness
// error in expat (the items before it are kept, see finish()).
void XMLCALL RssParser::onSkippedEntity(void* user, const XML_Char* name, int isParameterEntity) {
  if (isParameterEntity || !name) return;
  auto* self = static_cast<RssParser*>(user);
  if (std::strcmp(name, "nbsp") == 0) self->text(" ", 1);
}

void RssParser::beginField(const Field f, const BodyKind kind, const bool xhtml) {
  field_ = f;
  fieldDepth_ = depth_;
  xhtml_ = xhtml;
  if (f == Field::Summary) {
    item_.summary.clear();
    item_.summaryKind = kind;
  } else if (f == Field::Content) {
    item_.content.clear();
    item_.contentKind = kind;
  }
}

void RssParser::start(const char* name, const char** atts) {
  depth_++;
  if (stopped_) return;

  if (!sawRoot_) {
    sawRoot_ = true;
    if (is(name, "rss")) {
      format_ = FeedFormat::Rss;
    } else if (isAtom(name, "feed")) {
      format_ = FeedFormat::Atom;
      headerDepth_ = depth_;
    } else if (is(name, "rdf:RDF") || is(name, "RDF")) {
      format_ = FeedFormat::Rdf;
    } else {
      LOG_INF("RSS", "root element <%s> is not a feed", name);
      stop();
      return;
    }
    return;
  }

  // Inside an Atom xhtml body: keep the markup (tag names only) for RssText.
  if (field_ != Field::None && xhtml_ && depth_ > fieldDepth_) {
    // The re-serialized markup keeps tag names only: take an <img> picture here, while its attributes exist.
    if (itemDepth_ >= 0 && item_.imageRank < 1 && std::strcmp(localName(name), "img") == 0 &&
        !tinyDimension(attr(atts, "width")) && !tinyDimension(attr(atts, "height"))) {
      const char* src = attr(atts, "src");
      if (src && RssText::imageAcceptable(src, nullptr)) offerImage(src, 1);
    }
    PsBuffer& b = field_ == Field::Summary ? item_.summary : item_.content;
    b.push('<');
    b.append(localName(name));
    b.push('>');
    return;
  }
  if (field_ != Field::None) return;  // markup inside a text field (invalid, ignore)

  if (itemDepth_ < 0) {
    if ((is(name, "item") || isAtom(name, "entry")) && format_ != FeedFormat::Unknown) {
      itemDepth_ = depth_;
      item_.reset();
      updatedText_.clear();
      return;
    }
    if (headerDepth_ < 0 && is(name, "channel")) {
      headerDepth_ = depth_;
      return;
    }
    if (depth_ == headerDepth_ + 1) {
      if (isAtom(name, "title") && feedTitle_.empty()) {
        beginField(Field::FeedTitle, BodyKind::Text, false);
      } else if (isAtom(name, "link")) {
        const char* href = attr(atts, "href");
        const char* rel = attr(atts, "rel");
        if (href) {
          if ((!rel || is(rel, "alternate")) && siteLink_.empty()) siteLink_.assign(href, strnlen(href, MAX_LINK_BYTES));
        } else if (siteLink_.empty()) {
          beginField(Field::FeedLink, BodyKind::Text, false);
        }
      }
    }
    return;
  }

  // Pictures (Media RSS may nest them in <media:group>, so any depth inside the item).
  if (is(name, "media:thumbnail")) {
    const char* url = attr(atts, "url");
    if (url && RssText::imageAcceptable(url, attr(atts, "type"))) offerImage(url, 4);
    return;
  }
  if (is(name, "media:content")) {
    const char* url = attr(atts, "url");
    const char* medium = attr(atts, "medium");
    const char* type = attr(atts, "type");
    const bool image = (medium && is(medium, "image")) || isImageType(type);
    const bool other = (medium && !is(medium, "image")) || (type && *type && !isImageType(type));
    if (url && image && !other && RssText::imageAcceptable(url, type)) offerImage(url, 3);
    return;
  }
  if (is(name, "enclosure")) {
    const char* url = attr(atts, "url");
    const char* type = attr(atts, "type");
    if (url && isImageType(type) && RssText::imageAcceptable(url, type)) offerImage(url, 2);
    return;
  }

  if (depth_ != itemDepth_ + 1) return;  // only direct children of the item

  if (isAtom(name, "title")) {
    item_.title.clear();
    beginField(Field::Title, BodyKind::Text, false);
  } else if (isAtom(name, "link")) {
    const char* href = attr(atts, "href");
    if (href) {
      const char* rel = attr(atts, "rel");
      const bool alternate = !rel || is(rel, "alternate");
      if (alternate && (item_.link.empty() || rel)) item_.link.assign(href, strnlen(href, MAX_LINK_BYTES));
      if (rel && is(rel, "enclosure")) {  // Atom enclosure
        const char* type = attr(atts, "type");
        if (isImageType(type) && RssText::imageAcceptable(href, type)) offerImage(href, 2);
      }
    } else {
      item_.link.clear();
      beginField(Field::Link, BodyKind::Text, false);
    }
  } else if (is(name, "guid") || isAtom(name, "id")) {
    item_.id.clear();
    beginField(Field::Id, BodyKind::Text, false);
  } else if (is(name, "pubDate") || is(name, "dc:date") || isAtom(name, "published") || isAtom(name, "issued")) {
    item_.dateText.clear();
    beginField(Field::Date, BodyKind::Text, false);
  } else if (isAtom(name, "updated") || isAtom(name, "modified")) {
    updatedText_.clear();
    beginField(Field::Updated, BodyKind::Text, false);
  } else if (is(name, "description") || isAtom(name, "summary")) {
    const char* type = attr(atts, "type");
    const bool atom = !is(name, "description");
    // RSS description is always (escaped) HTML; Atom text constructs default to plain text.
    const bool xhtml = atom && type && is(type, "xhtml");
    const bool html = !atom || (type && (is(type, "html") || is(type, "text/html"))) || xhtml;
    beginField(Field::Summary, html ? BodyKind::Html : BodyKind::Text, xhtml);
  } else if (is(name, "content:encoded") || isAtom(name, "content")) {
    const char* type = attr(atts, "type");
    if (!is(name, "content:encoded") && attr(atts, "src")) return;  // out-of-line content: nothing to keep
    const bool encoded = is(name, "content:encoded");
    const bool xhtml = !encoded && type && is(type, "xhtml");
    const bool html = encoded || xhtml || (type && (is(type, "html") || is(type, "text/html")));
    beginField(Field::Content, html ? BodyKind::Html : BodyKind::Text, xhtml);
  }
}

void RssParser::end(const char* name) {
  if (!stopped_) {
    if (field_ != Field::None && xhtml_ && depth_ > fieldDepth_) {
      PsBuffer& b = field_ == Field::Summary ? item_.summary : item_.content;
      b.append("</");
      b.append(localName(name));
      b.push('>');
    } else if (field_ != Field::None && depth_ == fieldDepth_) {
      switch (field_) {
        case Field::Title:
          trim(item_.title);
          break;
        case Field::Link:
          trim(item_.link);
          break;
        case Field::Id:
          trim(item_.id);
          break;
        case Field::Date:
          trim(item_.dateText);
          break;
        case Field::FeedTitle:
          trim(feedTitle_);
          break;
        case Field::FeedLink:
          trim(siteLink_);
          break;
        default:
          break;
      }
      field_ = Field::None;
      fieldDepth_ = -1;
      xhtml_ = false;
    } else if (depth_ == itemDepth_) {
      endItem();
    } else if (depth_ == headerDepth_) {
      headerDepth_ = -2;  // header closed (RSS 1.0 items follow <channel>)
    }
  }
  depth_--;
}

void RssParser::text(const char* s, const size_t len) {
  if (stopped_) return;
  switch (field_) {
    case Field::Title:
      appendBounded(item_.title, s, len, MAX_TITLE_BYTES);
      break;
    case Field::Link:
      appendBounded(item_.link, s, len, MAX_LINK_BYTES);
      break;
    case Field::Id:
      appendBounded(item_.id, s, len, MAX_ID_BYTES);
      break;
    case Field::Date:
      appendBounded(item_.dateText, s, len, MAX_DATE_BYTES);
      break;
    case Field::Updated:
      appendBounded(updatedText_, s, len, MAX_DATE_BYTES);
      break;
    case Field::FeedTitle:
      appendBounded(feedTitle_, s, len, MAX_TITLE_BYTES);
      break;
    case Field::FeedLink:
      appendBounded(siteLink_, s, len, MAX_LINK_BYTES);
      break;
    case Field::Summary:
    case Field::Content: {
      PsBuffer& b = field_ == Field::Summary ? item_.summary : item_.content;
      if (xhtml_) {
        RssText::appendEscaped(b, s, len);  // expat decoded the entities; RssText expects HTML
      } else {
        b.append(s, len);
      }
      break;
    }
    case Field::None:
      break;
  }
}

void RssParser::offerImage(const char* url, const uint8_t rank) {
  if (!url || rank <= item_.imageRank) return;  // the first picture of each kind wins
  while (*url && static_cast<unsigned char>(*url) <= 0x20) url++;
  size_t n = strnlen(url, MAX_IMAGE_URL_BYTES + 1);
  while (n > 0 && static_cast<unsigned char>(url[n - 1]) <= 0x20) n--;
  if (n == 0 || n > MAX_IMAGE_URL_BYTES) return;
  item_.image.assign(url, n);
  item_.imageRank = rank;
}

void RssParser::endItem() {
  itemDepth_ = -1;
  field_ = Field::None;
  fieldDepth_ = -1;
  xhtml_ = false;
  if (item_.dateText.empty() && !updatedText_.empty()) {
    item_.dateText = updatedText_;
    trim(item_.dateText);
  }
  item_.published = RssText::parseDate(item_.dateText.c_str());
  if (item_.title.empty() && item_.link.empty() && item_.body().empty()) return;  // nothing to show
  // No media element: the first picture of the HTML text (content first, then the summary).
  if (item_.imageRank == 0) {
    if (item_.contentKind == BodyKind::Html && !item_.content.empty() &&
        RssText::firstImage(item_.content.data(), item_.content.size(), item_.image, MAX_IMAGE_URL_BYTES)) {
      item_.imageRank = 1;
    } else if (item_.summaryKind == BodyKind::Html && !item_.summary.empty() &&
               RssText::firstImage(item_.summary.data(), item_.summary.size(), item_.image, MAX_IMAGE_URL_BYTES)) {
      item_.imageRank = 1;
    }
  }
  items_++;
  const bool more = onItem_ ? onItem_(item_) : true;
  item_.reset();
  if (!more || items_ >= maxItems_) stop();
}

// ---- RssText -----------------------------------------------------------------------------------------------

namespace RssText {

namespace {

struct NamedEntity {
  const char* name;
  uint32_t cp;
};
// The entities that survive one layer of XML decoding in real feeds.
const NamedEntity kEntities[] = {
    {"amp", '&'},      {"lt", '<'},       {"gt", '>'},       {"quot", '"'},     {"apos", '\''},
    {"nbsp", ' '},     {"mdash", 0x2014}, {"ndash", 0x2013}, {"hellip", 0x2026}, {"rsquo", 0x2019},
    {"lsquo", 0x2018}, {"rdquo", 0x201D}, {"ldquo", 0x201C}, {"laquo", 0x00AB}, {"raquo", 0x00BB},
    {"bull", 0x2022},  {"middot", 0x00B7}, {"copy", 0x00A9}, {"reg", 0x00AE},   {"trade", 0x2122},
    {"euro", 0x20AC},  {"pound", 0x00A3}, {"deg", 0x00B0},   {"times", 0x00D7}, {"shy", 0},
    {"zwnj", 0},       {"zwj", 0},        {"thinsp", ' '},   {"ensp", ' '},     {"emsp", ' '},
    {"auml", 0x00E4},  {"ouml", 0x00F6},  {"uuml", 0x00FC},  {"Auml", 0x00C4},  {"Ouml", 0x00D6},
    {"Uuml", 0x00DC},  {"szlig", 0x00DF}, {"eacute", 0x00E9}, {"egrave", 0x00E8}, {"agrave", 0x00E0},
    {"ccedil", 0x00E7}, {"iexcl", 0x00A1}, {"iquest", 0x00BF}, {"sect", 0x00A7}, {"para", 0x00B6},
};

size_t utf8Encode(uint32_t cp, char out[4]) {
  if (cp < 0x80) {
    out[0] = static_cast<char>(cp);
    return 1;
  }
  if (cp < 0x800) {
    out[0] = static_cast<char>(0xC0 | (cp >> 6));
    out[1] = static_cast<char>(0x80 | (cp & 0x3F));
    return 2;
  }
  if (cp < 0x10000) {
    if (cp >= 0xD800 && cp <= 0xDFFF) return 0;
    out[0] = static_cast<char>(0xE0 | (cp >> 12));
    out[1] = static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
    out[2] = static_cast<char>(0x80 | (cp & 0x3F));
    return 3;
  }
  if (cp > 0x10FFFF) return 0;
  out[0] = static_cast<char>(0xF0 | (cp >> 18));
  out[1] = static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
  out[2] = static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
  out[3] = static_cast<char>(0x80 | (cp & 0x3F));
  return 4;
}

// Elements whose whole subtree is dropped.
bool isSkipElement(const char* n) {
  static const char* const kSkip[] = {"script", "style",  "noscript", "iframe", "svg",      "form",   "nav",
                                      "aside",  "footer", "button",   "select", "textarea", "object", "video",
                                      "audio",  "template", "head",   "canvas", "map",      "math"};
  for (const char* s : kSkip)
    if (std::strcmp(n, s) == 0) return true;
  return false;
}

bool isBlockElement(const char* n) {
  static const char* const kBlock[] = {"p",      "div",   "br",     "ul",      "ol",     "blockquote", "pre",
                                       "tr",     "table", "thead",  "tbody",   "section", "article",   "header",
                                       "hr",     "dl",    "dt",     "dd",      "figure", "figcaption", "main",
                                       "center", "address", "details", "summary", "body", "html"};
  for (const char* s : kBlock)
    if (std::strcmp(n, s) == 0) return true;
  return false;
}

bool startsWithNoCase(const char* s, size_t n, const char* prefix) {
  const size_t pn = std::strlen(prefix);
  if (n < pn) return false;
  for (size_t i = 0; i < pn; i++) {
    if (std::tolower(static_cast<unsigned char>(s[i])) != std::tolower(static_cast<unsigned char>(prefix[i])))
      return false;
  }
  return true;
}

bool contains(const char* s, size_t n, const char* needle) {
  const size_t k = std::strlen(needle);
  for (size_t i = 0; i + k <= n; i++)
    if (std::memcmp(s + i, needle, k) == 0) return true;
  return false;
}

// Feed footers and teaser links that add nothing offline.
bool isBoilerplate(const char* p, size_t n) {
  if (startsWithNoCase(p, n, "The post ") && contains(p, n, "appeared first on")) return true;
  if (n > 80) return false;
  static const char* const kShort[] = {"Continue reading", "Read more",     "Read the full", "Read the rest",
                                       "Share this",       "Like this:",    "Click here to", "Advertisement",
                                       "Weiterlesen",      "Mehr lesen",    "View comments", "Comments"};
  for (const char* s : kShort)
    if (startsWithNoCase(p, n, s)) return true;
  return n == 7 && startsWithNoCase(p, n, "Related");
}

class Scanner {
 public:
  Scanner(PsBuffer* readable, PsString* plain, size_t plainMax) : out_(readable), plain_(plain), plainMax_(plainMax) {
    para_.setLimit(64 * 1024);
  }

  bool full() const { return full_; }

  void run(const char* in, const size_t n, const bool isHtml) {
    size_t i = 0;
    while (i < n && !full_) {
      const char c = in[i];
      if (isHtml && c == '<') {
        i = tag(in, n, i);
        continue;
      }
      if (skipDepth_ > 0) {
        i++;
        continue;
      }
      if (isHtml && c == '&') {
        i = entity(in, n, i);
        continue;
      }
      if (!isHtml && c == '\n') {  // plain text: a blank line ends a paragraph
        size_t j = i + 1;
        while (j < n && (in[j] == ' ' || in[j] == '\t' || in[j] == '\r')) j++;
        if (j < n && in[j] == '\n') {
          flush();
          i = j + 1;
          continue;
        }
      }
      addByte(c);
      i++;
    }
    flush();
  }

 private:
  void addByte(const char c) {
    if (static_cast<unsigned char>(c) <= 0x20) {
      space_ = !para_.empty();
      return;
    }
    if (space_) para_.push(' ');
    space_ = false;
    para_.push(c);
  }

  void addCodepoint(const uint32_t cp) {
    if (cp == 0) return;
    if (cp == ' ' || cp == 0xA0) {
      addByte(' ');
      return;
    }
    char u[4];
    const size_t k = utf8Encode(cp, u);
    for (size_t j = 0; j < k; j++) addByte(u[j]);
  }

  size_t entity(const char* in, const size_t n, const size_t i) {
    size_t j = i + 1;
    while (j < n && j - i <= 10 && in[j] != ';' && (std::isalnum(static_cast<unsigned char>(in[j])) || in[j] == '#')) j++;
    if (j >= n || in[j] != ';' || j == i + 1) {
      addByte('&');
      return i + 1;
    }
    char name[12];
    const size_t len = j - i - 1;
    std::memcpy(name, in + i + 1, len);
    name[len] = '\0';
    if (name[0] == '#') {
      const bool hex = len > 1 && (name[1] == 'x' || name[1] == 'X');
      const uint32_t cp = static_cast<uint32_t>(std::strtoul(name + (hex ? 2 : 1), nullptr, hex ? 16 : 10));
      addCodepoint(cp);
      return j + 1;
    }
    for (const auto& e : kEntities) {
      if (std::strcmp(name, e.name) == 0) {
        addCodepoint(e.cp);
        return j + 1;
      }
    }
    addByte('&');  // unknown: keep it literally
    return i + 1;
  }

  size_t tag(const char* in, const size_t n, const size_t i) {
    size_t j = i + 1;
    if (j >= n) return n;
    if (in[j] == '!') {
      if (n - i >= 4 && std::memcmp(in + i, "<!--", 4) == 0) {
        for (size_t k = i + 4; k + 2 < n; k++)
          if (in[k] == '-' && in[k + 1] == '-' && in[k + 2] == '>') return k + 3;
        return n;
      }
      if (n - i >= 9 && std::memcmp(in + i, "<![CDATA[", 9) == 0) {
        size_t k = i + 9;
        while (k + 2 < n && !(in[k] == ']' && in[k + 1] == ']' && in[k + 2] == '>')) {
          if (skipDepth_ == 0) addByte(in[k]);
          k++;
        }
        return k + 2 < n ? k + 3 : n;
      }
    }
    const bool closing = in[j] == '/';
    if (closing) j++;
    char name[16];
    size_t len = 0;
    while (j < n && (std::isalnum(static_cast<unsigned char>(in[j])) || in[j] == ':' || in[j] == '-')) {
      if (len + 1 < sizeof(name)) name[len++] = static_cast<char>(std::tolower(static_cast<unsigned char>(in[j])));
      j++;
    }
    name[len] = '\0';
    if (len == 0 && in[i + 1] != '!' && in[i + 1] != '?') {  // "a < b": not a tag
      if (skipDepth_ == 0) addByte('<');
      return i + 1;
    }
    // Find the end of the tag, honoring quoted attribute values.
    char quote = 0;
    size_t k = j;
    for (; k < n; k++) {
      const char c = in[k];
      if (quote) {
        if (c == quote) quote = 0;
      } else if (c == '"' || c == '\'') {
        quote = c;
      } else if (c == '>') {
        break;
      }
    }
    if (k >= n) return n;  // cut inside a tag
    const bool selfClosing = k > i && in[k - 1] == '/';
    const char* nm = std::strchr(name, ':') ? std::strchr(name, ':') + 1 : name;  // xhtml:p -> p

    if (skipDepth_ > 0) {
      if (std::strcmp(nm, skipName_) == 0) {
        if (closing)
          skipDepth_--;
        else if (!selfClosing)
          skipDepth_++;
      }
      return k + 1;
    }
    if (!closing && !selfClosing && isSkipElement(nm)) {
      std::strncpy(skipName_, nm, sizeof(skipName_) - 1);
      skipName_[sizeof(skipName_) - 1] = '\0';
      skipDepth_ = 1;
      return k + 1;
    }
    if (nm[0] == 'h' && nm[1] >= '1' && nm[1] <= '6' && nm[2] == '\0') {
      flush();
      tag_ = closing ? 0 : static_cast<uint8_t>(nm[1] - '0');
    } else if (std::strcmp(nm, "li") == 0) {
      flush();
      bullet_ = !closing;
    } else if (isBlockElement(nm)) {
      flush();
    } else if (std::strcmp(nm, "td") == 0 || std::strcmp(nm, "th") == 0) {
      space_ = !para_.empty();
    }
    return k + 1;
  }

  void flush() {
    if (para_.empty() || full_) {
      para_.clear();
      space_ = false;
      return;
    }
    const char* p = para_.data();
    const size_t n = para_.size();
    if (!isBoilerplate(p, n)) {
      if (out_) emitReadable(p, n);
      if (plain_) emitPlain(p, n);
    }
    para_.clear();
    space_ = false;
    bullet_ = false;
  }

  void emitReadable(const char* p, const size_t n) {
    // Room for the escapes (worst case grows, cut below) plus the closing marker.
    if (out_->size() + n + 24 > out_->limit()) {
      full_ = true;
      out_->append("<p>[\xE2\x80\xA6]</p>\n");
      return;
    }
    char open[5] = "<p>";
    char close[6] = "</p>";
    if (tag_ >= 1 && tag_ <= 6) {
      std::snprintf(open, sizeof(open), "<h%u>", static_cast<unsigned>(tag_));
      std::snprintf(close, sizeof(close), "</h%u>", static_cast<unsigned>(tag_));
    }
    out_->append(open);
    if (bullet_) out_->append("\xE2\x80\xA2 ");
    appendEscaped(*out_, p, n);
    out_->append(close);
    out_->push('\n');
    if (out_->truncated()) full_ = true;
  }

  void emitPlain(const char* p, const size_t n) {
    if (!plain_->empty()) plain_->push_back(' ');
    appendBounded(*plain_, p, n, plainMax_ + 4);
    if (plain_->size() >= plainMax_) {
      plain_->resize(utf8Prefix(plain_->data(), plain_->size(), plainMax_));
      full_ = true;
    }
  }

  PsBuffer* out_;
  PsString* plain_;
  size_t plainMax_;
  PsBuffer para_;  // current paragraph, decoded UTF-8 (escaped when emitted)
  uint8_t tag_ = 0;
  bool bullet_ = false;
  bool space_ = false;
  bool full_ = false;
  int skipDepth_ = 0;
  char skipName_[16] = {0};
};

// ---- dates ----------------------------------------------------------------------------------------------
int64_t daysFromCivil(int64_t y, unsigned m, unsigned d) {
  y -= m <= 2;
  const int64_t era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = static_cast<unsigned>(y - era * 400);
  const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + static_cast<int64_t>(doe) - 719468;
}

uint32_t toUnix(int y, int mo, int d, int h, int mi, int s, int offsetMinutes) {
  if (y < 1970 || y > 2105 || mo < 1 || mo > 12 || d < 1 || d > 31 || h > 24 || mi > 59 || s > 60) return 0;
  const int64_t t = daysFromCivil(y, static_cast<unsigned>(mo), static_cast<unsigned>(d)) * 86400 + h * 3600 +
                    mi * 60 + s - static_cast<int64_t>(offsetMinutes) * 60;
  return t > 0 && t < 0xFFFFFFFFLL ? static_cast<uint32_t>(t) : 0;
}

int readInt(const char*& p, int maxDigits) {
  int v = 0, k = 0;
  while (k < maxDigits && *p >= '0' && *p <= '9') {
    v = v * 10 + (*p++ - '0');
    k++;
  }
  return k ? v : -1;
}

int zoneOffset(const char* p) {
  while (*p == ' ') p++;
  if (*p == '+' || *p == '-') {
    const int sign = *p == '-' ? -1 : 1;
    p++;
    const int hh = readInt(p, 2);
    if (*p == ':') p++;
    int mm = readInt(p, 2);
    if (hh < 0) return 0;
    if (mm < 0) mm = 0;
    return sign * (hh * 60 + mm);
  }
  static const struct {
    const char* n;
    int off;
  } kZones[] = {{"EST", -300}, {"EDT", -240}, {"CST", -360}, {"CDT", -300}, {"MST", -420},
                {"MDT", -360}, {"PST", -480}, {"PDT", -420}, {"CET", 60},   {"CEST", 120}};
  for (const auto& z : kZones)
    if (std::strncmp(p, z.n, std::strlen(z.n)) == 0) return z.off;
  return 0;  // GMT, UT, UTC, Z, unknown
}

}  // namespace

void appendEscaped(PsBuffer& out, const char* s, const size_t n) {
  size_t run = 0;  // copy unescaped spans in one go
  for (size_t i = 0; i < n; i++) {
    const char c = s[i];
    const char* rep = c == '&' ? "&amp;" : c == '<' ? "&lt;" : c == '>' ? "&gt;" : nullptr;
    const bool ctrl = static_cast<unsigned char>(c) < 0x20;
    if (rep || ctrl) {
      if (i > run) out.append(s + run, i - run);
      if (rep)
        out.append(rep);
      else
        out.push(' ');
      run = i + 1;
    }
  }
  if (n > run) out.append(s + run, n - run);
}

bool toReadable(const char* in, const size_t n, const bool isHtml, PsBuffer& out) {
  Scanner scanner(&out, nullptr, 0);
  scanner.run(in, n, isHtml);
  return !scanner.full();
}

void toPlain(const char* in, const size_t n, const bool isHtml, PsString& out, const size_t maxBytes) {
  out.clear();
  Scanner scanner(nullptr, &out, maxBytes);
  scanner.run(in, n, isHtml);
}

uint32_t parseDate(const char* s) {
  if (!s) return 0;
  while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r') s++;
  const char* p = s;
  // RFC 3339: YYYY-MM-DD[THH:MM[:SS[.frac]]][Z|+hh:mm]
  if (std::isdigit(static_cast<unsigned char>(p[0])) && std::isdigit(static_cast<unsigned char>(p[1])) &&
      std::isdigit(static_cast<unsigned char>(p[2])) && std::isdigit(static_cast<unsigned char>(p[3])) && p[4] == '-') {
    const int y = readInt(p, 4);
    p++;
    const int mo = readInt(p, 2);
    if (*p == '-') p++;
    const int d = readInt(p, 2);
    int h = 0, mi = 0, sec = 0;
    if (*p == 'T' || *p == 't' || *p == ' ') {
      p++;
      h = readInt(p, 2);
      if (*p == ':') p++;
      mi = readInt(p, 2);
      if (*p == ':') {
        p++;
        sec = readInt(p, 2);
      }
      if (*p == '.' || *p == ',') {
        p++;
        while (*p >= '0' && *p <= '9') p++;
      }
      if (h < 0 || mi < 0) return 0;
      if (sec < 0) sec = 0;
    }
    return toUnix(y, mo, d, h, mi, sec, (*p == 'Z' || *p == 'z') ? 0 : zoneOffset(p));
  }
  // RFC 822: [Day,] DD Mon YYYY HH:MM[:SS] zone
  static const char* const kMonths[] = {"jan", "feb", "mar", "apr", "may", "jun",
                                        "jul", "aug", "sep", "oct", "nov", "dec"};
  while (*p && !std::isdigit(static_cast<unsigned char>(*p))) p++;
  const int d = readInt(p, 2);
  while (*p == ' ') p++;
  int mo = 0;
  for (int m = 0; m < 12 && *p; m++) {
    if (std::tolower(static_cast<unsigned char>(p[0])) == kMonths[m][0] &&
        std::tolower(static_cast<unsigned char>(p[1])) == kMonths[m][1] &&
        std::tolower(static_cast<unsigned char>(p[2])) == kMonths[m][2]) {
      mo = m + 1;
      break;
    }
  }
  if (mo == 0) return 0;
  while (*p && *p != ' ') p++;
  while (*p == ' ') p++;
  int y = readInt(p, 4);
  if (y >= 0 && y < 100) y += y < 70 ? 2000 : 1900;
  while (*p == ' ') p++;
  int h = 0, mi = 0, sec = 0;
  if (std::isdigit(static_cast<unsigned char>(*p))) {
    h = readInt(p, 2);
    if (*p == ':') p++;
    mi = readInt(p, 2);
    if (*p == ':') {
      p++;
      sec = readInt(p, 2);
    }
    if (h < 0 || mi < 0) return 0;
    if (sec < 0) sec = 0;
  }
  return toUnix(y, mo, d, h, mi, sec, zoneOffset(p));
}

void formatDate(const uint32_t unixSeconds, char out[11]) {
  out[0] = '\0';
  if (unixSeconds == 0) return;
  const int64_t z0 = static_cast<int64_t>(unixSeconds / 86400) + 719468;
  const int64_t era = z0 / 146097;
  const unsigned doe = static_cast<unsigned>(z0 - era * 146097);
  const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
  const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
  const unsigned mp = (5 * doy + 2) / 153;
  const unsigned d = doy - (153 * mp + 2) / 5 + 1;
  const unsigned m = mp < 10 ? mp + 3 : mp - 9;
  const int64_t y = static_cast<int64_t>(yoe) + era * 400 + (m <= 2);
  std::snprintf(out, 11, "%04d-%02u-%02u", static_cast<int>(y), m, d);
}

// ---- images ---------------------------------------------------------------------------------------------------

namespace {

bool containsNoCase(const char* s, size_t n, const char* needle) {
  const size_t k = std::strlen(needle);
  for (size_t i = 0; i + k <= n; i++)
    if (startsWithNoCase(s + i, n - i, needle)) return true;
  return false;
}

// Tracking pixels and counters that are not the article's picture.
bool isTrackerUrl(const char* s, size_t n) {
  static const char* const kTrackers[] = {"feedburner.com/~", "/~ff/",          "/~r/",         "pixel.wp.com",
                                          "stats.wordpress",  "doubleclick.net", "/pixel.",      "/pixel?",
                                          "/tracking/",       "/beacon",         "gravatar.com/avatar"};
  for (const char* t : kTrackers)
    if (containsNoCase(s, n, t)) return true;
  return false;
}

// Appends an attribute value with the entities a URL usually carries decoded (&amp; &#38; &#x26;).
void appendUrlDecoded(PsString& out, const char* v, const size_t n, const size_t maxBytes) {
  for (size_t i = 0; i < n && out.size() <= maxBytes; i++) {
    if (v[i] == '&') {
      if (startsWithNoCase(v + i, n - i, "&amp;")) {
        out.push_back('&');
        i += 4;
        continue;
      }
      if (startsWithNoCase(v + i, n - i, "&#38;")) {
        out.push_back('&');
        i += 4;
        continue;
      }
      if (startsWithNoCase(v + i, n - i, "&#x26;")) {
        out.push_back('&');
        i += 5;
        continue;
      }
    }
    if (static_cast<unsigned char>(v[i]) < 0x20) continue;
    out.push_back(v[i]);
  }
}

}  // namespace

bool imageAcceptable(const char* url, const char* type) {
  if (!url) return false;
  while (*url && static_cast<unsigned char>(*url) <= 0x20) url++;
  const size_t n = std::strlen(url);
  if (n == 0) return false;
  // An absolute address must be http(s); "//host/x.jpg" and relative paths are resolved by RssSync.
  const char* colon = std::strchr(url, ':');
  const char* slash = std::strchr(url, '/');
  if (colon && (!slash || colon < slash) && !startsWithNoCase(url, n, "http://") &&
      !startsWithNoCase(url, n, "https://"))
    return false;
  // Format hints of image CDNs ("?format=webp", "fm=avif", ".jpg.webp").
  if (containsNoCase(url, n, "webp") || containsNoCase(url, n, "avif")) return false;
  if (type && *type) {
    if (!startsWithNoCase(type, std::strlen(type), "image/")) return false;
    const char* sub = type + 6;
    const size_t sn = std::strlen(sub);
    static const char* const kTypes[] = {"jpeg", "jpg", "pjpeg", "png", "gif"};
    for (const char* t : kTypes) {
      const size_t tn = std::strlen(t);
      if (startsWithNoCase(sub, sn, t) && (sub[tn] == '\0' || sub[tn] == ';' || sub[tn] == ' ')) return true;
    }
    return false;  // image/webp, image/avif, image/svg+xml, ...
  }
  // By the extension of the path (query and fragment cut off).
  const size_t pathEnd = std::strcspn(url, "?#");
  size_t dot = pathEnd;
  while (dot > 0 && url[dot - 1] != '.' && url[dot - 1] != '/') dot--;
  if (dot == 0 || url[dot - 1] != '.') return false;  // no extension: unknown format
  const char* ext = url + dot;
  const size_t en = pathEnd - dot;
  static const char* const kExt[] = {"jpg", "jpeg", "jpe", "png", "gif"};
  for (const char* e : kExt)
    if (en == std::strlen(e) && startsWithNoCase(ext, en, e)) return true;
  return false;
}

bool firstImage(const char* html, const size_t n, PsString& out, const size_t maxBytes) {
  PsString cand;
  for (size_t i = 0; i + 4 < n; i++) {
    if (html[i] != '<' || !startsWithNoCase(html + i + 1, n - i - 1, "img")) continue;
    size_t k = i + 4;
    if (k < n && !(std::isspace(static_cast<unsigned char>(html[k])) || html[k] == '/' || html[k] == '>')) continue;
    // Attributes up to '>' (quoted values may contain '>').
    const char* src = nullptr;
    size_t srcLen = 0;
    const char* lazy = nullptr;  // data-src / data-lazy-src: the real picture behind a placeholder src
    size_t lazyLen = 0;
    bool tiny = false;
    while (k < n && html[k] != '>') {
      while (k < n && (std::isspace(static_cast<unsigned char>(html[k])) || html[k] == '/')) k++;
      if (k >= n || html[k] == '>') break;
      const size_t ns = k;
      while (k < n && !std::isspace(static_cast<unsigned char>(html[k])) && html[k] != '=' && html[k] != '>' &&
             html[k] != '/')
        k++;
      const size_t nl = k - ns;
      if (nl == 0) {  // stray character (a quote): step over it
        k++;
        continue;
      }
      while (k < n && std::isspace(static_cast<unsigned char>(html[k]))) k++;
      const char* v = nullptr;
      size_t vl = 0;
      if (k < n && html[k] == '=') {
        k++;
        while (k < n && std::isspace(static_cast<unsigned char>(html[k]))) k++;
        if (k < n && (html[k] == '"' || html[k] == '\'')) {
          const char q = html[k++];
          v = html + k;
          while (k < n && html[k] != q) k++;
          vl = static_cast<size_t>(html + k - v);
          if (k < n) k++;
        } else {
          v = html + k;
          while (k < n && !std::isspace(static_cast<unsigned char>(html[k])) && html[k] != '>') k++;
          vl = static_cast<size_t>(html + k - v);
        }
      }
      const char* name = html + ns;
      if (!v) continue;
      if (nl == 3 && startsWithNoCase(name, nl, "src")) {
        src = v;
        srcLen = vl;
      } else if ((nl == 8 && startsWithNoCase(name, nl, "data-src")) ||
                 (nl == 13 && startsWithNoCase(name, nl, "data-lazy-src"))) {
        lazy = v;
        lazyLen = vl;
      } else if ((nl == 5 && startsWithNoCase(name, nl, "width")) || (nl == 6 && startsWithNoCase(name, nl, "height"))) {
        size_t d = 0;
        while (d < vl && v[d] == ' ') d++;
        if (d < vl && v[d] >= '0' && v[d] <= '9') {
          int num = 0;
          while (d < vl && v[d] >= '0' && v[d] <= '9' && num < 10000) num = num * 10 + (v[d++] - '0');
          if (num <= 2) tiny = true;
        }
      }
    }
    i = k;  // continue after this tag
    if (tiny) continue;
    const char* picks[2] = {src, lazy};
    const size_t lens[2] = {srcLen, lazyLen};
    for (int p = 0; p < 2; p++) {
      if (!picks[p] || lens[p] == 0 || lens[p] > maxBytes * 2) continue;
      cand.clear();
      appendUrlDecoded(cand, picks[p], lens[p], maxBytes);
      if (cand.empty() || cand.size() > maxBytes) continue;
      if (isTrackerUrl(cand.data(), cand.size()) || !imageAcceptable(cand.c_str(), nullptr)) continue;
      out = cand;
      return true;
    }
  }
  return false;
}

}  // namespace RssText

}  // namespace rss

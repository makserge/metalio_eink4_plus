#pragma once
// inkbrowser fork: streaming parser for RSS 0.9x/2.0, RSS 1.0 (RDF) and Atom 1.0 feeds.
//
// Built on the expat copy the firmware already links for OPDS (lib/expat, -DXML_GE=0, so no entity
// expansion attacks), fed chunk by chunk straight from the HTTP body: the feed is never held whole.
// Expat's own memory (parser, 2 KB input buffer, name pool) is allocated in PSRAM via XML_ParserCreate_MM.
// One item at a time is collected (title, link, id/guid, date, summary, content) and handed to the item
// callback; the buffers are reused for the next item.
//
// RssText turns the (escaped) HTML of a summary/content into the "readable XHTML" WebTextViewActivity
// shows (`<p>..</p>\n`, `<h1>`..`<h6>`, only &amp; &lt; &gt; escapes, see WebTextLayout.h), using a small
// tolerant tag scanner. Lexbor (WebPageProbe) is NOT called here: WebPageProbe::run() keeps static state
// (a static read buffer, the one-time lexbor memory setup) and is meant for the UI task, while this
// parser also runs on the RssSync worker task. Full web pages saved by RssSync are extracted by
// WebPageProbe on the UI task when the article is opened (see RssArticleListActivity).
#include <expat.h>

#include <cstddef>
#include <cstdint>
#include <functional>

#include "RssCommon.h"

namespace rss {

enum class FeedFormat : uint8_t { Unknown, Rss, Atom, Rdf };
enum class BodyKind : uint8_t { Html, Text };

struct RssItem {
  PsString title;
  PsString link;       // absolute address of the article (Atom: link rel="alternate")
  PsString id;         // guid / atom:id (may be empty)
  PsString dateText;   // as found in the feed (pubDate, dc:date, published, else updated)
  uint32_t published = 0;  // unix seconds UTC, 0 = unknown
  PsBuffer summary;    // description / atom:summary
  PsBuffer content;    // content:encoded / atom:content
  BodyKind summaryKind = BodyKind::Html;
  BodyKind contentKind = BodyKind::Html;
  // One picture for the list thumbnail, as found (may be relative: RssSync resolves it against the link).
  // Only http(s)/relative addresses of JPEG/PNG/GIF (by type or extension; see RssText::imageAcceptable).
  PsString image;
  uint8_t imageRank = 0;  // 4 media:thumbnail, 3 media:content, 2 enclosure, 1 first <img> of the body

  void reset();
  // The best body: content when present, else the summary.
  const PsBuffer& body() const { return content.empty() ? summary : content; }
  BodyKind bodyKind() const { return content.empty() ? summaryKind : contentKind; }
  // Stable identity for the article file name: id, else link, else title + date.
  uint32_t identityHash() const;
};

class RssParser {
 public:
  static constexpr size_t MAX_TITLE_BYTES = 300;
  static constexpr size_t MAX_LINK_BYTES = 1024;
  static constexpr size_t MAX_ID_BYTES = 512;
  static constexpr size_t MAX_DATE_BYTES = 64;
  static constexpr size_t MAX_SUMMARY_BYTES = 32 * 1024;
  static constexpr size_t MAX_CONTENT_BYTES = 384 * 1024;

  // Return false to stop parsing (the rest of the feed is ignored, finish() still succeeds).
  using ItemCallback = std::function<bool(const RssItem& item)>;

  explicit RssParser(ItemCallback onItem, size_t maxItems = 200);
  ~RssParser();
  RssParser(const RssParser&) = delete;
  RssParser& operator=(const RssParser&) = delete;

  // Feed bytes as they arrive. Returns false once parsing has stopped (error, callback said stop, item cap):
  // the caller may stop downloading then.
  bool write(const uint8_t* data, size_t len);
  // End of input. True when the document was a feed and parsing went fine, or was stopped on purpose, or
  // broke after at least one item (tolerant: a feed with a bad byte near the end still gives its items).
  bool finish();

  bool failed() const { return failed_; }
  bool stopped() const { return stopped_; }
  size_t itemCount() const { return items_; }
  FeedFormat format() const { return format_; }
  const PsString& feedTitle() const { return feedTitle_; }
  const PsString& siteLink() const { return siteLink_; }
  const char* errorText() const { return error_; }

 private:
  enum class Field : uint8_t { None, Title, Link, Id, Date, Updated, Summary, Content, FeedTitle, FeedLink };

  static void XMLCALL onStart(void* user, const XML_Char* name, const XML_Char** atts);
  static void XMLCALL onEnd(void* user, const XML_Char* name);
  static void XMLCALL onText(void* user, const XML_Char* s, int len);
  static void XMLCALL onSkippedEntity(void* user, const XML_Char* name, int isParameterEntity);

  void start(const char* name, const char** atts);
  void end(const char* name);
  void text(const char* s, size_t len);
  void beginField(Field f, BodyKind kind, bool xhtml);
  void offerImage(const char* url, uint8_t rank);
  void endItem();
  void stop();

  ItemCallback onItem_;
  const size_t maxItems_;
  XML_Parser parser_ = nullptr;
  FeedFormat format_ = FeedFormat::Unknown;
  RssItem item_;
  PsString feedTitle_;
  PsString siteLink_;
  PsString updatedText_;
  int depth_ = 0;
  int itemDepth_ = -1;     // depth of the open <item>/<entry>, -1 outside
  int headerDepth_ = -1;   // depth of <channel>/<feed>
  int fieldDepth_ = -1;    // depth of the element whose text is collected
  Field field_ = Field::None;
  bool xhtml_ = false;     // Atom type="xhtml": child elements are re-serialized into the body
  size_t items_ = 0;
  bool failed_ = false;
  bool stopped_ = false;
  bool sawRoot_ = false;
  const char* error_ = "";
};

namespace RssText {
// Appends readable XHTML for `in` to `out` (HTML when isHtml, else plain text where blank lines split
// paragraphs). Drops scripts, styles, forms, navigation, comments, tracking images and the usual feed
// footers ("The post .. appeared first on ..", "Continue reading"). Returns false when `out` hit its limit
// (the text is cut at a paragraph end and "[…]" appended).
bool toReadable(const char* in, size_t n, bool isHtml, PsBuffer& out);
// One-line plain text (for list subtitles), cut at maxBytes on a character boundary.
void toPlain(const char* in, size_t n, bool isHtml, PsString& out, size_t maxBytes);
// Appends s escaped for readable XHTML (& < > only), control characters as spaces.
void appendEscaped(PsBuffer& out, const char* s, size_t n);
// RFC 822 / RFC 1123 ("Tue, 10 Jun 2003 04:00:00 GMT", "+0200", "EST") and RFC 3339 / ISO 8601
// ("2003-12-13T18:30:02Z", "+01:00", date only). Returns unix seconds UTC, 0 when unreadable.
uint32_t parseDate(const char* s);
// "2026-12-18" (UTC) or "" for 0.
void formatDate(uint32_t unixSeconds, char out[11]);
// True for an image the cover pipeline can decode: a MIME type image/jpeg|png|gif (type may be null or
// empty), else a .jpg/.jpeg/.png/.gif path. Never WebP/AVIF/SVG (also not via ?format=webp hints); an
// address without a telling type or extension is refused. Non-http(s) absolute schemes (data:, ftp:) are
// refused; relative addresses pass (RssSync resolves them and keeps http(s) only).
bool imageAcceptable(const char* url, const char* type);
// The src of the first acceptable, non-tracking <img> in HTML (entities &amp; decoded). False when none.
bool firstImage(const char* html, size_t n, PsString& out, size_t maxBytes);
}  // namespace RssText

}  // namespace rss

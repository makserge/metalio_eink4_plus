#pragma once
// inkbrowser fork, phase 1: fetch (or read from SD) a page, parse it with
// Lexbor (all Lexbor memory in PSRAM), measure it, and extract readable XHTML
// for the paged text viewer.
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "WebForm.h"

// What to send instead of a plain GET (a submitted form). The body may hold a password: wipe() when done.
struct WebPageRequest {
  std::string method = "GET";  // "GET" or "POST"
  std::string body;
  std::string contentType;
  void wipe() { WebFormCodec::secureClear(body); }
};

struct WebLink {  // used only while extracting
  std::string url;   // absolute address
  std::string text;  // link text, shortened
};

// A link as kept with the page: both strings live in one PSRAM block (WebPageStats::linkArena), so a
// page left open under others costs only 16 bytes of internal RAM per link, not about 200.
struct WebLinkRef {
  const char* url = "";
  const char* text = "";
};

// An <img> of the page that is not part of a link. With inlineActions the text has <a href="img:N"> for it, where N is
// the index into WebPageStats::imageList (0 = first). Both strings live in the same PSRAM arena as the links.
struct WebImageRef {
  const char* url = "";  // absolute http(s) address of the picture itself (never a helper address)
  const char* alt = "";  // short alt text, may be empty
};

// Why a load failed, for the error screen. WebPageStats::error is the technical text for the log.
enum class WebError : uint8_t {
  None,        // no error, or cancelled
  Network,     // no answer, or the server is busy or broken (408, 429, 5xx)
  NotFound,    // 404, 410, or a missing file on the SD card
  TooBig,
  HelperAuth,  // a helper refused the stored code, and the page could not be loaded without it
  Memory,
  Form,        // a submitted form got no usable answer (it is never sent again)
  RobotCheck,  // the site wants to check that a person is reading
  NoText,      // loaded, but there is neither text nor a form to fill in
  Other,
};

struct WebPageStats {
  using WebError = ::WebError;
  bool ok = false;
  std::string error;                    // for the log, not for the screen
  WebError errorKind = WebError::None;  // set whenever run() returns false (None = cancelled)
  bool lowTlsHeap = false;              // Memory: too little internal heap for https, not a page that is too heavy
  bool viaHelper = false;               // the page came through a helper (WebProxy::selected())
  std::string title;
  int httpStatus = 0;
  size_t htmlBytes = 0;
  uint32_t fetchMs = 0;
  uint32_t parseMs = 0;
  uint32_t extractMs = 0;
  size_t domPeakBytes = 0;  // PSRAM held by Lexbor at its peak
  size_t nodes = 0, elems = 0, paragraphs = 0, headings = 0, links = 0;
  size_t textBytes = 0;
  size_t readableBytes = 0;  // size of the extracted XHTML
  std::string finalUrl;              // address that answered (after redirects); base for relative links
  WebFormSet forms;                  // the page's forms, packed in PSRAM (WebForm.h)
  std::vector<WebLinkRef> linkList;  // first links of the page (the text may have more)
  std::shared_ptr<char> linkArena;   // owns the strings the links and images point to (PSRAM)
  std::vector<WebImageRef> imageList;  // pictures worth showing, see WebImageRef
  uint32_t internalFreeBefore = 0, internalMinDuring = 0, internalFreeAfter = 0;
  uint32_t internalMaxBlockAfter = 0;
  bool setCookie = false;     // the answer set a cookie (such pages are not put into NavCache)
  bool fromCache = false;     // restored from NavCache instead of fetched
  std::string readerInfo;     // reader mode result for the stats screen ("main content, 2 parts", "link list", ...)
};

namespace NavCache {
class BlobWriter;
}

namespace WebPageProbe {
// Reader mode: Readability-style main-content detection (WebReadability.h) picks the article and skips menus,
// comments and the like. Link lists (Hacker News), small pages and undecidable pages keep the full-page output.
// Default on.
void setReaderMode(bool on);
bool readerMode();

// NavCache payload of a loaded page (stats, links, images, forms, readable text). packForCache() returns false
// (nothing to cache) when the page has a password form or the writer ran out of PSRAM. unpackFromCache() fills
// `out` and `readable` (out.fromCache = true); false on a foreign/corrupt payload (out is then reset).
bool packForCache(const WebPageStats& s, const std::string& readable, NavCache::BlobWriter& w);
bool unpackFromCache(const uint8_t* data, size_t size, WebPageStats& out, std::string& readable);

// Hard limits (see phase1-design.md).
constexpr size_t MAX_HTML_BYTES = 2 * 1024 * 1024;
constexpr size_t MAX_READABLE_BYTES = 256 * 1024;
constexpr size_t MAX_LINKS = 80;              // entries of linkList; links in the text are not limited
constexpr size_t MAX_LINK_URL_BYTES = 1024;   // longer addresses become plain text

enum class Via : uint8_t {
  Auto,        // through a helper when one is stored; when it fails: exactly one direct attempt
  Helper,      // only through a helper (public GET pages)
  DirectOnly,
};
// SD files, POSTs and private hosts are never sent to a helper, whatever `via` says.

// Local network address (10/8, 172.16/12, 192.168/16, 127/8, 169.254/16, localhost, names without a dot, .local .lan
// .home.arpa) or an address with a user name in it: never given to a helper.
bool isPrivateUrl(const std::string& url);

// `url` is an http(s) address, or "sd:/path/file.html" for a file on the SD card.
// When readableOut is not null it receives the extracted XHTML (h1-h6, p, and inline <a href="ABSOLUTE_URL">).
// shouldAbort is polled while waiting for the network; return true to cancel (run() then fails with "cancelled").
// `request` (optional): a POST to send instead of a GET (cookies are always handled, see WebCookies.h). Sent once.
// inlineActions: pictures become <a href="img:N"> links and an SD page may link to other "sd:/" pages. Only for a
// viewer that handles them (the browser); otherwise pictures are plain "Picture: ..." text.
// False with errorKind NoText: `out` is filled in (title, finalUrl), only the text is missing.
bool run(const std::string& url, WebPageStats& out, std::string* readableOut = nullptr,
         const std::function<bool()>& shouldAbort = nullptr, const WebPageRequest* request = nullptr,
         Via via = Via::Auto, bool inlineActions = false);
}  // namespace WebPageProbe

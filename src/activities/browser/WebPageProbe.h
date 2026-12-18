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

// An <img> of the page ("[image N: alt]" in the text). Both strings live in the same PSRAM arena as the links.
struct WebImageRef {
  const char* url = "";  // absolute http(s) address
  const char* alt = "";  // short alt text, may be empty
};

struct WebPageStats {
  bool ok = false;
  std::string error;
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
  std::vector<WebLinkRef> linkList;  // first links of the page, numbered [1].. in the text
  std::shared_ptr<char> linkArena;   // owns the strings the links and images point to (PSRAM)
  std::vector<WebImageRef> imageList;  // images worth showing, numbered [image 1].. in the text
  uint32_t internalFreeBefore = 0, internalMinDuring = 0, internalFreeAfter = 0;
  uint32_t internalMaxBlockAfter = 0;
};

namespace WebPageProbe {
// Hard limits (see phase1-design.md).
constexpr size_t MAX_HTML_BYTES = 2 * 1024 * 1024;
constexpr size_t MAX_READABLE_BYTES = 256 * 1024;
constexpr size_t MAX_LINKS = 80;

// `url` is an http(s) address, or "sd:/path/file.html" for a file on the SD card.
// When readableOut is not null it receives the extracted XHTML (h1-h6, p).
// shouldAbort is polled while waiting for the network; return true to cancel (run() then fails with "cancelled").
// `request` (optional): a POST to send instead of a GET (cookies are always handled, see WebCookies.h).
bool run(const std::string& url, WebPageStats& out, std::string* readableOut = nullptr,
         const std::function<bool()>& shouldAbort = nullptr, const WebPageRequest* request = nullptr);
}  // namespace WebPageProbe

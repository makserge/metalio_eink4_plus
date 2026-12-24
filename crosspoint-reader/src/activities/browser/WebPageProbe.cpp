#include "WebPageProbe.h"

#include <Arduino.h>
#include <HalStorage.h>
#include <Logging.h>
#include <Utf8.h>
#include <esp_heap_caps.h>
#include <WiFi.h>
#include <esp_wifi.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>

#include <SecureHttpClient.h>

#include <ArduinoJson.h>

#include "ProxyClient.h"
#include "WebCookies.h"
#include "WebImageCache.h"
#include "WebProxy.h"
#include "WebReadability.h"
#include "network/HttpDownloader.h"
#include "network/NavCacheBlob.h"

extern "C" {
#include <lexbor/core/base.h>
#include <lexbor/core/lexbor.h>
#include <lexbor/dom/dom.h>
#include <lexbor/html/html.h>
}

namespace {
size_t g_live = 0, g_peak = 0;

void* cntMalloc(size_t n) {
  auto* p = static_cast<size_t*>(heap_caps_malloc(n + 8, MALLOC_CAP_SPIRAM));
  if (!p) return nullptr;
  p[0] = n;
  g_live += n;
  if (g_live > g_peak) g_peak = g_live;
  return reinterpret_cast<uint8_t*>(p) + 8;
}
void cntFree(void* q) {
  if (!q) return;
  auto* p = reinterpret_cast<size_t*>(static_cast<uint8_t*>(q) - 8);
  g_live -= p[0];
  heap_caps_free(p);
}
void* cntCalloc(size_t a, size_t b) {
  void* q = cntMalloc(a * b);
  if (q) memset(q, 0, a * b);
  return q;
}
void* cntRealloc(void* q, size_t n) {
  if (!q) return cntMalloc(n);
  if (n == 0) {
    cntFree(q);
    return nullptr;
  }
  const size_t old = reinterpret_cast<size_t*>(static_cast<uint8_t*>(q) - 8)[0];
  void* r = cntMalloc(n);
  if (!r) return nullptr;
  memcpy(r, q, old < n ? old : n);
  cntFree(q);
  return r;
}

bool nameIs(const lxb_char_t* name, size_t len, const char* s) { return strlen(s) == len && memcmp(name, s, len) == 0; }

// Elements whose whole subtree is not page content.
bool isSkipped(const lxb_char_t* n, size_t len) {
  static const char* const kSkip[] = {"script", "style",  "noscript", "template", "head",   "nav",   "footer",
                                      "aside",  "svg",    "iframe",   "button",   "select", "input", "textarea",
                                      "canvas", "audio",  "video",    "object",   "embed",  "map"};
  for (const char* s : kSkip)
    if (nameIs(n, len, s)) return true;
  return false;
}

// Elements that start a new line of text. Returns the output tag ("" = not a block).
const char* blockTag(const lxb_char_t* n, size_t len) {
  if (len == 2 && n[0] == 'h' && n[1] >= '1' && n[1] <= '6') {
    static const char* const kH[] = {"h1", "h2", "h3", "h4", "h5", "h6"};
    return kH[n[1] - '1'];
  }
  static const char* const kBlock[] = {"p",       "div",     "li",       "ul",         "ol",      "blockquote",
                                       "pre",     "tr",      "td",       "th",         "table",   "section",
                                       "article", "main",    "dd",       "dt",         "dl",      "figure",
                                       "figcaption", "header", "address", "hr",        "center"};
  for (const char* s : kBlock)
    if (nameIs(n, len, s)) return strcmp(s, "li") == 0 ? "li" : "p";
  return "";
}

// True when the element carries a class word or attribute that marks it as not part of the readable page.
bool isHiddenOrChrome(lxb_dom_element_t* el) {
  size_t n = 0;
  // has_attribute: a bare <div hidden> has no value in Lexbor, so get_attribute returns NULL for it.
  if (lxb_dom_element_has_attribute(el, (const lxb_char_t*)"hidden", 6)) return true;
  const lxb_char_t* v = lxb_dom_element_get_attribute(el, (const lxb_char_t*)"aria-hidden", 11, &n);
  if (v && n == 4 && memcmp(v, "true", 4) == 0) return true;
  v = lxb_dom_element_get_attribute(el, (const lxb_char_t*)"class", 5, &n);
  if (v && n) {
    static const char* const kBad[] = {"jump-link", "skip-link", "skip-to", "sr-only", "visually-hidden",
                                       "screen-reader", "noprint", "navbox", "mw-editsection", "printfooter",
                                       "catlinks", "mw-authority-control"};
    std::string cls(reinterpret_cast<const char*>(v), n);
    for (const char* b : kBad)
      if (cls.find(b) != std::string::npos) return true;
  }
  return false;
}

// Elements nested deeper than this are not visited. Tree walks must not recurse: the loop task stack is small.
constexpr int MAX_DOM_DEPTH = 120;

// The node after `n` in document order, for a walk over a sibling list and its subtrees that starts at depth 0.
// `descend`: visit the children of `n` next. nullptr at the end of the walk.
lxb_dom_node_t* nextNode(lxb_dom_node_t* n, int& depth, const bool descend) {
  if (descend && lxb_dom_node_first_child(n)) {
    depth++;
    return lxb_dom_node_first_child(n);
  }
  while (!lxb_dom_node_next(n)) {
    if (depth == 0) return nullptr;
    depth--;
    n = n->parent;
  }
  return lxb_dom_node_next(n);
}

// First element with this tag name, depth first (nullptr if none).
lxb_dom_node_t* findTag(lxb_dom_node_t* n, const char* tag) {
  for (int depth = 0; n;) {
    const bool element = n->type == LXB_DOM_NODE_TYPE_ELEMENT;
    if (element) {
      size_t len = 0;
      const lxb_char_t* name = lxb_dom_element_local_name(lxb_dom_interface_element(n), &len);
      if (nameIs(name, len, tag)) return n;
    }
    n = nextNode(n, depth, element && depth < MAX_DOM_DEPTH);
  }
  return nullptr;
}

// Code points the built-in NotoSans 14 face can draw (see notosans_14_regular.h intervals).
bool glyphSupported(uint32_t cp) {
  return (cp >= 0x20 && cp <= 0x7E) || (cp >= 0xA0 && cp <= 0x17F) || cp == 0x18F || (cp >= 0x1A0 && cp <= 0x1A1) ||
         (cp >= 0x1AF && cp <= 0x1B0) || (cp >= 0x1C4 && cp <= 0x21F) || cp == 0x259 || (cp >= 0x300 && cp <= 0x36F) ||
         (cp >= 0x400 && cp <= 0x4FF) || (cp >= 0x1EA0 && cp <= 0x1EF9) || (cp >= 0x2000 && cp <= 0x2064) ||
         (cp >= 0x2066 && cp <= 0x2071) || (cp >= 0x2074 && cp <= 0x208E) || (cp >= 0x2090 && cp <= 0x209C) ||
         (cp >= 0x20A0 && cp <= 0x20C0) || cp == 0x2212 || (cp >= 0xFB00 && cp <= 0xFB06);
}

// An <img> found while extracting; the strings are packed into the PSRAM arena afterwards.
struct WebImageInfo {
  std::string url;
  std::string alt;
};

struct Extract {
  WebPageStats* stats = nullptr;
  std::string out;
  std::string para;
  const char* tag = "p";
  bool spacePending = false;
  bool lastUnsupported = false;
  std::vector<WebLink>* list = nullptr;
  std::vector<WebImageInfo>* images = nullptr;
  int linkDepth = 0;  // > 0 while walking the children of an <a> that becomes a link
  std::string base;
  bool fromHelper = false;     // HTML of a helper: pictures point to its /img?u=<original address>
  bool inlineActions = false;  // see WebPageProbe::run
  bool reader = false;  // walking roots chosen by WebReadability: clutter (share bars, comments) inside is skipped

  void flush() {
    size_t a = 0, b = para.size();
    while (a < b && para[a] == ' ') a++;
    while (b > a && para[b - 1] == ' ') b--;
    if (b > a && out.size() < WebPageProbe::MAX_READABLE_BYTES) {  // addText() keeps para within the limit
      const bool li = strcmp(tag, "li") == 0;
      const char* t = li ? "p" : tag;
      out += '<';
      out += t;
      out += '>';
      if (li) out += "\xE2\x80\xA2 ";  // bullet
      out.append(para, a, b - a);
      out += "</";
      out += t;
      out += ">\n";
    }
    para.clear();
    spacePending = false;
  }

  // The open paragraph counts too: a page separated only by <br> is one paragraph.
  bool full() const { return out.size() + para.size() >= WebPageProbe::MAX_READABLE_BYTES; }

  void addText(const char* d, size_t n) {
    for (size_t i = 0; i < n && !full();) {
      const unsigned char c = static_cast<unsigned char>(d[i]);
      uint32_t cp = c;
      size_t cl = 1;
      if (c >= 0xF0 && i + 3 < n) {
        cp = ((c & 0x07u) << 18) | ((d[i + 1] & 0x3Fu) << 12) | ((d[i + 2] & 0x3Fu) << 6) | (d[i + 3] & 0x3Fu);
        cl = 4;
      } else if (c >= 0xE0 && i + 2 < n) {
        cp = ((c & 0x0Fu) << 12) | ((d[i + 1] & 0x3Fu) << 6) | (d[i + 2] & 0x3Fu);
        cl = 3;
      } else if (c >= 0xC0 && i + 1 < n) {
        cp = ((c & 0x1Fu) << 6) | (d[i + 1] & 0x3Fu);
        cl = 2;
      }
      const size_t at = i;
      i += cl;
      // whitespace (incl. no-break and thin spaces)
      if (cp == ' ' || cp == '\t' || cp == '\n' || cp == '\r' || cp == '\f' || cp == 0xA0 || (cp >= 0x2000 && cp <= 0x200A) ||
          cp == 0x202F || cp == 0x205F || cp == 0x3000) {
        spacePending = true;
        continue;
      }
      // invisible: soft hyphen, zero width, bidi marks, word joiner, BOM, control
      if (cp == 0xAD || (cp >= 0x200B && cp <= 0x200F) || (cp >= 0x2028 && cp <= 0x202E) ||
          (cp >= 0x2060 && cp <= 0x2064) || cp == 0xFEFF || cp < 0x20) {
        continue;
      }
      if (spacePending && !para.empty()) para += ' ';
      spacePending = false;
      if (cp >= 0x2190 && cp <= 0x2193) {  // arrows
        static const char* const kArrow[4] = {"&lt;", "^", "&gt;", "v"};
        para += kArrow[cp - 0x2190];
        lastUnsupported = false;
        continue;
      }
      if (!glyphSupported(cp)) {  // one "?" per run of unsupported characters
        if (!lastUnsupported) para += '?';
        lastUnsupported = true;
        continue;
      }
      lastUnsupported = false;
      if (cp == '&')
        para += "&amp;";
      else if (cp == '<')
        para += "&lt;";
      else if (cp == '>')
        para += "&gt;";
      else
        para.append(d + at, cl);
    }
  }
};

// "a &amp; b" back to "a & b" for the link list (the text was escaped for XHTML). One pass, in place.
std::string unescapeXml(std::string t) {
  static constexpr struct {
    const char* from;
    size_t len;
    char to;
  } kEntities[] = {{"&amp;", 5, '&'}, {"&lt;", 4, '<'}, {"&gt;", 4, '>'}};
  size_t w = 0;
  for (size_t r = 0; r < t.size(); w++) {
    char c = t[r];
    size_t used = 1;
    if (c == '&') {
      for (const auto& e : kEntities) {
        if (t.compare(r, e.len, e.from) != 0) continue;
        c = e.to;
        used = e.len;
        break;
      }
    }
    t[w] = c;
    r += used;
  }
  t.resize(w);
  return t;
}

// Address for the log, without the query: it may hold what was typed into a form.
std::string logUrl(const std::string& url) { return url.substr(0, url.find('?')); }

// Absolute http(s) address for a link or picture, or "" when there is none. Other schemes are never returned, so a page
// cannot reach local files ("sd:") or the private "img:" links.
std::string absoluteLink(const std::string& base, const std::string& raw) {
  std::string href;
  href.reserve(raw.size());
  size_t a = 0, b = raw.size();
  while (a < b && static_cast<unsigned char>(raw[a]) <= 0x20) a++;
  while (b > a && static_cast<unsigned char>(raw[b - 1]) <= 0x20) b--;
  for (size_t i = a; i < b; i++) {
    const unsigned char c = static_cast<unsigned char>(raw[i]);
    if (c == ' ')
      href += "%20";
    else if (c > 0x20)  // line breaks inside an address are ignored, like browsers do
      href += raw[i];
  }
  if (href.empty() || href[0] == '#') return "";
  const size_t colon = href.find_first_of(":/?#");
  if (colon != std::string::npos && href[colon] == ':') {  // it has a scheme
    for (size_t i = 0; i < colon; i++)
      if (href[i] >= 'A' && href[i] <= 'Z') href[i] = static_cast<char>(href[i] + 32);
    if (href.rfind("http://", 0) == 0 || href.rfind("https://", 0) == 0) return href;
    return "";
  }
  if (base.rfind("http://", 0) != 0 && base.rfind("https://", 0) != 0) return "";  // SD file: no base address
  if (href[0] == '?') return base.substr(0, base.find_first_of("?#")) + href;
  std::string out;
  if (!freeink::SecureHttpClient::resolveUrl(base, href, out)) return "";
  return out;
}

// Address of an <a>, "" when it stays plain text.
std::string linkTarget(const Extract& ex, const std::string& href) {
  std::string url;
  if (ex.inlineActions && ex.base.rfind("sd:", 0) == 0 && href.rfind("sd:/", 0) == 0)
    url = href;
  else
    url = absoluteLink(ex.base, href);
  return url.size() <= WebPageProbe::MAX_LINK_URL_BYTES ? url : std::string();
}

// A helper rewrites pictures to "/img?u=<address>&w=..&t=..": gives back the address. Other addresses are unchanged.
std::string originalPicture(const std::string& src) {
  const size_t q = src.find("/img?");
  if (q == std::string::npos) return src;
  size_t p = q + 5;
  while (p < src.size() && src.compare(p, 2, "u=") != 0) {
    p = src.find('&', p);
    if (p == std::string::npos) return src;
    p++;
  }
  if (p >= src.size()) return src;
  p += 2;
  const size_t end = std::min(src.find('&', p), src.size());
  const auto hex = [](const char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
  };
  std::string out;
  for (; p < end; p++) {
    if (src[p] == '%' && p + 2 < end && hex(src[p + 1]) >= 0 && hex(src[p + 2]) >= 0) {
      out += static_cast<char>(hex(src[p + 1]) * 16 + hex(src[p + 2]));
      p += 2;
    } else {
      out += src[p] == '+' ? ' ' : src[p];
    }
  }
  return out;
}

// The address as it goes into an href attribute.
std::string escapeHref(const std::string& url) {
  std::string esc;
  esc.reserve(url.size() + 16);
  for (const char c : url) {
    if (c == '&') esc += "&amp;";
    else if (c == '<') esc += "&lt;";
    else if (c == '>') esc += "&gt;";
    else if (c == '"') esc += "%22";
    else esc += c;
  }
  return esc;
}

// Makes the text added to ex.para since `from` a link (without the blanks around it). False when there is none.
bool wrapLink(Extract& ex, const size_t from, const std::string& href) {
  size_t b = from, e = ex.para.size();
  while (b < e && ex.para[b] == ' ') b++;
  while (e > b && ex.para[e - 1] == ' ') e--;
  if (e <= b) return false;
  ex.para.insert(e, "</a>");
  ex.para.insert(b, "<a href=\"" + escapeHref(href) + "\">");
  return true;
}

bool endsWithLink(const std::string& para) {
  return para.size() >= 4 && para.compare(para.size() - 4, 4, "</a>") == 0;
}

std::string attrValue(lxb_dom_element_t* el, const char* name) {
  size_t n = 0;
  const lxb_char_t* v = lxb_dom_element_get_attribute(el, reinterpret_cast<const lxb_char_t*>(name), strlen(name), &n);
  return v ? std::string(reinterpret_cast<const char*>(v), n) : std::string();
}

// <img>: "Picture: description" as a paragraph of its own, a link to "img:N" when the viewer handles it (N = index in
// ex.images). Inside a link it is plain text of that link and not listed.
void addImage(lxb_dom_element_t* el, Extract& ex) {
  std::string lazy = attrValue(el, "data-src");
  if (lazy.empty()) lazy = attrValue(el, "data-original");
  if (lazy.empty()) lazy = attrValue(el, "data-lazy-src");
  std::string srcset = attrValue(el, "srcset");
  if (srcset.empty()) srcset = attrValue(el, "data-srcset");
  std::string src = WebImageLogic::pickSource(attrValue(el, "src"), lazy, srcset);
  if (src.empty()) return;
  if (ex.fromHelper) src = originalPicture(src);
  const std::string url = absoluteLink(ex.base, src);  // "" for data:, javascript:, '#', or no base address
  std::string check = url;
  if (ex.fromHelper) {  // the helper converts formats that the reader cannot read itself
    const size_t end = std::min(check.find_first_of("?#"), check.size());
    if (end >= 5 && (check.compare(end - 5, 5, ".webp") == 0 || check.compare(end - 5, 5, ".avif") == 0))
      check.erase(end - 5, 5);
  }
  const std::string alt = attrValue(el, "alt");
  if (WebImageLogic::shouldSkipImage(check, WebImageLogic::parseDimension(attrValue(el, "width")),
                                     WebImageLogic::parseDimension(attrValue(el, "height")), alt,
                                     attrValue(el, "style")))
    return;
  const std::string desc = WebImageLogic::shortAlt(alt);
  const std::string text = desc.empty() ? std::string("Picture") : "Picture: " + desc;
  if (ex.linkDepth > 0) {
    ex.spacePending = true;
    ex.addText(text.data(), text.size());  // escapes and drops glyphs the font cannot draw
    ex.spacePending = true;
    return;
  }
  if (ex.images->size() >= WebImageLogic::MAX_PAGE_IMAGES) return;
  const char* const prevTag = ex.tag;
  ex.flush();
  ex.tag = "p";
  ex.addText(text.data(), text.size());
  if (ex.inlineActions) wrapLink(ex, 0, "img:" + std::to_string(ex.images->size()));
  ex.images->push_back({url, desc});
  ex.flush();
  ex.tag = prevTag;
}

std::string textOf(lxb_dom_node_t* firstChild, size_t maxBytes = 160);
bool isWrapperForm(lxb_dom_node_t* form);

// Some sites wrap the whole page in one <form>: its text is page text. A small form is only controls and captions; the
// browser offers it separately (WebPageStats::forms).
constexpr size_t MIN_WRAPPER_FORM_TEXT = 500;

// An element whose children walk() is visiting, and what is left to do after them.
struct OpenElement {
  enum class Scope : uint8_t { Inline, Link, InlineBlock, Block };
  lxb_dom_node_t* node;
  const char* prevTag;  // Block only
  Scope scope;
};

// single: walk only `n` itself (a root chosen by WebReadability), not the siblings that follow it.
void walk(lxb_dom_node_t* n, Extract& ex, bool single = false) {
  WebPageStats& s = *ex.stats;
  std::vector<OpenElement> open;  // ancestors of `n`, at most MAX_DOM_DEPTH
  open.reserve(MAX_DOM_DEPTH);
  std::string href;  // of the open link; links do not nest
  size_t linkStart = 0;

  const auto close = [&](const OpenElement& e) {
    switch (e.scope) {
      case OpenElement::Scope::Inline:
        break;
      case OpenElement::Scope::InlineBlock:
        ex.spacePending = true;
        break;
      case OpenElement::Scope::Block:
        ex.flush();
        ex.tag = e.prevTag;
        break;
      case OpenElement::Scope::Link: {
        ex.linkDepth--;
        const bool listed = ex.list->size() < WebPageProbe::MAX_LINKS && href.size() < 300;
        // Only the first 48 bytes are kept: no need to copy a long link text.
        std::string text = listed ? ex.para.substr(linkStart, 512) : std::string();
        if (wrapLink(ex, linkStart, href) && listed) {
          size_t a = 0;
          while (a < text.size() && text[a] == ' ') a++;
          text.erase(0, a);
          while (!text.empty() && text.back() == ' ') text.pop_back();
          text = unescapeXml(std::move(text));
          if (text.size() > 48) {  // cut at a UTF-8 boundary
            size_t cut = 48;
            while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80) cut--;
            text.resize(cut);
            text += "...";
          }
          ex.list->push_back({href, text});
          if (WebReadability::linkSuffix()) ex.para += " [" + std::to_string(ex.list->size()) + "]";
        }
        break;
      }
    }
  };

  while (n) {
    bool enter = false;  // the element takes its children; `e` says what follows them
    OpenElement e{n, nullptr, OpenElement::Scope::Inline};
    if (n->type == LXB_DOM_NODE_TYPE_ELEMENT) {
      s.elems++;
      auto* el = lxb_dom_interface_element(n);
      size_t len = 0;
      const lxb_char_t* name = lxb_dom_element_local_name(el, &len);
      if (len == 1 && name[0] == 'p') s.paragraphs++;
      if (len == 2 && name[0] == 'h' && name[1] >= '1' && name[1] <= '6') s.headings++;
      size_t alen = 0;
      const lxb_char_t* hrefAttr = nullptr;
      if (len == 1 && name[0] == 'a') {
        hrefAttr = lxb_dom_element_get_attribute(el, (const lxb_char_t*)"href", 4, &alen);
        if (hrefAttr) s.links++;
      }
      if (isSkipped(name, len) || isHiddenOrChrome(el)) {
        // nothing
      } else if (ex.reader && !open.empty() && WebReadability::isClutter(el)) {  // never on the fallback path
      } else if (nameIs(name, len, "br")) {
        ex.spacePending = true;
      } else if (nameIs(name, len, "img")) {
        if (ex.images) addImage(el, ex);
      } else if (!nameIs(name, len, "form") || isWrapperForm(n)) {
        enter = true;
        std::string target;
        if (hrefAttr && ex.list && ex.linkDepth == 0)
          target = linkTarget(ex, std::string(reinterpret_cast<const char*>(hrefAttr), alen));
        const char* bt = blockTag(name, len);
        if (!target.empty()) {
          if (endsWithLink(ex.para)) ex.spacePending = true;  // links that only CSS keeps apart
          href = std::move(target);
          linkStart = ex.para.size();
          ex.linkDepth++;  // blocks inside do not end the paragraph, so the link stays in one piece
          e.scope = OpenElement::Scope::Link;
        } else if (bt[0] && ex.linkDepth > 0) {
          ex.spacePending = true;
          e.scope = OpenElement::Scope::InlineBlock;
        } else if (bt[0]) {
          ex.flush();
          e.prevTag = ex.tag;
          ex.tag = bt;
          e.scope = OpenElement::Scope::Block;
        }
      }
    } else if (n->type == LXB_DOM_NODE_TYPE_TEXT) {
      auto* cd = lxb_dom_interface_character_data(n);
      s.textBytes += cd->data.length;
      ex.addText(reinterpret_cast<const char*>(cd->data.data), cd->data.length);
    }
    s.nodes++;

    if (enter) {
      lxb_dom_node_t* child = lxb_dom_node_first_child(n);
      if (child && open.size() < MAX_DOM_DEPTH) {
        open.push_back(e);
        n = child;
        continue;
      }
      close(e);
    }
    // Next sibling, closing the elements that end here. Past the size limit only the open ones are closed.
    for (;;) {
      const bool done = ex.out.size() >= WebPageProbe::MAX_READABLE_BYTES || (open.empty() && single);
      n = done ? nullptr : lxb_dom_node_next(n);
      if (n || open.empty()) break;
      n = open.back().node;
      close(open.back());
      open.pop_back();
    }
  }
}
// ---- forms (inkbrowser fork): collected after the readable text; see WebForm.h --------------------------------

std::string attrOf(lxb_dom_element_t* el, const char* name) {
  size_t n = 0;
  const lxb_char_t* v = lxb_dom_element_get_attribute(el, reinterpret_cast<const lxb_char_t*>(name), strlen(name), &n);
  return v ? std::string(reinterpret_cast<const char*>(v), n) : std::string();
}

// has_attribute: bare boolean attributes (<input checked>, <option selected>, disabled) have no value in Lexbor,
// so get_attribute() returned NULL for them and they were missed.
bool hasAttr(lxb_dom_element_t* el, const char* name) {
  return lxb_dom_element_has_attribute(el, reinterpret_cast<const lxb_char_t*>(name), strlen(name));
}

std::string lowerOf(std::string s) {
  for (char& c : s)
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
  return s;
}

std::string tagName(lxb_dom_node_t* n) {
  size_t len = 0;
  const lxb_char_t* name = lxb_dom_element_local_name(lxb_dom_interface_element(n), &len);
  return std::string(reinterpret_cast<const char*>(name), len);
}

// Text of a subtree, blanks collapsed, at most maxBytes. Controls inside (select, textarea, button) are not text.
void formText(lxb_dom_node_t* n, std::string& out, size_t maxBytes) {
  for (int depth = 0; n && out.size() < maxBytes;) {
    bool descend = false;
    if (n->type == LXB_DOM_NODE_TYPE_TEXT) {
      auto* cd = lxb_dom_interface_character_data(n);
      const char* d = reinterpret_cast<const char*>(cd->data.data);
      for (size_t i = 0; i < cd->data.length && out.size() < maxBytes; i++) {
        const char c = d[i];
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f') {
          if (!out.empty() && out.back() != ' ') out += ' ';
        } else {
          out += c;
        }
      }
    } else if (n->type == LXB_DOM_NODE_TYPE_ELEMENT && depth < 40) {
      const std::string t = tagName(n);
      descend = t != "script" && t != "style" && t != "select" && t != "textarea" && t != "button";
    }
    n = nextNode(n, depth, descend);
  }
}

// A form around the page itself (ASP.NET) rather than a few controls. Counts bytes, nothing is trimmed.
bool isWrapperForm(lxb_dom_node_t* form) {
  std::string s;
  formText(lxb_dom_node_first_child(form), s, MIN_WRAPPER_FORM_TEXT);
  return s.size() >= MIN_WRAPPER_FORM_TEXT;
}

std::string textOf(lxb_dom_node_t* firstChild, size_t maxBytes) {
  std::string s;
  formText(firstChild, s, maxBytes);
  if (s.size() >= maxBytes)  // may end inside a UTF-8 character: drop only that one
    s.resize(utf8SafeTruncateBuffer(s.data(), static_cast<int>(s.size())));
  while (!s.empty() && s.back() == ' ') s.pop_back();
  size_t a = 0;
  while (a < s.size() && s[a] == ' ') a++;
  return s.substr(a);
}

struct FormBuild {
  std::vector<std::pair<std::string, std::string>> labelFor;  // id -> label text, from <label for=id>
};

void collectLabelFor(lxb_dom_node_t* n, FormBuild& fb) {
  for (int depth = 0; n;) {
    const bool element = n->type == LXB_DOM_NODE_TYPE_ELEMENT;
    if (element && tagName(n) == "label" && fb.labelFor.size() < 2 * WebForm::MAX_FIELDS) {
      const std::string id = attrOf(lxb_dom_interface_element(n), "for");
      if (!id.empty()) fb.labelFor.emplace_back(id, textOf(lxb_dom_node_first_child(n)));
    }
    n = nextNode(n, depth, element && depth < 60);
  }
}

// What the person sees for a control: its <label>, else aria-label, placeholder, title, name.
std::string fieldLabel(lxb_dom_element_t* el, const FormBuild& fb, const std::string& wrap) {
  const std::string id = attrOf(el, "id");
  if (!id.empty())
    for (const auto& p : fb.labelFor)
      if (p.first == id && !p.second.empty()) return p.second;
  if (!wrap.empty()) return wrap;
  static const char* const kAttrs[] = {"aria-label", "placeholder", "title", "name"};
  for (const char* a : kAttrs) {
    std::string v = attrOf(el, a);
    if (!v.empty()) return v;
  }
  return "";
}

void addInput(lxb_dom_element_t* el, WebForm& form, const FormBuild& fb, const std::string& wrap) {
  if (hasAttr(el, "disabled")) return;
  const std::string type = lowerOf(attrOf(el, "type"));
  WebFormField f;
  f.name = attrOf(el, "name");
  f.value = attrOf(el, "value");
  const std::string ml = attrOf(el, "maxlength");
  if (!ml.empty()) {
    const int v = atoi(ml.c_str());
    if (v > 0 && v < 65535) f.maxLength = static_cast<uint16_t>(v);
  }
  if (type.empty() || type == "text" || type == "tel" || type == "url" || type == "date" || type == "time" ||
      type == "datetime-local" || type == "month" || type == "week" || type == "color") {
    f.type = WebFieldType::Text;
  } else if (type == "search") {
    f.type = WebFieldType::Search;
  } else if (type == "password") {
    f.type = WebFieldType::Password;
    f.value.clear();  // a value in the page is never taken over
  } else if (type == "email") {
    f.type = WebFieldType::Email;
  } else if (type == "number" || type == "range") {
    f.type = WebFieldType::Number;
  } else if (type == "hidden") {
    f.type = WebFieldType::Hidden;
  } else if (type == "checkbox" || type == "radio") {
    f.type = type == "radio" ? WebFieldType::Radio : WebFieldType::Checkbox;
    f.checked = hasAttr(el, "checked");
  } else if (type == "submit" || type == "image") {
    f.type = WebFieldType::Submit;
    if (type == "image") f.value.clear();  // an image button sends coordinates, not a value
  } else {
    return;  // button, reset, file, ...
  }
  if (f.type == WebFieldType::Submit) {
    f.label = !f.value.empty() ? f.value : attrOf(el, "alt");
    if (f.label.empty()) f.label = "Submit";
    if (type == "submit" && f.value.empty()) f.value = "Submit";
  } else {
    if (f.name.empty()) return;  // a control without a name is not sent
    if (f.type != WebFieldType::Hidden) f.label = fieldLabel(el, fb, wrap);
    if (f.label.empty() && (f.type == WebFieldType::Radio || f.type == WebFieldType::Checkbox)) f.label = f.value;
  }
  form.fields.push_back(std::move(f));
}

void collectOptions(lxb_dom_node_t* n, WebFormField& f, int depth) {
  for (; n; n = lxb_dom_node_next(n)) {
    if (n->type != LXB_DOM_NODE_TYPE_ELEMENT) continue;
    if (tagName(n) == "option") {
      auto* el = lxb_dom_interface_element(n);
      const bool selected = hasAttr(el, "selected");
      const bool full = f.options.size() >= WebForm::MAX_OPTIONS;
      if (hasAttr(el, "disabled") || (full && !selected)) continue;
      WebFormOption o;
      o.label = textOf(lxb_dom_node_first_child(n), 80);
      // Without a value attribute the whole text is what gets sent (one byte over the cap: the form is refused).
      o.value = hasAttr(el, "value") ? attrOf(el, "value")
                                     : textOf(lxb_dom_node_first_child(n), WebForm::MAX_TEXT_BYTES + 2);
      if (full) {  // the page's choice is kept: it takes the place of the last listed one
        f.options.back() = std::move(o);
        f.selected = static_cast<int>(f.options.size()) - 1;
        continue;
      }
      if (selected) f.selected = static_cast<int>(f.options.size());
      f.options.push_back(std::move(o));
    } else if (depth < 6) {  // optgroup
      collectOptions(lxb_dom_node_first_child(n), f, depth + 1);
    }
  }
}

void addSelect(lxb_dom_node_t* n, WebForm& form, const FormBuild& fb, const std::string& wrap) {
  auto* el = lxb_dom_interface_element(n);
  if (hasAttr(el, "disabled")) return;
  WebFormField f;
  f.type = WebFieldType::Select;
  f.name = attrOf(el, "name");
  if (f.name.empty()) return;
  f.label = fieldLabel(el, fb, wrap);
  collectOptions(lxb_dom_node_first_child(n), f, 0);
  if (f.options.empty()) return;
  if (f.selected < 0) f.selected = 0;
  form.fields.push_back(std::move(f));
}

void addTextarea(lxb_dom_node_t* n, WebForm& form, const FormBuild& fb, const std::string& wrap) {
  auto* el = lxb_dom_interface_element(n);
  if (hasAttr(el, "disabled")) return;
  WebFormField f;
  f.type = WebFieldType::Textarea;
  f.name = attrOf(el, "name");
  if (f.name.empty()) return;
  f.label = fieldLabel(el, fb, wrap);
  // Two bytes over the cap (one may be the leading newline dropped below): cleanText() sees that the text is
  // too long and cuts it between characters.
  constexpr size_t readBytes = WebForm::MAX_TEXTAREA_BYTES + 2;
  for (lxb_dom_node_t* c = lxb_dom_node_first_child(n); c && f.value.size() < readBytes;
       c = lxb_dom_node_next(c)) {
    if (c->type != LXB_DOM_NODE_TYPE_TEXT) continue;
    auto* cd = lxb_dom_interface_character_data(c);
    f.value.append(reinterpret_cast<const char*>(cd->data.data),
                   std::min(cd->data.length, readBytes - f.value.size()));
  }
  if (!f.value.empty() && f.value[0] == '\n') f.value.erase(0, 1);
  form.fields.push_back(std::move(f));
}

void addButton(lxb_dom_node_t* n, WebForm& form) {
  auto* el = lxb_dom_interface_element(n);
  if (hasAttr(el, "disabled")) return;
  const std::string type = lowerOf(attrOf(el, "type"));
  if (!type.empty() && type != "submit") return;  // reset, button
  WebFormField f;
  f.type = WebFieldType::Submit;
  f.name = attrOf(el, "name");
  f.value = attrOf(el, "value");
  f.label = textOf(lxb_dom_node_first_child(n), 80);
  if (f.label.empty()) f.label = !f.value.empty() ? f.value : "Submit";
  form.fields.push_back(std::move(f));
}

void collectControls(lxb_dom_node_t* n, WebForm& form, const FormBuild& fb) {
  std::vector<std::pair<int, std::string>> wraps;  // open <label>s: depth and text
  static const std::string kNoWrap;
  for (int depth = 0; n;) {
    while (!wraps.empty() && wraps.back().first >= depth) wraps.pop_back();
    bool descend = false;
    if (n->type == LXB_DOM_NODE_TYPE_ELEMENT) {
      const std::string& wrap = wraps.empty() ? kNoWrap : wraps.back().second;
      const std::string t = tagName(n);
      auto* el = lxb_dom_interface_element(n);
      if (t == "label") {
        descend = depth < 60;
        if (descend) wraps.emplace_back(depth, textOf(lxb_dom_node_first_child(n)));
      } else if (t == "input") {
        addInput(el, form, fb, wrap);
      } else if (t == "select") {
        addSelect(n, form, fb, wrap);
      } else if (t == "textarea") {
        addTextarea(n, form, fb, wrap);
      } else if (t == "button") {
        addButton(n, form);
      } else if (t != "script" && t != "style" && t != "template" && t != "noscript" && t != "form") {
        descend = depth < 60;
      }
      if (form.fields.size() > WebForm::MAX_FIELDS) {  // one too many: the form would be sent without it
        form.fields.pop_back();
        form.incomplete = true;
        return;
      }
    }
    n = nextNode(n, depth, descend);
  }
}

std::string titleFromAction(const std::string& action) {
  std::string a = action.substr(0, action.find_first_of("?#"));
  while (!a.empty() && a.back() == '/') a.pop_back();
  const size_t slash = a.rfind('/');
  return slash == std::string::npos ? a : a.substr(slash + 1);
}

void collectForms(lxb_dom_node_t* n, const std::string& base, std::vector<WebForm>& forms) {
  for (int depth = 0; n;) {
    if (forms.size() >= WebForm::MAX_FORMS) return;
    if (n->type != LXB_DOM_NODE_TYPE_ELEMENT) {
      n = nextNode(n, depth, false);
      continue;
    }
    const std::string t = tagName(n);
    auto* el = lxb_dom_interface_element(n);
    if (t == "form") {  // forms do not nest: the subtree is not searched for more forms
      WebForm form;
      const std::string action = attrOf(el, "action");
      const bool baseIsHttp = base.rfind("http", 0) == 0;
      bool ok = true;
      if (lowerOf(action.substr(0, 11)) == "javascript:") {
        ok = false;
      } else if (action.empty() || action[0] == '#') {
        form.action = base.substr(0, base.find('#'));
        ok = baseIsHttp;
      } else if (baseIsHttp) {
        form.action = absoluteLink(base, action);  // also "?query": that keeps the file name of the page
        ok = !form.action.empty();
      } else {
        form.action = action;  // page from the SD card: only an absolute action can work
        ok = lowerOf(action.substr(0, 4)) == "http";
      }
      if (ok) {
        form.post = lowerOf(attrOf(el, "method")) == "post";
        FormBuild fb;
        collectLabelFor(lxb_dom_node_first_child(n), fb);
        collectControls(lxb_dom_node_first_child(n), form, fb);
        form.title = attrOf(el, "aria-label");
        if (form.title.empty()) form.title = attrOf(el, "name");
        if (form.title.empty()) form.title = attrOf(el, "id");
        if (form.title.empty()) form.title = titleFromAction(form.action);
        if (!form.fields.empty()) forms.push_back(std::move(form));
      }
      n = nextNode(n, depth, false);
      continue;
    }
    const bool skip = t == "script" || t == "style" || t == "template";
    n = nextNode(n, depth, !skip && depth < MAX_DOM_DEPTH);
  }
}

// Keep the links and images in one PSRAM block instead of 160 small strings in internal RAM.
void packArena(WebPageStats& out, const std::vector<WebLink>& links, const std::vector<WebImageInfo>& images) {
  out.linkList.clear();
  out.linkArena.reset();
  size_t arenaBytes = 0;
  for (const auto& l : links) arenaBytes += l.url.size() + l.text.size() + 2;
  for (const auto& im : images) arenaBytes += im.url.size() + im.alt.size() + 2;
  out.imageList.clear();
  if (arenaBytes == 0) return;
  char* arena = static_cast<char*>(heap_caps_malloc(arenaBytes, MALLOC_CAP_SPIRAM));
  if (!arena) arena = static_cast<char*>(heap_caps_malloc(arenaBytes, MALLOC_CAP_8BIT));
  if (!arena) return;
  out.linkArena.reset(arena, [](char* p) { heap_caps_free(p); });
  out.linkList.reserve(links.size());
  char* p = arena;
  for (const auto& l : links) {
    WebLinkRef ref;
    memcpy(p, l.url.c_str(), l.url.size() + 1);
    ref.url = p;
    p += l.url.size() + 1;
    memcpy(p, l.text.c_str(), l.text.size() + 1);
    ref.text = p;
    p += l.text.size() + 1;
    out.linkList.push_back(ref);
  }
  out.imageList.reserve(images.size());
  for (const auto& im : images) {
    WebImageRef ref;
    memcpy(p, im.url.c_str(), im.url.size() + 1);
    ref.url = p;
    p += im.url.size() + 1;
    memcpy(p, im.alt.c_str(), im.alt.size() + 1);
    ref.alt = p;
    p += im.alt.size() + 1;
    out.imageList.push_back(ref);
  }
}

// ---- proxy (inkbrowser fork): the same fields filled from the JSON of GET /v1/page of an old-style proxy ------

// ArduinoJson pool in PSRAM: the answer holds up to 256 KB of text.
struct PsramJsonAllocator : ArduinoJson::Allocator {
  void* allocate(size_t n) override { return heap_caps_malloc(n, MALLOC_CAP_SPIRAM); }
  void deallocate(void* p) override { heap_caps_free(p); }
  void* reallocate(void* p, size_t n) override { return heap_caps_realloc(p, n, MALLOC_CAP_SPIRAM); }
};

WebFieldType proxyFieldType(const char* t) {
  static const struct {
    const char* name;
    WebFieldType type;
  } kTypes[] = {{"text", WebFieldType::Text},         {"search", WebFieldType::Search},
                {"password", WebFieldType::Password}, {"email", WebFieldType::Email},
                {"number", WebFieldType::Number},     {"hidden", WebFieldType::Hidden},
                {"checkbox", WebFieldType::Checkbox}, {"radio", WebFieldType::Radio},
                {"select", WebFieldType::Select},     {"textarea", WebFieldType::Textarea},
                {"submit", WebFieldType::Submit}};
  for (const auto& k : kTypes)
    if (strcmp(k.name, t) == 0) return k.type;
  return WebFieldType::Text;
}

enum class ProxyOutcome { Done, Fallback };  // Done: `out` holds the result (ok or error). Fallback: try direct.

ProxyOutcome runViaProxy(const std::string& url, WebPageStats& out, std::string* readableOut,
                         const std::function<bool()>& shouldAbort) {
  const uint32_t t0 = millis();
  std::string json;
  LOG_INF("WEB", "old-style proxy: %s", logUrl(url).c_str());

  WebProxy::Body body;
  int status = 0;
  const bool answered = WebProxy::request("/v1/page?url=" + WebProxy::urlEncode(url), false, json, shouldAbort, 30000,
                                          body, status, 1024 * 1024);
  if (shouldAbort && shouldAbort()) {
    out.error = "cancelled";
    return ProxyOutcome::Done;
  }
  if (!answered) {
    LOG_INF("WEB", "proxy no answer (status %d, %u B) after %lu ms: direct", status, (unsigned)body.len,
            (unsigned long)(millis() - t0));
    WebProxy::markDown();
    return ProxyOutcome::Fallback;
  }
  if (status != 200) {
    LOG_INF("WEB", "proxy HTTP %d%s", status, status == 401 ? " (wrong or missing token)" : "");
    return ProxyOutcome::Fallback;
  }

  PsramJsonAllocator alloc;
  JsonDocument doc(&alloc);
  const uint32_t t1 = millis();
  const DeserializationError err = deserializeJson(doc, reinterpret_cast<const char*>(body.data), body.len);
  const size_t bodyBytes = body.len;
  body.release();  // the document owns copies of the strings now
  out.parseMs = millis() - t1;
  if (err) {
    LOG_ERR("WEB", "proxy JSON error: %s (%u B)", err.c_str(), (unsigned)bodyBytes);
    return ProxyOutcome::Fallback;
  }
  if (!(doc["ok"] | false)) {
    const char* e = doc["error"] | "proxy error";
    LOG_INF("WEB", "proxy says ok=false: %s", e);
    return ProxyOutcome::Fallback;
  }

  const char* fu = doc["final_url"] | "";
  out.finalUrl = fu[0] ? fu : url;
  const char* title = doc["title"] | "";
  size_t tl = strlen(title);
  if (tl > 120) {
    tl = 120;
    while (tl > 0 && (static_cast<unsigned char>(title[tl]) & 0xC0) == 0x80) tl--;
  }
  out.title.assign(title, tl);
  out.viaHelper = true;
  out.httpStatus = doc["http_status"] | 200;

  std::vector<WebLink> links;
  for (JsonObject o : doc["links"].as<JsonArray>()) {
    if (links.size() >= WebPageProbe::MAX_LINKS) break;
    const char* lu = o["url"] | "";
    const char* lt = o["text"] | "";
    links.push_back({lu, lt});  // never skip one: the [n] markers in the text count them all
  }
  std::vector<WebImageInfo> images;
  for (JsonObject o : doc["images"].as<JsonArray>()) {
    if (images.size() >= WebImageLogic::MAX_PAGE_IMAGES) break;
    const char* iu = o["url"] | "";
    const char* ia = o["alt"] | "";
    images.push_back({iu, ia});
  }
  {
    std::vector<WebForm> forms;
    for (JsonObject f : doc["forms"].as<JsonArray>()) {
      if (forms.size() >= WebForm::MAX_FORMS) break;
      WebForm form;
      form.post = f["post"] | false;
      form.action = static_cast<const char*>(f["action"] | "");
      form.title = static_cast<const char*>(f["title"] | "");
      for (JsonObject jf : f["fields"].as<JsonArray>()) {
        if (form.fields.size() >= WebForm::MAX_FIELDS) {
          form.incomplete = true;
          break;
        }
        WebFormField ff;
        ff.type = proxyFieldType(jf["type"] | "text");
        ff.name = static_cast<const char*>(jf["name"] | "");
        ff.label = static_cast<const char*>(jf["label"] | "");
        ff.value = static_cast<const char*>(jf["value"] | "");
        ff.checked = jf["checked"] | false;
        ff.selected = jf["selected"] | -1;
        const int ml = jf["maxlength"] | 0;
        ff.maxLength = ml > 0 && ml < 65535 ? static_cast<uint16_t>(ml) : 0;
        if (ff.type == WebFieldType::Password) ff.value.clear();
        int index = -1;
        for (JsonObject jo : jf["options"].as<JsonArray>()) {
          index++;
          const bool full = ff.options.size() >= WebForm::MAX_OPTIONS;
          if (full && index != ff.selected) continue;
          WebFormOption opt;
          opt.value = static_cast<const char*>(jo["value"] | "");
          opt.label = static_cast<const char*>(jo["label"] | "");
          if (full) {  // the page's choice is kept
            ff.options.back() = std::move(opt);
            ff.selected = static_cast<int>(ff.options.size()) - 1;
          } else {
            ff.options.push_back(std::move(opt));
          }
        }
        form.fields.push_back(std::move(ff));
      }
      if (!form.fields.empty() && !form.action.empty()) forms.push_back(std::move(form));
    }
    out.forms = WebFormSet::pack(forms);
  }
  packArena(out, links, images);

  const char* readable = doc["readable"] | "";
  const size_t rl = strlen(readable);
  for (const char* p = readable; (p = strchr(p, '<')) != nullptr; p++) {
    if (p[1] == 'p' && p[2] == '>') out.paragraphs++;
    if (p[1] == 'h' && p[2] >= '1' && p[2] <= '6' && p[3] == '>') out.headings++;
  }
  if (readableOut) readableOut->assign(readable, rl);
  out.readableBytes = rl;
  out.links = links.size();
  out.htmlBytes = bodyBytes;
  out.fetchMs = millis() - t0;
  out.internalMinDuring = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
  out.internalFreeAfter = out.internalMinDuring;
  out.internalMaxBlockAfter = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
  out.readerInfo = "by proxy";
  out.ok = true;
  LOG_INF("WEB",
          "proxy ok: %s http %d, %u B json, readable %u B, links %u, images %u, forms %u, total %lu ms (parse %lu ms), "
          "title %u B",
          logUrl(out.finalUrl).c_str(), out.httpStatus, (unsigned)bodyBytes, (unsigned)rl,
          (unsigned)out.linkList.size(), (unsigned)out.imageList.size(), (unsigned)out.forms.size(), (unsigned long)out.fetchMs,
          (unsigned long)out.parseMs, (unsigned)out.title.size());
  return ProxyOutcome::Done;
}
}  // namespace

// What the local network gave us, for the log.
static void logNetContext() {
  wifi_ap_record_t ap;
  if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
    LOG_INF("WEB", "net: ap rssi %d ch %d/%d auth %d phy b%d g%d n%d ax%d country %c%c", (int)ap.rssi, (int)ap.primary,
            (int)ap.second, (int)ap.authmode, (int)ap.phy_11b, (int)ap.phy_11g, (int)ap.phy_11n, (int)ap.phy_11ax,
            ap.country.cc[0] ? ap.country.cc[0] : '-', ap.country.cc[1] ? ap.country.cc[1] : '-');
  }
  LOG_INF("WEB", "net: ip %s gw %s mask %s dns %s / %s", WiFi.localIP().toString().c_str(),
          WiFi.gatewayIP().toString().c_str(), WiFi.subnetMask().toString().c_str(), WiFi.dnsIP(0).toString().c_str(),
          WiFi.dnsIP(1).toString().c_str());
}

// ---- page charset -----------------------------------------------------------------------------------------------
namespace {
bool validUtf8(const uint8_t* d, const size_t n) {
  for (size_t i = 0; i < n;) {
    const uint8_t c = d[i];
    size_t cl = 0;
    if (c < 0x80) cl = 1;
    else if (c >= 0xC2 && c < 0xE0) cl = 2;
    else if (c >= 0xE0 && c < 0xF0) cl = 3;
    else if (c >= 0xF0 && c < 0xF5) cl = 4;
    if (cl == 0 || i + cl > n) return false;
    for (size_t k = 1; k < cl; k++)
      if ((d[i + k] & 0xC0) != 0x80) return false;
    i += cl;
  }
  return true;
}

enum class Charset : uint8_t { Other, Cp1251, Cp1252, Koi8r };

// Value after "charset=" in `s` (Content-Type header or the start of the page).
Charset charsetIn(const std::string& s) {
  size_t p = 0;
  while ((p = s.find("charset", p)) != std::string::npos) {
    p += 7;
    size_t q = p;
    while (q < s.size() && s[q] == ' ') q++;
    if (q >= s.size() || s[q] != '=') continue;
    q++;
    while (q < s.size() && (s[q] == ' ' || s[q] == '"' || s[q] == '\'')) q++;
    static const struct {
      const char* name;
      Charset cs;
    } kNames[] = {{"windows-1251", Charset::Cp1251}, {"cp1251", Charset::Cp1251},      {"x-cp1251", Charset::Cp1251},
                  {"windows-1252", Charset::Cp1252}, {"iso-8859-1", Charset::Cp1252},  {"latin1", Charset::Cp1252},
                  {"us-ascii", Charset::Cp1252},     {"koi8-r", Charset::Koi8r},       {"koi8-u", Charset::Koi8r}};
    size_t e = q;
    while (e < s.size() && (isalnum(static_cast<unsigned char>(s[e])) || s[e] == '-' || s[e] == '_')) e++;
    const std::string name = s.substr(q, e - q);
    for (const auto& k : kNames)
      if (name == k.name) return k.cs;
    return Charset::Other;
  }
  return Charset::Other;
}

uint16_t codePoint(const Charset cs, const uint8_t c) {
  static const uint16_t k1252[32] = {
      0x20AC, 0x81, 0x201A, 0x192,  0x201E, 0x2026, 0x2020, 0x2021, 0x2C6, 0x2030, 0x160, 0x2039, 0x152,
      0x8D, 0x17D, 0x8F, 0x90, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014, 0x2DC, 0x2122, 0x161, 0x203A,
      0x153, 0x9D, 0x17E, 0x178};
  static const uint16_t k1251[64] = {
      0x402,  0x403,  0x201A, 0x453,  0x201E, 0x2026, 0x2020, 0x2021, 0x20AC, 0x2030, 0x409, 0x2039, 0x40A,
      0x40C,  0x40B,  0x40F,  0x452,  0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014, 0x98,  0x2122,
      0x459,  0x203A, 0x45A,  0x45C,  0x45B,  0x45F,  0xA0,   0x40E,  0x45E,  0x408,  0xA4,  0x490,  0xA6,
      0xA7,   0x401,  0xA9,   0x404,  0xAB,   0xAC,   0xAD,   0xAE,   0x407,  0xB0,   0xB1,  0x406,  0x456,
      0x491,  0xB5,   0xB6,   0xB7,   0x451,  0x2116, 0x454,  0xBB,   0x458,  0x405,  0x455, 0x457};
  // KOI8 letters 0xC0-0xDF as offsets from U+0430; 0xE0-0xFF are the capitals.
  static const uint8_t kKoi[32] = {30, 0,  1,  22, 4,  5,  20, 3,  21, 8, 9,  10, 11, 12, 13, 14,
                                   15, 31, 16, 17, 18, 19, 6,  2,  28, 27, 7,  24, 29, 25, 23, 26};
  if (c < 0x80) return c;
  switch (cs) {
    case Charset::Cp1251:
      return c >= 0xC0 ? 0x410 + (c - 0xC0) : k1251[c - 0x80];
    case Charset::Koi8r:
      if (c >= 0xE0) return 0x410 + kKoi[c - 0xE0];
      if (c >= 0xC0) return 0x430 + kKoi[c - 0xC0];
      return c == 0xA3 ? 0x451 : c == 0xB3 ? 0x401 : c == 0x9A ? 0xA0 : ' ';  // the rest are box drawing signs
    default:
      return c >= 0xA0 ? c : k1252[c - 0x80];
  }
}

size_t putUtf8(const uint16_t cp, uint8_t* o) {  // o may be nullptr: only the size
  if (cp < 0x80) {
    if (o) o[0] = static_cast<uint8_t>(cp);
    return 1;
  }
  if (cp < 0x800) {
    if (o) {
      o[0] = static_cast<uint8_t>(0xC0 | (cp >> 6));
      o[1] = static_cast<uint8_t>(0x80 | (cp & 0x3F));
    }
    return 2;
  }
  if (o) {
    o[0] = static_cast<uint8_t>(0xE0 | (cp >> 12));
    o[1] = static_cast<uint8_t>(0x80 | ((cp >> 6) & 0x3F));
    o[2] = static_cast<uint8_t>(0x80 | (cp & 0x3F));
  }
  return 3;
}

// Lexbor reads UTF-8 only: converts a page in a single-byte charset (named by the server or by <meta>). `buf` is
// replaced (PSRAM). Text that already is UTF-8 stays as it is, whatever the page says.
void toUtf8(uint8_t*& buf, size_t& len, const std::string& contentType) {
  if (validUtf8(buf, len)) return;
  Charset cs = Charset::Other;
  const std::string header = lowerOf(contentType);
  if (header.find("charset") != std::string::npos)
    cs = charsetIn(header);
  else
    cs = charsetIn(lowerOf(std::string(reinterpret_cast<const char*>(buf), std::min<size_t>(len, 4096))));
  if (cs == Charset::Other) return;
  size_t need = 0;
  for (size_t i = 0; i < len; i++) need += putUtf8(codePoint(cs, buf[i]), nullptr);
  auto* nb = static_cast<uint8_t*>(heap_caps_malloc(need + 1, MALLOC_CAP_SPIRAM));
  if (!nb) return;
  size_t o = 0;
  for (size_t i = 0; i < len; i++) o += putUtf8(codePoint(cs, buf[i]), nb + o);
  nb[o] = 0;
  LOG_INF("WEB", "charset converted: %u -> %u B", (unsigned)len, (unsigned)o);
  heap_caps_free(buf);
  buf = nb;
  len = o;
}

// "" when it cannot be read (wrong charset); callers then show the site name.
std::string cleanTitle(const lxb_char_t* t, const size_t n) {
  if (!t || !validUtf8(t, n)) return "";
  const std::string title(reinterpret_cast<const char*>(t), n);
  if (title.find("\xEF\xBF\xBD") != std::string::npos) return "";
  return WebFormCodec::cleanText(title, 120);
}

bool isHttp(const std::string& url) { return url.rfind("http://", 0) == 0 || url.rfind("https://", 0) == 0; }

WebError errorOfStatus(const int status) {
  if (status == 404 || status == 410) return WebError::NotFound;
  if (status == 0 || status >= 500 || status == 408 || status == 429) return WebError::Network;
  return WebError::Other;
}

bool enoughHeapForTls() {
  const size_t free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
  const size_t block = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
  if (free >= HttpDownloader::MIN_TLS_FREE_HEAP && block >= HttpDownloader::MIN_TLS_MAX_ALLOC) return true;
  LOG_ERR("WEB", "heap too low for https: free=%u max block=%u", (unsigned)free, (unsigned)block);
  return false;
}

// Something a person can fill in or choose.
bool hasVisibleField(const std::vector<WebForm>& forms) {
  for (const auto& f : forms)
    for (const auto& ff : f.fields)
      if (ff.type != WebFieldType::Hidden && ff.type != WebFieldType::Submit) return true;
  return false;
}
}  // namespace

bool WebPageProbe::isPrivateUrl(const std::string& url) {
  const size_t a = url.find("://");
  if (a == std::string::npos) return false;
  std::string host = lowerOf(url.substr(a + 3, url.find_first_of("/?#", a + 3) - (a + 3)));
  if (host.find('@') != std::string::npos) return true;  // carries a user name, maybe a password
  if (!host.empty() && host[0] == '[') return true;      // IPv6 literal
  const size_t colon = host.find(':');
  if (colon != std::string::npos) host.resize(colon);
  while (!host.empty() && host.back() == '.') host.pop_back();
  if (host.find('.') == std::string::npos) return true;  // localhost, "nas"
  static const char* const kLocal[] = {".localhost", ".local", ".lan", ".home.arpa"};
  for (const char* e : kLocal) {
    const size_t n = strlen(e);
    if (host.size() > n && host.compare(host.size() - n, n, e) == 0) return true;
  }
  if (host.find_first_not_of("0123456789.") != std::string::npos) return false;
  const int b0 = atoi(host.c_str());
  const int b1 = atoi(host.c_str() + host.find('.') + 1);
  return b0 == 10 || b0 == 127 || (b0 == 172 && b1 >= 16 && b1 <= 31) || (b0 == 192 && b1 == 168) ||
         (b0 == 169 && b1 == 254);
}

bool WebPageProbe::run(const std::string& url, WebPageStats& out, std::string* readableOut,
                       const std::function<bool()>& shouldAbort, const WebPageRequest* request, const Via via,
                       const bool inlineActions) {
  out = WebPageStats{};
  if (readableOut) readableOut->clear();
  static bool lexborReady = false;
  if (!lexborReady) {
    lexbor_memory_setup(cntMalloc, cntRealloc, cntCalloc, cntFree);
    lexborReady = true;
  }
  // The caller may report a cancel only once: remember it.
  bool cancelled = false;
  const std::function<bool()> abortNow = [&cancelled, &shouldAbort]() {
    if (!cancelled && shouldAbort && shouldAbort()) cancelled = true;
    return cancelled;
  };
  const auto failed = [&out](const WebError kind, const std::string& text) {
    out.errorKind = kind;
    out.error = text;
    return false;
  };

  // 0. Helper: it opens the page in a real browser and sends cleaned HTML, which is read from a temp file on the SD
  // card like an "sd:" page below. When it fails or refuses the address, the page is loaded directly, once.
  const bool isPost = request && request->method != "GET";
  bool liteFile = false;
  bool helperAuth = false;
  if (isHttp(url) && !isPost && via != Via::DirectOnly && !isPrivateUrl(url)) {
    ProxyClient::LiteResult lite;
    std::string perr;
    const ProxyClient::Status ps = ProxyClient::fetchLiteAny(url, abortNow, perr, lite);
    if (ps == ProxyClient::Status::Cancelled) return failed(WebError::None, "cancelled");
    if (ps == ProxyClient::Status::Ok) {
      out.viaHelper = true;
      out.finalUrl = url;
      if (lite.challenge) {
        Storage.remove(ProxyClient::kLiteTmpPath);
        return failed(WebError::RobotCheck, "robot check");
      }
      liteFile = true;
    } else if (ps == ProxyClient::Status::NotPaired && WebProxy::available()) {
      if (runViaProxy(url, out, readableOut, abortNow) == ProxyOutcome::Done) {
        if (out.ok && out.readableBytes == 0 && out.forms.size() == 0) {
          out.ok = false;
          return failed(WebError::NoText, "no readable text");
        }
        return out.ok;
      }
      out = WebPageStats{};  // direct path starts clean
      if (readableOut) readableOut->clear();
    }
    helperAuth = ps == ProxyClient::Status::AuthFailed;
    if (!liteFile) {
      if (via == Via::Helper) return failed(helperAuth ? WebError::HelperAuth : WebError::Network, "helper: " + perr);
      if (ps != ProxyClient::Status::NotPaired) LOG_INF("WEB", "helper failed (%s): direct", perr.c_str());
    }
  }

  // 1. Get the HTML into one PSRAM buffer: from the SD card or over HTTP(S), capped.
  uint8_t* buf = nullptr;
  size_t len = 0, cap = 0;
  bool tooBig = false, allocFail = false;
  size_t chunks = 0;
  out.internalFreeBefore = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
  const uint32_t t0 = millis();
  bool fetched = false;
  bool cutOff = false;  // 2xx (or an error page), but the connection broke inside the body
  int status = 0;
  std::string contentType;
  out.finalUrl = url;

  uint32_t tFirst = 0, tLast = 0, maxGap = 0;
  auto rssiNow = []() {
    wifi_ap_record_t ap;
    return esp_wifi_sta_get_ap_info(&ap) == ESP_OK ? static_cast<int>(ap.rssi) : 0;
  };
  const int rssiBefore = rssiNow();
  auto append = [&](const uint8_t* d, size_t n) {
    chunks++;
    {
      const uint32_t now = millis();
      if (chunks == 1)
        tFirst = now - t0;
      else if (now - tLast > maxGap)
        maxGap = now - tLast;
      tLast = now;
    }
    if (len + n > MAX_HTML_BYTES) {
      tooBig = true;
      return false;
    }
    if (len + n + 1 > cap) {
      size_t ncap = cap ? cap * 2 : 64 * 1024;
      while (ncap < len + n + 1) ncap *= 2;
      auto* nb = static_cast<uint8_t*>(heap_caps_realloc(buf, ncap, MALLOC_CAP_SPIRAM));
      if (!nb) {
        allocFail = true;
        return false;
      }
      buf = nb;
      cap = ncap;
    }
    memcpy(buf + len, d, n);
    len += n;
    return true;
  };

  const bool fromSd = liteFile || url.rfind("sd:", 0) == 0;
  if (fromSd) {
    const std::string path = liteFile ? std::string(ProxyClient::kLiteTmpPath) : url.substr(3);
    HalFile file;
    if (!Storage.openFileForRead("WEB", path.c_str(), file))
      return failed(WebError::NotFound, "file not found: " + path);
    // inkbrowser fork: PSRAM chunk (was a static 2 KB in internal DRAM); small stack buffer as fallback.
    uint8_t smallChunk[256];
    uint8_t* chunk = static_cast<uint8_t*>(heap_caps_malloc(2048, MALLOC_CAP_SPIRAM));
    const size_t chunkSize = chunk ? 2048 : sizeof(smallChunk);
    if (!chunk) chunk = smallChunk;
    fetched = true;
    for (;;) {
      const int n = file.read(chunk, chunkSize);
      if (n <= 0) break;
      if (!append(chunk, static_cast<size_t>(n))) {
        fetched = false;
        break;
      }
    }
    if (chunk != smallChunk) heap_caps_free(chunk);
    file.close();
    if (liteFile) Storage.remove(ProxyClient::kLiteTmpPath);
    status = 200;
  } else {
    logNetContext();
    // Checked here and not earlier: a page through a helper needs no TLS, and the heap may have changed since.
    if (url.rfind("https://", 0) == 0 && !enoughHeapForTls()) {
      out.lowTlsHeap = true;
      return failed(helperAuth ? WebError::HelperAuth : WebError::Memory, "not enough memory for https");
    }
    HttpDownloader::FetchOptions opt;
    opt.statusOut = &status;
    opt.shouldAbort = abortNow;
    if (!isPost) opt.timeoutMs = 12000;  // a POST keeps the long default: it is sent only once
    opt.responseHeaderName = "Content-Type";
    opt.responseHeaderOut = &contentType;
    opt.accept = "text/html,application/xhtml+xml;q=0.5,*/*;q=0.5";
    // inkbrowser fork: cookies on every request, and a POST when a form was submitted.
    opt.finalUrlOut = &out.finalUrl;
    opt.cookieProvider = [](const std::string& u) {
      return WebCookies::jar().cookieHeader(u, WebCookies::nowSeconds());
    };
    opt.onSetCookie = [&out](const std::string& u, const std::string& setCookie) {
      out.setCookie = true;  // a page that changes the session is never cached (NavCache)
      WebCookies::jar().setFromHeader(u, setCookie, WebCookies::nowSeconds());
    };
    if (isPost) {
      opt.method = request->method;
      opt.body = request->body;  // wiped below (and by fetchUrl)
      opt.contentType = request->contentType;
      opt.deliverErrorBodies = true;  // show the page of a failed login (401/403/422) like a browser
    }
    LOG_INF("WEB", "request %s %s (body %u bytes)", opt.method.empty() ? "GET" : opt.method.c_str(),
            logUrl(url).c_str(), (unsigned)opt.body.size());
    bool complete = false;
    opt.completeOut = &complete;
    fetched = HttpDownloader::fetchUrl(url, [&](const uint8_t* d, size_t n) { return append(d, n); }, opt);
    WebFormCodec::secureClear(opt.body);
    cutOff = fetched && !complete;
    if (cutOff) fetched = false;  // part of a page is never shown, cached or saved
    if (WebCookies::jar().needsSave()) WebCookies::jar().save();  // only persistent cookies make it dirty
  }
  out.fetchMs = millis() - t0;
  if (!fromSd)
    LOG_INF("WEB", "net diag: first byte at %lu ms, max gap between chunks %lu ms, chunks %u, rssi %d -> %d",
            (unsigned long)tFirst, (unsigned long)maxGap, (unsigned)chunks, rssiBefore, rssiNow());
  out.httpStatus = status;
  out.htmlBytes = len;
  LOG_INF("WEB", "load done: ok=%d status=%d bytes=%u chunks=%u tooBig=%d allocFail=%d %lu ms", (int)fetched, status,
          (unsigned)len, (unsigned)chunks, (int)tooBig, (int)allocFail, (unsigned long)out.fetchMs);
  if (!fetched || !buf) {
    heap_caps_free(buf);
    if (abortNow()) return failed(WebError::None, "cancelled");
    WebError kind = tooBig      ? WebError::TooBig
                    : allocFail ? WebError::Memory
                    : cutOff    ? WebError::Network
                    : fetched   ? WebError::NoText  // an empty answer
                    : isPost    ? WebError::Form
                                : errorOfStatus(status);
    if (helperAuth && (kind == WebError::Network || kind == WebError::TooBig || kind == WebError::Memory))
      kind = WebError::HelperAuth;  // the page needs the helper, and the helper needs its code again
    std::string why = tooBig      ? "page larger than 2 MB"
                      : allocFail ? "out of memory"
                      : cutOff    ? "answer cut off"
                                  : "fetch failed";
    if (status) why += " (HTTP " + std::to_string(status) + ")";
    return failed(kind, why);
  }
  buf[len] = 0;
  toUtf8(buf, len, contentType);

  // 2. Parse.
  g_live = g_peak = 0;
  const uint32_t t1 = millis();
  lxb_html_document_t* doc = lxb_html_document_create();
  const lxb_status_t st = doc ? lxb_html_document_parse(doc, buf, len) : LXB_STATUS_ERROR;
  out.parseMs = millis() - t1;
  out.internalMinDuring = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);

  // 3. Walk the DOM: count, and extract readable XHTML.
  if (st == LXB_STATUS_OK) {
    size_t tl = 0;
    const lxb_char_t* t = lxb_html_document_title(doc, &tl);
    out.title = cleanTitle(t, tl);
    const uint32_t t2 = millis();
    Extract ex;
    ex.stats = &out;
    std::vector<WebLink> links;
    ex.list = &links;
    std::vector<WebImageInfo> images;
    ex.images = &images;
    ex.base = out.finalUrl.empty() ? url : out.finalUrl;  // relative links: against the answering address
    ex.fromHelper = liteFile;
    ex.inlineActions = inlineActions;
    lxb_dom_node_t* top = lxb_dom_node_first_child(lxb_dom_interface_node(doc));
    // Reader mode: main content by Readability scoring. Fallback (link lists such as Hacker News, small or
    // undecidable pages, switch off) keeps the old <main>/<article>/whole-page walk unchanged.
    const WebReadability::Result rd =
        WebReadability::analyze(lxb_dom_interface_node(lxb_html_document_body_element(doc)));
    LOG_INF("WEB", "readability: %s, score %d, link density %d%%, nodes %u, candidates %u, roots %u, text %u B",
            WebReadability::reasonName(rd.reason), static_cast<int>(rd.bestScore),
            static_cast<int>(rd.pageLinkDensity * 100.0f), (unsigned)rd.nodesVisited, (unsigned)rd.candidates,
            (unsigned)rd.rootCount, (unsigned)rd.textBytes);
    if (!rd.fallback && rd.rootCount > 0) {
      out.readerInfo = "main content, " + std::to_string(rd.rootCount) + (rd.rootCount == 1 ? " part" : " parts");
      ex.reader = true;
      for (uint8_t i = 0; i < rd.rootCount && ex.out.size() < MAX_READABLE_BYTES; i++) {
        ex.tag = "p";
        walk(rd.roots[i], ex, /*single=*/true);  // the root element itself, not its siblings
        ex.flush();
      }
    } else {
      out.readerInfo = std::string("whole page (") + WebReadability::reasonName(rd.reason) + ")";
      lxb_dom_node_t* root = findTag(top, "main");
      if (!root) root = findTag(top, "article");
      if (root) {
        ex.tag = "p";
        walk(lxb_dom_node_first_child(root), ex);  // only the main content area
      } else {
        walk(top, ex);
      }
    }
    ex.flush();
    bool canFillIn = false;
    {
      std::vector<WebForm> forms;
      collectForms(top, ex.base, forms);
      canFillIn = hasVisibleField(forms);
      out.forms = WebFormSet::pack(forms);  // one PSRAM block; the WebForm strings go away here
    }
    out.extractMs = millis() - t2;
    packArena(out, links, images);
    if (liteFile && ex.out == "<p>(no readable content)</p>\n") ex.out.clear();  // the helpers' text for an empty page
    out.readableBytes = ex.out.size();
    if (ex.out.empty() && !canFillIn) failed(WebError::NoText, "no readable text");
    if (readableOut) *readableOut = std::move(ex.out);
  } else {
    failed(!doc || st == LXB_STATUS_ERROR_MEMORY_ALLOCATION ? WebError::Memory : WebError::Other, "parse failed");
  }
  out.domPeakBytes = g_peak;
  if (doc) lxb_html_document_destroy(doc);
  heap_caps_free(buf);
  out.internalFreeAfter = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
  out.internalMaxBlockAfter = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
  out.ok = out.errorKind == WebError::None;
  LOG_INF("WEB",
          "%s: %u B html, load %lu ms, parse %lu ms, extract %lu ms, readable %u B, DOM peak %u B, nodes %u, "
          "internal free %u -> %u, links %u, images %u, forms %u, paragraphs %u, headings %u, title %u B",
          logUrl(url).c_str(), (unsigned)out.htmlBytes, (unsigned long)out.fetchMs, (unsigned long)out.parseMs,
          (unsigned long)out.extractMs, (unsigned)out.readableBytes, (unsigned)out.domPeakBytes, (unsigned)out.nodes,
          (unsigned)out.internalFreeBefore, (unsigned)out.internalFreeAfter, (unsigned)out.linkList.size(),
          (unsigned)out.imageList.size(), (unsigned)out.forms.size(), (unsigned)out.paragraphs,
          (unsigned)out.headings, (unsigned)out.title.size());  // a title can hold search words
  return out.ok;
}

void WebPageProbe::setReaderMode(const bool on) { WebReadability::setEnabled(on); }
bool WebPageProbe::readerMode() { return WebReadability::enabled(); }

// ---- NavCache payload (inkbrowser fork) ----------------------------------------------------------------------
// Layout: magic, version, strings and counters of WebPageStats, links, images, forms (decoded with
// WebFormSet::get, packed again on restore), readable XHTML. Little-endian, this firmware only.
namespace {
constexpr uint8_t kCacheMagic = 0x57;  // 'W'
constexpr uint8_t kCacheVersion = 3;   // bump on any layout change, also of the readable text

struct StrRef {
  const char* p;
  size_t n;
};
}  // namespace

bool WebPageProbe::packForCache(const WebPageStats& s, const std::string& readable, NavCache::BlobWriter& w) {
  const auto u = [&w](const size_t v) { w.u32(static_cast<uint32_t>(v)); };
  w.u8(kCacheMagic);
  w.u8(kCacheVersion);
  w.str(s.title);
  w.str(s.finalUrl);
  w.str(s.readerInfo);
  w.u8(s.viaHelper ? 1 : 0);
  w.i32(s.httpStatus);
  u(s.htmlBytes);
  u(s.fetchMs);
  u(s.parseMs);
  u(s.extractMs);
  u(s.domPeakBytes);
  u(s.nodes);
  u(s.elems);
  u(s.paragraphs);
  u(s.headings);
  u(s.links);
  u(s.textBytes);
  u(s.linkList.size());
  for (const auto& l : s.linkList) {
    w.str(l.url);
    w.str(l.text);
  }
  u(s.imageList.size());
  for (const auto& im : s.imageList) {
    w.str(im.url);
    w.str(im.alt);
  }
  u(s.forms.size());
  for (size_t i = 0; i < s.forms.size(); i++) {
    WebForm f;
    if (!s.forms.get(i, f)) return false;
    if (f.hasPassword()) {  // login pages are never cached (session-bound, and the SD copy would outlive a logout)
      f.wipe();
      return false;
    }
    for (const auto& ff : f.fields) {  // hidden values of a POST form are session secrets (CSRF): not cached
      if (f.post && ff.type == WebFieldType::Hidden && !ff.value.empty()) {
        f.wipe();
        return false;
      }
    }
    w.str(f.action);
    w.u8(f.post ? 1 : 0);
    w.str(f.title);
    w.u8(f.incomplete ? 1 : 0);
    u(f.fields.size());
    for (const auto& ff : f.fields) {
      w.u8(static_cast<uint8_t>(ff.type));
      w.str(ff.name);
      w.str(ff.label);
      w.str(ff.value);
      w.u8(ff.checked ? 1 : 0);
      w.i32(ff.selected);
      u(ff.maxLength);
      u(ff.options.size());
      for (const auto& o : ff.options) {
        w.str(o.value);
        w.str(o.label);
      }
    }
  }
  w.str(readable);
  return w.ok();
}

bool WebPageProbe::unpackFromCache(const uint8_t* data, const size_t size, WebPageStats& out, std::string& readable) {
  out = WebPageStats{};
  readable.clear();
  const auto fail = [&out, &readable]() {
    out = WebPageStats{};
    readable.clear();
    return false;
  };
  if (!data || size < 2) return false;
  NavCache::BlobReader r(data, size);
  if (r.u8() != kCacheMagic || r.u8() != kCacheVersion) return false;
  r.str(out.title);
  r.str(out.finalUrl);
  r.str(out.readerInfo);
  out.viaHelper = r.u8() != 0;
  out.httpStatus = r.i32();
  out.htmlBytes = r.u32();
  out.fetchMs = r.u32();
  out.parseMs = r.u32();
  out.extractMs = r.u32();
  out.domPeakBytes = r.u32();
  out.nodes = r.u32();
  out.elems = r.u32();
  out.paragraphs = r.u32();
  out.headings = r.u32();
  out.links = r.u32();
  out.textBytes = r.u32();

  // Links and images: views into the payload first, then one arena (PSRAM) like packArena().
  std::vector<StrRef> refs;
  size_t arenaBytes = 0;
  const auto view = [&r, &refs, &arenaBytes]() {
    StrRef v{"", 0};
    r.strView(v.p, v.n);
    arenaBytes += v.n + 1;
    refs.push_back(v);
  };
  const uint32_t linkCount = r.u32();
  if (!r.ok() || linkCount > MAX_LINKS) return fail();
  refs.reserve(2u * linkCount);
  for (uint32_t i = 0; i < linkCount; i++) {
    view();
    view();
  }
  const uint32_t imageCount = r.u32();
  if (!r.ok() || imageCount > WebImageLogic::MAX_PAGE_IMAGES) return fail();
  for (uint32_t i = 0; i < imageCount; i++) {
    view();
    view();
  }
  if (!r.ok()) return fail();
  if (arenaBytes > 0) {
    char* arena = static_cast<char*>(heap_caps_malloc(arenaBytes, MALLOC_CAP_SPIRAM));
    if (!arena) arena = static_cast<char*>(heap_caps_malloc(arenaBytes, MALLOC_CAP_8BIT));
    if (!arena) return fail();
    out.linkArena.reset(arena, [](char* p) { heap_caps_free(p); });
    char* p = arena;
    std::vector<const char*> ptrs;
    ptrs.reserve(refs.size());
    for (const StrRef& v : refs) {
      memcpy(p, v.p, v.n);
      p[v.n] = 0;
      ptrs.push_back(p);
      p += v.n + 1;
    }
    out.linkList.reserve(linkCount);
    for (uint32_t i = 0; i < linkCount; i++) {
      WebLinkRef ref;
      ref.url = ptrs[2 * i];
      ref.text = ptrs[2 * i + 1];
      out.linkList.push_back(ref);
    }
    out.imageList.reserve(imageCount);
    for (uint32_t i = 0; i < imageCount; i++) {
      WebImageRef ref;
      ref.url = ptrs[2 * (linkCount + i)];
      ref.alt = ptrs[2 * (linkCount + i) + 1];
      out.imageList.push_back(ref);
    }
  }
  refs.clear();
  refs.shrink_to_fit();

  const uint32_t formCount = r.u32();
  if (!r.ok() || formCount > WebForm::MAX_FORMS) return fail();
  {
    std::vector<WebForm> forms;
    forms.reserve(formCount);
    for (uint32_t i = 0; i < formCount && r.ok(); i++) {
      WebForm f;
      r.str(f.action);
      f.post = r.u8() != 0;
      r.str(f.title);
      f.incomplete = r.u8() != 0;
      const uint32_t fieldCount = r.u32();
      if (!r.ok() || fieldCount > WebForm::MAX_FIELDS) return fail();
      for (uint32_t k = 0; k < fieldCount && r.ok(); k++) {
        WebFormField ff;
        const uint8_t t = r.u8();
        if (t > static_cast<uint8_t>(WebFieldType::Submit)) return fail();
        ff.type = static_cast<WebFieldType>(t);
        r.str(ff.name);
        r.str(ff.label);
        r.str(ff.value);
        ff.checked = r.u8() != 0;
        ff.selected = r.i32();
        ff.maxLength = static_cast<uint16_t>(r.u32());
        const uint32_t optionCount = r.u32();
        if (!r.ok() || optionCount > WebForm::MAX_OPTIONS) return fail();
        for (uint32_t o = 0; o < optionCount && r.ok(); o++) {
          WebFormOption opt;
          r.str(opt.value);
          r.str(opt.label);
          ff.options.push_back(std::move(opt));
        }
        f.fields.push_back(std::move(ff));
      }
      forms.push_back(std::move(f));
    }
    if (!r.ok()) return fail();
    out.forms = WebFormSet::pack(forms);
  }
  r.str(readable);
  if (!r.ok() || !r.atEnd()) return fail();
  out.readableBytes = readable.size();
  out.internalFreeBefore = out.internalMinDuring = out.internalFreeAfter =
      heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
  out.internalMaxBlockAfter = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
  out.fromCache = true;
  out.ok = true;
  return true;
}

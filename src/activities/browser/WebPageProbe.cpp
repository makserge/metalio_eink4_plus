#include "WebPageProbe.h"

#include <Arduino.h>
#include <HalStorage.h>
#include <Logging.h>
#include <esp_heap_caps.h>
#include <WiFi.h>
#include <esp_wifi.h>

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
                                      "aside",  "form",   "svg",      "iframe",   "button", "select", "input",
                                      "textarea", "canvas", "audio",  "video",    "object", "embed", "map"};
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

// First element with this tag name, depth first (nullptr if none).
lxb_dom_node_t* findTag(lxb_dom_node_t* n, const char* tag, int depth) {
  for (; n; n = lxb_dom_node_next(n)) {
    if (n->type == LXB_DOM_NODE_TYPE_ELEMENT) {
      size_t len = 0;
      const lxb_char_t* name = lxb_dom_element_local_name(lxb_dom_interface_element(n), &len);
      if (nameIs(name, len, tag)) return n;
      if (depth < 120) {
        lxb_dom_node_t* r = findTag(lxb_dom_node_first_child(n), tag, depth + 1);
        if (r) return r;
      }
    }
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
  int linkDepth = 0;  // > 0 while walking the children of a listed <a>
  std::string base;
  size_t flushes = 0;
  bool reader = false;  // walking roots chosen by WebReadability: clutter (share bars, comments) inside is skipped

  void flush() {
    flushes++;
    size_t a = 0, b = para.size();
    while (a < b && para[a] == ' ') a++;
    while (b > a && para[b - 1] == ' ') b--;
    if (b > a && out.size() < WebPageProbe::MAX_READABLE_BYTES) {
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

  void addText(const char* d, size_t n) {
    for (size_t i = 0; i < n;) {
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
        static const char kArrow[4] = {'<', '^', '>', 'v'};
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

// "a &amp; b" back to "a & b" for the link list (the text was escaped for XHTML).
std::string unescapeXml(std::string t) {
  const char* const from[] = {"&amp;", "&lt;", "&gt;"};
  const char to[] = {'&', '<', '>'};
  for (int k = 0; k < 3; k++) {
    size_t pos = 0;
    while ((pos = t.find(from[k], pos)) != std::string::npos) {
      t.replace(pos, strlen(from[k]), 1, to[k]);
      pos++;
    }
  }
  return t;
}

// Absolute http(s) address for a link, or "" when it is not worth listing.
std::string absoluteLink(const std::string& base, const std::string& href) {
  if (href.empty() || href[0] == '#') return "";
  if (href.rfind("javascript:", 0) == 0 || href.rfind("mailto:", 0) == 0 || href.rfind("tel:", 0) == 0 ||
      href.rfind("data:", 0) == 0)
    return "";
  if (href.rfind("http://", 0) == 0 || href.rfind("https://", 0) == 0) return href;
  if (base.rfind("http", 0) != 0) return "";  // relative link on an SD file: no base address
  std::string out;
  if (!freeink::SecureHttpClient::resolveUrl(base, href, out)) return "";
  return out;
}

std::string attrValue(lxb_dom_element_t* el, const char* name) {
  size_t n = 0;
  const lxb_char_t* v = lxb_dom_element_get_attribute(el, reinterpret_cast<const lxb_char_t*>(name), strlen(name), &n);
  return v ? std::string(reinterpret_cast<const char*>(v), n) : std::string();
}

// <img>: a marker line "[image N: alt]" in the text and an entry in ex.images. The browser lists the entries
// after the links; opening one shows the picture full screen (WebImageActivity). Inside a link the marker stays
// inline, so the link keeps a text and its number.
void addImage(lxb_dom_element_t* el, Extract& ex) {
  std::string lazy = attrValue(el, "data-src");
  if (lazy.empty()) lazy = attrValue(el, "data-original");
  if (lazy.empty()) lazy = attrValue(el, "data-lazy-src");
  std::string srcset = attrValue(el, "srcset");
  if (srcset.empty()) srcset = attrValue(el, "data-srcset");
  const std::string src = WebImageLogic::pickSource(attrValue(el, "src"), lazy, srcset);
  if (src.empty()) return;
  const std::string url = absoluteLink(ex.base, src);  // "" for data:, javascript:, '#', or no base address
  const std::string alt = attrValue(el, "alt");
  if (WebImageLogic::shouldSkipImage(url, WebImageLogic::parseDimension(attrValue(el, "width")),
                                     WebImageLogic::parseDimension(attrValue(el, "height")), alt,
                                     attrValue(el, "style")))
    return;
  ex.images->push_back({url, WebImageLogic::shortAlt(alt)});
  const std::string marker = WebImageLogic::imageMarker(static_cast<int>(ex.images->size()), alt);
  const char* const prevTag = ex.tag;
  if (ex.linkDepth == 0) {
    ex.flush();  // text before the picture ends its paragraph; the marker gets a line of its own
    ex.tag = "p";
  } else if (!ex.para.empty()) {
    ex.spacePending = true;
  }
  ex.addText(marker.data(), marker.size());  // escapes and drops glyphs the font cannot draw
  if (ex.linkDepth == 0) {
    ex.flush();
    ex.tag = prevTag;
  }
}

// single: walk only `n` itself (a root chosen by WebReadability), not the siblings that follow it.
void walk(lxb_dom_node_t* n, Extract& ex, int depth, bool single = false) {
  WebPageStats& s = *ex.stats;
  for (; n; n = single ? nullptr : lxb_dom_node_next(n)) {
    s.nodes++;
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
      if (isSkipped(name, len) || isHiddenOrChrome(el)) continue;
      if (ex.reader && depth > 0 && WebReadability::isClutter(el)) continue;  // never on the fallback path
      if (nameIs(name, len, "br")) {
        ex.spacePending = true;
        continue;
      }
      if (nameIs(name, len, "img")) {
        if (ex.images && ex.images->size() < WebImageLogic::MAX_PAGE_IMAGES) addImage(el, ex);
        continue;
      }
      if (hrefAttr && ex.list && ex.list->size() < WebPageProbe::MAX_LINKS) {
        const size_t startPara = ex.para.size();
        const size_t f0 = ex.flushes;
        ex.linkDepth++;
        if (depth < 120) walk(lxb_dom_node_first_child(n), ex, depth + 1);
        ex.linkDepth--;
        if (ex.flushes == f0 && ex.para.size() > startPara) {
          std::string text = ex.para.substr(startPara);
          size_t a = 0;
          while (a < text.size() && text[a] == ' ') a++;
          text.erase(0, a);
          while (!text.empty() && text.back() == ' ') text.pop_back();
          const std::string url = absoluteLink(ex.base, std::string(reinterpret_cast<const char*>(hrefAttr), alen));
          if (!text.empty() && !url.empty() && url.size() < 300) {
            text = unescapeXml(text);
            if (text.size() > 48) {  // cut at a UTF-8 boundary
              size_t cut = 48;
              while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80) cut--;
              text.resize(cut);
              text += "...";
            }
            ex.list->push_back({url, text});
            // Inline link span (tapped directly on the page); the old " [n]" suffix only when asked for.
            {
              size_t b = startPara;
              while (b < ex.para.size() && ex.para[b] == ' ') b++;
              size_t e = ex.para.size();
              while (e > b && ex.para[e - 1] == ' ') e--;
              std::string esc;
              esc.reserve(url.size() + 16);
              for (const char c : url) {
                if (c == '&') esc += "&amp;";
                else if (c == '<') esc += "&lt;";
                else if (c == '>') esc += "&gt;";
                else if (c == '"') esc += "%22";
                else esc += c;
              }
              if (e > b) {
                ex.para.insert(e, "</a>");
                ex.para.insert(b, "<a href=\"" + esc + "\">");
              }
              if (WebReadability::linkSuffix()) ex.para += " [" + std::to_string(ex.list->size()) + "]";
            }
          }
        }
        continue;
      }
      const char* bt = blockTag(name, len);
      if (bt[0]) {
        ex.flush();
        const char* prev = ex.tag;
        ex.tag = bt;
        if (depth < 120) walk(lxb_dom_node_first_child(n), ex, depth + 1);
        ex.flush();
        ex.tag = prev;
      } else if (depth < 120) {
        walk(lxb_dom_node_first_child(n), ex, depth + 1);
      }
    } else if (n->type == LXB_DOM_NODE_TYPE_TEXT) {
      auto* cd = lxb_dom_interface_character_data(n);
      s.textBytes += cd->data.length;
      ex.addText(reinterpret_cast<const char*>(cd->data.data), cd->data.length);
    }
    if (ex.out.size() >= WebPageProbe::MAX_READABLE_BYTES) return;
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
void formText(lxb_dom_node_t* n, std::string& out, size_t maxBytes, int depth) {
  for (; n && out.size() < maxBytes; n = lxb_dom_node_next(n)) {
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
      if (t == "script" || t == "style" || t == "select" || t == "textarea" || t == "button") continue;
      formText(lxb_dom_node_first_child(n), out, maxBytes, depth + 1);
    }
  }
}

std::string textOf(lxb_dom_node_t* firstChild, size_t maxBytes = 160) {
  std::string s;
  formText(firstChild, s, maxBytes, 0);
  if (s.size() >= maxBytes)  // may end inside a UTF-8 character: drop the multi-byte tail
    while (!s.empty() && (static_cast<unsigned char>(s.back()) & 0x80)) s.pop_back();
  while (!s.empty() && s.back() == ' ') s.pop_back();
  size_t a = 0;
  while (a < s.size() && s[a] == ' ') a++;
  return s.substr(a);
}

struct FormBuild {
  std::vector<std::pair<std::string, std::string>> labelFor;  // id -> label text, from <label for=id>
};

void collectLabelFor(lxb_dom_node_t* n, FormBuild& fb, int depth) {
  for (; n; n = lxb_dom_node_next(n)) {
    if (n->type != LXB_DOM_NODE_TYPE_ELEMENT) continue;
    if (tagName(n) == "label" && fb.labelFor.size() < 2 * WebForm::MAX_FIELDS) {
      const std::string id = attrOf(lxb_dom_interface_element(n), "for");
      if (!id.empty()) fb.labelFor.emplace_back(id, textOf(lxb_dom_node_first_child(n)));
    }
    if (depth < 60) collectLabelFor(lxb_dom_node_first_child(n), fb, depth + 1);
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
      if (hasAttr(el, "disabled") || f.options.size() >= WebForm::MAX_OPTIONS) continue;
      WebFormOption o;
      o.label = textOf(lxb_dom_node_first_child(n), 80);
      o.value = hasAttr(el, "value") ? attrOf(el, "value") : o.label;
      if (hasAttr(el, "selected")) f.selected = static_cast<int>(f.options.size());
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
  for (lxb_dom_node_t* c = lxb_dom_node_first_child(n); c && f.value.size() < WebForm::MAX_TEXTAREA_BYTES;
       c = lxb_dom_node_next(c)) {
    if (c->type != LXB_DOM_NODE_TYPE_TEXT) continue;
    auto* cd = lxb_dom_interface_character_data(c);
    f.value.append(reinterpret_cast<const char*>(cd->data.data), cd->data.length);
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

void collectControls(lxb_dom_node_t* n, WebForm& form, const FormBuild& fb, const std::string& wrap, int depth) {
  for (; n; n = lxb_dom_node_next(n)) {
    if (n->type != LXB_DOM_NODE_TYPE_ELEMENT) continue;
    if (form.fields.size() >= WebForm::MAX_FIELDS) return;
    const std::string t = tagName(n);
    auto* el = lxb_dom_interface_element(n);
    if (t == "label") {
      const std::string w = textOf(lxb_dom_node_first_child(n));
      if (depth < 60) collectControls(lxb_dom_node_first_child(n), form, fb, w, depth + 1);
    } else if (t == "input") {
      addInput(el, form, fb, wrap);
    } else if (t == "select") {
      addSelect(n, form, fb, wrap);
    } else if (t == "textarea") {
      addTextarea(n, form, fb, wrap);
    } else if (t == "button") {
      addButton(n, form);
    } else if (t == "script" || t == "style" || t == "template" || t == "noscript" || t == "form") {
      continue;
    } else if (depth < 60) {
      collectControls(lxb_dom_node_first_child(n), form, fb, wrap, depth + 1);
    }
  }
}

std::string titleFromAction(const std::string& action) {
  std::string a = action.substr(0, action.find_first_of("?#"));
  while (!a.empty() && a.back() == '/') a.pop_back();
  const size_t slash = a.rfind('/');
  return slash == std::string::npos ? a : a.substr(slash + 1);
}

void collectForms(lxb_dom_node_t* n, const std::string& base, std::vector<WebForm>& forms, int depth) {
  for (; n; n = lxb_dom_node_next(n)) {
    if (forms.size() >= WebForm::MAX_FORMS) return;
    if (n->type != LXB_DOM_NODE_TYPE_ELEMENT) continue;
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
        ok = freeink::SecureHttpClient::resolveUrl(base, action, form.action);
      } else {
        form.action = action;  // page from the SD card: only an absolute action can work
        ok = lowerOf(action.substr(0, 4)) == "http";
      }
      if (ok) {
        form.post = lowerOf(attrOf(el, "method")) == "post";
        FormBuild fb;
        collectLabelFor(lxb_dom_node_first_child(n), fb, 0);
        collectControls(lxb_dom_node_first_child(n), form, fb, "", 0);
        form.title = attrOf(el, "aria-label");
        if (form.title.empty()) form.title = attrOf(el, "name");
        if (form.title.empty()) form.title = attrOf(el, "id");
        if (form.title.empty()) form.title = titleFromAction(form.action);
        if (!form.fields.empty()) forms.push_back(std::move(form));
      }
      continue;
    }
    if (t == "script" || t == "style" || t == "template") continue;
    if (depth < 120) collectForms(lxb_dom_node_first_child(n), base, forms, depth + 1);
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

// ---- proxy (inkbrowser fork): the same fields filled from the JSON of GET /v1/page, POST /v1/submit -----------

// ArduinoJson pool in PSRAM: the answer holds up to 256 KB of text.
struct PsramJsonAllocator : ArduinoJson::Allocator {
  void* allocate(size_t n) override { return heap_caps_malloc(n, MALLOC_CAP_SPIRAM); }
  void deallocate(void* p) override { heap_caps_free(p); }
  void* reallocate(void* p, size_t n) override { return heap_caps_realloc(p, n, MALLOC_CAP_SPIRAM); }
};

void jsonEscapeAppend(std::string& out, const std::string& s) {
  static const char hex[] = "0123456789abcdef";
  for (const char ch : s) {
    const unsigned char c = static_cast<unsigned char>(ch);
    if (c == '"' || c == '\\') {
      out += '\\';
      out += ch;
    } else if (c < 0x20) {
      out += "\\u00";
      out += hex[c >> 4];
      out += hex[c & 15];
    } else {
      out += ch;
    }
  }
}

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
                         const std::function<bool()>& shouldAbort, const WebPageRequest* request) {
  const bool post = request && request->method == "POST";
  const uint32_t t0 = millis();
  std::string path, json;
  if (post) {
    json.reserve(request->body.size() + url.size() + request->contentType.size() + 96);
    json += "{\"action\":\"";
    jsonEscapeAppend(json, url);
    json += "\",\"method\":\"POST\",\"content_type\":\"";
    jsonEscapeAppend(json, request->contentType);
    json += "\",\"body\":\"";
    jsonEscapeAppend(json, request->body);
    json += "\"}";
    path = "/v1/submit";
  } else {
    path = "/v1/page?url=" + WebProxy::urlEncode(url);
  }
  LOG_INF("WEB", "proxy %s %s (%u B body)", post ? "submit" : "page", url.c_str(), (unsigned)json.size());

  WebProxy::Body body;
  int status = 0;
  const bool answered = WebProxy::request(path, post, json, shouldAbort, 30000, body, status, 1024 * 1024);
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
    // A POST the proxy did process must not be sent a second time; 400/401 mean it was refused unseen.
    if (post && status != 400 && status != 401) {
      out.error = "proxy error (HTTP " + std::to_string(status) + ")";
      return ProxyOutcome::Done;
    }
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
    if (post) {
      out.error = "proxy answer unreadable";
      return ProxyOutcome::Done;
    }
    return ProxyOutcome::Fallback;
  }
  if (!(doc["ok"] | false)) {
    const char* e = doc["error"] | "proxy error";
    LOG_INF("WEB", "proxy says ok=false: %s", e);
    if (post) {
      out.error = e;
      out.httpStatus = doc["http_status"] | 0;
      return ProxyOutcome::Done;
    }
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
        if (form.fields.size() >= WebForm::MAX_FIELDS) break;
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
        for (JsonObject jo : jf["options"].as<JsonArray>()) {
          if (ff.options.size() >= WebForm::MAX_OPTIONS) break;
          WebFormOption opt;
          opt.value = static_cast<const char*>(jo["value"] | "");
          opt.label = static_cast<const char*>(jo["label"] | "");
          ff.options.push_back(std::move(opt));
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
          "title [%s]",
          out.finalUrl.c_str(), out.httpStatus, (unsigned)bodyBytes, (unsigned)rl, (unsigned)out.linkList.size(),
          (unsigned)out.imageList.size(), (unsigned)out.forms.size(), (unsigned long)out.fetchMs,
          (unsigned long)out.parseMs, out.title.c_str());
  return ProxyOutcome::Done;
}
}  // namespace

// Network context for the log: what the local network gave us, what the host resolves to and
// whether a raw TCP connect to it works. Helps tell a router/DNS problem from a device problem.
static void logNetContext(const std::string& url) {
  wifi_ap_record_t ap;
  if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
    LOG_INF("WEB", "net: ap rssi %d ch %d/%d auth %d phy b%d g%d n%d ax%d country %c%c", (int)ap.rssi, (int)ap.primary,
            (int)ap.second, (int)ap.authmode, (int)ap.phy_11b, (int)ap.phy_11g, (int)ap.phy_11n, (int)ap.phy_11ax,
            ap.country.cc[0] ? ap.country.cc[0] : '-', ap.country.cc[1] ? ap.country.cc[1] : '-');
  }
  LOG_INF("WEB", "net: ip %s gw %s mask %s dns %s / %s", WiFi.localIP().toString().c_str(),
          WiFi.gatewayIP().toString().c_str(), WiFi.subnetMask().toString().c_str(), WiFi.dnsIP(0).toString().c_str(),
          WiFi.dnsIP(1).toString().c_str());
  const bool https = url.rfind("https://", 0) == 0;
  size_t a = url.find("://");
  if (a == std::string::npos) return;
  a += 3;
  size_t b = url.find_first_of("/:", a);
  std::string host = url.substr(a, b == std::string::npos ? std::string::npos : b - a);
  IPAddress ip;
  uint32_t t = millis();
  const int dnsOk = WiFi.hostByName(host.c_str(), ip);
  LOG_INF("WEB", "net: dns %s -> %s ok=%d in %lu ms", host.c_str(), ip.toString().c_str(), dnsOk,
          (unsigned long)(millis() - t));
  if (!dnsOk || true) return;  // raw TCP probe below is disabled: it added up to 6 s to every load
  WiFiClient c;
  t = millis();
  const bool conn = c.connect(ip, https ? 443 : 80, 6000);
  LOG_INF("WEB", "net: raw tcp connect to %s:%d ok=%d in %lu ms", ip.toString().c_str(), https ? 443 : 80, (int)conn,
          (unsigned long)(millis() - t));
  c.stop();
}

bool WebPageProbe::run(const std::string& url, WebPageStats& out, std::string* readableOut,
                       const std::function<bool()>& shouldAbort, const WebPageRequest* request) {
  out = WebPageStats{};
  if (readableOut) readableOut->clear();
  static bool lexborReady = false;
  if (!lexborReady) {
    lexbor_memory_setup(cntMalloc, cntRealloc, cntCalloc, cntFree);
    lexborReady = true;
  }

  // 0. Proxy (inkbrowser fork): when one is configured and healthy it does the TLS, parsing and extraction.
  // Any failure falls through to the direct path below.
  // Lite mode (paired proxy, /info protocol): ProxyClient streams the cleaned HTML to a temp file on the SD card,
  // which is then read like an "sd:" page below. Proxy errors are shown, never hidden by a direct fetch.
  bool liteFile = false;
  if ((url.rfind("http://", 0) == 0 || url.rfind("https://", 0) == 0) && WebProxy::isLite() &&
      !(request && request->method != "GET")) {  // lite has no form submit: a POST goes direct
    std::string perr;
    const ProxyClient::Status ps = ProxyClient::fetchLite(url, shouldAbort, perr);
    if (ps != ProxyClient::Status::Ok) {
      out.error = ps == ProxyClient::Status::Cancelled ? perr : "Proxy: " + perr;
      return false;
    }
    liteFile = true;
  }
  if (!liteFile && (url.rfind("http://", 0) == 0 || url.rfind("https://", 0) == 0)) {
    if (!WebProxy::pairedName().empty()) {
      // Paired (new protocol) proxy that is switched off, or a form POST: direct, below.
    } else if (WebProxy::available()) {
      if (runViaProxy(url, out, readableOut, shouldAbort, request) == ProxyOutcome::Done) return out.ok;
      out = WebPageStats{};  // direct path starts clean
      if (readableOut) readableOut->clear();
    } else if (WebProxy::configured()) {
      LOG_INF("WEB", "proxy configured but not available: direct");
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
  int status = 0;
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
  if (!fromSd) logNetContext(url);
  if (fromSd) {
    const std::string path = liteFile ? std::string(ProxyClient::kLiteTmpPath) : url.substr(3);
    HalFile file;
    if (!Storage.openFileForRead("WEB", path.c_str(), file)) {
      out.error = "file not found: " + path;
      return false;
    }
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
    HttpDownloader::FetchOptions opt;
    opt.statusOut = &status;
    opt.shouldAbort = shouldAbort;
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
    if (request && request->method == "POST") {
      opt.method = "POST";
      opt.body = request->body;  // wiped below (and by fetchUrl)
      opt.contentType = request->contentType;
      opt.deliverErrorBodies = true;  // show the page of a failed login (401/403/422) like a browser
    }
    LOG_INF("WEB", "request %s %s (body %u bytes)", opt.method.empty() ? "GET" : opt.method.c_str(), url.c_str(),
            (unsigned)opt.body.size());
    fetched = HttpDownloader::fetchUrl(url, [&](const uint8_t* d, size_t n) { return append(d, n); }, opt);
    WebFormCodec::secureClear(opt.body);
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
    out.error = tooBig ? "page larger than 2 MB" : allocFail ? "out of memory" : "fetch failed";
    if (shouldAbort && shouldAbort()) out.error = "cancelled";
    if (status) out.error += " (HTTP " + std::to_string(status) + ")";
    heap_caps_free(buf);
    return false;
  }
  buf[len] = 0;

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
    if (t) out.title.assign(reinterpret_cast<const char*>(t), tl > 120 ? 120 : tl);
    const uint32_t t2 = millis();
    Extract ex;
    ex.stats = &out;
    std::vector<WebLink> links;
    ex.list = &links;
    std::vector<WebImageInfo> images;
    ex.images = &images;
    ex.base = out.finalUrl.empty() ? url : out.finalUrl;  // relative links: against the answering address
    if (liteFile) ex.base = WebProxy::baseUrl();           // lite HTML: links absolute, images relative to the proxy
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
        walk(rd.roots[i], ex, 0, /*single=*/true);  // the root element itself, not its siblings
        ex.flush();
      }
    } else {
      out.readerInfo = std::string("whole page (") + WebReadability::reasonName(rd.reason) + ")";
      lxb_dom_node_t* root = findTag(top, "main", 0);
      if (!root) root = findTag(top, "article", 0);
      if (root) {
        ex.tag = "p";
        walk(lxb_dom_node_first_child(root), ex, 0);  // only the main content area
      } else {
        walk(top, ex, 0);
      }
    }
    ex.flush();
    if (liteFile) out.readerInfo = ProxyClient::modeLabel() + ", " + out.readerInfo;
    {
      std::vector<WebForm> forms;
      collectForms(top, ex.base, forms, 0);
      out.forms = WebFormSet::pack(forms);  // one PSRAM block; the WebForm strings go away here
    }
    out.extractMs = millis() - t2;
    packArena(out, links, images);
    out.readableBytes = ex.out.size();
    if (readableOut) *readableOut = std::move(ex.out);
  } else {
    out.error = "parse failed";
  }
  out.domPeakBytes = g_peak;
  if (doc) lxb_html_document_destroy(doc);
  heap_caps_free(buf);
  out.internalFreeAfter = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
  out.internalMaxBlockAfter = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
  out.ok = st == LXB_STATUS_OK;
  LOG_INF("WEB",
          "%s: %u B html, load %lu ms, parse %lu ms, extract %lu ms, readable %u B, DOM peak %u B, nodes %u, "
          "internal free %u -> %u, links %u, images %u, forms %u, paragraphs %u, headings %u, title [%s]",
          url.c_str(), (unsigned)out.htmlBytes, (unsigned long)out.fetchMs, (unsigned long)out.parseMs,
          (unsigned long)out.extractMs, (unsigned)out.readableBytes, (unsigned)out.domPeakBytes, (unsigned)out.nodes,
          (unsigned)out.internalFreeBefore, (unsigned)out.internalFreeAfter, (unsigned)out.linkList.size(),
          (unsigned)out.imageList.size(), (unsigned)out.forms.size(), (unsigned)out.paragraphs,
          (unsigned)out.headings, out.title.c_str());
  return out.ok;
}

void WebPageProbe::setReaderMode(const bool on) { WebReadability::setEnabled(on); }
bool WebPageProbe::readerMode() { return WebReadability::enabled(); }

// ---- NavCache payload (inkbrowser fork) ----------------------------------------------------------------------
// Layout: magic, version, strings and counters of WebPageStats, links, images, forms (decoded with
// WebFormSet::get, packed again on restore), readable XHTML. Little-endian, this firmware only.
namespace {
constexpr uint8_t kCacheMagic = 0x57;  // 'W'
constexpr uint8_t kCacheVersion = 1;   // bump on any layout change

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
    for (const auto& ff : f.fields) {  // CSRF tokens and the like must not be written to RAM/SD cache: refuse the page
      if (ff.type == WebFieldType::Hidden && !ff.value.empty()) {
        f.wipe();
        return false;
      }
    }
    w.str(f.action);
    w.u8(f.post ? 1 : 0);
    w.str(f.title);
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

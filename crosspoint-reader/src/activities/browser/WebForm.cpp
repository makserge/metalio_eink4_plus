#include "WebForm.h"

#include <cstdlib>
#include <cstring>
#include <initializer_list>

#ifndef WEB_HOST_TEST
#include <esp_heap_caps.h>
#endif

namespace {

bool startsWithNoCase(const std::string& s, const char* prefix) {
  const size_t n = strlen(prefix);
  if (s.size() < n) return false;
  for (size_t i = 0; i < n; i++) {
    char a = s[i], b = prefix[i];
    if (a >= 'A' && a <= 'Z') a = static_cast<char>(a + 32);
    if (b >= 'A' && b <= 'Z') b = static_cast<char>(b + 32);
    if (a != b) return false;
  }
  return true;
}

char* allocBlock(size_t n) {
#ifdef WEB_HOST_TEST
  return static_cast<char*>(malloc(n));
#else
  char* p = static_cast<char*>(heap_caps_malloc(n, MALLOC_CAP_SPIRAM));
  if (!p) p = static_cast<char*>(heap_caps_malloc(n, MALLOC_CAP_8BIT));
  return p;
#endif
}

void freeBlock(char* p) {
#ifdef WEB_HOST_TEST
  free(p);
#else
  heap_caps_free(p);
#endif
}

// Splits a line at tabs into at most maxParts parts (the last part keeps any remaining text).
size_t splitTabs(const char* b, const char* e, std::string* parts, size_t maxParts) {
  size_t n = 0;
  const char* s = b;
  while (n < maxParts) {
    const char* t = s;
    if (n + 1 < maxParts) {
      while (t < e && *t != '\t') t++;
    } else {
      t = e;
    }
    parts[n++].assign(s, static_cast<size_t>(t - s));
    if (t >= e) break;
    s = t + 1;
  }
  return n;
}

int toInt(const std::string& s) { return atoi(s.c_str()); }

// Tab and newline separate the parts of a packed record: hidden and textarea values are escaped to keep them.
std::string escapeValue(const std::string& s) {
  std::string out;
  out.reserve(s.size());
  for (const char c : s) {
    if (c == '\\')
      out += "\\\\";
    else if (c == '\t')
      out += "\\t";
    else if (c == '\n')
      out += "\\n";
    else if (c == '\r')
      out += "\\r";
    else
      out += c;
  }
  return out;
}

std::string unescapeValue(const std::string& s) {
  std::string out;
  out.reserve(s.size());
  for (size_t i = 0; i < s.size(); i++) {
    char c = s[i];
    if (c == '\\' && i + 1 < s.size()) {
      c = s[++i];
      c = c == 't' ? '\t' : c == 'n' ? '\n' : c == 'r' ? '\r' : c;
    }
    out += c;
  }
  return out;
}

bool keepsLines(const WebFieldType type) { return type == WebFieldType::Hidden || type == WebFieldType::Textarea; }

// s cut at maxBytes on a UTF-8 boundary.
std::string cutText(const std::string& s, size_t maxBytes) {
  size_t n = s.size();
  if (n <= maxBytes) return s;
  n = maxBytes;
  while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) n--;
  return s.substr(0, n);
}

}  // namespace

// ---------------------------------------------------------------------------------------------
// codec helpers

void WebFormCodec::appendUrlEncoded(std::string& out, const std::string& in) {
  static const char* const hex = "0123456789ABCDEF";
  for (size_t i = 0; i < in.size(); i++) {
    const unsigned char c = static_cast<unsigned char>(in[i]);
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '*' || c == '-' ||
        c == '.' || c == '_') {
      out += static_cast<char>(c);
    } else if (c == ' ') {
      out += '+';
    } else if (c == '\n') {
      out += "%0D%0A";
    } else if (c == '\r') {
      if (i + 1 < in.size() && in[i + 1] == '\n') continue;  // the "\n" produces the pair
      out += "%0D%0A";
    } else {
      out += '%';
      out += hex[c >> 4];
      out += hex[c & 15];
    }
  }
}

void WebFormCodec::secureClear(std::string& s) {
  if (!s.empty()) {
    volatile char* p = &s[0];
    for (size_t i = 0; i < s.size(); i++) p[i] = 0;
  }
  s.clear();
}

std::string WebFormCodec::cleanText(const std::string& s, size_t maxBytes) {
  size_t n = s.size();
  if (n > maxBytes) {
    n = maxBytes;
    while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) n--;  // not inside a character
  }
  std::string out;
  out.reserve(n);
  for (size_t i = 0; i < n; i++) {
    const unsigned char c = static_cast<unsigned char>(s[i]);
    out += (c < 0x20 || c == 0x7F) ? ' ' : static_cast<char>(c);
  }
  return out;
}

void WebFormRequest::wipe() {
  WebFormCodec::secureClear(body);
  if (!post) WebFormCodec::secureClear(url);
}

// ---------------------------------------------------------------------------------------------
// WebForm

bool WebForm::hasPassword() const {
  for (const auto& f : fields)
    if (f.type == WebFieldType::Password) return true;
  return false;
}

size_t WebForm::submitCount() const {
  size_t n = 0;
  for (const auto& f : fields) n += f.type == WebFieldType::Submit;
  return n;
}

size_t WebForm::limitFor(size_t i) const {
  if (i >= fields.size()) return MAX_TEXT_BYTES;
  const WebFormField& f = fields[i];
  const size_t cap = f.type == WebFieldType::Textarea ? MAX_TEXTAREA_BYTES : MAX_TEXT_BYTES;
  return (f.maxLength > 0 && f.maxLength < cap) ? f.maxLength : cap;
}

void WebForm::toggle(size_t i) {
  if (i >= fields.size()) return;
  WebFormField& f = fields[i];
  if (f.type == WebFieldType::Checkbox) {
    f.checked = !f.checked;
  } else if (f.type == WebFieldType::Radio) {
    if (!f.name.empty()) {
      for (auto& o : fields)
        if (o.type == WebFieldType::Radio && o.name == f.name) o.checked = false;
    }
    f.checked = true;
  }
}

void WebForm::selectOption(size_t i, int option) {
  if (i >= fields.size()) return;
  WebFormField& f = fields[i];
  if (f.type == WebFieldType::Select && option >= 0 && option < static_cast<int>(f.options.size())) f.selected = option;
}

std::string WebForm::displayValue(size_t i) const {
  if (i >= fields.size()) return "";
  const WebFormField& f = fields[i];
  switch (f.type) {
    case WebFieldType::Password:
      return f.value.empty() ? "(empty)" : "********";  // fixed width: the length is not shown
    case WebFieldType::Select:
      if (f.selected >= 0 && f.selected < static_cast<int>(f.options.size())) {
        const std::string& l = f.options[f.selected].label;
        return l.empty() ? f.options[f.selected].value : l;
      }
      return "(none)";
    case WebFieldType::Checkbox:
    case WebFieldType::Radio:
      return f.checked ? "(*)" : "( )";
    case WebFieldType::Submit:
      return "";
    default: {
      if (f.value.empty()) return "(empty)";
      std::string v = WebFormCodec::cleanText(f.value, 40);  // one line, cut on a character boundary
      if (v.size() < f.value.size()) v += "...";
      return v;
    }
  }
}

bool WebForm::buildRequest(int submitIndex, WebFormRequest& out, std::string& error) const {
  error.clear();
  out = WebFormRequest{};
  if (incomplete) {
    error = "Form incomplete";  // sending it would drop or cut values
    return false;
  }
  if (action.empty()) {
    error = "No form address";
    return false;
  }
  const bool https = startsWithNoCase(action, "https://");
  if (!https && !startsWithNoCase(action, "http://")) {
    error = "Unsupported address";
    return false;
  }
  bool passwordUsed = false;
  for (const auto& f : fields)
    if (f.type == WebFieldType::Password && !f.value.empty()) passwordUsed = true;
  if (passwordUsed && !post) {
    error = "Password not sent in a link";
    return false;
  }
  if (passwordUsed && !https) {
    error = "Password needs https";
    return false;
  }

  std::string body;
  const auto add = [&body](const std::string& name, const std::string& value) {
    if (!body.empty()) body += '&';
    WebFormCodec::appendUrlEncoded(body, name);
    body += '=';
    WebFormCodec::appendUrlEncoded(body, value);
  };
  for (size_t i = 0; i < fields.size(); i++) {
    const WebFormField& f = fields[i];
    if (f.name.empty() && f.type != WebFieldType::Submit) continue;
    switch (f.type) {
      case WebFieldType::Submit:
        if (static_cast<int>(i) == submitIndex && !f.name.empty()) add(f.name, f.value);
        break;
      case WebFieldType::Checkbox:
      case WebFieldType::Radio:
        if (f.checked) add(f.name, f.value.empty() ? "on" : f.value);
        break;
      case WebFieldType::Select:
        if (f.selected >= 0 && f.selected < static_cast<int>(f.options.size())) add(f.name, f.options[f.selected].value);
        break;
      default:
        add(f.name, f.value);
        break;
    }
    if (body.size() > MAX_BODY_BYTES) {
      WebFormCodec::secureClear(body);
      error = "Form data too large";
      return false;
    }
  }

  if (post) {
    out.post = true;
    out.url = action;
    out.body = std::move(body);
    out.contentType = "application/x-www-form-urlencoded";
    return true;
  }
  // GET: the query of the action is replaced by the form data (HTML spec); a fragment is dropped.
  std::string base = action;
  const size_t cut = base.find_first_of("?#");
  if (cut != std::string::npos) base.erase(cut);
  out.url = body.empty() ? base : base + "?" + body;
  if (out.url.size() > 2000) {
    out = WebFormRequest{};
    error = "Query too long";
    return false;
  }
  return true;
}

void WebForm::wipe() {
  for (auto& f : fields)
    if (f.type == WebFieldType::Password) WebFormCodec::secureClear(f.value);
}

// ---------------------------------------------------------------------------------------------
// WebFormSet: forms packed as text records.
//   F <tab> post <tab> action <tab> title <tab> incomplete
//   f <tab> type <tab> checked <tab> selected <tab> maxLength <tab> name <tab> label <tab> value
//   o <tab> value <tab> label                      (option of the preceding select field)
// No string holds a tab or newline: cleanText() removes them, hidden and textarea values are escaped instead.

namespace {
void putLine(std::string& out, const char tag, std::initializer_list<std::string> parts) {
  out += tag;
  for (const auto& p : parts) {
    out += '\t';
    out += p;
  }
  out += '\n';
}
}  // namespace

WebFormSet WebFormSet::pack(const std::vector<WebForm>& forms) {
  WebFormSet set;
  std::string text;
  for (size_t fi = 0; fi < forms.size() && fi < WebForm::MAX_FORMS; fi++) {
    const WebForm& f = forms[fi];
    set.starts.push_back(static_cast<uint32_t>(text.size()));
    bool incomplete =
        f.incomplete || f.fields.size() > WebForm::MAX_FIELDS || f.action.size() > WebForm::MAX_ACTION_BYTES;
    std::string records;
    for (size_t i = 0; i < f.fields.size() && i < WebForm::MAX_FIELDS; i++) {
      const WebFormField& x = f.fields[i];
      const size_t cap = x.type == WebFieldType::Textarea ? WebForm::MAX_TEXTAREA_BYTES
                         : x.type == WebFieldType::Hidden ? WebForm::MAX_BODY_BYTES
                                                          : WebForm::MAX_TEXT_BYTES;
      // A password value from the page is never taken over.
      std::string value;
      if (x.type != WebFieldType::Password) {
        incomplete = incomplete || x.value.size() > cap;
        value = keepsLines(x.type) ? escapeValue(cutText(x.value, cap)) : WebFormCodec::cleanText(x.value, cap);
      }
      incomplete = incomplete || x.name.size() > 200 || x.options.size() > WebForm::MAX_OPTIONS;
      putLine(records, 'f',
              {std::to_string(static_cast<int>(x.type)), x.checked ? "1" : "0", std::to_string(x.selected),
               std::to_string(x.maxLength), WebFormCodec::cleanText(x.name, 200),
               WebFormCodec::cleanText(x.label, WebForm::MAX_LABEL_BYTES), value});
      for (size_t o = 0; o < x.options.size() && o < WebForm::MAX_OPTIONS; o++) {
        incomplete = incomplete || x.options[o].value.size() > WebForm::MAX_TEXT_BYTES;
        putLine(records, 'o',
                {WebFormCodec::cleanText(x.options[o].value, WebForm::MAX_TEXT_BYTES),
                 WebFormCodec::cleanText(x.options[o].label, WebForm::MAX_LABEL_BYTES)});
      }
    }
    putLine(text, 'F',
            {f.post ? "1" : "0", WebFormCodec::cleanText(f.action, WebForm::MAX_ACTION_BYTES),
             WebFormCodec::cleanText(f.title, WebForm::MAX_LABEL_BYTES), incomplete ? "1" : "0"});
    text += records;
  }
  if (set.starts.empty()) return set;
  char* block = allocBlock(text.size() + 1);
  if (!block) {
    set.starts.clear();
    return set;
  }
  memcpy(block, text.data(), text.size());
  block[text.size()] = '\0';
  set.arena.reset(block, [](char* p) { freeBlock(p); });
  set.bytes = text.size();
  return set;
}

bool WebFormSet::range(size_t index, const char*& b, const char*& e) const {
  if (!arena || index >= starts.size()) return false;
  b = arena.get() + starts[index];
  e = arena.get() + (index + 1 < starts.size() ? starts[index + 1] : bytes);
  return true;
}

bool WebFormSet::get(size_t index, WebForm& out) const {
  out = WebForm{};
  const char *b, *e;
  if (!range(index, b, e)) return false;
  std::string p[8];
  bool sawHeader = false;
  while (b < e) {
    const char* nl = static_cast<const char*>(memchr(b, '\n', static_cast<size_t>(e - b)));
    const char* le = nl ? nl : e;
    if (le > b + 1 && b[1] == '\t') {
      const char tag = b[0];
      const size_t n = splitTabs(b + 2, le, p, 8);
      if (tag == 'F' && n >= 3) {
        out.post = p[0] == "1";
        out.action = p[1];
        out.title = p[2];
        out.incomplete = n >= 4 && p[3] == "1";
        sawHeader = true;
      } else if (tag == 'f' && n >= 7) {
        WebFormField f;
        f.type = static_cast<WebFieldType>(toInt(p[0]));
        f.checked = p[1] == "1";
        f.selected = toInt(p[2]);
        f.maxLength = static_cast<uint16_t>(toInt(p[3]));
        f.name = p[4];
        f.label = p[5];
        f.value = keepsLines(f.type) ? unescapeValue(p[6]) : p[6];
        out.fields.push_back(std::move(f));
      } else if (tag == 'o' && n >= 2 && !out.fields.empty()) {
        out.fields.back().options.push_back({p[0], p[1]});
      }
    }
    b = nl ? nl + 1 : e;
  }
  return sawHeader;
}

std::string WebFormSet::summary(size_t index) const {
  const char *b, *e;
  if (!range(index, b, e)) return "";
  std::string title, method = "GET";
  size_t visible = 0;
  std::string p[8];
  while (b < e) {
    const char* nl = static_cast<const char*>(memchr(b, '\n', static_cast<size_t>(e - b)));
    const char* le = nl ? nl : e;
    if (le > b + 1 && b[1] == '\t') {
      const size_t n = splitTabs(b + 2, le, p, 8);
      if (b[0] == 'F' && n >= 3) {
        method = p[0] == "1" ? "POST" : "GET";
        title = p[2];
      } else if (b[0] == 'f' && n >= 1) {
        const auto t = static_cast<WebFieldType>(toInt(p[0]));
        if (t != WebFieldType::Hidden && t != WebFieldType::Submit) visible++;
      }
    }
    b = nl ? nl + 1 : e;
  }
  if (title.empty()) title = "form";
  return title + " (" + method + ", " + std::to_string(visible) + (visible == 1 ? " field)" : " fields)");
}

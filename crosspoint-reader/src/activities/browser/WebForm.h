#pragma once
// inkbrowser fork: a parsed HTML form and the request it produces.
//
// WebForm            one form: action, method, fields (text, search, password, email, number, hidden, checkbox,
//                    radio, select, textarea, submit buttons). buildRequest() makes the GET url or the POST body
//                    (application/x-www-form-urlencoded; multipart is not supported).
// WebFormSet         the forms of a page, packed into ONE PSRAM block (like WebPageStats::linkArena), so a page
//                    left open under other screens costs a few bytes of internal RAM, not the field strings.
//
// Security: password values are never logged and never written to disk. wipe()/WebFormRequest::wipe() overwrite
// them in RAM. A form with a password field is refused when it would send the password in a URL (GET) or over
// plain http.
//
// No firmware dependencies except the PSRAM allocation in WebFormSet::pack (guarded for host tests).
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

enum class WebFieldType : uint8_t { Text, Search, Password, Email, Number, Hidden, Checkbox, Radio, Select, Textarea, Submit };

struct WebFormOption {
  std::string value;
  std::string label;
};

struct WebFormField {
  WebFieldType type = WebFieldType::Text;
  std::string name;   // request parameter name; "" = never sent
  std::string label;  // shown in the list
  std::string value;  // text types: current text. checkbox/radio: value sent when checked. submit: value sent.
  bool checked = false;
  int selected = -1;  // select: index into options
  uint16_t maxLength = 0;  // 0 = default limit
  std::vector<WebFormOption> options;
};

// What a submitted form turns into. body may hold a password: call wipe() when the request is done.
struct WebFormRequest {
  bool post = false;
  std::string url;          // POST: the action address. GET: action + "?" + query
  std::string body;         // POST only
  std::string contentType;  // POST only
  void wipe();
};

struct WebForm {
  static constexpr size_t MAX_FORMS = 6;
  static constexpr size_t MAX_FIELDS = 40;
  static constexpr size_t MAX_OPTIONS = 60;
  static constexpr size_t MAX_TEXT_BYTES = 1024;       // text, search, email, ...
  static constexpr size_t MAX_TEXTAREA_BYTES = 4096;
  static constexpr size_t MAX_LABEL_BYTES = 60;
  static constexpr size_t MAX_BODY_BYTES = 16 * 1024;  // whole request body / query; also one hidden value
  static constexpr size_t MAX_ACTION_BYTES = 2048;

  std::string action;  // absolute http(s) address
  bool post = false;
  std::string title;   // short name for lists ("login", first heading of the form, id, ...)
  std::vector<WebFormField> fields;
  // Fields, options or parts of a value of the page were left out: buildRequest() refuses the form.
  bool incomplete = false;

  bool hasPassword() const;
  size_t limitFor(size_t fieldIndex) const;  // max bytes for typing into this field
  // Checkbox: flips it. Radio: checks it and unchecks the others of the same name.
  void toggle(size_t fieldIndex);
  void selectOption(size_t fieldIndex, int option);
  // Text for the list row value: masked for passwords (no length shown), shortened for long text.
  std::string displayValue(size_t fieldIndex) const;
  // submitIndex: index into fields of the pressed submit button, or -1 for the implicit submit (Enter).
  // false + error text when the form must not be sent.
  bool buildRequest(int submitIndex, WebFormRequest& out, std::string& error) const;
  // Overwrites the password values (and clears all text of password fields).
  void wipe();
  size_t submitCount() const;
};

namespace WebFormCodec {
// application/x-www-form-urlencoded: space -> '+', unreserved characters kept, the rest %XX. "\n" -> "%0D%0A".
void appendUrlEncoded(std::string& out, const std::string& in);
// Overwrites s with zeros (not removed by the optimizer) and clears it.
void secureClear(std::string& s);
// Copies s without control characters (they become blanks) and cuts at maxBytes on a UTF-8 boundary.
std::string cleanText(const std::string& s, size_t maxBytes);
}  // namespace WebFormCodec

// The forms of one page, packed in one PSRAM block.
class WebFormSet {
 public:
  static WebFormSet pack(const std::vector<WebForm>& forms);
  size_t size() const { return starts.size(); }
  bool get(size_t index, WebForm& out) const;
  // "login (POST, 3 fields)" without decoding the fields.
  std::string summary(size_t index) const;
  void clear() {
    arena.reset();
    starts.clear();
    bytes = 0;
  }

 private:
  std::shared_ptr<char> arena;
  std::vector<uint32_t> starts;  // start offset of each form's records
  size_t bytes = 0;
  bool range(size_t index, const char*& b, const char*& e) const;
};

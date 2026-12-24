#include <gtest/gtest.h>

#include "WebForm.h"

namespace {
WebFormField field(const WebFieldType type, const char* name, std::string value) {
  WebFormField f;
  f.type = type;
  f.name = name;
  f.value = std::move(value);
  return f;
}

WebForm formWith(WebFormField f) {
  WebForm form;
  form.action = "https://example.org/save?do=1";
  form.post = true;
  form.fields.push_back(std::move(f));
  return form;
}

WebForm roundTrip(const WebForm& in) {
  WebForm out;
  EXPECT_TRUE(WebFormSet::pack({in}).get(0, out));
  return out;
}
}  // namespace

TEST(WebForm, TextareaKeepsLineBreaksAndBackslashes) {
  const std::string text = "one\ntwo\tthree \\n four\r\n";
  const WebForm out = roundTrip(formWith(field(WebFieldType::Textarea, "body", text)));
  ASSERT_EQ(out.fields.size(), 1u);
  EXPECT_EQ(out.fields[0].value, text);
  EXPECT_FALSE(out.incomplete);
}

TEST(WebForm, LongHiddenValueStaysWhole) {
  const std::string token(8000, 'x');
  const WebForm out = roundTrip(formWith(field(WebFieldType::Hidden, "__VIEWSTATE", token)));
  EXPECT_EQ(out.fields.at(0).value, token);
  WebFormRequest request;
  std::string error;
  EXPECT_TRUE(out.buildRequest(-1, request, error)) << error;
  EXPECT_EQ(request.body, "__VIEWSTATE=" + token);
}

TEST(WebForm, FormThatWouldLoseDataIsNotSent) {
  std::vector<WebForm> cases;
  cases.push_back(formWith(field(WebFieldType::Hidden, "h", std::string(WebForm::MAX_BODY_BYTES + 1, 'x'))));
  cases.push_back(formWith(field(WebFieldType::Text, "t", std::string(WebForm::MAX_TEXT_BYTES + 1, 'x'))));
  WebForm many = formWith(field(WebFieldType::Text, "a", ""));
  many.fields.resize(WebForm::MAX_FIELDS + 1, many.fields[0]);
  cases.push_back(many);
  WebForm marked = formWith(field(WebFieldType::Text, "a", ""));
  marked.incomplete = true;
  cases.push_back(marked);
  for (const auto& in : cases) {
    const WebForm out = roundTrip(in);
    EXPECT_TRUE(out.incomplete);
    WebFormRequest request;
    std::string error;
    EXPECT_FALSE(out.buildRequest(-1, request, error));
  }
}

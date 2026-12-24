#pragma once
// inkbrowser fork: screen for one HTML form of a web page.
//
// A list with one row per visible field: tap a text/email/number/search/textarea row to type (KeyboardEntryActivity,
// InputType::Password for password fields, shown as ******** on screen), tap a checkbox/radio row to toggle, tap a
// select row to pick an option (the list then shows the options), and the form's buttons (or "Send") at the end.
// Internal field names are never shown: a field without a label is called "Text", "Password", ...
// Submit builds the request (WebForm::buildRequest). On success the request is stored in `out` (valid = true) and
// the screen finishes; the caller then loads it. Back (or a refused form) leaves `out->valid` false.
// A form with a filled password asks for confirmation first: the browser does not check server certificates.
// Password values are wiped from RAM when the screen closes; nothing is logged.
#include <memory>
#include <string>
#include <vector>

#include "WebForm.h"
#include "activities/UiListActivity.h"

struct WebFormSubmission {
  bool valid = false;
  WebFormRequest request;
  void wipe() {
    request.wipe();
    valid = false;
  }
};

class WebFormActivity final : public UiListActivity {
 public:
  WebFormActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, WebForm form,
                  std::shared_ptr<WebFormSubmission> out);
  ~WebFormActivity() override {
    form.wipe();
    pending.wipe();
  }

  void onEnter() override;
  void onExit() override;

 private:
  enum class Mode : uint8_t { Fields, Options };
  enum class RowKind : uint8_t { Field, Option, Submit };
  struct Row {
    RowKind kind;
    int index;  // Field: field index. Option: option index. Submit: field index of the button, -1 = implicit submit
  };

  WebForm form;
  std::shared_ptr<WebFormSubmission> out;
  Mode mode = Mode::Fields;
  int pickField = -1;                       // select field whose options are listed
  WebFormRequest pending;                   // holds a password while the confirmation is shown
  std::string errorText;                    // short message in the header, cleared on the next action
  std::vector<Row> rowInfo;
  std::vector<std::string> rowLabels;       // owned text; rowItems_ point into these
  std::vector<std::string> rowValues;
  std::vector<freeink::ui::ListItem> rowItems_;

  int listCount() const override { return static_cast<int>(rowItems_.size()); }
  void buildScreen(UiScreen& screen) override;
  void activateIndex(int index) override;
  void onBackButton() override;
  const char* headerTitle() const override;

  void rebuildRows();
  void editText(int fieldIndex);
  void submit(int fieldIndex);
  void deliver(WebFormRequest request);  // hands the request to the caller and closes
  void cancel();
};

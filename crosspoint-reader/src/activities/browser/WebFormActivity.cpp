#include "WebFormActivity.h"

#include <FetchOrigin.h>
#include <GfxRenderer.h>
#include <I18n.h>
#include <Logging.h>
#include <Memory.h>

#include <variant>

#include "MappedInputManager.h"
#include "activities/RenderLock.h"
#include "activities/util/ConfirmationActivity.h"
#include "activities/util/KeyboardEntryActivity.h"
#include "components/UITheme.h"

namespace fui = freeink::ui;

namespace {
// A label the page wrote for people: not empty and not the field's internal name.
bool usable(const std::string& label, const std::string& name) { return !label.empty() && label != name; }

bool isChoice(const WebFormField& f) { return f.type == WebFieldType::Checkbox || f.type == WebFieldType::Radio; }

// Fewer than 3 letters ("q") say nothing about a text field; for a checkbox ("No") they do.
bool hasLabel(const WebFormField& f) {
  if (!usable(f.label, f.name)) return false;
  int letters = 0;
  for (const char c : f.label) letters += (static_cast<unsigned char>(c) & 0xC0) != 0x80;
  return letters >= 3 || isChoice(f);
}

const char* typeWord(const WebFieldType type) {
  switch (type) {
    case WebFieldType::Search:
      return "Search";
    case WebFieldType::Password:
      return "Password";
    case WebFieldType::Email:
      return "E-mail";
    case WebFieldType::Number:
      return "Number";
    case WebFieldType::Checkbox:
    case WebFieldType::Radio:
    case WebFieldType::Select:
      return "Choice";
    default:
      return "Text";
  }
}

// Label of a field; fields without one are "Text", "Text 2", ...
std::string labelOf(const WebForm& form, const size_t index) {
  const WebFormField& f = form.fields[index];
  if (hasLabel(f)) return f.label;
  const std::string word = typeWord(f.type);
  int n = 1;
  for (size_t i = 0; i < index; i++) {
    const WebFormField& o = form.fields[i];
    if (o.type == WebFieldType::Hidden || o.type == WebFieldType::Submit || hasLabel(o)) continue;
    if (word == typeWord(o.type)) n++;
  }
  return n == 1 ? word : word + " " + std::to_string(n);
}

std::string submitLabel(const WebFormField& f) {
  if (usable(f.label, f.name)) return f.label;
  return usable(f.value, f.name) ? f.value : "Send";
}

// Plain sentence for a reason of WebForm::buildRequest().
const char* refusalText(const std::string& reason) {
  if (reason.rfind("Password", 0) == 0) return "Not safe to send a password";
  if (reason == "Query too long" || reason == "Form data too large") return "The text is too long";
  return "This form cannot be sent";
}
}  // namespace

WebFormActivity::WebFormActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, WebForm formIn,
                                 std::shared_ptr<WebFormSubmission> outIn)
    : UiListActivity("WebForm", renderer, mappedInput), form(std::move(formIn)), out(std::move(outIn)) {}

void WebFormActivity::onEnter() {
  UiListActivity::onEnter();
  if (out) out->wipe();
  rebuildRows();
}

void WebFormActivity::onExit() {
  form.wipe();  // password values leave RAM with the screen
  UiListActivity::onExit();
}

const char* WebFormActivity::headerTitle() const {
  if (!errorText.empty()) return errorText.c_str();
  if (mode == Mode::Options && pickField >= 0 && pickField < static_cast<int>(form.fields.size())) {
    const WebFormField& f = form.fields[pickField];
    return hasLabel(f) ? f.label.c_str() : "Choose";
  }
  // One word can be an internal name ("loginForm", "login.php"): only a title with a space is shown.
  const bool internal = form.title.find(' ') == std::string::npos;
  return form.title.empty() || internal ? "Fill in form" : form.title.c_str();
}

// Rebuilds the rows. The strings are complete before any ListItem points at them, and the render lock keeps the
// render task from drawing rows while they are replaced.
void WebFormActivity::rebuildRows() {
  RenderLock lock(*this);
  rowInfo.clear();
  rowLabels.clear();
  rowValues.clear();
  rowItems_.clear();

  const auto addRow = [this](RowKind kind, int index, std::string label, std::string value) {
    rowInfo.push_back({kind, index});
    rowLabels.push_back(std::move(label));
    rowValues.push_back(std::move(value));
  };

  if (mode == Mode::Options) {
    const WebFormField& f = form.fields[pickField];
    for (size_t o = 0; o < f.options.size(); o++) {
      const WebFormOption& op = f.options[o];
      addRow(RowKind::Option, static_cast<int>(o), op.label.empty() ? op.value : op.label,
             static_cast<int>(o) == f.selected ? "Chosen" : "");
    }
  } else {
    for (size_t i = 0; i < form.fields.size(); i++) {
      const WebFormField& f = form.fields[i];
      if (f.type == WebFieldType::Hidden || f.type == WebFieldType::Submit) continue;
      std::string value;
      if (f.type == WebFieldType::Radio) {
        if (f.checked) value = "Chosen";
      } else if (f.type == WebFieldType::Select ? f.selected >= 0 : !f.value.empty()) {
        value = form.displayValue(i);
      }
      addRow(RowKind::Field, static_cast<int>(i), labelOf(form, i), std::move(value));
    }
    bool anySubmit = false;
    for (size_t i = 0; i < form.fields.size(); i++) {
      const WebFormField& f = form.fields[i];
      if (f.type != WebFieldType::Submit) continue;
      anySubmit = true;
      addRow(RowKind::Submit, static_cast<int>(i), submitLabel(f), "");
    }
    if (!anySubmit) addRow(RowKind::Submit, -1, "Send", "");
  }

  rowItems_.reserve(rowInfo.size());
  for (size_t r = 0; r < rowInfo.size(); r++) {
    fui::ListItem item;
    item.label = rowLabels[r].c_str();
    item.actionValue = static_cast<int16_t>(r);  // touch reports this as the row index
    const Row& info = rowInfo[r];
    if (info.kind == RowKind::Submit) {
      item.bold = true;
    } else if (info.kind == RowKind::Field &&
               (form.fields[info.index].type == WebFieldType::Checkbox)) {
      GUI.setCheckboxRow(item, form.fields[info.index].checked);
    } else if (!rowValues[r].empty()) {
      item.value = rowValues[r].c_str();
    }
    rowItems_.push_back(item);
  }
  const int count = static_cast<int>(rowItems_.size());
  if (nav.selected >= count) nav.selected = count > 0 ? count - 1 : 0;
}

void WebFormActivity::editText(const int fi) {
  const WebFormField& f = form.fields[fi];
  const bool password = f.type == WebFieldType::Password;
  const std::string title = labelOf(form, static_cast<size_t>(fi));
  auto keyboard = makeUniqueNoThrow<KeyboardEntryActivity>(renderer, mappedInput, title, f.value, form.limitFor(fi),
                                                          password ? InputType::Password : InputType::Text);
  if (!keyboard) {
    LOG_ERR("WEBF", "OOM: keyboard");
    return;
  }
  startActivityForResult(std::move(keyboard), [this, fi](const ActivityResult& result) {
    if (!result.isCancelled && fi < static_cast<int>(form.fields.size())) {
      std::string text = std::get<KeyboardResult>(result.data).text;  // may be a password: never logged
      const size_t limit = form.limitFor(fi);
      if (text.size() > limit) text.resize(limit);
      form.fields[fi].value = std::move(text);
    }
    errorText.clear();
    rebuildRows();
  });
}

void WebFormActivity::submit(const int fi) {
  WebFormRequest request;
  std::string error;
  if (!form.buildRequest(fi, request, error)) {
    errorText = refusalText(error);  // shown in the header
    LOG_INF("WEBF", "form refused: %s", error.c_str());  // reason only: no field values
    requestUpdate();
    return;
  }
  bool hasPassword = false;
  for (const auto& f : form.fields)
    if (f.type == WebFieldType::Password && !f.value.empty()) hasPassword = true;
  if (!hasPassword) {
    deliver(std::move(request));
    return;
  }
  // The action may be on another host than the page: name the one that gets the password.
  const std::string origin = freeink::fetchOrigin(request.url);
  const std::string host = origin.substr(origin.find("://") + 3, origin.rfind(':') - origin.find("://") - 3);
  auto confirm = makeUniqueNoThrow<ConfirmationActivity>(renderer, mappedInput, tr(STR_WEB_PASSWORD_CONFIRM),
                                                         std::string(tr(STR_WEB_PASSWORD_UNCHECKED)) + host);
  if (!confirm) {
    LOG_ERR("WEBF", "OOM: confirmation");
    request.wipe();
    return;
  }
  pending = std::move(request);
  startActivityForResult(std::move(confirm), [this](const ActivityResult& result) {
    if (result.isCancelled) {
      pending.wipe();
      rebuildRows();
      requestUpdate();
      return;
    }
    deliver(std::move(pending));
  });
}

void WebFormActivity::deliver(WebFormRequest request) {
  LOG_INF("WEBF", "form submitted: %s, %u body bytes", request.post ? "POST" : "GET",
          static_cast<unsigned>(request.body.size()));  // never the address or the body (may hold a password)
  if (out) {
    out->request = std::move(request);
    out->valid = true;
  }
  form.wipe();
  ActivityResult result;
  result.data = KeyboardResult{};
  setResult(std::move(result));
  finish();
}

void WebFormActivity::cancel() {
  ActivityResult result;
  result.isCancelled = true;
  setResult(std::move(result));
  finish();
}

void WebFormActivity::activateIndex(const int index) {
  if (index < 0 || index >= static_cast<int>(rowInfo.size())) return;
  app.clearTapFlash();
  errorText.clear();
  const Row row = rowInfo[index];
  if (row.kind == RowKind::Submit) {
    submit(row.index);
    return;
  }
  if (row.kind == RowKind::Option) {
    const int field = pickField;
    form.selectOption(static_cast<size_t>(field), row.index);
    mode = Mode::Fields;
    pickField = -1;
    rebuildRows();
    for (size_t r = 0; r < rowInfo.size(); r++)  // selection back on the select row
      if (rowInfo[r].kind == RowKind::Field && rowInfo[r].index == field) nav.selected = static_cast<int>(r);
    requestUpdate();
    return;
  }
  switch (form.fields[row.index].type) {
    case WebFieldType::Checkbox:
    case WebFieldType::Radio:
      form.toggle(static_cast<size_t>(row.index));
      rebuildRows();
      requestUpdate();
      break;
    case WebFieldType::Select:
      if (form.fields[row.index].options.empty()) break;
      mode = Mode::Options;
      pickField = row.index;
      rebuildRows();
      nav.selected = form.fields[row.index].selected >= 0 ? form.fields[row.index].selected : 0;
      requestUpdate();
      break;
    default:
      editText(row.index);
      break;
  }
}

void WebFormActivity::onBackButton() {
  if (mode == Mode::Options) {
    const int field = pickField;
    mode = Mode::Fields;
    pickField = -1;
    errorText.clear();
    rebuildRows();
    for (size_t r = 0; r < rowInfo.size(); r++)
      if (rowInfo[r].kind == RowKind::Field && rowInfo[r].index == field) nav.selected = static_cast<int>(r);
    requestUpdate();
    return;
  }
  cancel();
}

void WebFormActivity::buildScreen(UiScreen& screen) {
  screen.setContentMarginFromScreen(safeAreaContentMargin(renderer));

  fui::ListProps props = makeListProps();
  props.items = rowItems_.data();
  props.count = static_cast<uint16_t>(rowItems_.size());
  props.action = ACTION_ROW;
  props.valueInset = 8;
  syncListViewport(screen, props);
  screen.list(props);
}

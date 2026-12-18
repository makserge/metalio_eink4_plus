#include "WebFormActivity.h"

#include <GfxRenderer.h>
#include <Logging.h>
#include <Memory.h>

#include <variant>

#include "MappedInputManager.h"
#include "activities/RenderLock.h"
#include "activities/util/KeyboardEntryActivity.h"
#include "components/UITheme.h"

namespace fui = freeink::ui;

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
    const std::string& l = form.fields[pickField].label;
    return l.empty() ? "Choose" : l.c_str();
  }
  return form.title.empty() ? "Form" : form.title.c_str();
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
             static_cast<int>(o) == f.selected ? "(*)" : "");
    }
  } else {
    for (size_t i = 0; i < form.fields.size(); i++) {
      const WebFormField& f = form.fields[i];
      if (f.type == WebFieldType::Hidden || f.type == WebFieldType::Submit) continue;
      std::string label = !f.label.empty() ? f.label : !f.name.empty() ? f.name : "(unnamed)";
      addRow(RowKind::Field, static_cast<int>(i), std::move(label), form.displayValue(i));
    }
    bool anySubmit = false;
    for (size_t i = 0; i < form.fields.size(); i++) {
      const WebFormField& f = form.fields[i];
      if (f.type != WebFieldType::Submit) continue;
      anySubmit = true;
      addRow(RowKind::Submit, static_cast<int>(i), ">> " + (!f.label.empty() ? f.label : f.value.empty() ? "Submit" : f.value), "");
    }
    if (!anySubmit) addRow(RowKind::Submit, -1, ">> Submit", "");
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
  const std::string title = !f.label.empty() ? f.label : !f.name.empty() ? f.name : "Text";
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
    errorText = error;  // short text in the header
    LOG_INF("WEBF", "form refused: %s", error.c_str());  // reason only: no field values
    requestUpdate();
    return;
  }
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
  const auto& metrics = UITheme::getInstance().getMetrics();
  const Rect safe = UITheme::getInstance().getScreenSafeArea(renderer, true, false);
  screen.setContentMarginFromScreen(
      fui::Insets{static_cast<int16_t>(safe.y + metrics.topPadding + metrics.headerHeight),
                  static_cast<int16_t>(renderer.getScreenWidth() - (safe.x + safe.width)),
                  static_cast<int16_t>(renderer.getScreenHeight() - (safe.y + safe.height) + metrics.buttonHintsHeight),
                  static_cast<int16_t>(safe.x)});
  screen.spacer(static_cast<int16_t>(metrics.verticalSpacing));

  fui::ListProps props;
  props.items = rowItems_.data();
  props.count = static_cast<uint16_t>(rowItems_.size());
  props.action = ACTION_ROW;
  props.inputMask = fui::InputTouch;  // tap activates; buttons stay in loop()
  props.valueInset = 8;
  syncListViewport(screen, props);
  screen.list(props);
}

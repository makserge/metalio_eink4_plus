#include "ProxyPairActivity.h"

#include <GfxRenderer.h>
#include <Logging.h>
#include <Memory.h>
#include <WiFi.h>

#include <memory>

#include "MappedInputManager.h"
#include "StreamBrowserActivity.h"
#include "WebForm.h"
#include "WebProxy.h"
#include "activities/RenderLock.h"
#include "activities/network/WifiSelectionActivity.h"
#include "activities/util/KeyboardEntryActivity.h"
#include "components/UITheme.h"

namespace fui = freeink::ui;

namespace {
constexpr unsigned long kWifiWaitMs = 20000;

std::string kindName(const std::string& type) {
  if (type == "ha") return "Home Assistant";
  if (type == "android") return "Phone";
  return "Helper";
}

std::string addressOf(const ProxyDiscovery::Found& f) { return std::string(f.host) + ":" + std::to_string(f.port); }

std::string trimmed(const std::string& s) {
  size_t a = 0, b = s.size();
  while (a < b && static_cast<unsigned char>(s[a]) <= 0x20) a++;
  while (b > a && static_cast<unsigned char>(s[b - 1]) <= 0x20) b--;
  return s.substr(a, b - a);
}
}  // namespace

ProxyPairActivity::ProxyPairActivity(GfxRenderer& renderer, MappedInputManager& mappedInput)
    : UiListActivity("ProxyPair", renderer, mappedInput) {}

void ProxyPairActivity::onEnter() {
  UiListActivity::onEnter();
  message_.clear();
  startSearch();
}

void ProxyPairActivity::startSearch(const bool mayWait) {
  message_.clear();
  waitingWifi_ = false;
  if (WiFi.status() != WL_CONNECTED) {  // rebuildRows() says so and offers to connect
    waitingWifi_ = mayWait && WiFi.getMode() == WIFI_MODE_STA;
    waitStart_ = millis();
    searching_ = false;
  } else {
    // When a search is already running (screen reopened): keep waiting for it.
    searching_ = ProxyDiscovery::start() || ProxyDiscovery::state() == ProxyDiscovery::State::Running;
    if (!searching_) message_ = "The search did not start. Try again.";
  }
  foundCount_ = 0;
  rebuildRows();
  requestUpdate();
}

void ProxyPairActivity::openWifi() {
  auto wifi = makeUniqueNoThrow<WifiSelectionActivity>(renderer, mappedInput);
  if (!wifi) {
    LOG_ERR("PXP", "OOM: Wi-Fi selection");
    showMessage("The reader is low on memory.");
    return;
  }
  startActivityForResult(std::move(wifi), [this](const ActivityResult&) { startSearch(/*mayWait=*/false); });
}

void ProxyPairActivity::loop() {
  if (waitingWifi_ && (WiFi.status() == WL_CONNECTED || millis() - waitStart_ >= kWifiWaitMs)) {
    startSearch(/*mayWait=*/false);
  }
  if (searching_ && ProxyDiscovery::state() == ProxyDiscovery::State::Done) {
    searching_ = false;
    foundCount_ = ProxyDiscovery::results(found_, ProxyDiscovery::kMaxResults);
    if (foundCount_ == 0 && !WebProxy::configured()) message_ = "Nothing found on this Wi-Fi.";
    rebuildRows();
    requestUpdate();
  }
  UiListActivity::loop();
}

void ProxyPairActivity::showMessage(const std::string& text, const bool now) {
  {
    RenderLock lock(*this);
    message_ = text;
  }
  rebuildRows();
  requestUpdate(now);
}

// The router can give a helper a new address: its old one is not among the search results, but exactly one helper of
// its type is.
int ProxyPairActivity::movedTo(const int helper) const {
  const std::string address = WebProxy::helperAddress(helper);
  const std::string type = WebProxy::helperType(helper);
  int match = -1;
  for (int i = 0; i < foundCount_; i++) {
    if (addressOf(found_[i]) == address) return -1;
    if (type != found_[i].type) continue;
    if (match >= 0) return -1;
    match = i;
  }
  return match;
}

// Rows and their strings are replaced under the render lock (the render task reads them).
void ProxyPairActivity::rebuildRows() {
  RenderLock lock(*this);
  items_.clear();
  defs_.clear();
  texts_.clear();
  const auto add = [&](RowKind kind, int idx, const std::string& label, const std::string& sub) {
    defs_.push_back({kind, idx});
    texts_.push_back(label);
    texts_.push_back(sub);
  };

  const bool wifi = WiFi.status() == WL_CONNECTED;
  const int stored = WebProxy::helperCount();
  std::string names;
  bool needsCode = false;
  for (int i = 0; i < stored; i++) {
    if (ProxyClient::isDown(i)) continue;
    if (ProxyClient::needsCode(i)) {
      needsCode = true;
      continue;
    }
    const std::string type = WebProxy::helperType(i);
    if (!names.empty()) names += " and ";
    names += type == "android" ? "your phone" : type == "ha" ? "Home Assistant" : "an old helper";
  }
  std::string state, sub = message_.empty() && searching_ ? "Searching..." : message_;
  if (!wifi) {
    state = waitingWifi_ ? "Connecting to Wi-Fi..." : "Wi-Fi is not connected";
    if (sub.empty() && !waitingWifi_) sub = "A helper works only with Wi-Fi";
  } else if (stored == 0) {
    state = "No helper yet";
    if (sub.empty()) sub = "Big pages may not open. Connect one below.";
  } else if (names.empty() && needsCode) {
    state = "Your helper must be connected again";
    if (sub.empty()) sub = "Tap it below";
  } else if (names.empty()) {
    state = "Your helper is not answering";
    if (sub.empty()) sub = "Switch it on, then tap it below";
  } else {
    state = "Connected to " + names;
    if (sub.empty()) sub = "Big pages open through it by themselves";
  }
  add(RowKind::Status, 0, state, sub);

  bool shown[ProxyDiscovery::kMaxResults] = {};
  for (int i = 0; i < stored; i++) {
    const std::string type = WebProxy::helperType(i);
    const int moved = movedTo(i);
    if (moved >= 0) shown[moved] = true;
    for (int f = 0; f < foundCount_; f++)
      if (addressOf(found_[f]) == WebProxy::helperAddress(i)) shown[f] = true;
    add(RowKind::Stored, i, type.empty() ? "Old helper" : kindName(type),
        !wifi                         ? "Needs Wi-Fi"
        : moved >= 0                  ? "Tap to connect again"
        : ProxyClient::isDown(i)      ? "Not answering - tap to try again"
        : ProxyClient::needsCode(i) ? "Tap to connect again"
                                      : "Connected");
  }
  int phones = 0;
  for (int f = 0; f < foundCount_; f++) phones += std::string(found_[f].type) == "android";
  for (int f = 0; f < foundCount_; f++) {
    if (shown[f]) continue;
    std::string label = kindName(found_[f].type);
    if (phones > 1 && label == "Phone" && found_[f].name[0]) label += std::string(" - ") + found_[f].name;
    add(RowKind::Found, f, label, "Tap to connect");
  }
  if (wifi)
    add(RowKind::Search, 0, "Search again", "Look for a helper on this Wi-Fi");
  else if (!waitingWifi_)
    add(RowKind::Wifi, 0, "Connect to Wi-Fi", "Then the reader looks for a helper");
  if (WebProxy::helperIndexOf("ha") >= 0) add(RowKind::OpenHa, 0, "Open Home Assistant", "Live view of your dashboard");
  for (int i = 0; i < stored; i++) {
    const std::string type = WebProxy::helperType(i);
    const std::string name = type.empty() ? "old helper" : type == "android" ? "phone" : kindName(type);
    add(RowKind::Disconnect, i, stored > 1 ? "Disconnect " + name : "Disconnect", "Stop using " + name);
  }
  add(RowKind::Manual, 0, "Type helper address", "Only if it is not found");

  items_.reserve(defs_.size());
  for (size_t i = 0; i < defs_.size(); i++) {
    fui::ListItem item;
    item.label = texts_[i * 2].c_str();
    if (!texts_[i * 2 + 1].empty()) item.subtitle = texts_[i * 2 + 1].c_str();
    item.actionValue = static_cast<int16_t>(i);
    items_.push_back(item);
  }
  if (nav.selected >= static_cast<int>(items_.size())) nav.selected = 0;
}

void ProxyPairActivity::activateIndex(const int index) {
  if (popup_.isActive() || index < 0 || index >= static_cast<int>(defs_.size())) return;
  app.clearTapFlash();
  nav.selected = index;
  const RowDef def = defs_[index];
  switch (def.kind) {
    case RowKind::Status:
      break;
    case RowKind::Stored: {  // checks the helper again; also the way to type a new code
      if (WebProxy::helperType(def.index).empty()) break;
      const int moved = movedTo(def.index);
      connectTo(moved >= 0 ? addressOf(found_[moved]) : WebProxy::helperAddress(def.index));
      break;
    }
    case RowKind::Found:
      if (def.index < foundCount_) connectTo(addressOf(found_[def.index]));
      break;
    case RowKind::Search:
      if (!searching_) startSearch();
      break;
    case RowKind::Wifi:
      openWifi();
      break;
    case RowKind::OpenHa:
      openHomeAssistant();
      break;
    case RowKind::Disconnect:
      askDisconnect(def.index);
      break;
    case RowKind::Manual:
      askManual();
      break;
  }
}

void ProxyPairActivity::openHomeAssistant() {
  auto view = makeUniqueNoThrow<StreamBrowserActivity>(renderer, mappedInput, std::string());
  if (!view) {
    LOG_ERR("PXP", "OOM: live view");
    return;
  }
  startActivityForResult(std::move(view), [this](const ActivityResult&) {
    rebuildRows();  // the helper may have stopped answering
    requestUpdate();
  });
}

void ProxyPairActivity::askDisconnect(const int helper) {
  const std::string type = WebProxy::helperType(helper);
  const std::string address = WebProxy::helperAddress(helper);
  const std::string title = type.empty()        ? "Disconnect old helper?"
                            : type == "android" ? "Disconnect phone?"
                                                : "Disconnect " + kindName(type) + "?";
  static const char* const options[] = {"Disconnect", "Cancel"};
  popup_.show(title.c_str(), options, 2, 1, [this, type, address](const int choice) {
    if (choice != 0) {
      requestUpdate();
      return;
    }
    const int i = WebProxy::helperIndexOf(type);
    if (i < 0 || WebProxy::helperAddress(i) != address || !WebProxy::forgetHelper(i)) {
      showMessage("That did not work. Try again.");
      return;
    }
    ProxyClient::reset();
    showMessage("Disconnected.");
  });
  requestUpdate();
}

// GET /info takes up to 9 s for an address that does not answer; Back stops it.
void ProxyPairActivity::connectTo(const std::string& hostPort) {
  if (WiFi.status() != WL_CONNECTED) {
    if (waitingWifi_)
      showMessage("");  // the state row says it
    else
      openWifi();
    return;
  }
  showMessage("Connecting...", /*now=*/true);
  ProxyClient::Info info;
  std::string err;
  bool cancelled = false, goHomeAfter = false;
  unsigned long lastPoll = 0;
  const auto shouldAbort = [this, &cancelled, &goHomeAfter, &lastPoll]() {
    const unsigned long now = millis();
    if (!cancelled && now - lastPoll >= 50) {
      lastPoll = now;
      mappedInput.update(true);
      goHomeAfter = mappedInput.wasHomeGesture();
      cancelled = goHomeAfter || mappedInput.wasReleased(MappedInputManager::Button::Back);
    }
    return cancelled;
  };
  const bool gotInfo = ProxyClient::fetchInfo(hostPort, info, err, shouldAbort);
  if (goHomeAfter) {
    onGoHome();
    return;
  }
  if (cancelled) {
    showMessage("");
    return;
  }
  if (!gotInfo) {
    showMessage(err);
    return;
  }
  if (info.type != "ha" && info.type != "android") {
    LOG_INF("PXP", "unknown helper type %s", info.type.c_str());
    showMessage("This helper does not fit this reader.");
    return;
  }
  if (!info.auth) {  // home-network mode: nothing to type
    store(hostPort, "", info);
    return;
  }
  askCode(hostPort, info);
}

void ProxyPairActivity::store(const std::string& hostPort, const std::string& code, const ProxyClient::Info& info) {
  if (!WebProxy::setPairing(hostPort, code, info.name, info.type)) {
    showMessage("Could not save it. Try again.");
    return;
  }
  ProxyClient::reset();
  showMessage("");  // the state row says "Connected to ..."
}

void ProxyPairActivity::askCode(const std::string& hostPort, const ProxyClient::Info& info) {
  auto keyboard = makeUniqueNoThrow<KeyboardEntryActivity>(
      renderer, mappedInput,
      info.type == "android" ? "Code shown on your phone" : "Code shown by " + kindName(info.type), "",
      static_cast<size_t>(96), InputType::Text);
  if (!keyboard) {
    LOG_ERR("PXP", "OOM: keyboard");
    showMessage("The reader is low on memory.");
    return;
  }
  startActivityForResult(std::move(keyboard), [this, hostPort, info](const ActivityResult& result) {
    if (result.isCancelled) {
      showMessage("");
      return;
    }
    std::string code = trimmed(std::get<KeyboardResult>(result.data).text);
    std::string err;
    if (code.empty()) {
      showMessage("No code was typed.");
      return;
    }
    showMessage("Connecting...", /*now=*/true);
    if (ProxyClient::checkToken(hostPort, code, err)) {
      store(hostPort, code, info);
    } else {
      showMessage(err + " Try again.");
    }
    WebFormCodec::secureClear(code);
  });
}

// "host" or "host:port" -> /info and connect. "host:port code" (a space) = old /v1 proxy, stored as typed.
void ProxyPairActivity::askManual() {
  auto keyboard = makeUniqueNoThrow<KeyboardEntryActivity>(renderer, mappedInput, "Helper address", "",
                                                          static_cast<size_t>(120), InputType::Url);
  if (!keyboard) {
    LOG_ERR("PXP", "OOM: keyboard");
    showMessage("The reader is low on memory.");
    return;
  }
  startActivityForResult(std::move(keyboard), [this](const ActivityResult& result) {
    if (result.isCancelled) {
      requestUpdate();
      return;
    }
    std::string text = trimmed(std::get<KeyboardResult>(result.data).text);
    if (text.rfind("http://", 0) == 0) text.erase(0, 7);
    if (text.empty()) {
      requestUpdate();
      return;
    }
    if (text.find_first_of(" \t") != std::string::npos) {
      const bool saved = WebProxy::setAddress(text);
      WebFormCodec::secureClear(text);
      ProxyClient::reset();
      showMessage(saved ? "" : "This is not a valid address.");
      return;
    }
    while (!text.empty() && text.back() == '/') text.pop_back();
    if (text.find(':') == std::string::npos) text += ":8099";
    connectTo(text);
  });
}

bool ProxyPairActivity::handleCustomInput() {
  return popup_.handleInput(mappedInput, [this] { requestUpdate(); });
}

void ProxyPairActivity::onBackButton() {
  ActivityResult result;
  result.isCancelled = true;
  setResult(std::move(result));
  finish();
}

void ProxyPairActivity::buildScreen(UiScreen& screen) {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const Rect safe = UITheme::getInstance().getScreenSafeArea(renderer, true, false);
  screen.setContentMarginFromScreen(
      fui::Insets{static_cast<int16_t>(safe.y + metrics.topPadding + metrics.headerHeight),
                  static_cast<int16_t>(renderer.getScreenWidth() - (safe.x + safe.width)),
                  static_cast<int16_t>(renderer.getScreenHeight() - (safe.y + safe.height) + metrics.buttonHintsHeight),
                  static_cast<int16_t>(safe.x)});
  screen.spacer(static_cast<int16_t>(metrics.verticalSpacing));

  fui::ListProps props;
  props.items = items_.data();
  props.count = static_cast<uint16_t>(items_.size());
  props.action = ACTION_ROW;
  props.inputMask = fui::InputTouch;
  syncListViewport(screen, props);
  screen.list(props);
}

void ProxyPairActivity::render(RenderLock&& lock) {
  if (popup_.processRender(renderer, mappedInput)) return;
  UiListActivity::render(std::move(lock));
}

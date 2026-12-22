#include "ProxyPairActivity.h"

#include <GfxRenderer.h>
#include <Logging.h>
#include <WiFi.h>

#include <memory>

#include "MappedInputManager.h"
#include "WebForm.h"
#include "StreamBrowserActivity.h"
#include "WebProxy.h"
#include "activities/RenderLock.h"
#include "activities/util/KeyboardEntryActivity.h"
#include "components/UITheme.h"

namespace fui = freeink::ui;

ProxyPairActivity::ProxyPairActivity(GfxRenderer& renderer, MappedInputManager& mappedInput)
    : UiListActivity("ProxyPair", renderer, mappedInput) {}

void ProxyPairActivity::onEnter() {
  UiListActivity::onEnter();
  message_.clear();
  rebuildRows();
  startSearch();
}

void ProxyPairActivity::startSearch() {
  if (WiFi.status() != WL_CONNECTED) {
    message_ = "Wi-Fi is off";
    searching_ = false;
  } else if (ProxyDiscovery::start()) {
    searching_ = true;
    message_.clear();
  } else {
    // A browse is already running (screen reopened): keep waiting for it.
    searching_ = ProxyDiscovery::state() == ProxyDiscovery::State::Running;
  }
  foundCount_ = 0;
  rebuildRows();
  requestUpdate();
}

void ProxyPairActivity::loop() {
  if (searching_ && ProxyDiscovery::state() == ProxyDiscovery::State::Done) {
    searching_ = false;
    foundCount_ = ProxyDiscovery::results(found_, ProxyDiscovery::kMaxResults);
    if (foundCount_ == 0) message_ = "No proxy found. Is it running on this Wi-Fi?";
    rebuildRows();
    requestUpdate();
  }
  UiListActivity::loop();
}

// Rows and their strings are replaced under the render lock (the render task reads them).
void ProxyPairActivity::rebuildRows() {
  RenderLock lock(*this);
  items_.clear();
  defs_.clear();
  texts_.clear();
  auto add = [&](RowKind kind, int idx, const std::string& label, const std::string& sub) {
    defs_.push_back({kind, idx});
    texts_.push_back(label);
    texts_.push_back(sub);
  };

  // Status row.
  std::string st, sub;
  if (searching_) {
    st = "Searching the network...";
  } else if (!message_.empty()) {
    st = message_;
  } else if (WebProxy::configured()) {
    st = WebProxy::pairedName().empty() ? "Old-style proxy" : "Paired: " + WebProxy::pairedName();
  } else {
    st = "Not paired";
  }
  if (WebProxy::configured()) {
    sub = WebProxy::address();
    if (!WebProxy::pairedName().empty()) sub += WebProxy::isLite() ? "  (Lite on)" : "  (Direct)";
  }
  add(RowKind::Status, 0, st, sub);
  for (int i = 0; i < foundCount_; i++) {
    const auto& f = found_[i];
    std::string label = f.name[0] ? f.name : "e-ink proxy";
    if (f.type[0]) label += std::string(" (") + f.type + ")";
    if (!f.haReady) label += " - no dashboard";
    add(RowKind::Found, i, label, std::string(f.host) + ":" + std::to_string(f.port));
  }
  add(RowKind::Search, 0, ">> Search again", "find proxies on this Wi-Fi");
  add(RowKind::Manual, 0, ">> Enter host:port", "if it is not found");
  if (!WebProxy::pairedName().empty())
    add(RowKind::Switch, 0, WebProxy::isLite() ? ">> Use Direct mode" : ">> Use Lite mode",
        WebProxy::isLite() ? "fetch pages without the proxy" : "fetch pages through the proxy");
  if (!WebProxy::pairedName().empty()) {
    add(RowKind::StreamHa, 0, ">> Stream: Home Assistant", "the HA dashboard, as the proxy sees it");
    add(RowKind::StreamUrl, 0, ">> Stream: open address", "any page, rendered by the proxy");
  }
  if (WebProxy::configured()) add(RowKind::Forget, 0, ">> Forget proxy", "delete address and token");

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
  if (index < 0 || index >= static_cast<int>(defs_.size())) return;
  nav.selected = index;
  const RowDef def = defs_[index];
  switch (def.kind) {
    case RowKind::Status:
      break;
    case RowKind::Found:
      pickFound(def.index);
      break;
    case RowKind::Search:
      if (!searching_) startSearch();
      break;
    case RowKind::Manual:
      askManual();
      break;
    case RowKind::Switch:
      WebProxy::setLiteEnabled(!WebProxy::isLite());
      ProxyClient::reset();
      message_.clear();
      rebuildRows();
      requestUpdate();
      break;
    case RowKind::StreamHa:
      startActivityForResult(std::make_unique<StreamBrowserActivity>(renderer, mappedInput, std::string()),
                             [this](const ActivityResult&) { requestUpdate(); });
      break;
    case RowKind::StreamUrl:
      askStreamUrl();
      break;
    case RowKind::Forget:
      WebProxy::forget();
      ProxyClient::reset();
      message_ = "Proxy forgotten";
      rebuildRows();
      requestUpdate();
      break;
  }
}

void ProxyPairActivity::pickFound(const int index) {
  if (index < 0 || index >= foundCount_) return;
  const auto& f = found_[index];
  pairWith(std::string(f.host) + ":" + std::to_string(f.port));
}

// GET /info takes up to 3 s; the screen stays as it is meanwhile.
void ProxyPairActivity::pairWith(const std::string& hostPort) {
  ProxyClient::Info info;
  std::string err;
  ProxyClient::setProgressHandler([this](const std::string& msg) {  // retries of a lost first request
    message_ = msg;
    rebuildRows();
    requestUpdate(true);
  });
  const bool gotInfo = ProxyClient::fetchInfo(hostPort, info, err);
  ProxyClient::setProgressHandler(nullptr);
  if (!gotInfo) {
    message_ = err;
    rebuildRows();
    requestUpdate();
    return;
  }
  if (!info.auth) {  // home-network mode: nothing to type, pair at once
    if (!WebProxy::setPairing(hostPort, "", info.name, info.type)) {
      message_ = "Could not save the pairing";
    } else {
      ProxyClient::reset();
      message_ = "Paired with " + info.name + " (no token needed)";
    }
    rebuildRows();
    requestUpdate();
    return;
  }
  askToken(hostPort, info);
}

void ProxyPairActivity::askToken(const std::string& hostPort, const ProxyClient::Info& info) {
  auto keyboard = std::make_unique<KeyboardEntryActivity>(renderer, mappedInput, "Token shown on " + info.name, "",
                                                          static_cast<size_t>(96), InputType::Text);
  startActivityForResult(std::move(keyboard), [this, hostPort, info](const ActivityResult& result) {
    if (result.isCancelled) {
      requestUpdate();
      return;
    }
    std::string token = std::get<KeyboardResult>(result.data).text;
    while (!token.empty() && static_cast<unsigned char>(token.back()) <= 0x20) token.pop_back();
    size_t a = 0;
    while (a < token.size() && static_cast<unsigned char>(token[a]) <= 0x20) a++;
    token.erase(0, a);
    std::string err;
    if (token.empty()) {
      message_ = "No token entered";
    } else if (!ProxyClient::checkToken(hostPort, token, err)) {
      message_ = err;
    } else if (!WebProxy::setPairing(hostPort, token, info.name, info.type)) {
      message_ = "Could not save the pairing";
    } else {
      ProxyClient::reset();
      message_ = "Paired with " + info.name;
    }
    WebFormCodec::secureClear(token);
    rebuildRows();
    requestUpdate();
  });
}

// "host:port" -> /info and pairing. "host:port token" (a space) = old /v1 proxy, stored as typed.
void ProxyPairActivity::askStreamUrl() {
  auto keyboard = std::make_unique<KeyboardEntryActivity>(renderer, mappedInput, "Stream address", "https://",
                                                          static_cast<size_t>(200), InputType::Url);
  startActivityForResult(std::move(keyboard), [this](const ActivityResult& result) {
    if (result.isCancelled) {
      requestUpdate();
      return;
    }
    const std::string text = std::get<KeyboardResult>(result.data).text;
    if (text.empty() || text == "https://" || text == "http://") {
      requestUpdate();
      return;
    }
    startActivityForResult(std::make_unique<StreamBrowserActivity>(renderer, mappedInput, text),
                           [this](const ActivityResult&) { requestUpdate(); });
  });
}

void ProxyPairActivity::askManual() {
  auto keyboard = std::make_unique<KeyboardEntryActivity>(renderer, mappedInput, "Proxy host:port", "",
                                                          static_cast<size_t>(120), InputType::Url);
  startActivityForResult(std::move(keyboard), [this](const ActivityResult& result) {
    if (result.isCancelled) {
      requestUpdate();
      return;
    }
    std::string text = std::get<KeyboardResult>(result.data).text;
    const size_t a = text.find_first_not_of(" \t");
    text = a == std::string::npos ? std::string() : text.substr(a);
    if (text.rfind("http://", 0) == 0) text.erase(0, 7);
    if (text.empty()) {
      requestUpdate();
      return;
    }
    if (text.find_first_of(" \t") != std::string::npos) {  // old protocol: "host:port token"
      message_ = WebProxy::setAddress(text) ? "Saved (old-style proxy)" : "Address not saved";
      WebFormCodec::secureClear(text);
      ProxyClient::reset();
      rebuildRows();
      requestUpdate();
      return;
    }
    while (!text.empty() && text.back() == '/') text.pop_back();
    if (text.find(':') == std::string::npos) text += ":8099";
    pairWith(text);
  });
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

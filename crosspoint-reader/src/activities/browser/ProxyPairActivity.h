#pragma once
// inkbrowser fork: screen "Helper for big pages". Shows the stored helpers (at most one "ha" and one "android"),
// looks for helpers on this Wi-Fi (mDNS, ProxyDiscovery) and connects the chosen one: GET /info (name/type), then, when
// the helper asks for it, the code shown on its own screen is typed once, checked, and stored with WebProxy::setPairing().
// Rows: state, helpers, search again, live view of Home Assistant, disconnect (asks first), type an address.
// Back leaves (cancelled result); the caller reads WebProxy:: for the new state.
#include <string>
#include <vector>

#include "ProxyClient.h"
#include "ProxyDiscovery.h"
#include "activities/UiListActivity.h"
#include "components/OptionPopup.h"

class ProxyPairActivity final : public UiListActivity {
 public:
  ProxyPairActivity(GfxRenderer& renderer, MappedInputManager& mappedInput);

  void onEnter() override;
  void loop() override;
  void render(RenderLock&&) override;

 private:
  enum class RowKind : uint8_t { Status, Stored, Found, Search, Wifi, OpenHa, Disconnect, Manual };
  struct RowDef {
    RowKind kind;
    int index;  // Stored, Disconnect: helper index of WebProxy. Found: index into found_
  };

  ProxyDiscovery::Found found_[ProxyDiscovery::kMaxResults];
  int foundCount_ = 0;
  bool searching_ = false;
  bool waitingWifi_ = false;  // a Wi-Fi join is still running
  unsigned long waitStart_ = 0;
  std::string message_;  // progress or last result, second line of the state row
  std::vector<RowDef> defs_;
  std::vector<std::string> texts_;  // 2 per row: label, subtitle (stable until the next rebuild)
  std::vector<freeink::ui::ListItem> items_;
  OptionPopup popup_;

  int listCount() const override { return static_cast<int>(items_.size()); }
  void buildScreen(UiScreen& screen) override;
  void activateIndex(int index) override;
  bool handleCustomInput() override;
  void onBackButton() override;
  bool preventAutoSleep() override { return searching_ || waitingWifi_; }
  const char* headerTitle() const override { return "Helper for big pages"; }

  void startSearch(bool mayWait = true);  // mayWait: give a running Wi-Fi join some time first
  void openWifi();
  void rebuildRows();
  void showMessage(const std::string& text, bool now = false);  // now: draw while this task is about to block
  int movedTo(int helper) const;  // found_ index of a stored helper that has a new address, else -1
  void connectTo(const std::string& hostPort);  // GET /info, then ask for the code if one is needed
  void askCode(const std::string& hostPort, const ProxyClient::Info& info);
  void store(const std::string& hostPort, const std::string& code, const ProxyClient::Info& info);
  void askManual();
  void askDisconnect(int helper);
  void openHomeAssistant();
};

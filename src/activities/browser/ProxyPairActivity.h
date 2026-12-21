#pragma once
// inkbrowser fork: screen "Proxy". Finds e-ink proxies on the network (mDNS, ProxyDiscovery), lists them, and
// pairs with the chosen one: GET /info (name/type), then the short token shown on the proxy's own screen is
// typed once (KeyboardEntryActivity), checked, and stored with WebProxy::setPairing(). Rows after the list:
// search again, enter host:port by hand ("host:port token" without pairing = old /v1 proxy), Lite/Direct switch,
// Forget. Back leaves (cancelled result); the caller reads WebProxy:: for the new state.
#include <string>
#include <vector>

#include "ProxyClient.h"
#include "ProxyDiscovery.h"
#include "activities/UiListActivity.h"

class ProxyPairActivity final : public UiListActivity {
 public:
  ProxyPairActivity(GfxRenderer& renderer, MappedInputManager& mappedInput);

  void onEnter() override;
  void loop() override;

 private:
  enum class RowKind : uint8_t { Status, Found, Search, Manual, Switch, Forget, StreamHa, StreamUrl };
  struct RowDef {
    RowKind kind;
    int index;  // Found: index into found_
  };

  ProxyDiscovery::Found found_[ProxyDiscovery::kMaxResults];
  int foundCount_ = 0;
  bool searching_ = false;
  std::string message_;  // last result / error, shown in the status row
  std::vector<RowDef> defs_;
  std::vector<std::string> texts_;  // 2 per row: label, subtitle (stable until the next rebuild)
  std::vector<freeink::ui::ListItem> items_;

  int listCount() const override { return static_cast<int>(items_.size()); }
  void buildScreen(UiScreen& screen) override;
  void activateIndex(int index) override;
  void onBackButton() override;
  bool preventAutoSleep() override { return searching_; }
  const char* headerTitle() const override { return "Proxy"; }

  void startSearch();
  void rebuildRows();
  void pickFound(int index);
  void pairWith(const std::string& hostPort);       // GET /info, then ask for the token
  void askToken(const std::string& hostPort, const ProxyClient::Info& info);
  void askManual();
  void askStreamUrl();
};

#pragma once
// inkbrowser fork: one-shot mDNS browse for e-ink proxies (service _einkproxy._tcp, TXT type=ha|android,
// ha_ready, v=1, path=/). Runs on a short-lived worker task: MDNS.begin(unique name) -> queryService
// (about 3 s) -> MDNS.end(). mDNS is never left running (internal heap is tight with Wi-Fi up).
// All state is static, so a screen may close while the worker still runs.
#include <cstdint>

namespace ProxyDiscovery {

constexpr int kMaxResults = 4;

struct Found {
  char host[24] = {};  // "a.b.c.d"
  uint16_t port = 0;
  char type[10] = {};  // "ha" / "android" / "" when the TXT record had none
  char name[32] = {};  // mDNS host name (the real display name comes from GET /info)
  bool haReady = true;
};

enum class State : uint8_t { Idle, Running, Done };

// Starts a browse unless one is running. Needs Wi-Fi joined. Returns false when it could not start.
bool start();
State state();
// Copies the results of the last finished browse; returns the count (0..kMaxResults).
int results(Found* out, int max);

}  // namespace ProxyDiscovery

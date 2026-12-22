#include "ProxyDiscovery.h"

#include <ESPmDNS.h>
#include <Logging.h>
#include <WiFi.h>
#include <esp_mac.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <atomic>
#include <cstdio>
#include <cstring>

namespace ProxyDiscovery {

namespace {
std::atomic<uint8_t> g_state{static_cast<uint8_t>(State::Idle)};
Found g_found[kMaxResults];
int g_count = 0;

void copyStr(char* dst, size_t cap, const String& s) {
  strncpy(dst, s.c_str(), cap - 1);
  dst[cap - 1] = 0;
}

void worker(void*) {
  int count = 0;
  Found local[kMaxResults];
  uint8_t mac[6] = {};
  char hostname[24];
  if (esp_read_mac(mac, ESP_MAC_WIFI_STA) != ESP_OK) memset(mac, 0x5a, sizeof(mac));
  snprintf(hostname, sizeof(hostname), "reader-%02x%02x%02x", mac[3], mac[4], mac[5]);

  MDNS.end();  // the pairing and browser screens run no other mDNS; start clean
  if (MDNS.begin(hostname)) {
    const int n = MDNS.queryService("einkproxy", "tcp");  // blocks about 3 s
    LOG_INF("PXD", "mDNS query: %d answer(s)", n);
    for (int i = 0; i < n && count < kMaxResults; i++) {
      const IPAddress ip = MDNS.address(i);
      if (ip == IPAddress(0, 0, 0, 0) || MDNS.port(i) == 0) continue;
      Found& f = local[count];
      copyStr(f.host, sizeof(f.host), ip.toString());
      f.port = MDNS.port(i);
      copyStr(f.type, sizeof(f.type), MDNS.txt(i, "type"));
      copyStr(f.name, sizeof(f.name), MDNS.hostname(i));
      const String ready = MDNS.txt(i, "ha_ready");
      f.haReady = !(ready == "0" || ready == "false");
      LOG_INF("PXD", "found %s:%u type=%s name=%s", f.host, (unsigned)f.port, f.type, f.name);
      count++;
    }
    MDNS.end();  // never leave mDNS running
  } else {
    LOG_ERR("PXD", "MDNS.begin failed");
  }
  for (int i = 0; i < count; i++) g_found[i] = local[i];
  g_count = count;
  g_state.store(static_cast<uint8_t>(State::Done));
  vTaskDelete(nullptr);
}
}  // namespace

bool start() {
  if (WiFi.status() != WL_CONNECTED) return false;
  uint8_t expected = static_cast<uint8_t>(State::Idle);
  if (!g_state.compare_exchange_strong(expected, static_cast<uint8_t>(State::Running))) {
    expected = static_cast<uint8_t>(State::Done);  // a finished browse may be run again
    if (!g_state.compare_exchange_strong(expected, static_cast<uint8_t>(State::Running))) return false;
  }
  g_count = 0;
  if (xTaskCreate(worker, "einkproxy_mdns", 6144, nullptr, 1, nullptr) != pdPASS) {
    g_state.store(static_cast<uint8_t>(State::Idle));
    LOG_ERR("PXD", "cannot start the browse task");
    return false;
  }
  return true;
}

State state() { return static_cast<State>(g_state.load()); }

int results(Found* out, const int max) {
  if (state() != State::Done) return 0;
  int n = g_count < max ? g_count : max;
  for (int i = 0; i < n; i++) out[i] = g_found[i];
  return n;
}

}  // namespace ProxyDiscovery

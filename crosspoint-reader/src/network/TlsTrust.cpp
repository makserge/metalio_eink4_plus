#include "TlsTrust.h"

#include <FetchOrigin.h>
#include <SecureHttpClient.h>
#include <TrustedTime.h>
#include <esp_sntp.h>

#include "TlsRoots.h"

namespace tls_trust {

namespace {
constexpr uint32_t CLOCK_SYNC_TIMEOUT_MS = 5000;
}

bool needsVerification(const std::string& url) {
  const std::string origin = freeink::fetchOrigin(url);  // "scheme://host:port", lowercased, no userinfo
  if (origin.rfind("https://", 0) != 0) return false;
  const std::string authority = origin.substr(8);
  return !isLocalHost(authority.substr(0, authority.rfind(':')));
}

void apply(freeink::SecureHttpClient& http, const bool verify) {
  if (verify) {
    http.setCACert(ROOTS_PEM);
  } else {
    http.setInsecure();
  }
}

bool syncClock() {
  // A failed sync is not fatal when an earlier one (or the RTC) set the clock: an outdated time can only
  // make a valid certificate fail, not an invalid one pass.
  // Not trustedtime::syncNow(): it writes the time to NVS on the calling task, and callers may run on a
  // PSRAM stack, where a flash operation asserts. The SNTP callback persists the time from the lwIP task.
  if (esp_sntp_enabled()) {
    esp_sntp_restart();  // ask now: a restored clock may be stale enough to reject a new certificate
  } else {
    trustedtime::startSync();
  }
  const unsigned long start = millis();
  while (millis() - start < CLOCK_SYNC_TIMEOUT_MS && sntp_get_sync_status() != SNTP_SYNC_STATUS_COMPLETED) {
    delay(100);
  }
  return trustedtime::trustedNow() != 0;
}

}  // namespace tls_trust

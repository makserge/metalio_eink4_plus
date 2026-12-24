#pragma once

// inkbrowser fork: which HTTPS peers get their certificate checked (against TlsRoots.h).
// Used for firmware updates (always) and the Fever server (public hosts). Everything else stays unverified.

#include <string>

namespace freeink {
class SecureHttpClient;
}

namespace tls_trust {

// Hosts that normally have no public certificate: loopback and private IPs (100.64/10 included, as used by
// VPN overlays), ".local" names and single-label names. `host` is without port.
inline bool isLocalHost(std::string host) {
  for (char& c : host)
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
  while (!host.empty() && host.back() == '.') host.pop_back();
  if (host.empty()) return false;
  if (host.front() == '[') {  // IPv6 literal: loopback, unique local, link local
    return host.rfind("[::1]", 0) == 0 || host.rfind("[fc", 0) == 0 || host.rfind("[fd", 0) == 0 ||
           host.rfind("[fe80:", 0) == 0;
  }
  int part[4] = {0, 0, 0, 0};
  int parts = 0, digits = 0;
  bool ipv4 = true;
  for (const char c : host) {
    if (c >= '0' && c <= '9' && parts < 4 && digits < 3) {
      part[parts] = part[parts] * 10 + (c - '0');
      digits++;
    } else if (c == '.' && digits > 0 && parts < 3) {
      parts++;
      digits = 0;
    } else {
      ipv4 = false;
      break;
    }
  }
  if (ipv4 && parts == 3 && digits > 0 && part[0] < 256 && part[1] < 256 && part[2] < 256 && part[3] < 256) {
    return part[0] == 10 || part[0] == 127 || (part[0] == 172 && part[1] >= 16 && part[1] <= 31) ||
           (part[0] == 192 && part[1] == 168) || (part[0] == 169 && part[1] == 254) ||
           (part[0] == 100 && part[1] >= 64 && part[1] <= 127);
  }
  if (host.find('.') == std::string::npos) return true;
  return host.size() > 6 && host.compare(host.size() - 6, 6, ".local") == 0;
}

// True for an https URL whose host is public.
bool needsVerification(const std::string& url);

// Sets the client to check the certificate chain and host name (verify), or to skip the check.
void apply(freeink::SecureHttpClient& http, bool verify);

// Certificates carry dates: syncs the clock (Wi-Fi must be up). False when there is still no trusted time.
bool syncClock();

}  // namespace tls_trust

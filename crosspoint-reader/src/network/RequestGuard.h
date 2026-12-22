#pragma once

#include <ctype.h>
#include <string.h>
#include <strings.h>

#include <string_view>

// Keeps other web sites away from the unauthenticated HTTP API: a page open in
// a browser on the same network must neither call it (CSRF) nor reach it under
// its own name (DNS rebinding). Apps and scripts send no Origin header.
namespace requestguard {

namespace detail {
inline bool equalsNoCase(std::string_view a, std::string_view b) {
  return a.size() == b.size() && strncasecmp(a.data(), b.data(), a.size()) == 0;
}

// "name[:port]" -> "name"; "[v6]:port" -> "[v6]"
inline std::string_view hostName(std::string_view host) {
  if (!host.empty() && host.front() == '[') {
    const size_t end = host.find(']');
    return end == std::string_view::npos ? host : host.substr(0, end + 1);
  }
  return host.substr(0, host.find(':'));
}

inline bool isIpLiteral(std::string_view name) {
  if (!name.empty() && name.front() == '[') return true;
  int dots = 0;
  int digits = 0;
  for (const char c : name) {
    if (c == '.') {
      if (digits == 0) return false;
      dots++;
      digits = 0;
    } else if (!isdigit(static_cast<unsigned char>(c)) || ++digits > 3) {
      return false;
    }
  }
  return dots == 3 && digits > 0;
}

inline std::string_view withoutPort80(std::string_view host) {
  if (host.size() > 3 && host.substr(host.size() - 3) == ":80") host.remove_suffix(3);
  return host;
}
}  // namespace detail

// Host header: an IP address, a .local name, the reader's own name or
// "crosspoint" (hotspot mode). No Host (old clients; browsers always send one)
// is allowed.
inline bool isAllowedHost(const char* host, const char* deviceName) {
  const std::string_view name = detail::hostName(host);
  if (name.empty()) return true;
  if (detail::isIpLiteral(name)) return true;
  if (name.size() > 6 && detail::equalsNoCase(name.substr(name.size() - 6), ".local")) return true;
  return detail::equalsNoCase(name, "crosspoint") || (deviceName && detail::equalsNoCase(name, deviceName));
}

// Origin header of an HTTP request: absent, or the page this server served.
inline bool isSameOrigin(const char* origin, const char* host) {
  if (origin[0] == '\0') return true;
  if (strncasecmp(origin, "http://", 7) != 0) return false;  // also "null"
  return detail::equalsNoCase(detail::withoutPort80(origin + 7), detail::withoutPort80(host));
}

// Origin header of a WebSocket handshake (port 81, so never the same origin as
// the page): the reader's own address or name. "file://" is what the Arduino
// WebSockets client sends; browsers send "null" for local files.
inline bool isReaderOrigin(const char* origin, const char* ip, const char* apIp, const char* deviceName) {
  if (strcmp(origin, "file://") == 0) return true;
  if (strncasecmp(origin, "http://", 7) != 0) return false;
  std::string_view name = detail::hostName(origin + 7);
  if (name.empty()) return false;
  if (detail::equalsNoCase(name, ip) || detail::equalsNoCase(name, apIp)) return true;
  if (name.size() > 6 && detail::equalsNoCase(name.substr(name.size() - 6), ".local")) name.remove_suffix(6);
  return detail::equalsNoCase(name, "crosspoint") || (deviceName && detail::equalsNoCase(name, deviceName));
}

inline bool isJsonContentType(const char* type) {
  if (strncasecmp(type, "application/json", 16) != 0) return false;
  return type[16] == '\0' || type[16] == ';' || type[16] == ' ';
}

}  // namespace requestguard

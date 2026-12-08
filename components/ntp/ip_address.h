// An IPv4 or IPv6 address (no port); plain C++17. A family is built when ESPHome's `network:` enables it
// (USE_NETWORK_IPV4 / USE_NETWORK_IPV6) and the testing-only NTP_DISABLE_IPV4 / NTP_DISABLE_IPV6 don't turn it off
// (NTP_HAS_IPV4 / NTP_HAS_IPV6). A family that is off is not built: its literals don't parse.
#pragma once

#include <cstddef>
#include <cstdint>

#include "core_config.h"

// Without ESPHome or `network:` (the stand-alone core, gps_pps alone): IPv4 only, as lwIP's default.
#ifdef USE_NETWORK_IPV4
#define NTP_NETWORK_IPV4 USE_NETWORK_IPV4  // NOLINT: used in #if
#else
#define NTP_NETWORK_IPV4 1  // NOLINT: used in #if
#endif
#ifdef USE_NETWORK_IPV6
#define NTP_NETWORK_IPV6 USE_NETWORK_IPV6  // NOLINT: used in #if
#else
#define NTP_NETWORK_IPV6 0  // NOLINT: used in #if
#endif
#if NTP_NETWORK_IPV4 && !defined(NTP_DISABLE_IPV4)
#define NTP_HAS_IPV4 1  // NOLINT: used in #if
#else
#define NTP_HAS_IPV4 0  // NOLINT: used in #if
#endif
#if NTP_NETWORK_IPV6 && !defined(NTP_DISABLE_IPV6)
#define NTP_HAS_IPV6 1  // NOLINT: used in #if
#else
#define NTP_HAS_IPV6 0  // NOLINT: used in #if
#endif
#if !NTP_HAS_IPV4 && !NTP_HAS_IPV6
#error "esphome-ntp: at least one address family (NTP_HAS_IPV4 or NTP_HAS_IPV6) must be on"
#endif

namespace esphome::ntp::core {

struct IpAddress {
  static constexpr size_t TEXT_MAX = 46;  // INET6_ADDRSTRLEN, with the NUL

  uint8_t family{0};    // 4 or 6; 0 = unset
  uint8_t bytes[16]{};  // network order; IPv4 uses the first 4

#if NTP_HAS_IPV4
  static IpAddress v4(uint32_t network_order);
#endif
#if NTP_HAS_IPV6
  // With IPv4 built in, an IPv4-mapped address (::ffff:a.b.c.d) becomes that IPv4 address.
  static IpAddress v6(const uint8_t b[16]);
#endif
  // A literal of a family that is built in ("192.0.2.1", "2001:db8::1", "::ffff:192.0.2.1"). An IPv4-mapped
  // IPv6 address comes back as IPv4 when IPv4 is built in. No zone ("%eth0") and no brackets. False (and *out
  // unset) for anything else.
  static bool parse(const char *text, IpAddress *out);

  bool valid() const;  // a family, and not all zero
  bool is_v4() const { return NTP_HAS_IPV4 && this->family == 4; }
  bool is_v6() const { return NTP_HAS_IPV6 && this->family == 6; }
  bool is_loopback() const;  // 127.0.0.0/8 or ::1
#if NTP_HAS_IPV4
  uint32_t ipv4() const;  // network order; 0 unless IPv4
#endif
  // "a.b.c.d", or IPv6 in RFC 5952 form (lower case, the longest run of 2+ zero groups as "::").
  void format(char *buf, size_t len) const;

  bool operator==(const IpAddress &o) const;
  bool operator!=(const IpAddress &o) const { return !(*this == o); }
};

}  // namespace esphome::ntp::core

#include "ip_address.h"

#include <cstdio>
#include <cstring>

namespace esphome::ntp::core {

namespace {

// "a.b.c.d" exactly (decimal, 0-255, no leading zeros beyond one digit "0"), ending at end.
bool parse_v4(const char *s, const char *end, uint8_t out[4]) {
  for (int i = 0; i < 4; i++) {
    if (s >= end || *s < '0' || *s > '9')
      return false;
    unsigned v = 0;
    int digits = 0;
    const char *start = s;
    while (s < end && *s >= '0' && *s <= '9') {
      v = v * 10 + unsigned(*s - '0');
      if (++digits > 3 || v > 255)
        return false;
      s++;
    }
    if (digits > 1 && *start == '0')
      return false;
    out[i] = uint8_t(v);
    if (i < 3) {
      if (s >= end || *s != '.')
        return false;
      s++;
    }
  }
  return s == end;
}

#if NTP_HAS_IPV6
// The value of one hex digit (either case), or -1.
int hex_digit(char c) {
  if (c >= '0' && c <= '9')
    return c - '0';
  if (c >= 'a' && c <= 'f')
    return c - 'a' + 10;
  if (c >= 'A' && c <= 'F')
    return c - 'A' + 10;
  return -1;
}

// One group of 1 to 4 hex digits at *s, which moves past it.
bool parse_hex_group(const char **s, const char *end, uint16_t *group) {
  unsigned v = 0;
  int digits = 0;
  while (*s < end && hex_digit(**s) >= 0) {
    v = v << 4 | unsigned(hex_digit(**s));
    if (++digits > 4)
      return false;
    (*s)++;
  }
  if (digits == 0)
    return false;
  *group = uint16_t(v);
  return true;
}

// The n groups read become the 16 bytes, with zero groups where "::" stood (gap: before which group; -1: no "::").
// False when the number of groups doesn't fit: not 8 without a "::", more than 7 with one.
bool expand_groups(const uint16_t *groups, int n, int gap, uint8_t out[16]) {
  if (gap < 0 && n != 8)
    return false;
  if (gap >= 0 && n > 7)
    return false;
  uint16_t full[8] = {};
  if (gap < 0) {
    std::memcpy(full, groups, sizeof(full));
  } else {
    for (int i = 0; i < gap; i++)
      full[i] = groups[i];
    const int tail = n - gap;
    for (int i = 0; i < tail; i++)
      full[8 - tail + i] = groups[gap + i];
  }
  for (int i = 0; i < 8; i++) {
    out[2 * i] = uint8_t(full[i] >> 8);
    out[2 * i + 1] = uint8_t(full[i]);
  }
  return true;
}

// Whether the text up to the next colon has a dot: an IPv4 address in dotted form.
bool starts_v4(const char *s, const char *end) {
  while (s < end && *s != ':' && *s != '.')
    s++;
  return s < end && *s == '.';
}

// What separates a group from the next: one colon, or a "::" (*gap becomes n, the groups read so far). False for
// anything else, for a single colon that ends the text, and for a second "::".
bool parse_colons(const char **s, const char *end, int n, int *gap) {
  if (**s != ':')
    return false;
  (*s)++;
  if (*s == end)
    return false;
  if (**s != ':')
    return true;
  if (*gap >= 0)
    return false;
  *gap = n;
  (*s)++;
  return true;
}

bool parse_v6(const char *s, const char *end, uint8_t out[16]) {
  uint16_t groups[8] = {};
  int n = 0;     // groups written
  int gap = -1;  // where "::" was, in groups
  if (end - s >= 2 && s[0] == ':' && s[1] == ':') {
    gap = 0;
    s += 2;
  } else if (s < end && *s == ':') {
    return false;  // a single leading colon
  }
  while (s < end) {
    if (starts_v4(s, end)) {
      // An embedded IPv4 tail ("::ffff:1.2.3.4"): only as the last 32 bits.
      uint8_t v4[4];
      if (n > 6 || !parse_v4(s, end, v4))
        return false;
      groups[n++] = uint16_t(v4[0] << 8 | v4[1]);
      groups[n++] = uint16_t(v4[2] << 8 | v4[3]);
      break;
    }
    if (n >= 8)
      return false;
    if (!parse_hex_group(&s, end, &groups[n++]))
      return false;
    if (s < end && !parse_colons(&s, end, n, &gap))
      return false;
  }
  return expand_groups(groups, n, gap, out);
}

// RFC 5952 4.2: where the longest run of two or more zero groups starts (the first one on a tie), and its length:
// the run that is written "::". -1: there is none.
int longest_zero_run(const uint16_t g[8], int *length) {
  int best = -1, best_len = 0;
  for (int i = 0; i < 8;) {
    if (g[i] != 0) {
      i++;
      continue;
    }
    int j = i;
    while (j < 8 && g[j] == 0)
      j++;
    if (j - i > best_len && j - i >= 2) {
      best = i;
      best_len = j - i;
    }
    i = j;
  }
  *length = best_len;
  return best;
}
#endif  // NTP_HAS_IPV6

}  // namespace

#if NTP_HAS_IPV4
IpAddress IpAddress::v4(uint32_t network_order) {
  IpAddress a;
  a.family = 4;
  std::memcpy(a.bytes, &network_order, 4);
  return a;
}
#endif

#if NTP_HAS_IPV6
IpAddress IpAddress::v6(const uint8_t b[16]) {
  IpAddress a;
  a.family = 6;
  std::memcpy(a.bytes, b, 16);
#if NTP_HAS_IPV4
  // IPv4-mapped (::ffff:a.b.c.d): it is an IPv4 peer, and must compare equal to one.
  static constexpr uint8_t MAPPED[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};
  if (std::memcmp(b, MAPPED, 12) == 0) {
    uint32_t v;
    std::memcpy(&v, b + 12, 4);
    return IpAddress::v4(v);
  }
#endif
  return a;
}
#endif

bool IpAddress::parse(const char *text, IpAddress *out) {
  if (text == nullptr)
    return false;
  const char *end = text + std::strlen(text);
  uint8_t b[16];
#if NTP_HAS_IPV4
  if (parse_v4(text, end, b)) {
    uint32_t v;
    std::memcpy(&v, b, 4);
    *out = IpAddress::v4(v);
    return true;
  }
#endif
#if NTP_HAS_IPV6
  if (std::strchr(text, ':') != nullptr && parse_v6(text, end, b)) {
    *out = IpAddress::v6(b);
    return true;
  }
#endif
  return false;
}

bool IpAddress::valid() const {
  if (!this->is_v4() && !this->is_v6())
    return false;
  const size_t n = this->family == 4 ? 4 : 16;
  for (size_t i = 0; i < n; i++) {
    if (this->bytes[i] != 0)
      return true;
  }
  return false;
}

#if NTP_HAS_IPV4
uint32_t IpAddress::ipv4() const {
  if (this->family != 4)
    return 0;
  uint32_t v;
  std::memcpy(&v, this->bytes, 4);
  return v;
}
#endif

void IpAddress::format(char *buf, size_t len) const {
  if (len == 0)
    return;
#if NTP_HAS_IPV4
  if (this->family == 4) {
    std::snprintf(buf, len, "%u.%u.%u.%u", this->bytes[0], this->bytes[1], this->bytes[2], this->bytes[3]);
    return;
  }
#endif
#if NTP_HAS_IPV6
  if (this->family != 6) {
    std::snprintf(buf, len, "?");
    return;
  }
  uint16_t g[8];
  for (int i = 0; i < 8; i++)
    g[i] = uint16_t(this->bytes[2 * i] << 8 | this->bytes[2 * i + 1]);
  int best_len = 0;
  const int best = longest_zero_run(g, &best_len);
  char tmp[TEXT_MAX];
  size_t n = 0;
  for (int i = 0; i < 8; i++) {
    if (i == best) {
      n += size_t(std::snprintf(tmp + n, sizeof(tmp) - n, "::"));
      i += best_len - 1;
      continue;
    }
    const bool colon = i > 0 && i != best + best_len;
    n += size_t(std::snprintf(tmp + n, sizeof(tmp) - n, colon ? ":%x" : "%x", unsigned(g[i])));
  }
  std::snprintf(buf, len, "%s", tmp);
#else
  std::snprintf(buf, len, "?");
#endif
}

bool IpAddress::is_loopback() const {
  if (this->is_v4())
    return this->bytes[0] == 127;
  if (this->is_v6()) {
    for (int i = 0; i < 15; i++) {
      if (this->bytes[i] != 0)
        return false;
    }
    return this->bytes[15] == 1;
  }
  return false;
}

bool IpAddress::operator==(const IpAddress &o) const {
  if (this->family != o.family)
    return false;
  return std::memcmp(this->bytes, o.bytes, this->family == 4 ? 4 : 16) == 0;
}

}  // namespace esphome::ntp::core

// NTP packet layer: the 48-byte RFC 5905 header, timestamp formats and era handling (plain C++17, no allocation).
#pragma once

#include <cstddef>
#include <cstdint>

#include "units.h"

namespace esphome::ntp::core {

constexpr size_t NTP_PACKET_SIZE = 48;
constexpr uint16_t NTP_PORT = 123;
constexpr int64_t NTP_UNIX_OFFSET_S = 2208988800LL;

enum class Mode : uint8_t {
  MODE_RESERVED = 0,
  MODE_SYMMETRIC_ACTIVE = 1,
  MODE_SYMMETRIC_PASSIVE = 2,
  MODE_CLIENT = 3,
  MODE_SERVER = 4,
  MODE_BROADCAST = 5,
  MODE_CONTROL = 6,
  MODE_PRIVATE = 7,
};

// The smallest poll exponent the protocol allows (RFC 5905 7.2, MINPOLL): 2^4 = 16 s between polls of one server.
constexpr int8_t NTP_MINPOLL = 4;

constexpr uint8_t LEAP_NONE = 0;
constexpr uint8_t LEAP_INSERT = 1;  // the last minute of the month has 61 seconds (23:59:60 exists)
constexpr uint8_t LEAP_DELETE = 2;  // the last minute of the month has 59 seconds (23:59:59 is skipped)
constexpr uint8_t LEAP_UNSYNCHRONIZED = 3;
constexpr uint8_t STRATUM_KOD = 0;
constexpr uint8_t STRATUM_UNSYNCHRONIZED = 16;

// Four ASCII characters as a reference id / kiss code, in wire (big-endian) order.
constexpr uint32_t make_refid(char a, char b, char c, char d) {
  return (uint32_t(uint8_t(a)) << 24) | (uint32_t(uint8_t(b)) << 16) | (uint32_t(uint8_t(c)) << 8) |
         uint32_t(uint8_t(d));
}
// A reference id as text, for a name like "GPS": its characters up to the first NUL, one that isn't printable
// ASCII as '?'.
void refid_text(uint32_t refid, char out[5]);
constexpr uint32_t KISS_RATE = make_refid('R', 'A', 'T', 'E');
constexpr uint32_t KISS_DENY = make_refid('D', 'E', 'N', 'Y');
constexpr uint32_t KISS_RSTR = make_refid('R', 'S', 'T', 'R');

// The fixed header. Timestamps are raw 64-bit NTP timestamps (32.32 seconds since an era start);
// root delay and dispersion are NTP short format (16.16 seconds).
struct Packet {
  uint8_t leap{LEAP_NONE};
  uint8_t version{4};
  Mode mode{Mode::MODE_CLIENT};
  uint8_t stratum{0};
  int8_t poll{0};
  int8_t precision{0};
  uint32_t root_delay{0};
  uint32_t root_dispersion{0};
  uint32_t reference_id{0};
  NtpTimestamp reference_ts{};
  NtpTimestamp origin_ts{};
  NtpTimestamp receive_ts{};
  NtpTimestamp transmit_ts{};
};

// Writes exactly NTP_PACKET_SIZE bytes.
void encode(const Packet &p, uint8_t *out);
// Reads the header; false if len < NTP_PACKET_SIZE. Bytes after the header are not looked at here.
bool decode(const uint8_t *buf, size_t len, Packet &p);

// Unix time in ns -> 64-bit NTP timestamp (the era is lost, as on the wire). Rounds to the nearest 2^-32 s.
NtpTimestamp unix_ns_to_ntp(UnixNs unix_ns);
// 64-bit NTP timestamp -> Unix time in ns, choosing the era that puts the result within +-68 years of
// pivot_unix_s (the current best guess of the time: the clock model, or the firmware build time before sync).
// This is what handles 2036 (the end of era 0).
UnixNs ntp_to_unix_ns(NtpTimestamp ntp, int64_t pivot_unix_s);

inline double ntp_short_to_s(uint32_t v) { return double(v) / 65536.0; }
uint32_t s_to_ntp_short(double s);  // clamps to [0, 65535.99998] s

// Is the UTC day with this number (days since 1970-01-01) the last day of June or December? A leap second is
// only accepted at the end of one of those two days.
bool is_leap_second_day(int64_t unix_days);

// 2^precision seconds, precision as in the packet's log2 field.
double precision_to_s(int8_t precision);

}  // namespace esphome::ntp::core

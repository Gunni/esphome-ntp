#include "ntp_packet.h"

#include <cmath>

namespace esphome::ntp::core {

namespace {

void put32(uint8_t *p, uint32_t v) {
  p[0] = uint8_t(v >> 24);
  p[1] = uint8_t(v >> 16);
  p[2] = uint8_t(v >> 8);
  p[3] = uint8_t(v);
}
void put64(uint8_t *p, uint64_t v) {
  put32(p, uint32_t(v >> 32));
  put32(p + 4, uint32_t(v));
}
uint32_t get32(const uint8_t *p) {
  return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}
uint64_t get64(const uint8_t *p) { return (uint64_t(get32(p)) << 32) | get32(p + 4); }

constexpr int64_t NS_PER_S = 1000000000LL;

}  // namespace

void encode(const Packet &p, uint8_t *out) {
  out[0] = uint8_t(((p.leap & 0x3) << 6) | ((p.version & 0x7) << 3) | (uint8_t(p.mode) & 0x7));
  out[1] = p.stratum;
  out[2] = uint8_t(p.poll);
  out[3] = uint8_t(p.precision);
  put32(out + 4, p.root_delay);
  put32(out + 8, p.root_dispersion);
  put32(out + 12, p.reference_id);
  put64(out + 16, p.reference_ts.bits);
  put64(out + 24, p.origin_ts.bits);
  put64(out + 32, p.receive_ts.bits);
  put64(out + 40, p.transmit_ts.bits);
}

bool decode(const uint8_t *buf, size_t len, Packet &p) {
  if (buf == nullptr || len < NTP_PACKET_SIZE)
    return false;
  p.leap = uint8_t(buf[0] >> 6);
  p.version = uint8_t((buf[0] >> 3) & 0x7);
  p.mode = Mode(buf[0] & 0x7);
  p.stratum = buf[1];
  p.poll = int8_t(buf[2]);
  p.precision = int8_t(buf[3]);
  p.root_delay = get32(buf + 4);
  p.root_dispersion = get32(buf + 8);
  p.reference_id = get32(buf + 12);
  p.reference_ts = NtpTimestamp{get64(buf + 16)};
  p.origin_ts = NtpTimestamp{get64(buf + 24)};
  p.receive_ts = NtpTimestamp{get64(buf + 32)};
  p.transmit_ts = NtpTimestamp{get64(buf + 40)};
  return true;
}

NtpTimestamp unix_ns_to_ntp(UnixNs unix_ns) {
  int64_t s = unix_ns.ns / NS_PER_S;
  int64_t ns = unix_ns.ns % NS_PER_S;
  if (ns < 0) {
    ns += NS_PER_S;
    s -= 1;
  }
  uint64_t frac = ((uint64_t(ns) << 32) + uint64_t(NS_PER_S / 2)) / uint64_t(NS_PER_S);
  uint32_t sec = uint32_t(uint64_t(s + NTP_UNIX_OFFSET_S));  // modulo 2^32: the era is not on the wire
  return NtpTimestamp{(uint64_t(sec) << 32) | frac};
}

void refid_text(uint32_t refid, char out[5]) {
  int n = 0;
  for (int k = 0; k < 4; k++) {
    const char c = char(refid >> (24 - 8 * k));
    if (c == '\0')
      break;
    out[n++] = c >= 0x20 && c < 0x7f ? c : '?';
  }
  out[n] = '\0';
}

UnixNs ntp_to_unix_ns(NtpTimestamp ntp, int64_t pivot_unix_s) {
  uint32_t sec = uint32_t(ntp.bits >> 32);
  uint64_t frac = ntp.bits & 0xFFFFFFFFULL;
  uint32_t pivot_sec = uint32_t(uint64_t(pivot_unix_s + NTP_UNIX_OFFSET_S));
  // Signed distance on the 2^32 circle: the nearest era to the pivot.
  int32_t diff = int32_t(sec - pivot_sec);
  int64_t unix_s = pivot_unix_s + diff;
  int64_t ns = int64_t((frac * uint64_t(NS_PER_S) + (1ULL << 31)) >> 32);
  return UnixNs{unix_s * NS_PER_S + ns};
}

uint32_t s_to_ntp_short(double s) {
  if (!(s > 0.0))
    return 0;
  double v = std::round(s * 65536.0);
  if (v >= 4294967295.0)
    return 0xFFFFFFFFu;
  return uint32_t(v);
}

bool is_leap_second_day(int64_t unix_days) {
  // The day after is the 1st of July or January. Civil date from a day count: Howard Hinnant's civil_from_days.
  int64_t z = unix_days + 1 + 719468;
  const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
  const int64_t doe = z - era * 146097;                                       // [0, 146096]
  const int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;  // [0, 399]
  const int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);                // [0, 365], March-based
  const int64_t mp = (5 * doy + 2) / 153;                                     // [0, 11]
  const int64_t day = doy - (153 * mp + 2) / 5 + 1;                           // [1, 31]
  // mp counts from March: 4 is July, 10 is January.
  return day == 1 && (mp == 4 || mp == 10);
}

double precision_to_s(int8_t precision) { return std::ldexp(1.0, precision); }

}  // namespace esphome::ntp::core

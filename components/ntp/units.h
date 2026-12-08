// Distinct types for the units and time bases that cross boundaries, so that swapping them doesn't compile:
//   UtcUs         UTC, µs since the Unix epoch
//   UnixNs        the same scale in ns
//   NtpTimestamp  a 64-bit NTP timestamp as on the wire (RFC 5905 6; the era not kept)
//   Ppm           a rate in ppm (an error bound); a frequency itself is a dimensionless double
// The raw clock (monotonic µs: every `now` and `raw`) stays a plain int64_t. No implicit conversions.
#pragma once

#include <cstdint>

namespace esphome::ntp::core {

struct UtcUs {
  int64_t us{0};
  constexpr UtcUs() = default;
  constexpr explicit UtcUs(int64_t v) : us(v) {}
};

struct UnixNs {
  int64_t ns{0};
  constexpr UnixNs() = default;
  constexpr explicit UnixNs(int64_t v) : ns(v) {}
};

constexpr UnixNs to_unix_ns(UtcUs t) { return UnixNs{t.us * 1000}; }

struct NtpTimestamp {
  uint64_t bits{0};
  constexpr NtpTimestamp() = default;
  constexpr explicit NtpTimestamp(uint64_t v) : bits(v) {}
  constexpr bool operator==(NtpTimestamp o) const { return this->bits == o.bits; }
  constexpr bool operator!=(NtpTimestamp o) const { return this->bits != o.bits; }
};

struct Ppm {
  double ppm{0.0};
  constexpr Ppm() = default;
  constexpr explicit Ppm(double v) : ppm(v) {}
};

}  // namespace esphome::ntp::core

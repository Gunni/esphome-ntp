// Helpers shared by the unit tests: a seeded RNG and a hand-built server reply.
#pragma once

#include <cmath>
#include <cstdint>

#include "../../components/ntp/ntp_packet.h"
#include "../../components/ntp/random_source.h"

namespace test_util {

using namespace esphome::ntp::core;

class TestRng final : public RandomSource {
 public:
  // The seed goes through a SplitMix64 step first: small seeds then start with well mixed state bits, and
  // different seeds give different streams.
  explicit TestRng(uint64_t seed = 0x9E3779B97F4A7C15ULL) : s_(mix(seed)) {
    if (this->s_ == 0)
      this->s_ = 0x9E3779B97F4A7C15ULL;  // xorshift never leaves the all-zero state
  }
  uint32_t next_u32() override {
    this->s_ ^= this->s_ << 13;
    this->s_ ^= this->s_ >> 7;
    this->s_ ^= this->s_ << 17;
    return uint32_t(this->s_ >> 32);
  }
  // Standard normal (Box-Muller).
  double normal() {
    double u1 = (double(this->next_u32()) + 1.0) / 4294967297.0;
    double u2 = double(this->next_u32()) / 4294967296.0;
    return std::sqrt(-2.0 * std::log(u1)) * std::cos(6.283185307179586 * u2);
  }

 private:
  static uint64_t mix(uint64_t x) {
    uint64_t z = x + 0x9E3779B97F4A7C15ULL;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
  }
  uint64_t s_;
};

// A generator whose every draw is the top of its range: the longest random interval.
class TopRng final : public RandomSource {
 public:
  uint32_t next_u32() override { return 0xFFFFFFFFu; }
};

struct ReplyOptions {
  uint8_t leap{0};
  uint8_t stratum{2};
  uint8_t version{4};
  Mode mode{Mode::MODE_SERVER};
  uint32_t reference_id{make_refid('T', 'E', 'S', 'T')};
  double root_delay_s{0.0001};
  double root_dispersion_s{0.0001};
  int8_t precision{-20};
  int64_t reference_before_t2_ns{1000000000LL};  // the reference timestamp: this long before t2 (< 0: after)
  bool reference_zero{false};
};

// A server reply to `request` (48 bytes) with receive/transmit at the given Unix ns.
inline void make_reply(const uint8_t *request, int64_t t2_unix_ns, int64_t t3_unix_ns, uint8_t *out,
                       const ReplyOptions &o = {}) {
  Packet req;
  decode(request, NTP_PACKET_SIZE, req);
  Packet p;
  p.leap = o.leap;
  p.version = o.version;
  p.mode = o.mode;
  p.stratum = o.stratum;
  p.poll = req.poll;
  p.precision = o.precision;
  p.root_delay = s_to_ntp_short(o.root_delay_s);
  p.root_dispersion = s_to_ntp_short(o.root_dispersion_s);
  p.reference_id = o.reference_id;
  p.reference_ts = o.reference_zero ? NtpTimestamp{} : unix_ns_to_ntp(UnixNs{t2_unix_ns - o.reference_before_t2_ns});
  p.origin_ts = req.transmit_ts;
  p.receive_ts = unix_ns_to_ntp(UnixNs{t2_unix_ns});
  p.transmit_ts = unix_ns_to_ntp(UnixNs{t3_unix_ns});
  encode(p, out);
}

}  // namespace test_util

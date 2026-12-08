// Injected randomness (nonces, poll jitter, source ports): ESPHome's random_uint32() in the glue, a seeded generator
// in the tests, so the core builds and runs reproducibly without ESPHome.
#pragma once

#include <cstdint>

namespace esphome::ntp::core {

class RandomSource {
 public:
  virtual ~RandomSource() = default;
  virtual uint32_t next_u32() = 0;

  uint64_t next_u64() { return (uint64_t(this->next_u32()) << 32) | this->next_u32(); }
  double next_unit() { return double(this->next_u32()) / 4294967296.0; }
};

// A UDP source port for a client association (RFC 9109, RFC 6056): uniform over the dynamic range 49152-65535.
inline uint16_t pick_ephemeral_port(RandomSource &rng) { return uint16_t(49152u + (rng.next_u32() >> 18)); }

}  // namespace esphome::ntp::core

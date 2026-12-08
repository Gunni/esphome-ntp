// One NTP or reference clock sample. Stored model-independently: y_us is the server's time at `raw` minus (raw +
// epoch), epoch one constant per client, so samples stay valid across steps and slews of the model.
#pragma once

#include <cstdint>

#include "clock_model.h"

namespace esphome::ntp::core {

struct Sample {
  int64_t raw{0};             // midpoint of t1 and t4 on the raw clock, µs
  double y_us{0.0};           // server time at raw - (raw + epoch), µs
  double delay_us{0.0};       // round trip minus server time, µs (>= precision)
  double dispersion_us{0.0};  // precisions + PHI * round trip, µs
  double root_delay_us{0.0};  // the server's root delay
  double root_dispersion_us{0.0};
  uint8_t stratum{0};
  uint32_t reference_id{0};
};

// The bound on a sample's error against the primary source (RFC 5905's root distance, of one sample): half the
// server's root delay and half our round trip, with both dispersions.
inline double sample_error_bound_us(const Sample &s) {
  return s.root_delay_us / 2.0 + s.root_dispersion_us + s.delay_us / 2.0 + s.dispersion_us;
}

// Offset of a sample against the model (positive: the model is behind the server).
inline double sample_offset_us(const Sample &s, const ModelSnapshot &model, int64_t epoch) {
  return s.y_us - model.utc_minus(s.raw, UtcUs{s.raw + epoch});
}

}  // namespace esphome::ntp::core

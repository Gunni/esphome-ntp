// The clock model: UTC as a piecewise-linear function of the raw clock (monotonic, never-adjusted µs):
//   UTC(R) = U0 + (R - R0) * (1 + freq)                         for R <= R0
//   UTC(R) = U0 + (R - R0) * (1 + freq + slew)                  for R0 < R <= slew_end
//   UTC(R) = U0 + (slew_end - R0) * (1 + freq + slew) + (R - slew_end) * (1 + freq)   after that
// |freq + slew| < 1 keeps it strictly increasing; explicit steps bump `generation` so consumers can re-anchor.
#pragma once

#include <cmath>
#include <cstdint>

#include "units.h"

namespace esphome::ntp::core {

struct ModelSnapshot {
  int64_t raw0{0};         // R0, raw µs
  int64_t utc0{0};         // U0, µs since the Unix epoch (integer part)
  double utc0_frac{0.0};   // U0's fractional µs, [0, 1)
  double freq{0.0};        // rate error, dimensionless
  double slew{0.0};        // temporary extra rate until slew_end
  int64_t slew_end{0};     // raw µs
  double err0_us{0.0};     // estimated error at raw0 (root distance of the last update)
  double err_rate{0.0};    // error growth per µs without updates (skew + wander allowance)
  uint32_t generation{0};  // +1 on every step
  uint32_t valid{0};       // 0 until the first step/update set the time (then the initial guess is a pivot)

  // (UTC(raw) - ref_utc) in µs, without losing sub-µs precision to the large absolute values.
  double utc_minus(int64_t raw, UtcUs ref_utc) const {
    return double(this->utc0 - ref_utc.us) + this->utc0_frac + this->delta_(raw);
  }
  // Arguments and results are clamped to +-LIMIT_US (2^61 µs), so any int64 is safe.
  static constexpr int64_t LIMIT_US = int64_t(1) << 61;
  static int64_t clamp(int64_t v) { return v > LIMIT_US ? LIMIT_US : v < -LIMIT_US ? -LIMIT_US : v; }
  // UTC(raw) in whole µs (floor, so it stays monotonic).
  UtcUs raw_to_utc(int64_t raw) const {
    double d = this->utc0_frac + this->delta_(clamp(raw));
    return UtcUs{clamp(this->utc0 + to_int_(std::floor(d)))};
  }
  // The first raw µs at which UTC(raw) >= utc. Exact while float rounding stays within MAX_FIXUP µs (any time within
  // centuries of the anchor); beyond that, or for a model that doesn't increase, the nearest the arithmetic gives.
  static constexpr int MAX_FIXUP = 4;
  int64_t utc_to_raw(UtcUs utc_in) const {
    const int64_t utc = clamp(utc_in.us);
    double a = double(utc - this->utc0) - this->utc0_frac;
    double r;
    if (a <= 0.0) {
      r = double(this->raw0) + a / (1.0 + this->freq);
    } else {
      double k1 = 1.0 + this->freq + this->slew;
      double seg = this->slew_end > this->raw0 ? double(this->slew_end - this->raw0) * k1 : 0.0;
      if (a <= seg) {
        r = double(this->raw0) + a / k1;
      } else {
        r = double(this->slew_end > this->raw0 ? this->slew_end : this->raw0) + (a - seg) / (1.0 + this->freq);
      }
    }
    int64_t out = to_int_(std::ceil(r));
    // Float rounding can land one µs either side; fix it up against the forward map.
    for (int i = 0; i < MAX_FIXUP && this->raw_to_utc(out - 1).us >= utc; i++)
      out--;
    for (int i = 0; i < MAX_FIXUP && this->raw_to_utc(out).us < utc; i++)
      out++;
    return clamp(out);
  }
  // Phase correction not yet applied at raw (µs, signed): what the slew still has to add.
  double pending_slew_us(int64_t raw) const {
    if (raw >= this->slew_end)
      return 0.0;
    int64_t from = raw > this->raw0 ? raw : this->raw0;
    return double(this->slew_end - from) * this->slew;
  }
  // Estimated error bound at raw (µs): last update's distance + its growth since + the slew still pending.
  double error_us(int64_t raw) const {
    double age = raw > this->raw0 ? double(raw - this->raw0) : 0.0;
    return this->err0_us + this->err_rate * age + std::fabs(this->pending_slew_us(raw));
  }

 private:
  // double to int64 within +-LIMIT_US; NaN (a model with freq + slew = -1) becomes -LIMIT_US.
  static int64_t to_int_(double v) {
    if (!(v > -double(LIMIT_US)))
      return -LIMIT_US;
    return v < double(LIMIT_US) ? int64_t(v) : LIMIT_US;
  }
  double delta_(int64_t raw) const {
    int64_t dt = raw - this->raw0;
    if (dt <= 0)
      return double(dt) * (1.0 + this->freq);
    int64_t end = this->slew_end > this->raw0 ? this->slew_end : this->raw0;
    if (raw <= end)
      return double(dt) * (1.0 + this->freq + this->slew);
    return double(end - this->raw0) * (1.0 + this->freq + this->slew) + double(raw - end) * (1.0 + this->freq);
  }
};

// Writer-side operations on a snapshot (the discipline owns one and publishes copies).
class ClockModel {
 public:
  ClockModel() = default;
  // Before the first sync: UTC(raw) = guess_utc at raw, running at freq (e.g. a saved drift value).
  void init(int64_t raw, UtcUs guess_utc, double freq) {
    this->s_ = ModelSnapshot{};
    this->s_.raw0 = raw;
    this->s_.utc0 = guess_utc.us;
    this->s_.freq = freq;
    this->s_.slew_end = raw;
    this->s_.err0_us = 1e12;  // unknown
  }
  const ModelSnapshot &snapshot() const { return this->s_; }

  // Move the anchor to raw (not before the old one): the mapping from raw onward is unchanged and a pending slew
  // carries on; times before the new anchor map with the frequency alone.
  void reanchor(int64_t raw) {
    double u = this->s_.utc0_frac + this->delta_at_(raw);
    double whole = std::floor(u);
    double err = this->s_.error_us(raw) - std::fabs(this->s_.pending_slew_us(raw));
    this->s_.utc0 += int64_t(whole);
    this->s_.utc0_frac = u - whole;
    this->s_.raw0 = raw;
    if (this->s_.slew_end <= raw) {
      this->s_.slew = 0.0;
      this->s_.slew_end = raw;
    }
    this->s_.err0_us = err;
  }
  // Re-anchor at raw, drop any pending slew, then add offset_us at once (a step).
  void step(int64_t raw, double offset_us) {
    this->reanchor(raw);
    this->s_.slew = 0.0;
    this->s_.slew_end = raw;
    this->add_phase_(offset_us);
    this->s_.generation++;
    this->s_.valid = 1;
  }
  // Re-anchor at raw, drop any pending slew, then spread offset_us over duration_us of raw time.
  void slew(int64_t raw, double offset_us, double duration_us) {
    this->reanchor(raw);
    if (duration_us < 1.0 || offset_us == 0.0) {
      this->s_.slew = 0.0;
      this->s_.slew_end = raw;
      if (offset_us != 0.0)
        this->add_phase_(offset_us);
      return;
    }
    int64_t dur = int64_t(std::ceil(duration_us));
    this->s_.slew = offset_us / double(dur);
    this->s_.slew_end = raw + dur;
  }
  // Frequency change from the current anchor on (call reanchor first, or step/slew which do).
  void set_frequency(double freq) { this->s_.freq = freq; }
  void set_error(double err0_us, double err_rate) {
    this->s_.err0_us = err0_us;
    this->s_.err_rate = err_rate;
  }
  void set_valid(bool v) { this->s_.valid = v ? 1 : 0; }

 private:
  double delta_at_(int64_t raw) const { return this->s_.utc_minus(raw, UtcUs{this->s_.utc0}) - this->s_.utc0_frac; }
  void add_phase_(double offset_us) {
    double u = this->s_.utc0_frac + offset_us;
    double whole = std::floor(u);
    this->s_.utc0 += int64_t(whole);
    this->s_.utc0_frac = u - whole;
  }
  ModelSnapshot s_{};
};

}  // namespace esphome::ntp::core

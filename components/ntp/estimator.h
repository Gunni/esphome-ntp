// One source's statistics (SPEC 3): its samples' fit and what it says about the source at a given time, for NTP
// sources and reference clocks alike.
#pragma once

#include <cstdint>

#include "clock_model.h"
#include "core_config.h"
#include "regression.h"
#include "sample.h"
#include "units.h"

namespace esphome::ntp::core {

enum class SourceStatus : uint8_t {
  SOURCE_STATUS_BAD_STATS,
  SOURCE_STATUS_BAD_DISTANCE,
  SOURCE_STATUS_JITTERY,
  SOURCE_STATUS_UNREACHABLE,
  SOURCE_STATUS_OK
};

// The constants shared by a client's sources (SPEC 0.4 symbols), and what the loop test needs to know about this
// device (SPEC 2.3).
struct SourceContext {
  double local_precision_us{1.0};   // rho
  double max_distance_us{3e6};      // D_max
  double max_jitter_us{1e6};        // J_max
  double phi{15e-6};                // PHI
  double max_clock_error_ppm{1.0};  // omega
#if NTP_HAS_SERVED
  bool serving{false};
#endif
  // The discipline has a frequency estimate: filtered samples aren't provisional any more (SPEC 2.5 step 6).
  bool frequency_known{false};
#if NTP_HAS_SERVED
  static constexpr int MAX_LOCAL_REFIDS = 12;
  uint32_t local_refids[MAX_LOCAL_REFIDS]{};
  int local_refid_count{0};
  // What this device's server sends (SPEC 2.3, the second test): [0] from its last publish, [1] from the one
  // before (valid while that publish is recent); the reference time on the model as it is, or as it was before.
  struct OwnReply {
    bool valid{false};
    bool before_valid{false};
    uint8_t stratum{0};
    uint32_t reference_id{0};
    NtpTimestamp reference_ts{};
    NtpTimestamp reference_ts_before{};
    uint32_t root_delay{0};  // NTP short format
  };
  OwnReply own[2]{};
#endif
};

// A source at one time (SPEC 3.6), and whether it is selectable by SPEC 3.7 tests 1-3 (test 4, reachability, is
// a test of the reach register: the selection's).
struct SourceEstimate {
  bool usable{false};
  SourceStatus status{SourceStatus::SOURCE_STATUS_BAD_STATS};
  bool has_stats{false};    // test 1
  double offset_us{0.0};    // the fitted line against the model
  double centre_us{0.0};    // the selection interval's centre
  double distance_us{0.0};  // ... and half-width
  double freq_ppm{0.0};     // the slope
  bool freq_valid{false};
  double freq_sd_ppm{2000.0};  // sd_b
  double skew_ppm{2000.0};     // the frequency bound
  double offset_sd_us{4e6};    // sd_a
  double jitter_us{0.0};
  double delay_us{0.0};  // the latest sample's
  uint8_t stratum{16};
  uint32_t reference_id{0};
  double root_delay_us{0.0};  // the latest sample's (the server's)
  double root_dispersion_us{0.0};
  int64_t oldest_raw{0};  // of the fit window
  int64_t newest_raw{0};
  int64_t best_raw{0};             // the best sample (SPEC 3.6)
  double best_root_delay_us{0.0};  // its root delay and dispersion to the primary
  double best_root_dispersion_us{0.0};
};

class Estimator {
 public:
  using Regression = BasicRegression<64>;

  // W_cap and W_floor (SPEC 10: 0 or less means 64; W_floor 1 .. W_cap).
  void configure(int max_samples, int min_samples);
  void clear();
  // A new sample into the fit (SPEC 3.1-3.5): the root delay and dispersion are its totals to the primary;
  // prior_slope_ppm the model's frequency; provisional: SPEC 2.5 step 6.
  void add(const Sample &s, double root_delay_us, double root_dispersion_us, double prior_slope_ppm, double rho_us,
           bool provisional = false);
  // Everything stored moves by us (a leap second).
  void shift(double us);

  // y the statistics predict for raw before a new sample is added (SPEC 1.1): the line from 3 samples, else the
  // newest sample carried forward at the model's frequency, else the model itself.
  double predict_y(int64_t raw, const ModelSnapshot &model, int64_t epoch) const;
  // SPEC 2.4. omega_ppm: the wander allowance.
  bool is_spike(const Sample &s, double omega_ppm) const;
  // The offset of the sample with the asymmetry of the delay jitter removed (SPEC 3.3a), to compare with the fit.
  double adjusted_y(const Sample &s) const { return this->reg_.adjusted_y(s.y_us, s.delay_us); }
  // SPEC 3.7 test 1.
  bool has_stats() const;
  SourceEstimate estimate(int64_t now, const ModelSnapshot &model, int64_t epoch, const SourceContext &ctx) const;

  const Regression &regression() const { return this->reg_; }
  int size() const { return this->reg_.size(); }

 private:
  static constexpr int SPIKE_MIN_SAMPLES = 6;
  static constexpr double SPIKE_RATIO = 10.0;
  static constexpr int SETTLED_SAMPLES = 3;  // non-provisional samples that make the provisional ones go

  Regression reg_{};
  int min_samples_{6};
  Sample latest_{};  // the newest sample in the fit (its stratum, delay and the server's root values are reported)
  bool has_latest_{false};
};

}  // namespace esphome::ntp::core

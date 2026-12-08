// The clock discipline (SPEC 6.2-6.5, 6.8): steers the clock model with each combined estimate the selection accepts.
#pragma once

#include <cstdint>

#include "clock_model.h"
#include "selection.h"

namespace esphome::ntp::core {

struct DisciplineConfig {             // the first six fields, in this order, are initialised by position (gps_pps)
  double step_threshold_us{1e6};      // S_thr
  int step_limit{3};                  // S_lim (-1: always)
  double max_step_us{0.0};            // X (0: off)
  double max_slew_rate{1.0 / 12.0};   // R_slew
  double max_frequency{500e-6};       // F_max (dimensionless)
  double wander_ppm{1.0};             // omega for the error growth
  double max_freq_bound_ppm{1000.0};  // B_upd
  int unchecked_updates{1};           // X_start
  int ignored_corrections{2};         // X_ign (-1: without end)
  double correction_ratio{3.0};       // K_corr
};

enum class UpdateResult : uint8_t {
  UPDATE_RESULT_STEPPED,
  UPDATE_RESULT_SLEWED,
  UPDATE_RESULT_REFUSED_STEP,
  UPDATE_RESULT_REFUSED_STEP_RESTART
};

class Discipline {
 public:
  // SPEC 6.1: UTC = guess_utc at now, running at freq (dimensionless, clamped to +-F_max) +- freq_skew; the error
  // bound unknown, not valid.
  void init(const DisciplineConfig &cfg, int64_t now, UtcUs guess_utc, double freq, Ppm freq_skew);
  // SPEC 6.2 (the correction limit) to 6.5. *step_us: the step made, if one was.
  UpdateResult update(int64_t now, const Combined &c, double *step_us = nullptr);
  // A leap second (SPEC 6.6): the model steps by step_us at raw, which is not an update; a slew in progress goes on.
  void leap(int64_t raw, double step_us);

  const ModelSnapshot &model() const { return this->model_.snapshot(); }
  int updates() const { return this->updates_; }
  double freq_skew_ppm() const { return this->skew_ppm_; }
  double residual_freq() const { return this->residual_; }  // dimensionless
  double last_offset_us() const { return this->last_offset_us_; }
  double last_offset_sd_us() const { return this->last_offset_sd_us_; }
  double rms_offset_us() const;
  int64_t last_update_raw() const { return this->last_update_raw_; }
  int64_t update_interval_us() const { return this->update_interval_us_; }
  uint32_t frequency_refusals() const { return this->freq_refusals_; }

 private:
  static constexpr int RMS_WARMUP = 10;
  static constexpr double RMS_GAIN = 0.1;

  bool refuse_correction_(double theta_us);
  void update_frequency_(const Combined &c, double dt_s);
  bool step_allowed_() const;
  void slew_(int64_t now, const Combined &c, double dt_s);
  void note_slewed_offset_(double theta_us);

  DisciplineConfig cfg_{};
  ClockModel model_{};
  double freq_{0.0};      // f, dimensionless
  double skew_ppm_{1e6};  // s
  double residual_{0.0};
  int updates_{0};
  int refusals_{0};  // corrections over X since the (re)start
  uint32_t freq_refusals_{0};
  int64_t last_update_raw_{0};
  int64_t update_interval_us_{0};
  double last_offset_us_{0.0};
  double last_offset_sd_us_{0.0};
  double mean_sq_offset_{0.0};
  int slewed_{0};
};

}  // namespace esphome::ntp::core

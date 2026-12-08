#include "discipline.h"

#include <cmath>

#include "reset.h"

namespace esphome::ntp::core {

void Discipline::init(const DisciplineConfig &cfg, int64_t now, UtcUs guess_utc, double freq, Ppm freq_skew) {
  reset_in_place(this);
  this->cfg_ = cfg;
  // A start frequency beyond F_max (saved under a larger max_frequency) starts at F_max: from beyond it, an update
  // near it would be refused (6.3) and the frequency could never come back.
  freq = std::fmax(-cfg.max_frequency, std::fmin(freq, cfg.max_frequency));
  this->model_.init(now, guess_utc, freq);
  this->freq_ = freq;
  this->skew_ppm_ = freq_skew.ppm;
}

UpdateResult Discipline::update(int64_t now, const Combined &c, double *step_us) {
  const double theta = c.offset_us;
  if (this->cfg_.max_step_us > 0.0 && this->refuse_correction_(theta)) {
    // Over X X_ign times: the device's clock is the one that is wrong; start over as after a restart.
    if (this->cfg_.ignored_corrections >= 0 && this->refusals_ > this->cfg_.ignored_corrections) {
      this->updates_ = 0;
      this->refusals_ = 0;
      return UpdateResult::UPDATE_RESULT_REFUSED_STEP_RESTART;
    }
    return UpdateResult::UPDATE_RESULT_REFUSED_STEP;
  }
  const double dt_s = this->updates_ > 0 ? double(now - this->last_update_raw_) * 1e-6 : 0.0;
  this->update_frequency_(c, dt_s);

  const bool valid = this->model_.snapshot().valid != 0;
  UpdateResult result;
  if (this->step_allowed_() && (!valid || std::fabs(theta) > this->cfg_.step_threshold_us)) {
    this->model_.step(now, theta);
    if (step_us != nullptr)
      *step_us = theta;
    result = UpdateResult::UPDATE_RESULT_STEPPED;
  } else {
    this->slew_(now, c, dt_s);
    this->note_slewed_offset_(theta);
    result = UpdateResult::UPDATE_RESULT_SLEWED;
  }
  this->model_.set_frequency(this->freq_);
  this->model_.set_valid(true);
  // SPEC 6.5: grows at the measured bound plus the residual plus the wander allowance, tighter than RFC 5905's fixed
  // PHI and still covering the oscillator.
  const double rate_ppm = this->skew_ppm_ + std::fabs(this->residual_) * 1e6 + this->cfg_.wander_ppm;
  this->model_.set_error(c.distance_us, rate_ppm * 1e-6);
  if (this->updates_ > 0)
    this->update_interval_us_ = now - this->last_update_raw_;
  this->updates_++;
  this->last_update_raw_ = now;
  this->last_offset_us_ = theta;
  this->last_offset_sd_us_ = c.offset_sd_us;
  return result;
}

void Discipline::leap(int64_t raw, double step_us) {
  const ModelSnapshot &m = this->model_.snapshot();
  const double pending = m.pending_slew_us(raw);
  const double remaining_us = double(m.slew_end - raw);
  this->model_.step(raw, step_us);
  if (pending != 0.0 && remaining_us > 0.0)
    this->model_.slew(raw, pending, remaining_us);
}

double Discipline::rms_offset_us() const { return std::sqrt(this->mean_sq_offset_); }

// SPEC 6.2 step 3: the first X_start updates aren't checked, so that a large initial offset can be corrected.
bool Discipline::refuse_correction_(double theta_us) {
  if (this->updates_ < this->cfg_.unchecked_updates || std::fabs(theta_us) <= this->cfg_.max_step_us)
    return false;
  this->refusals_++;
  return true;
}

// SPEC 6.3: a scalar Kalman update of the frequency, the measurement's spread from the prior widening the bound.
void Discipline::update_frequency_(const Combined &c, double dt_s) {
  this->residual_ = 0.0;
  if (!c.freq_valid || c.skew_ppm > this->cfg_.max_freq_bound_ppm)
    return;                                                     // no frequency information
  const double wander = this->cfg_.wander_ppm * dt_s / 1000.0;  // omega per 1000 s
  const double sp2 = this->skew_ppm_ * this->skew_ppm_ + wander * wander;
  const double sm2 = c.skew_ppm * c.skew_ppm;
  const double g = sp2 / (sp2 + sm2);
  const double diff_ppm = (c.freq - this->freq_) * 1e6;
  const double f = this->freq_ + g * (c.freq - this->freq_);
  const double s2 = sp2 * sm2 / (sp2 + sm2) + g * (1.0 - g) * diff_ppm * diff_ppm;
  if (std::fabs(f) > this->cfg_.max_frequency) {
    this->freq_refusals_++;
    this->residual_ = c.freq - this->freq_;
    return;
  }
  this->freq_ = f;
  this->skew_ppm_ = std::sqrt(s2);
  this->residual_ = c.freq - f;
}

bool Discipline::step_allowed_() const {
  return this->model_.snapshot().valid == 0 || this->cfg_.step_limit < 0 || this->updates_ < this->cfg_.step_limit;
}

// SPEC 6.4: an offset known to within its sd is corrected over a time proportional to that uncertainty and to how
// often updates come, so that noise is averaged out; a large, certain one as fast as the slew limit allows.
void Discipline::slew_(int64_t now, const Combined &c, double dt_s) {
  const double theta = c.offset_us;
  const double mag = std::fabs(theta);
  if (mag < 1e-3) {
    this->model_.slew(now, theta, 0.0);  // under 1 ns: at once
    return;
  }
  double t_s = 1.0;
  const double by_sd = this->cfg_.correction_ratio * (c.offset_sd_us / 2.0) * dt_s / mag;
  const double by_rate = mag * 1e-6 / this->cfg_.max_slew_rate;
  t_s = by_sd > t_s ? by_sd : t_s;
  t_s = by_rate > t_s ? by_rate : t_s;
  this->model_.slew(now, theta, t_s * 1e6);
}

void Discipline::note_slewed_offset_(double theta_us) {
  // Steps are set-up, not tracking error: only slewed updates count.
  const double sq = theta_us * theta_us;
  this->slewed_++;
  if (this->slewed_ <= RMS_WARMUP) {
    this->mean_sq_offset_ += (sq - this->mean_sq_offset_) / double(this->slewed_);
  } else {
    this->mean_sq_offset_ += RMS_GAIN * (sq - this->mean_sq_offset_);
  }
}

}  // namespace esphome::ntp::core

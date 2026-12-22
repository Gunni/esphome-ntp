#include "pps_clock.h"

#include <cmath>

namespace esphome::gps_pps::core {

const char *pps_state_str(PpsState s) {
  switch (s) {
    case PpsState::PPS_STATE_NO_FIX:
      return "no fix";
    case PpsState::PPS_STATE_NO_PPS:
      return "no pps";
    case PpsState::PPS_STATE_LOCKING:
      return "locking";
    case PpsState::PPS_STATE_LOCKED:
      return "locked";
    case PpsState::PPS_STATE_HOLDOVER:
      return "holdover";
  }
  return "?";
}

void PpsClock::init(const PpsClockConfig &cfg, int64_t raw_now, ntpc::UtcUs guess_utc, double freq,
                    ntpc::Ppm freq_skew) {
  this->cfg_ = cfg;
  this->labeler_.init(cfg.labeler);
  this->regression_.clear();
  this->discipline_.init(cfg.discipline, raw_now, guess_utc, freq, freq_skew);
  this->published_.store(this->discipline_.model());
  this->state_ = PpsState::PPS_STATE_NO_FIX;
  this->epoch_set_ = false;
  this->label_generation_ = 0;
  this->model_generation_ = 0;
  this->have_trusted_ = false;
  this->synced_once_ = false;
  this->outlier_streak_ = 0;
  this->last_offset_us_ = 0.0;
  this->trusted_pulses_ = this->outliers_ = this->steps_ = 0;
  this->pending_count_ = 0;
}

inline void PpsClock::queue_for_client_(int64_t raw, ntpc::UtcUs utc, uint32_t generation) {
  // For the ntp client (take_samples()); when it doesn't take them, the oldest goes.
  if (this->pending_count_ == PENDING_CAPACITY) {
    for (int i = 1; i < PENDING_CAPACITY; i++)
      this->pending_[i - 1] = this->pending_[i];
    this->pending_count_--;
  }
  this->pending_[this->pending_count_++] = ntpc::RefclockSample{raw, utc, this->cfg_.capture_precision_us, generation};
}

inline bool PpsClock::outlier_(int64_t raw, double y) {
  if (this->regression_.fitted() && this->regression_.size() >= 4) {
    double resid = y - this->regression_.predict(raw);
    double thr = this->cfg_.outlier_sigmas * this->regression_.sd_us();
    if (thr < this->cfg_.outlier_us)
      thr = this->cfg_.outlier_us;
    if (std::fabs(resid) > thr) {
      this->outliers_++;
      if (++this->outlier_streak_ < 3)
        return true;
      // Three in a row: not noise, the reference (or our raw clock's relation to it) moved. Start over.
      this->regression_.clear();
    }
  }
  this->outlier_streak_ = 0;
  return false;
}

inline void PpsClock::update_model_(int64_t raw, ntpc::UtcUs utc, double y) {
  const ntpc::ModelSnapshot &m = this->discipline_.model();
  const double prec = this->cfg_.capture_precision_us;

  // GPS - model at this edge, before the update (what a "last offset" sensor shows).
  this->last_offset_us_ = -m.utc_minus(raw, utc);

  this->regression_.add(raw, y, prec);
  this->regression_.expire(raw - int64_t(this->regression_.MAX + 4) * 1000000);
  // No runs test (it keeps all MAX): over a window of MAX pulses, one a second, the crystal doesn't wander
  // measurably, and the test's 5 % false alarms, at one fit a second, would only keep the window short.
  this->regression_.fit(m.freq * 1e6, prec, this->regression_.MAX);

  ntpc::Combined c;
  c.ok = true;
  c.offset_us = this->regression_.predict(raw) - m.utc_minus(raw, ntpc::UtcUs{raw + this->epoch_});
  c.freq = this->regression_.slope_ppm() * 1e-6;
  c.freq_valid = this->regression_.slope_valid();
  c.freq_sd_ppm = this->regression_.freq_sd_ppm();
  c.skew_ppm = this->regression_.skew_ppm();
  c.distance_us = prec + this->regression_.sd_us();
  c.selected = 0;
  c.used = 1;
  if (this->discipline_.update(raw, c) == ntpc::UpdateResult::UPDATE_RESULT_STEPPED)
    this->steps_++;
  this->published_.store(this->discipline_.model());
  this->model_generation_ = this->label_generation_;

  this->trusted_pulses_++;
  this->have_trusted_ = true;
  this->last_trusted_raw_ = raw;
}

inline void PpsClock::update_lock_state_(int64_t raw) {
  const bool good = this->regression_.size() >= this->cfg_.lock_samples && this->regression_.slope_valid() &&
                    this->regression_.sd_us() <= this->cfg_.lock_max_jitter_us &&
                    std::fabs(this->last_offset_us_) <= this->cfg_.lock_max_offset_us;
  if (this->state_ == PpsState::PPS_STATE_LOCKED) {
    if (this->regression_.sd_us() > 3.0 * this->cfg_.lock_max_jitter_us)
      this->set_state_(PpsState::PPS_STATE_LOCKING, raw);
  } else if (good) {
    this->set_state_(PpsState::PPS_STATE_LOCKED, raw);
  } else if (this->state_ != PpsState::PPS_STATE_HOLDOVER) {
    this->set_state_(PpsState::PPS_STATE_LOCKING, raw);
  }
  // HOLDOVER and not good yet: stays in holdover (the old model is still within its bound) until locked.
}

PulseResult PpsClock::on_pulse(int64_t raw) {
  PulseResult r = this->labeler_.on_pulse(raw);
  if (r.label_generation != this->label_generation_) {
    this->label_generation_ = r.label_generation;
    this->regression_.clear();
    this->outlier_streak_ = 0;
    this->pending_count_ = 0;  // edges named by the old count
  }
  if (r.status == PulseStatus::PULSE_STATUS_FIRST && !r.trusted)
    this->outlier_streak_ = 0;
  if (!r.trusted || r.status == PulseStatus::PULSE_STATUS_GLITCH)
    return r;

  const ntpc::UtcUs utc{r.utc_s * 1000000};
  this->queue_for_client_(raw, utc, r.label_generation);
  if (!this->epoch_set_) {
    this->epoch_ = utc.us - raw;
    this->epoch_set_ = true;
  }
  const double y = double(utc.us - raw - this->epoch_);
  if (this->outlier_(raw, y))
    return r;
  this->update_model_(raw, utc, y);
  this->update_lock_state_(raw);
  return r;
}

PpsState PpsClock::base_state_(int64_t raw_now) const {
  if (!this->labeler_.has_fix(raw_now))
    return PpsState::PPS_STATE_NO_FIX;
  if (!this->pps_fresh_(raw_now))
    return PpsState::PPS_STATE_NO_PPS;
  return PpsState::PPS_STATE_LOCKING;
}

void PpsClock::set_state_(PpsState s, int64_t raw) {
  if (s == PpsState::PPS_STATE_HOLDOVER && this->state_ != PpsState::PPS_STATE_HOLDOVER)
    this->holdover_since_ = raw;
  this->state_ = s;
}

void PpsClock::tick(int64_t raw_now) {
  switch (this->state_) {
    case PpsState::PPS_STATE_LOCKED:
      if (!this->pps_fresh_(raw_now))
        this->set_state_(PpsState::PPS_STATE_HOLDOVER, this->last_trusted_raw_);
      break;
    case PpsState::PPS_STATE_HOLDOVER:
      if (raw_now - this->holdover_since_ > this->cfg_.holdover_us ||
          this->discipline_.model().error_us(raw_now) > this->cfg_.holdover_max_error_us)
        this->set_state_(this->base_state_(raw_now), raw_now);
      break;
    default:
      this->set_state_(this->base_state_(raw_now), raw_now);
      break;
  }
  if (this->synced())
    this->synced_once_ = true;
}

PpsStatus PpsClock::status(int64_t raw_now) const {
  PpsStatus s;
  s.state = this->state_;
  s.synced = this->synced();
  s.fix = this->labeler_.has_fix(raw_now);
  s.pps_ok = this->pps_fresh_(raw_now);
  s.satellites = this->labeler_.satellites();
  s.last_offset_us = this->last_offset_us_;
  s.jitter_us = this->regression_.fitted() ? this->regression_.sd_us() : 0.0;
  const ntpc::ModelSnapshot &m = this->discipline_.model();
  s.freq_correction_ppm = m.freq * 1e6;
  s.skew_ppm = this->discipline_.freq_skew_ppm();
  s.error_us = m.valid ? m.error_us(raw_now) : 1e12;
  s.fit_samples = this->regression_.size();
  s.trusted_pulses = this->trusted_pulses_;
  s.outliers = this->outliers_;
  s.steps = this->steps_;
  s.last_pulse_raw = this->labeler_.last_pulse_raw();
  return s;
}

int PpsClock::take_samples(int64_t raw_now, ntpc::RefclockSample *out, int max) {
  if (this->labeler_.disputed()) {
    this->pending_count_ = 0;
    return 0;
  }
  int n = 0;
  while (n < max && n < this->pending_count_ && raw_now - this->pending_[n].raw >= this->cfg_.labeler.nmea_window_us) {
    out[n] = this->pending_[n];
    n++;
  }
  for (int i = n; i < this->pending_count_; i++)
    this->pending_[i - n] = this->pending_[i];
  this->pending_count_ -= n;
  return n;
}

}  // namespace esphome::gps_pps::core

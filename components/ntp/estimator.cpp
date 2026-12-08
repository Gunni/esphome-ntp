#include "estimator.h"

#include <cmath>

namespace esphome::ntp::core {

namespace {
// The model's y at raw (SPEC 0.3): the value a sample with zero offset would have.
double model_y(const ModelSnapshot &m, int64_t raw, int64_t epoch) { return m.utc_minus(raw, UtcUs{raw + epoch}); }
}  // namespace

void Estimator::configure(int max_samples, int min_samples) {
  const int cap = max_samples <= 0 ? Regression::MAX : max_samples;
  this->reg_.set_capacity(cap);
  const int c = this->reg_.capacity();
  this->min_samples_ = min_samples < 1 ? 1 : min_samples > c ? c : min_samples;
}

void Estimator::clear() {
  this->reg_.clear();
  this->has_latest_ = false;
}

void Estimator::add(const Sample &s, double root_delay_us, double root_dispersion_us, double prior_slope_ppm,
                    double rho_us, bool provisional) {
  const double distance = s.dispersion_us + s.delay_us / 2.0;
  this->reg_.add(s.raw, s.y_us, distance, s.delay_us, root_delay_us, root_dispersion_us, provisional);
  // SPEC 2.5 step 6: samples detrended before there was a frequency estimate made the first fits possible; once
  // enough later ones are in, they go.
  if (this->reg_.provisional_count() > 0 && this->reg_.settled_count() >= SETTLED_SAMPLES)
    this->reg_.remove_provisional();
  this->reg_.fit(prior_slope_ppm, rho_us, this->min_samples_);
  this->latest_ = s;
  this->has_latest_ = true;
}

void Estimator::shift(double us) {
  this->reg_.shift(us);
  this->latest_.y_us += us;
}

double Estimator::predict_y(int64_t raw, const ModelSnapshot &model, int64_t epoch) const {
  const int n = this->reg_.size();
  if (n >= 3 && this->reg_.fitted())
    return this->reg_.predict(raw);
  if (n >= 1)
    return this->reg_.newest_y() + model.freq * double(raw - this->reg_.newest_raw());
  return model_y(model, raw, epoch);
}

bool Estimator::is_spike(const Sample &s, double omega_ppm) const {
  if (this->reg_.size() < SPIKE_MIN_SAMPLES || !this->reg_.fitted())
    return false;
  // Half the extra delay is the most offset error it can cause (RFC 5905 8).
  const double excess = (s.delay_us - this->reg_.min_delay_us()) / 2.0;
  const double age_s = double(s.raw - this->reg_.newest_raw()) * 1e-6;
  const double allow = SPIKE_RATIO * this->reg_.sd_us() + age_s * (this->reg_.skew_ppm() + omega_ppm);
  if (excess <= allow)
    return false;
  // Moved by more than the extra delay explains: the path or the server changed, and that must show.
  return !(std::fabs(s.y_us - this->reg_.predict(s.raw)) - excess > allow);
}

bool Estimator::has_stats() const {
  const int n = this->reg_.size(), cap = this->reg_.capacity();
  const bool enough = n >= 3 || (cap <= 2 && n == cap);
  return enough && this->has_latest_ && this->latest_.stratum < 16;
}

SourceEstimate Estimator::estimate(int64_t now, const ModelSnapshot &model, int64_t epoch,
                                   const SourceContext &ctx) const {
  SourceEstimate e;
  const Regression &r = this->reg_;
  if (this->has_latest_) {
    e.delay_us = this->latest_.delay_us;
    e.stratum = this->latest_.stratum;
    e.reference_id = this->latest_.reference_id;
    e.root_delay_us = this->latest_.root_delay_us;
    e.root_dispersion_us = this->latest_.root_dispersion_us;
  }
  e.has_stats = this->has_stats();
  if (r.size() == 0 || !r.fitted()) {
    e.status = SourceStatus::SOURCE_STATUS_BAD_STATS;
    return e;
  }
  const double my = model_y(model, now, epoch);
  const Regression::Best &best = r.best();
  e.offset_us = r.predict(now) - my;
  e.freq_ppm = r.slope_ppm();
  e.freq_valid = r.slope_valid();
  e.freq_sd_ppm = r.freq_sd_ppm();
  e.skew_ppm = r.skew_ppm();
  e.offset_sd_us = r.offset_sd_us();
  e.jitter_us = r.size() < 3 ? ctx.max_jitter_us : r.sd_us();
  e.oldest_raw = r.oldest_raw();
  e.newest_raw = r.newest_raw();
  e.best_raw = best.raw;
  e.best_root_delay_us = best.root_delay_us;
  e.best_root_dispersion_us = best.root_dispersion_us;
  // The best sample carried forward with the slope, and its bound grown at the skew.
  e.centre_us = best.y_us + e.freq_ppm * double(now - best.raw) * 1e-6 - my;
  const double age_best_s = std::fabs(double(now - best.raw)) * 1e-6;
  // A source silent for longer than its window spans grows by the wander allowance too.
  const double silent = double(now - r.newest_raw()), span = double(r.newest_raw() - r.oldest_raw());
  const double stale = silent > span ? ctx.max_clock_error_ppm * (silent - span) * 1e-6 : 0.0;
  e.distance_us = best.root_distance_us + e.skew_ppm * age_best_s + stale;

  if (!e.has_stats) {
    e.status = SourceStatus::SOURCE_STATUS_BAD_STATS;
  } else if (!(e.distance_us <= ctx.max_distance_us) || !(e.centre_us - e.distance_us <= e.centre_us + e.distance_us)) {
    e.status = SourceStatus::SOURCE_STATUS_BAD_DISTANCE;
  } else if (!(e.jitter_us <= ctx.max_jitter_us)) {
    e.status = SourceStatus::SOURCE_STATUS_JITTERY;
  } else {
    e.status = SourceStatus::SOURCE_STATUS_OK;
    e.usable = true;
  }
  return e;
}

}  // namespace esphome::ntp::core

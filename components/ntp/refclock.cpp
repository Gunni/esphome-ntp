#include "refclock.h"

#include "reset.h"

namespace esphome::ntp::core {

void RefclockSource::start(Refclock *clock, const RefclockConfig &cfg, int64_t now) {
  reset_in_place(this);
  this->clock_ = clock;
  this->cfg_ = cfg;
  // SPEC 10: poll 0 .. 10, filter 1 .. 64.
  if (this->cfg_.poll < 0)
    this->cfg_.poll = 0;
  if (this->cfg_.poll > 10)
    this->cfg_.poll = 10;
  this->filter_.set_capacity(this->cfg_.filter);
  this->stats_.configure(0, REFCLOCK_MIN_SAMPLES);
  this->next_poll_ = now;  // the first poll at once
}

RefclockSource::TickResult RefclockSource::tick(int64_t now, const ModelSnapshot &model, int64_t &epoch,
                                                bool &epoch_set, double rho_us, bool frequency_known) {
  TickResult r;
  if (this->clock_ == nullptr)
    return r;
  RefclockSample batch[TAKE_BATCH];
  for (;;) {
    const int n = this->clock_->take_samples(now, batch, TAKE_BATCH);
    for (int k = 0; k < n; k++)
      this->take_(batch[k], now, epoch, epoch_set, rho_us, &r);
    if (n < TAKE_BATCH)
      break;
  }
  if (now >= this->next_poll_) {
    this->next_poll_ += this->poll_interval_us_();
    if (this->next_poll_ <= now)  // a tick came late: no catching up
      this->next_poll_ = now + this->poll_interval_us_();
    this->poll_(model, rho_us, !frequency_known, &r);
  }
  return r;
}

void RefclockSource::take_(const RefclockSample &rs, int64_t now, int64_t &epoch, bool &epoch_set, double rho_us,
                           TickResult *r) {
  this->samples_++;
  if (this->have_generation_ && rs.generation != this->generation_) {
    // The clock's time scale jumped: nothing learned from it so far holds.
    this->filter_.clear();
    this->stats_.clear();
  }
  this->have_generation_ = true;
  this->generation_ = rs.generation;
  const int64_t two_polls = 2 * this->poll_interval_us_();
  const int64_t max_age = two_polls > MIN_SAMPLE_AGE_LIMIT_US ? two_polls : MIN_SAMPLE_AGE_LIMIT_US;
  if (rs.raw > now || now - rs.raw > max_age) {
    this->dropped_++;
    return;
  }
  if (!epoch_set) {
    epoch = rs.utc.us - rs.raw;
    epoch_set = true;
  }
  Sample s;
  s.raw = rs.raw;
  s.y_us = double(rs.utc.us - rs.raw - epoch);
  s.dispersion_us = rs.dispersion_us > rho_us ? rs.dispersion_us : rho_us;
  s.stratum = this->cfg_.stratum;
  s.reference_id = this->cfg_.reference_id;
  if (!this->filter_.add(s)) {
    this->dropped_++;  // out of order
    return;
  }
  r->got_sample = true;
}

void RefclockSource::poll_(const ModelSnapshot &model, double rho_us, bool provisional, TickResult *r) {
  const int n = this->filter_.size();
  this->reach_ = uint8_t((this->reach_ << 1) | (n > 0 ? 1 : 0));
  this->size_ = this->size_ < 8 ? this->size_ + 1 : 8;
  this->unreach_run_ = this->reach_ == 0 ? this->unreach_run_ + 1 : 0;
  if (n == 0) {
    // On every empty poll while the register is empty, not only when it runs empty (as Source's does): one more
    // selection pass per poll while the clock is gone, without a new sample to take.
    r->ran_empty = this->reach_ == 0;
    return;
  }
  Sample s = trimmed_mean_sample(this->filter_.samples(), n, model.freq, rho_us);
  this->filter_.clear();
  s.stratum = this->cfg_.stratum;
  s.reference_id = this->cfg_.reference_id;
  // No delay, no root delay; the root dispersion (to itself, the primary) is its dispersion.
  this->stats_.add(s, 0.0, s.root_dispersion_us, model.freq * 1e6, rho_us, provisional);
  this->last_filtered_ = s;
  this->has_filtered_ = true;
  r->new_sample = true;
}

void RefclockSource::shift(double us) {
  this->filter_.shift(us);
  this->stats_.shift(us);
  this->last_filtered_.y_us += us;
}

}  // namespace esphome::ntp::core

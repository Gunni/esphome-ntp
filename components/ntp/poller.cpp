#include "poller.h"

#include <cmath>

#include "reset.h"

namespace esphome::ntp::core {

void Poller::start(const PollConfig &cfg, int64_t now) {
  const bool online = this->online_;
  reset_in_place(this);
  this->online_ = online;
  this->cfg_ = cfg;
  this->level_ = cfg.min_poll;
  this->next_ = now;
  this->burst_ = cfg.burst;
}

int8_t Poller::poll() const {
  const int p = int(std::floor(this->level_));
  return int8_t(p < this->cfg_.max_poll ? p : this->cfg_.max_poll);
}

bool Poller::adjust(double a) {
  const int8_t before = this->poll();
  double l = this->level_ + a;
  const double lo = this->cfg_.min_poll, hi = double(this->cfg_.max_poll) + 1.0;
  // One step of headroom above P_hi, so that one small step down there doesn't lower the exponent at once.
  this->level_ = l < lo ? lo : l > hi ? hi : l;
  return this->poll() != before;
}

int64_t Poller::interval_us_() const {
  if (this->burst_)
    return BURST_SPACING_US;
  return int64_t(1000000) << this->poll();
}

// Only ever longer (RFC 8633 3.6: devices started together must not poll in lock-step), by up to 2 %.
int64_t Poller::randomised_(int64_t interval_us, RandomSource &rng) const {
  return interval_us + int64_t(double(interval_us) * 0.02 * rng.next_unit());
}

bool Poller::on_send(int64_t t1, RandomSource &rng) {
  const bool missed = this->outstanding_;
  if (missed)
    this->adjust(MISSED);
  // RFC 5905 9.2: a 0 enters for this request; a valid reply sets it.
  this->reach_ = uint8_t(this->reach_ << 1);
  this->size_ = this->size_ < 8 ? this->size_ + 1 : 8;
  this->unreach_run_ = this->reach_ == 0 ? this->unreach_run_ + 1 : 0;
  if (this->burst_ && ++this->burst_sent_ >= BURST_REQUESTS)
    this->burst_ = false;  // the 8th request: the next one at the normal interval
  this->outstanding_ = true;
  this->last_send_ = t1;
  this->next_ = t1 + this->randomised_(this->interval_us_(), rng);
  return missed;
}

void Poller::on_reply(bool reachable) {
  this->outstanding_ = false;
  if (reachable) {
    this->reach_ |= 1;
    this->unreach_run_ = 0;
  }
}

bool Poller::on_good_sample() {
  if (!this->burst_ || ++this->burst_good_ < BURST_GOOD)
    return false;
  this->burst_ = false;
  return true;
}

void Poller::reschedule_after_reply(bool p_changed, bool burst_ended, RandomSource &rng) {
  if (this->burst_ || !(p_changed || burst_ended))
    return;  // within a burst the burst spacing stays
  // The interval counts from the request, not from the reply.
  this->next_ = this->last_send_ + this->randomised_(this->interval_us_(), rng);
}

void Poller::on_rate(int64_t now, RandomSource &rng) {
  // Pushed back once by 4 further intervals of 2^P, from the reply (a deliberate deviation, docs/standards.md:
  // RFC 5905 7.4 says to reduce the rate); a persistent cut would leave a recovered server under-used.
  const int64_t extra = 4 * (int64_t(1000000) << this->poll());
  this->next_ = now + this->randomised_(this->interval_us_() + extra, rng);
  if (this->burst_)
    this->burst_good_ = BURST_GOOD - 1;  // no good samples left to wait for: the next one ends it
}

void Poller::set_online(bool online, int64_t now) {
  if (online == this->online_)
    return;
  this->online_ = online;
  if (online) {
    this->restart(now);
    return;
  }
  this->reach_ = 0;
  this->unreach_run_ = 1;
  this->size_ = 1;
  this->outstanding_ = false;
  this->burst_ = false;
}

void Poller::restart(int64_t now) {
  this->next_ = now;
  this->begin_burst_();
}

void Poller::begin_burst_() {
  this->burst_ = this->cfg_.burst;
  this->burst_good_ = 0;
  this->burst_sent_ = 0;
}

}  // namespace esphome::ntp::core

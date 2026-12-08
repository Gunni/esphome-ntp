// When an NTP source is polled (SPEC 1): its poll level and exponent, the schedule with its randomisation, the start-up
// burst, the reach register, and being online.
#pragma once

#include <cstdint>

#include "random_source.h"

namespace esphome::ntp::core {

struct PollConfig {
  int8_t min_poll{4};  // P_lo
  int8_t max_poll{6};  // P_hi
  bool burst{true};
};

class Poller {
 public:
  static constexpr double MISSED = 1.0 / 4.0;
  static constexpr double NO_SAMPLE = 1.0 / 8.0;
  static constexpr double SPIKE = 1.0 / 32.0;

  // Due at once, at the lowest level, with a burst when configured.
  void start(const PollConfig &cfg, int64_t now);

  int8_t poll() const;  // P, the exponent a request carries and is scheduled by
  double level() const { return this->level_; }
  bool online() const { return this->online_; }
  bool due(int64_t now) const { return this->online_ && now >= this->next_; }
  int64_t next_poll() const { return this->next_; }
  bool in_burst() const { return this->burst_; }

  // SPEC 1.1: adds a to the level; true when P changed.
  bool adjust(double a);

  // A request goes out at t1 (SPEC 1.2-1.4). True when the previous one was still unanswered: it is counted missed
  // here (its level adjustment included).
  bool on_send(int64_t t1, RandomSource &rng);
  // A reply consumed the outstanding request; reachable: it sets the reach bit (SPEC 2.1).
  void on_reply(bool reachable);
  // A good sample (SPEC 1.3); true when it ended the burst.
  bool on_good_sample();
  // After a valid reply (SPEC 1.2): re-scheduled from the last request when P changed or the burst ended.
  void reschedule_after_reply(bool p_changed, bool burst_ended, RandomSource &rng);
  // A KoD RATE received at now (SPEC 1.8).
  void on_rate(int64_t now, RandomSource &rng);
  // The outstanding request is given up (a leap second, going offline).
  void abandon() { this->outstanding_ = false; }

  // SPEC 1.5: offline clears the reach history; online again: due now, with a burst.
  void set_online(bool online, int64_t now);
  // Due now, with a burst (resuming after a pause).
  void restart(int64_t now);

  bool outstanding() const { return this->outstanding_; }
  uint8_t reach() const { return this->reach_; }
  // Without the bit of the request still awaiting its reply.
  uint8_t reach_known() const { return this->outstanding_ ? uint8_t(this->reach_ >> 1) : this->reach_; }
  int reach_size() const { return this->size_; }
  uint32_t unreach_run() const { return this->unreach_run_; }

 private:
  static constexpr int BURST_GOOD = 4;
  static constexpr int BURST_REQUESTS = 8;
  static constexpr int64_t BURST_SPACING_US = 2000000;

  int64_t interval_us_() const;
  int64_t randomised_(int64_t interval_us, RandomSource &rng) const;
  void begin_burst_();

  PollConfig cfg_{};
  double level_{4.0};
  int64_t next_{0};
  int64_t last_send_{0};
  bool online_{true};
  bool outstanding_{false};
  bool burst_{false};
  int burst_good_{0};
  int burst_sent_{0};
  uint8_t reach_{0};
  int size_{0};
  uint32_t unreach_run_{0};
};

}  // namespace esphome::ntp::core

// A reference clock (a GPS's PPS) as a source of the client beside the servers (SPEC 4), and the interface its
// driver implements.
#pragma once

#include <cstdint>

#include "clock_model.h"
#include "estimator.h"
#include "sample.h"
#include "sample_filter.h"
#include "selection.h"

namespace esphome::ntp::core {

struct RefclockConfig {
  bool prefer{false};
  bool trust{false};
  bool require{false};
  bool noselect{false};
  uint32_t reference_id{0};
  uint8_t stratum{0};
  int8_t poll{4};
  int filter{64};  // SampleFilter::MAX_SAMPLES

  uint8_t select_options() const {
    return uint8_t((this->noselect ? SELECT_OPTION_NOSELECT : 0) | (this->prefer ? SELECT_OPTION_PREFER : 0) |
                   (this->trust ? SELECT_OPTION_TRUST : 0) | (this->require ? SELECT_OPTION_REQUIRE : 0));
  }
};

struct RefclockSample {
  int64_t raw{0};
  UtcUs utc{};
  double dispersion_us{0.0};
  uint32_t generation{0};  // a change: the clock's time scale jumped (SPEC 4)
};

class Refclock {  // implemented by gps_pps's clock; the driver interface
 public:
  virtual ~Refclock() = default;
  // The final samples taken since the last call, oldest first, at most max; called again while it returns max.
  virtual int take_samples(int64_t now, RefclockSample *out, int max) = 0;
};

class RefclockSource {
 public:
  // What a tick did, for the client core.
  struct TickResult {
    bool got_sample{false};  // a sample of the clock went into the filter
    bool new_sample{false};  // a poll put a filtered sample into the statistics
    bool ran_empty{false};   // a poll without a filtered sample left the reach register empty
  };

  void start(Refclock *clock, const RefclockConfig &cfg, int64_t now);
  bool active() const { return this->clock_ != nullptr; }
  // SPEC 4: takes the clock's new samples and polls when due. epoch / epoch_set: the client's.
  // frequency_known: the discipline has a frequency estimate (else the filtered samples are provisional, 2.5 step 6).
  TickResult tick(int64_t now, const ModelSnapshot &model, int64_t &epoch, bool &epoch_set, double rho_us,
                  bool frequency_known = true);
  // A leap second (SPEC 6.6): everything stored moves by us.
  void shift(double us);

  SourceEstimate estimate(int64_t now, const ModelSnapshot &model, int64_t epoch, const SourceContext &ctx) const {
    return this->stats_.estimate(now, model, epoch, ctx);
  }

  const RefclockConfig &config() const { return this->cfg_; }
  uint8_t reach() const { return this->reach_; }
  int reach_size() const { return this->size_; }
  uint32_t unreach_run() const { return this->unreach_run_; }
  bool has_filtered() const { return this->has_filtered_; }
  const Sample &last_filtered() const { return this->last_filtered_; }
  uint32_t samples() const { return this->samples_; }  // taken from the clock
  uint32_t dropped() const { return this->dropped_; }  // of which not used
  const Estimator &statistics() const { return this->stats_; }

  bool truechimer{false};
  bool selected{false};

 private:
  // The 4 s floor keeps a clock that holds a sample back until its label is final from expiring samples at poll 0.
  static constexpr int64_t MIN_SAMPLE_AGE_LIMIT_US = 4000000;
  static constexpr int REFCLOCK_MIN_SAMPLES = 6;  // W_floor
  static constexpr int TAKE_BATCH = 8;

  int64_t poll_interval_us_() const { return int64_t(1000000) << this->cfg_.poll; }
  void take_(const RefclockSample &rs, int64_t now, int64_t &epoch, bool &epoch_set, double rho_us, TickResult *r);
  void poll_(const ModelSnapshot &model, double rho_us, bool provisional, TickResult *r);

  Refclock *clock_{nullptr};
  RefclockConfig cfg_{};
  SampleFilter filter_{};
  Estimator stats_{};
  int64_t next_poll_{0};
  bool have_generation_{false};
  uint32_t generation_{0};
  uint8_t reach_{0};
  int size_{0};
  uint32_t unreach_run_{0};
  bool has_filtered_{false};
  Sample last_filtered_{};
  uint32_t samples_{0};
  uint32_t dropped_{0};
};

}  // namespace esphome::ntp::core

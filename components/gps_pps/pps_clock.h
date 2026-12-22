// The GPS/PPS reference clock: labelled PPS edges -> a regression of (UTC - raw) -> the ntp core's discipline -> a
// published model (a PreciseClock any task reads lock-free). Plain C++17, deterministic, no allocation; tick()
// about once a second.
// As a reference clock of the ntp client (`ntp_id`) only take_samples() reaches the client; the regression, model
// and states then feed only this clock's entities.
// synced() is LOCKED or HOLDOVER, except from an NMEA second that disagrees with the count (an unannounced leap
// second) until NMEA agrees again or the relabelled count has reached the model through a trusted edge.
#pragma once

#include <cstdint>

#include "pps_labeler.h"
#include "pps_ntp_core.h"

namespace esphome::gps_pps::core {

enum class PpsState : uint8_t {
  PPS_STATE_NO_FIX,    // no trusted NMEA
  PPS_STATE_NO_PPS,    // a fix, but no usable edges
  PPS_STATE_LOCKING,   // trusted edges, the fit not good enough yet
  PPS_STATE_LOCKED,    // lock_samples edges, with sd and |offset| within their lock limits
  PPS_STATE_HOLDOVER,  // edges stopped after LOCKED: synced within holdover_max_error_us and holdover_us
};
const char *pps_state_str(PpsState s);

struct PpsClockConfig {
  LabelerConfig labeler{};
  ntpc::DisciplineConfig discipline{
      /*step_threshold_us=*/1000.0,  // a reference clock steps any real phase error (a relabel, first lock) ...
      /*step_limit=*/-1,             // ... at any time: GPS is the truth here
      /*max_step_us=*/0.0,
      /*max_slew_rate=*/1.0 / 64.0,
      /*max_frequency=*/500e-6,
      /*wander_ppm=*/0.5,
  };
  double capture_precision_us{2.0};  // ISR capture: ~1-5 µs; hardware capture < 0.1 µs
  double outlier_us{20.0};           // minimum outlier threshold
  double outlier_sigmas{5.0};
  int lock_samples{8};
  double lock_max_jitter_us{10.0};
  double lock_max_offset_us{50.0};
  int64_t pps_timeout_us{2500000};  // no trusted edge for this long: not LOCKED any more
  int64_t holdover_us{1800000000};  // 30 min
  double holdover_max_error_us{1000.0};
};

struct PpsStatus {
  PpsState state{PpsState::PPS_STATE_NO_FIX};
  bool synced{false};  // LOCKED or HOLDOVER, and no NMEA dispute or relabel pending (see synced())
  bool fix{false};
  bool pps_ok{false};  // a trusted edge within pps_timeout
  int satellites{-1};
  double last_offset_us{0.0};  // GPS - model at the last trusted edge, before the discipline's update
  double jitter_us{0.0};       // residual sd of the fit
  // The correction the raw clock gets: the crystal's error with the other sign (-20: 20 ppm fast).
  double freq_correction_ppm{0.0};
  double skew_ppm{0.0};
  double error_us{0.0};  // the model's error bound now
  int fit_samples{0};
  uint32_t trusted_pulses{0}, outliers{0}, steps{0};
  int64_t last_pulse_raw{0};
};

class PpsClock final : public ntpc::Refclock {
 public:
  // raw_now / guess_utc / freq / freq_skew: as ntpc::Discipline::init (a saved drift value can go in).
  void init(const PpsClockConfig &cfg, int64_t raw_now, ntpc::UtcUs guess_utc, double freq = 0.0,
            ntpc::Ppm freq_skew = ntpc::Ppm{1e6});

  PulseResult on_pulse(int64_t raw);
  // earliest_raw: the earliest the sentence can have come in (Labeler::on_nmea).
  NmeaStatus on_nmea(int64_t raw, const NmeaTime &t, int64_t earliest_raw) {
    return this->labeler_.on_nmea(raw, t, earliest_raw);
  }
  NmeaStatus on_nmea(int64_t raw, const NmeaTime &t) { return this->labeler_.on_nmea(raw, t); }
  // Timeouts (holdover, lost edges). Call about once a second.
  void tick(int64_t raw_now);

  PpsState state() const { return this->state_; }
  bool synced() const {
    return (this->state_ == PpsState::PPS_STATE_LOCKED || this->state_ == PpsState::PPS_STATE_HOLDOVER) &&
           !this->labeler_.disputed() && this->labeler_.label_generation() == this->model_generation_;
  }
  // The system clock follows the model from the first sync on, whatever the state, as the ntp client does: after
  // holdover it runs on at the learned frequency.
  bool steers_system_clock() const { return this->synced_once_ && this->discipline_.model().valid != 0; }
  PpsStatus status(int64_t raw_now) const;
  const ntpc::ModelSnapshot &model() const { return this->discipline_.model(); }
  // Lock-free reads of the published model (any task).
  const ntpc::SeqLock<ntpc::ModelSnapshot> &published() const { return this->published_; }
  const Labeler &labeler() const { return this->labeler_; }
  const ntpc::BasicRegression<16> &regression() const { return this->regression_; }

  // ntpc::Refclock: the trusted edges since the last call, before this clock's outlier test. An edge goes out
  // once nmea_window has passed after it; while NMEA disputes the count none do, and those waiting are dropped. A
  // relabel changes the samples' generation.
  int take_samples(int64_t raw_now, ntpc::RefclockSample *out, int max) override;

 private:
  void set_state_(PpsState s, int64_t raw);
  PpsState base_state_(int64_t raw_now) const;
  bool pps_fresh_(int64_t raw_now) const {
    return this->have_trusted_ && raw_now - this->last_trusted_raw_ <= this->cfg_.pps_timeout_us;
  }
  void queue_for_client_(int64_t raw, ntpc::UtcUs utc, uint32_t generation);
  bool outlier_(int64_t raw, double y);
  void update_model_(int64_t raw, ntpc::UtcUs utc, double y);
  void update_lock_state_(int64_t raw);

  PpsClockConfig cfg_{};
  Labeler labeler_{};
  ntpc::BasicRegression<16> regression_{};  // the last 16 pulses
  ntpc::Discipline discipline_{};
  ntpc::SeqLockWriter<ntpc::ModelSnapshot> published_{};
  PpsState state_{PpsState::PPS_STATE_NO_FIX};
  int64_t epoch_{0};
  bool epoch_set_{false};
  uint32_t label_generation_{0};
  uint32_t model_generation_{0};  // the label generation of the last edge that went into the model
  bool have_trusted_{false};
  bool synced_once_{false};  // synced() was true at a tick since init()
  int64_t last_trusted_raw_{0};
  int64_t holdover_since_{0};
  int outlier_streak_{0};
  double last_offset_us_{0.0};
  uint32_t trusted_pulses_{0}, outliers_{0}, steps_{0};
  // Edges not yet handed to the client (take_samples()): a few, should it be late taking them.
  static constexpr int PENDING_CAPACITY = 8;
  ntpc::RefclockSample pending_[PENDING_CAPACITY]{};
  int pending_count_{0};
};

class PpsPreciseClock final : public ntpc::PreciseClock {
 public:
  PpsPreciseClock(const PpsClock &pps, const ntpc::RawClock &raw) : clock_(pps.published(), raw) {}
  int64_t raw_now_us() const override { return this->clock_.raw_now_us(); }
  int64_t raw_to_utc_us(int64_t raw_us) const override { return this->clock_.raw_to_utc_us(raw_us); }
  int64_t utc_to_raw_us(int64_t utc_us) const override { return this->clock_.utc_to_raw_us(utc_us); }
  uint32_t error_us(int64_t raw_us) const override { return this->clock_.error_us(raw_us); }
  uint32_t generation() const override { return this->clock_.generation(); }
  bool valid() const override { return this->clock_.valid(); }

 private:
  ntpc::ModelClock clock_;
};

}  // namespace esphome::gps_pps::core

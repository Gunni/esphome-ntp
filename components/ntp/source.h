// One NTP server as a source of the client (SPEC 1-3): its polls, the tests its replies must pass, the spike test,
// the optional median filter and its statistics.
#pragma once

#include <cstddef>
#include <cstdint>

#include "clock_model.h"
#include "estimator.h"
#include "ntp_packet.h"
#include "poller.h"
#include "random_source.h"
#include "regression.h"
#include "sample.h"
#include "sample_filter.h"

namespace esphome::ntp::core {

constexpr int DEFAULT_POLL_TARGET = 8;
constexpr int DEFAULT_MIN_SAMPLES = 6;

// The glue sets every field for a listed server, only the poll range for a DHCP one (the rest keep these defaults);
// tests use SourceConfig{}.
struct SourceConfig {
  int8_t min_poll{NTP_MINPOLL};  // SPEC P_lo
  int8_t max_poll{6};            // P_hi
  bool iburst{true};             // the start-up burst, SPEC 1.3
  bool prefer{false};
  int poll_target{DEFAULT_POLL_TARGET};  // N_t
  int filter{0};                         // F
  int min_samples{DEFAULT_MIN_SAMPLES};  // W_floor
  int max_samples{0};                    // W_cap (0: 64)
};

enum class RxStatus : uint8_t {
  RX_STATUS_SAMPLE_NEW,
  RX_STATUS_SAMPLE_STORED,
  RX_STATUS_SAMPLE_SPIKE,
  RX_STATUS_BAD_LENGTH,
  RX_STATUS_BAD_MODE,
  RX_STATUS_BAD_VERSION,
  RX_STATUS_BAD_ORIGIN,
  RX_STATUS_NOT_SYNCHRONIZED,
  RX_STATUS_BAD_TIMESTAMPS,
  RX_STATUS_BAD_DISTANCE,
  RX_STATUS_KOD_RATE,
  RX_STATUS_KOD_DENY,
  RX_STATUS_KOD_OTHER,
  RX_STATUS_SYNC_LOOP,
  RX_STATUS_STAMPS_LATE,  // a valid reply whose stamps the glue knows were held up: no sample (SPEC 2.1 test 11a)
  RX_STATUS_NOT_ACTIVE
};
const char *rx_status_str(RxStatus s);

using Regression = Estimator::Regression;

class Source {
 public:
  static constexpr int MIN_SAMPLES = 3;

  // (Re)starts the source: nothing of before is kept but whether it is online. Due at once (SPEC 1.2).
  void start(const SourceConfig &cfg, int64_t now, const SourceContext *ctx);
  void stop() { this->active_ = false; }

  bool active() const { return this->active_; }
  const SourceConfig &config() const { return this->cfg_; }
  bool due(int64_t now) const { return this->active_ && this->poller_.due(now); }
  int64_t next_poll() const { return this->poller_.next_poll(); }

  // SPEC 2.6: the request (NTP_PACKET_SIZE bytes) for a poll at now.
  void make_request(int64_t now, uint8_t *out, RandomSource &rng);
  // The raw time the request really left (the glue's transmit stamp).
  void set_transmit_raw(int64_t raw_t1) { this->t1_ = raw_t1; }
  // SPEC 2.1. epoch / epoch_set: the client's (set from the first sample); build_time_unix_s: the era pivot before
  // the model is valid. stamps_late: the glue knows the request's or the reply's stamp was held up (test 11a).
  RxStatus on_response(const uint8_t *buf, size_t len, int64_t raw_rx, const ModelSnapshot &model, int64_t &epoch,
                       bool &epoch_set, int64_t build_time_unix_s, RandomSource &rng, bool stamps_late = false);
  // After a poll that left the median filter complete without a reply (SPEC 2.5): its sample into the statistics.
  // True when one went in.
  bool flush_filter(const ModelSnapshot &model, int64_t epoch);

  // What the last make_request / on_response / flush_filter did, taken once by the client core.
  bool take_new_sample();       // a new sample entered the statistics
  bool take_ran_unreachable();  // the reach register ran empty at a poll

  void set_online(bool online, int64_t now) { this->poller_.set_online(online, now); }
  void restart_polling(int64_t now) { this->poller_.restart(now); }
  void abandon_request() { this->poller_.abandon(); }
  // A leap second was applied (SPEC 6.6): every stored sample moves by us, and the recorded leap indicator, which
  // announced it, is cleared.
  void shift(double us);

  SourceEstimate estimate(int64_t now, const ModelSnapshot &model, int64_t epoch) const;

  uint8_t reach() const { return this->poller_.reach(); }
  uint8_t reach_known() const { return this->poller_.reach_known(); }
  int reach_size() const { return this->poller_.reach_size(); }
  uint32_t unreach_run() const { return this->poller_.unreach_run(); }
  bool online() const { return this->poller_.online(); }
  int8_t poll() const { return this->poller_.poll(); }
  double poll_level() const { return this->poller_.level(); }
  bool in_burst() const { return this->poller_.in_burst(); }
  bool has_stats() const { return this->stats_.has_stats(); }  // SPEC 3.7 test 1
  int samples() const { return this->stats_.size(); }
  bool has_sample() const { return this->has_sample_; }
  const Sample &last_sample() const { return this->last_sample_; }  // SPEC 2.2, last valid reply
  double last_measured_offset_us() const { return this->last_offset_us_; }
#if NTP_HAS_SERVED
  bool sync_loop() const { return this->sync_loop_; }  // SPEC 2.3
#else
  bool sync_loop() const { return false; }  // nothing serves this clock: nobody can follow it
#endif
  uint8_t leap() const { return this->leap_; }  // latest accepted reply's leap indicator
  uint8_t latest_stratum() const { return this->stratum_; }
  uint32_t sent() const { return this->sent_; }
  uint32_t received() const { return this->received_; }
  const Regression &regression() const { return this->stats_.regression(); }
  const Estimator &statistics() const { return this->stats_; }

  bool truechimer{false};  // set by each selection
  bool selected{false};    // the clock follows it

 private:
  // SPEC 2.1 tests 7-13, for a reply that consumed the request.
  RxStatus judge_reply_(const Packet &p, int64_t raw_rx, const ModelSnapshot &model, int64_t &epoch, bool &epoch_set,
                        int64_t build_time_unix_s, bool stamps_late, bool *p_changed, bool *burst_ended);
  // A reply that is no sample, or a sample that isn't used: the level moves by a, the filter counts a poll.
  void no_sample_(double a, bool *p_changed);
#if NTP_HAS_SERVED
  bool is_loop_(const Packet &p) const;
#endif
  Sample sample_from_(const Packet &p, int64_t t4, int64_t pivot_unix_s, int64_t &epoch, bool &epoch_set) const;
  // A good sample: into the filter, or straight into the statistics. *stored: the filter keeps it.
  void take_good_(const Sample &s, const ModelSnapshot &model, int64_t epoch, bool *p_changed, bool *stored);
  // A sample into the statistics, with its poll-level adjustment (SPEC 1.1).
  void enter_statistics_(const Sample &s, const ModelSnapshot &model, int64_t epoch, bool *p_changed,
                         bool provisional = false);
  // The filter counts a poll; true when it has counted F of them.
  bool count_filter_poll_();

  SourceConfig cfg_{};
  const SourceContext *ctx_{nullptr};
  bool active_{false};
  Poller poller_{};
  Estimator stats_{};
  NtpFilter filter_{};
  int filter_polls_{0};
  bool filter_due_{false};
  NtpTimestamp nonce_{};
  int64_t t1_{0};
  Sample last_sample_{};
  bool has_sample_{false};
  double last_offset_us_{0.0};
#if NTP_HAS_SERVED
  bool sync_loop_{false};
#endif
  uint8_t leap_{LEAP_NONE};
  uint8_t stratum_{STRATUM_UNSYNCHRONIZED};
  uint32_t reference_id_{0};
  uint32_t sent_{0};
  uint32_t received_{0};
  bool new_sample_{false};
  bool ran_unreachable_{false};
  double prediction_bias_{0.0};  // running mean of the signed prediction misses, in jitters (SPEC 1.1)
};

}  // namespace esphome::ntp::core

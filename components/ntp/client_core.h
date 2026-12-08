// The NTP client core: its servers and reference clocks, the selection among them, the clock discipline, the sync
// states, the leap seconds and the reports (SPEC 1-6). Plain C++17, no ESPHome or ESP-IDF includes, no allocation
// after setup; called from one context only (the main loop), and read from others through published() alone.
#pragma once

#include <cstddef>
#include <cstdint>

#include "clock_model.h"
#include "core_config.h"
#include "discipline.h"
#include "ntp_packet.h"
#include "random_source.h"
#include "refclock.h"
#include "selection.h"
#include "seqlock.h"
#include "source.h"

namespace esphome::ntp::core {

enum class SyncState : uint8_t { SYNC_STATE_UNSYNCED, SYNC_STATE_SYNCING, SYNC_STATE_SYNCED, SYNC_STATE_HOLDOVER };
const char *sync_state_str(SyncState s);  // "unsynced", "syncing", "synced", "holdover"

struct ClientConfig {
  DisciplineConfig discipline{};
  SourceContext source{};
  int min_sources{1};
  int64_t holdover_us{3600LL * 1000000};
  double max_error_us{100000.0};
  int64_t build_time_unix_s{0};  // 0: unknown
  double initial_freq{0.0};      // dimensionless
  Ppm initial_freq_skew{1e6};
};

enum class ClockAction : uint8_t {
  CLOCK_ACTION_NONE,
  CLOCK_ACTION_NO_NEW_SAMPLE,
  CLOCK_ACTION_REFUSED_BUILD_TIME,
  CLOCK_ACTION_REFUSED_STEP,
  CLOCK_ACTION_STEPPED,
  CLOCK_ACTION_SLEWED
};

struct SourceReport {
  bool active{false};
  uint8_t options{0};  // SelectOption bits
  SourceStatus status{SourceStatus::SOURCE_STATUS_BAD_STATS};
  SelectState state{SelectState::SELECT_STATE_NOT_CANDIDATE};
  double offset_us{0.0};  // the selection interval's centre
  double distance_us{0.0};
  double jitter_us{0.0};
  double score{1.0};  // SPEC 5.9: exp of the switch score
};
struct SelectionReport {
  uint32_t count{0};
  SelectionOutcome outcome{SelectionOutcome::SELECTION_OUTCOME_NONE};
  ClockAction action{ClockAction::CLOCK_ACTION_NONE};
  int candidates{0};  // the majority's "of"
  int agree{0};       // ... and its "agreeing"
  bool trusted{false};
  int updated{-1};  // selection index of the source whose sample started it
  int selected{-1};
  double offset_us{0.0};
  int update{0};
  SourceReport sources[MAX_SELECTION]{};
};

class ClientListener {
 public:
  virtual ~ClientListener() = default;
  virtual void on_state(SyncState /*from*/, SyncState /*to*/) {}
  virtual void on_step(double /*step_us*/) {}
  virtual void on_refused_step(double /*offset_us*/) {}
  virtual void on_discipline_restart() {}
  virtual void on_leap(double /*step_us*/) {}  // -1e6 inserted, +1e6 deleted; on_step not called for it
  virtual void on_refused_time(UtcUs /*utc*/) {}
};

#if NTP_HAS_SERVED
// What this device's ntp_server publishes about this clock (once a second), as its replies carry it.
struct ServedInfo {
  bool valid{false};  // it serves this clock
  uint8_t stratum{0};
  uint32_t reference_id{0};
  int64_t reference_raw{0};  // the raw time whose UTC is the reference timestamp (0: none)
  uint32_t root_delay_us{0};
};
// How long after a publish a reply built from the one before is still known: the server publishes once a second.
constexpr int64_t SERVED_OVERLAP_US = 1000000;
#endif

struct ClientStatus {  // SPEC 6.8
  SyncState state{SyncState::SYNC_STATE_UNSYNCED};
  int selected{-1};  // NTP source index, -1: none or a reference clock
  int selected_refclock{-1};
  double offset_us{0.0};
  double offset_sd_us{0.0};
  double error_us{0.0};
  double jitter_us{0.0};
  double delay_us{0.0};
  double freq_ppm{0.0};  // the model's frequency, ppm
  double skew_ppm{0.0};
  uint8_t stratum{16};
  uint32_t reference_id{0};
  double root_delay_us{0.0};
  double root_dispersion_us{0.0};
  int8_t poll{0};
  uint8_t leap{LEAP_NONE};
  bool leap_armed{false};
  int updates{0};
  uint32_t refused_times{0};
  int truechimers{0};
  uint32_t generation{0};
  int64_t last_update_raw{0};
  double rms_offset_us{0.0};
  double residual_freq_ppm{0.0};
  int64_t update_interval_us{0};
};

class ClientCore {
 public:
  static constexpr int64_t LEAP_GUARD_US = 5000000;

  ClientCore(const ClientConfig &cfg, RandomSource &rng, int64_t now);
  ClientCore(const ClientCore &) = delete;  // the sources point into it
  ClientCore &operator=(const ClientCore &) = delete;

  int add_source(const SourceConfig &cfg, int64_t now);  // index, or -1 when full
  void remove_source(int i, int64_t now);
  void restart_source(int i, int64_t now);  // SPEC 7.1
#if NTP_MAX_REFCLOCKS > 0
  int add_refclock(Refclock *clock, const RefclockConfig &cfg, int64_t now);  // index, or -1 when full
#endif
  void set_online(int i, bool online, int64_t now);
  int next_due(int64_t now) const;                      // a due source, or -1
  void make_request(int i, int64_t now, uint8_t *out);  // NTP_PACKET_SIZE bytes
  void set_transmit_raw(int i, int64_t raw_t1);
  // stamps_late: the glue knows this reply's or its request's stamp was held up (SPEC 2.1 test 11a).
  RxStatus on_response(int i, const uint8_t *buf, size_t len, int64_t raw_rx, bool stamps_late = false);
  void tick(int64_t now);    // about every second
  int64_t leap_raw() const;  // INT64_MAX: none armed
  void resume_polling(int64_t now);
#if NTP_HAS_SERVED
  void set_local_refids(const uint32_t *ids, int n);
  void set_serving(bool on) { this->ctx_.serving = on; }
  // What our server published about this clock, each time it publishes (SPEC 2.3): its replies are built from
  // it, and are told apart by it.
  void note_served(const ServedInfo &info, int64_t now);
#endif
  void set_source_refid(int i, uint32_t refid);  // what a server synchronised to source i shows (SPEC 2.3)
  void set_listener(ClientListener *l) { this->listener_ = l; }
  SyncState state() const { return this->state_; }
  const SeqLock<ModelSnapshot> &published() const { return this->published_; }
  const ModelSnapshot &model() const { return this->discipline_.model(); }
  const Source &source(int i) const { return this->sources_[i]; }
  SourceEstimate source_estimate(int i, int64_t now) const;
#if NTP_MAX_REFCLOCKS > 0
  int refclock_count() const { return this->refclock_count_; }
  const RefclockSource &refclock(int r) const { return this->refclocks_[r]; }
  SourceEstimate refclock_estimate(int r, int64_t now) const;
#endif
  const Discipline &discipline() const { return this->discipline_; }
  int64_t epoch() const { return this->epoch_; }
  const SelectionReport &selection_report() const { return this->report_; }
  ClientStatus status(int64_t now) const;

 private:
  bool in_leap_guard_(int64_t now) const;

  // Every source as a selection sees it (SPEC 5.1).
  void selection_inputs_(int64_t now, SelectInput *in) const;
  SourceEstimate estimate_of_(int index, int64_t now) const;
  // SPEC 5: a selection, with a clock update when a new sample of `updated` started it.
  void select_(int updated, bool with_update, int64_t now);
  void report_selection_(const SelectionResult &r, const SelectInput *in, int updated);
  // SPEC 5.3: a failed selection; nothing is followed from now.
  void lose_selection_();
  // SPEC 6.2-6.4 with the combined estimate.
  ClockAction update_clock_(const Combined &c, int64_t now);

  void set_state_(SyncState s);
  // The clock runs on without updates: SYNCED becomes HOLDOVER; any other state stays.
  void fall_to_holdover_();
  void note_frequency_();
  void note_sample_();  // SPEC 6.7: the first sample of anything before any update
  bool any_reachable_() const;
  void check_holdover_(int64_t now);
  void refresh_leap_(int64_t now);
  void apply_leap_(int64_t now);
  void after_poll_(int i, int64_t now);
  void publish_() { this->published_.store(this->discipline_.model()); }
#if NTP_HAS_SERVED
  // What our server sends (SPEC 2.3), from what it published, for the loop test of a reply.
  void refresh_own_reply_(int64_t now);
  // Before the model changes (an update, a leap): what it was, for our server's replies built just before.
  void keep_model_(int64_t now);
#endif
  // The source the clock was last updated from (selection index), its statistics now.
  bool reference_estimate_(int64_t now, SourceEstimate *e) const;

  ClientConfig cfg_;
  SourceContext ctx_;
  RandomSource &rng_;
  ClientListener *listener_{nullptr};
  Discipline discipline_{};
  SeqLockWriter<ModelSnapshot> published_{};
  Source sources_[MAX_SOURCES]{};
  uint32_t source_refid_[MAX_SOURCES]{};
#if NTP_HAS_SERVED
  ServedInfo served_[2]{};        // what our server published last, and before that
  int64_t served_raw_{0};         // when served_[0] was published
  ModelSnapshot model_before_{};  // the model before its last change (keep_model_)
  int64_t model_changed_raw_{0};  // when it changed (0: never)
#endif
#if NTP_MAX_REFCLOCKS > 0
  RefclockSource refclocks_[MAX_REFCLOCKS]{};
  int refclock_count_{0};
#endif
  Selector selector_{};
  SelectionReport report_{};
  SyncState state_{SyncState::SYNC_STATE_UNSYNCED};
  int64_t epoch_{0};
  bool epoch_set_{false};
  int reference_{-1};  // selection index of the source of the last update; kept through holdover
  int truechimers_{0};
  uint32_t refused_times_{0};
  uint8_t leap_announced_{LEAP_NONE};
  bool leap_armed_{false};
  int64_t leap_raw_{INT64_MAX};
  int64_t leap_done_day_{INT64_MIN};  // the UTC day of the last leap applied: once per day
  int64_t leap_applied_raw_{INT64_MIN};
};

}  // namespace esphome::ntp::core

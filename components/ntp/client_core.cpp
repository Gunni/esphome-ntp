#include "client_core.h"

#include <cmath>

#include "reset.h"

namespace esphome::ntp::core {

const char *sync_state_str(SyncState s) {
  switch (s) {
    case SyncState::SYNC_STATE_UNSYNCED:
      return "unsynced";
    case SyncState::SYNC_STATE_SYNCING:
      return "syncing";
    case SyncState::SYNC_STATE_SYNCED:
      return "synced";
    case SyncState::SYNC_STATE_HOLDOVER:
      return "holdover";
  }
  return "?";
}

namespace {
constexpr int64_t DAY_US = 86400LL * 1000000;
constexpr double LEAP_STEP_US = 1e6;

int64_t floor_div(int64_t a, int64_t b) { return a >= 0 ? a / b : -((-a + b - 1) / b); }
#if NTP_MAX_REFCLOCKS > 0
bool is_refclock(int index) { return index >= MAX_SOURCES; }
#endif
}  // namespace

ClientCore::ClientCore(const ClientConfig &cfg, RandomSource &rng, int64_t now)
    : cfg_(cfg), ctx_(cfg.source), rng_(rng) {
  // SPEC 6.1: anchored at the client's creation, at the build time (or 0), the saved frequency.
  this->discipline_.init(cfg.discipline, now, UtcUs{cfg.build_time_unix_s * 1000000}, cfg.initial_freq,
                         cfg.initial_freq_skew);
  this->note_frequency_();
  this->publish_();
}

int ClientCore::add_source(const SourceConfig &cfg, int64_t now) {
  for (int i = 0; i < MAX_SOURCES; i++) {
    if (this->sources_[i].active())
      continue;
    reset_in_place(&this->sources_[i]);  // a new source starts online
    this->sources_[i].start(cfg, now, &this->ctx_);
    this->source_refid_[i] = 0;
    this->selector_.reset(i);
    return i;
  }
  return -1;
}

void ClientCore::remove_source(int i, int64_t now) {
  if (i < 0 || i >= MAX_SOURCES)
    return;
  const bool followed = this->selector_.followed() == i;
  this->sources_[i].stop();
  this->sources_[i].truechimer = false;
  this->sources_[i].selected = false;
  this->selector_.reset(i);
  if (this->reference_ == i)
    this->reference_ = -1;
  if (followed)
    this->select_(-1, false, now);
}

void ClientCore::restart_source(int i, int64_t now) {
  if (i < 0 || i >= MAX_SOURCES || !this->sources_[i].active())
    return;
  const bool followed = this->selector_.followed() == i;
  const SourceConfig cfg = this->sources_[i].config();
  this->sources_[i].start(cfg, now, &this->ctx_);  // keeps whether it is online
  this->selector_.reset(i);
  if (this->reference_ == i)
    this->reference_ = -1;
  if (followed)
    this->select_(-1, false, now);
}

#if NTP_MAX_REFCLOCKS > 0
int ClientCore::add_refclock(Refclock *clock, const RefclockConfig &cfg, int64_t now) {
  if (clock == nullptr || this->refclock_count_ >= MAX_REFCLOCKS)
    return -1;
  const int r = this->refclock_count_++;
  this->refclocks_[r].start(clock, cfg, now);
  this->selector_.reset(MAX_SOURCES + r);
  return r;
}
#endif

void ClientCore::set_online(int i, bool online, int64_t now) {
  if (i < 0 || i >= MAX_SOURCES || !this->sources_[i].active() || this->sources_[i].online() == online)
    return;
  this->sources_[i].set_online(online, now);
  if (!online && this->selector_.followed() == i)
    this->select_(-1, false, now);
}

#if NTP_HAS_SERVED
void ClientCore::set_local_refids(const uint32_t *ids, int n) {
  const int max = SourceContext::MAX_LOCAL_REFIDS;
  this->ctx_.local_refid_count = n < 0 ? 0 : n > max ? max : n;
  for (int i = 0; i < this->ctx_.local_refid_count; i++)
    this->ctx_.local_refids[i] = ids[i];
}
#endif

void ClientCore::set_source_refid(int i, uint32_t refid) {
  if (i >= 0 && i < MAX_SOURCES)
    this->source_refid_[i] = refid;
}

bool ClientCore::in_leap_guard_(int64_t now) const {
  // A reply stamped on one side of the leap and judged on the other would look like a 1 s offset.
  if (this->leap_armed_ && now >= this->leap_raw_ - LEAP_GUARD_US)
    return true;
  return this->leap_applied_raw_ != INT64_MIN && now < this->leap_applied_raw_ + LEAP_GUARD_US;
}

int ClientCore::next_due(int64_t now) const {
  if (this->in_leap_guard_(now))
    return -1;
  for (int i = 0; i < MAX_SOURCES; i++) {
    if (this->sources_[i].due(now))
      return i;
  }
  return -1;
}

void ClientCore::make_request(int i, int64_t now, uint8_t *out) {
  this->sources_[i].make_request(now, out, this->rng_);
  this->after_poll_(i, now);
}

void ClientCore::after_poll_(int i, int64_t now) {
  Source &s = this->sources_[i];
  s.flush_filter(this->model(), this->epoch_);
  const bool new_sample = s.take_new_sample();
  const bool ran_empty = s.take_ran_unreachable();
  if (new_sample) {
    this->selector_.set_fresh(i);
    this->select_(i, true, now);
  } else if (ran_empty) {
    this->select_(-1, false, now);  // it may have been the followed source
  }
}

void ClientCore::set_transmit_raw(int i, int64_t raw_t1) {
  if (i >= 0 && i < MAX_SOURCES)
    this->sources_[i].set_transmit_raw(raw_t1);
}

RxStatus ClientCore::on_response(int i, const uint8_t *buf, size_t len, int64_t raw_rx, bool stamps_late) {
  if (i < 0 || i >= MAX_SOURCES)
    return RxStatus::RX_STATUS_NOT_ACTIVE;
#if NTP_HAS_SERVED
  if (this->ctx_.serving)
    this->refresh_own_reply_(raw_rx);
#endif
  Source &s = this->sources_[i];
  const RxStatus st = s.on_response(buf, len, raw_rx, this->model(), this->epoch_, this->epoch_set_,
                                    this->cfg_.build_time_unix_s, this->rng_, stamps_late);
  if (st == RxStatus::RX_STATUS_SAMPLE_NEW || st == RxStatus::RX_STATUS_SAMPLE_STORED ||
      st == RxStatus::RX_STATUS_SAMPLE_SPIKE)
    this->note_sample_();
  if (s.take_new_sample()) {
    this->selector_.set_fresh(i);
    // The selection's time is the receive stamp, but never before the model's anchor: a reply can be handed over
    // after a later update, and the model is only anchored forwards (ClockModel::reanchor()).
    const int64_t anchor = this->model().raw0;
    this->select_(i, true, raw_rx > anchor ? raw_rx : anchor);
  }
  return st;
}

void ClientCore::resume_polling(int64_t now) {
  for (Source &s : this->sources_) {
    if (s.active())
      s.restart_polling(now);
  }
}

void ClientCore::tick(int64_t now) {
  if (this->leap_armed_ && now >= this->leap_raw_)
    this->apply_leap_(now);
#if NTP_MAX_REFCLOCKS > 0
  for (int r = 0; r < this->refclock_count_; r++) {
    RefclockSource &rc = this->refclocks_[r];
    const RefclockSource::TickResult res = rc.tick(now, this->model(), this->epoch_, this->epoch_set_,
                                                   this->ctx_.local_precision_us, this->ctx_.frequency_known);
    if (res.got_sample)
      this->note_sample_();
    // A clock's seconds are relabelled a moment later than ours after a leap.
    const bool after_leap = this->leap_applied_raw_ != INT64_MIN && now - this->leap_applied_raw_ < LEAP_GUARD_US;
    const int index = MAX_SOURCES + r;
    if (res.new_sample && !rc.config().noselect && !after_leap) {
      this->selector_.set_fresh(index);
      this->select_(index, true, now);
    } else if (res.ran_empty) {
      this->select_(-1, false, now);
    }
  }
#endif
  this->check_holdover_(now);
  this->refresh_leap_(now);
}

// SPEC 2.5 step 6: a frequency estimate exists once its bound is below B_upd (a saved one, or one an update took).
void ClientCore::note_frequency_() {
  this->ctx_.frequency_known = this->discipline_.freq_skew_ppm() < this->cfg_.discipline.max_freq_bound_ppm;
}

void ClientCore::set_state_(SyncState s) {
  if (s == this->state_)
    return;
  const SyncState from = this->state_;
  this->state_ = s;
  if (s == SyncState::SYNC_STATE_UNSYNCED) {
    this->leap_announced_ = LEAP_NONE;
    this->leap_armed_ = false;
    this->leap_raw_ = INT64_MAX;
    this->reference_ = -1;
  }
  if (this->listener_ != nullptr)
    this->listener_->on_state(from, s);
}

void ClientCore::fall_to_holdover_() {
  if (this->state_ == SyncState::SYNC_STATE_SYNCED)
    this->set_state_(SyncState::SYNC_STATE_HOLDOVER);
}

void ClientCore::note_sample_() {
  if (this->state_ == SyncState::SYNC_STATE_UNSYNCED && this->discipline_.updates() == 0)
    this->set_state_(SyncState::SYNC_STATE_SYNCING);
}

// SPEC 6.7: whether any source that could be followed answered one of its last 8 polls.
bool ClientCore::any_reachable_() const {
  for (const Source &s : this->sources_) {
    if (s.active() && s.reach() != 0)
      return true;
  }
#if NTP_MAX_REFCLOCKS > 0
  for (int r = 0; r < this->refclock_count_; r++) {
    if (!this->refclocks_[r].config().noselect && this->refclocks_[r].reach() != 0)
      return true;
  }
#endif
  return false;
}

void ClientCore::check_holdover_(int64_t now) {
  // Between samples SYNCED is left only once nothing is reachable: distance is tested by the selection a sample
  // starts, not at every tick, where a young fit's skew would end the sync within seconds.
  if (this->state_ == SyncState::SYNC_STATE_SYNCED && !this->any_reachable_())
    this->set_state_(SyncState::SYNC_STATE_HOLDOVER);
  if (this->state_ == SyncState::SYNC_STATE_HOLDOVER) {
    const bool too_long = now - this->discipline_.last_update_raw() > this->cfg_.holdover_us;
    if (too_long || this->model().error_us(now) > this->cfg_.max_error_us)
      this->set_state_(SyncState::SYNC_STATE_UNSYNCED);
  }
}

int64_t ClientCore::leap_raw() const { return this->leap_armed_ ? this->leap_raw_ : INT64_MAX; }

// SPEC 6.6 (RFC 5905 7.3, RFC 8633 3.7): armed on the last day of June or December only, once per such day.
void ClientCore::refresh_leap_(int64_t now) {
  const ModelSnapshot &m = this->model();
  this->leap_armed_ = false;
  this->leap_raw_ = INT64_MAX;
  if (this->leap_announced_ == LEAP_NONE || !m.valid || this->state_ == SyncState::SYNC_STATE_UNSYNCED)
    return;
  const int64_t day = floor_div(m.raw_to_utc(now).us, DAY_US);
  if (!is_leap_second_day(day) || day == this->leap_done_day_)
    return;
  // An insertion at 24:00 (23:59:59 is played twice), a deletion at 23:59:59 (it is skipped).
  const int64_t midnight = (day + 1) * DAY_US;
  const int64_t at = this->leap_announced_ == LEAP_INSERT ? midnight : midnight - 1000000;
  this->leap_armed_ = true;
  this->leap_raw_ = m.utc_to_raw(UtcUs{at});
}

void ClientCore::apply_leap_(int64_t now) {
  const double step = this->leap_announced_ == LEAP_INSERT ? -LEAP_STEP_US : LEAP_STEP_US;
  const ModelSnapshot &m = this->model();
  const int64_t at = this->leap_raw_ > m.raw0 ? this->leap_raw_ : m.raw0;
  this->leap_done_day_ = floor_div(m.raw_to_utc(at - 1).us, DAY_US);
  // Not an update: it doesn't count towards S_lim and is never refused. The stored samples move with the time
  // scale, so the leap never shows up as an offset.
#if NTP_HAS_SERVED
  this->keep_model_(now);
#endif
  this->discipline_.leap(at, step);
  for (Source &s : this->sources_) {
    if (!s.active())
      continue;
    s.shift(step);
    s.abandon_request();
  }
#if NTP_MAX_REFCLOCKS > 0
  for (int r = 0; r < this->refclock_count_; r++)
    this->refclocks_[r].shift(step);
#endif
  this->leap_announced_ = LEAP_NONE;
  this->leap_armed_ = false;
  this->leap_raw_ = INT64_MAX;
  this->leap_applied_raw_ = now;
  this->publish_();
  if (this->listener_ != nullptr)
    this->listener_->on_leap(step);
}

void ClientCore::selection_inputs_(int64_t now, SelectInput *in) const {
  const ModelSnapshot &m = this->model();
  for (int i = 0; i < MAX_SOURCES; i++) {
    const Source &s = this->sources_[i];
    in[i] = SelectInput{};
    if (!s.active())
      continue;
    in[i].active = true;
    in[i].ntp = true;
    in[i].options = s.config().prefer ? SELECT_OPTION_PREFER : 0;
    in[i].est = s.estimate(now, m, this->epoch_);
    in[i].reach = s.reach();
    in[i].known_reach = s.reach_known();
    in[i].reach_size = s.reach_size();
    in[i].leap = s.leap();
  }
#if NTP_MAX_REFCLOCKS > 0
  for (int r = 0; r < MAX_REFCLOCKS; r++) {
    SelectInput &x = in[MAX_SOURCES + r];
    x = SelectInput{};
    if (r >= this->refclock_count_)
      continue;
    const RefclockSource &rc = this->refclocks_[r];
    x.active = true;
    x.ntp = false;
    x.options = rc.config().select_options();
    x.est = rc.estimate(now, m, this->epoch_, this->ctx_);
    x.reach = rc.reach();
    x.known_reach = rc.reach();
    x.reach_size = rc.reach_size();
    x.leap = LEAP_NONE;  // NMEA announces no leap second
  }
#endif
}

SourceEstimate ClientCore::estimate_of_(int index, int64_t now) const {
  SelectInput in[MAX_SELECTION];
  this->selection_inputs_(now, in);
  SourceStatus status[MAX_SELECTION];
  bool candidate[MAX_SELECTION];
  Selector::classify(in, status, candidate);
  SourceEstimate e = in[index].est;
  if (status[index] == SourceStatus::SOURCE_STATUS_UNREACHABLE) {
    e.usable = false;
    e.status = SourceStatus::SOURCE_STATUS_UNREACHABLE;
  }
  return e;
}

SourceEstimate ClientCore::source_estimate(int i, int64_t now) const {
  if (i < 0 || i >= MAX_SOURCES || !this->sources_[i].active())
    return SourceEstimate{};
  return this->estimate_of_(i, now);
}

#if NTP_MAX_REFCLOCKS > 0
SourceEstimate ClientCore::refclock_estimate(int r, int64_t now) const {
  if (r < 0 || r >= this->refclock_count_)
    return SourceEstimate{};
  return this->estimate_of_(MAX_SOURCES + r, now);
}
#endif

void ClientCore::select_(int updated, bool with_update, int64_t now) {
  SelectInput in[MAX_SELECTION];
  this->selection_inputs_(now, in);
  const SelectionResult r = this->selector_.select(in, updated, this->cfg_.min_sources, this->ctx_.max_clock_error_ppm);
  const int followed = this->selector_.followed();
  for (int i = 0; i < MAX_SOURCES; i++) {
    this->sources_[i].truechimer = r.truechimer[i];
    this->sources_[i].selected = followed == i;
  }
#if NTP_MAX_REFCLOCKS > 0
  for (int k = 0; k < this->refclock_count_; k++) {
    this->refclocks_[k].truechimer = r.truechimer[MAX_SOURCES + k];
    this->refclocks_[k].selected = followed == MAX_SOURCES + k;
  }
#endif
  this->truechimers_ = r.survivors;
  if (r.voted)
    this->leap_announced_ = r.leap;
  this->report_selection_(r, in, updated);

  ClockAction action = ClockAction::CLOCK_ACTION_NONE;
  switch (r.outcome) {
    case SelectionOutcome::SELECTION_OUTCOME_NO_CANDIDATES:
    case SelectionOutcome::SELECTION_OUTCOME_NO_MAJORITY:
    case SelectionOutcome::SELECTION_OUTCOME_NO_REQUIRED:
    case SelectionOutcome::SELECTION_OUTCOME_TOO_FEW_SOURCES:
      this->lose_selection_();
      break;
    case SelectionOutcome::SELECTION_OUTCOME_SELECTED:
      if (with_update)
        action = r.update ? this->update_clock_(r.combined, now) : ClockAction::CLOCK_ACTION_NO_NEW_SAMPLE;
      break;
    case SelectionOutcome::SELECTION_OUTCOME_NONE:
    case SelectionOutcome::SELECTION_OUTCOME_WAITS_UPDATE:
    case SelectionOutcome::SELECTION_OUTCOME_WAITS_STATS:
      break;
  }
  this->report_.action = action;
  this->report_.update = this->discipline_.updates();
}

void ClientCore::report_selection_(const SelectionResult &r, const SelectInput *in, int updated) {
  SelectionReport &rep = this->report_;
  rep.count++;
  rep.outcome = r.outcome;
  rep.candidates = r.candidates;
  rep.agree = r.agree;
  rep.trusted = r.trusted;
  rep.updated = updated;
  rep.selected = r.outcome == SelectionOutcome::SELECTION_OUTCOME_SELECTED ? r.chosen : -1;
  rep.offset_us = r.combined.offset_us;
  for (int i = 0; i < MAX_SELECTION; i++) {
    SourceReport &s = rep.sources[i];
    s = SourceReport{};
    s.active = in[i].active;
    if (!s.active)
      continue;
    s.options = in[i].options;
    s.status = r.status[i];
    s.state = r.state[i];
    s.offset_us = in[i].est.centre_us;
    s.distance_us = in[i].est.distance_us;
    s.jitter_us = in[i].est.jitter_us;
    s.score = r.score[i];
  }
}

void ClientCore::lose_selection_() {
  // The clock runs on until a selection chooses again.
  this->selector_.unfollow();
  for (Source &s : this->sources_)
    s.selected = false;
#if NTP_MAX_REFCLOCKS > 0
  for (RefclockSource &rc : this->refclocks_)
    rc.selected = false;
#endif
  this->fall_to_holdover_();
}

ClockAction ClientCore::update_clock_(const Combined &c, int64_t now) {
  const ModelSnapshot &m = this->model();
  // RFC 8633 5.2: whatever the servers say, this firmware didn't exist before it was built (a dead server RTC, a
  // rollover upstream, spoofing). The fresh flags stay.
  const double utc_after = double(m.raw_to_utc(now).us) + c.offset_us;
  if (this->cfg_.build_time_unix_s != 0 && utc_after < double(this->cfg_.build_time_unix_s) * 1e6) {
    this->refused_times_++;
    if (this->listener_ != nullptr)
      this->listener_->on_refused_time(UtcUs{int64_t(utc_after)});
    this->fall_to_holdover_();
    return ClockAction::CLOCK_ACTION_REFUSED_BUILD_TIME;
  }
  this->selector_.clear_fresh();
  double step_us = 0.0;
#if NTP_HAS_SERVED
  this->keep_model_(now);
#endif
  const UpdateResult res = this->discipline_.update(now, c, &step_us);
  if (res == UpdateResult::UPDATE_RESULT_REFUSED_STEP || res == UpdateResult::UPDATE_RESULT_REFUSED_STEP_RESTART) {
    if (this->listener_ != nullptr) {
      this->listener_->on_refused_step(c.offset_us);
      if (res == UpdateResult::UPDATE_RESULT_REFUSED_STEP_RESTART)
        this->listener_->on_discipline_restart();
    }
    this->fall_to_holdover_();
    return ClockAction::CLOCK_ACTION_REFUSED_STEP;
  }
  this->reference_ = c.selected;
  this->note_frequency_();
  this->publish_();
  if (res == UpdateResult::UPDATE_RESULT_STEPPED && this->listener_ != nullptr)
    this->listener_->on_step(step_us);  // before the state change
  this->set_state_(SyncState::SYNC_STATE_SYNCED);
  this->refresh_leap_(now);
  return res == UpdateResult::UPDATE_RESULT_STEPPED ? ClockAction::CLOCK_ACTION_STEPPED
                                                    : ClockAction::CLOCK_ACTION_SLEWED;
}

bool ClientCore::reference_estimate_(int64_t now, SourceEstimate *e) const {
  const int ref = this->reference_;
  if (ref < 0)
    return false;
#if NTP_MAX_REFCLOCKS > 0
  if (is_refclock(ref)) {
    const RefclockSource &rc = this->refclocks_[ref - MAX_SOURCES];
    if (rc.statistics().size() == 0)
      return false;
    *e = rc.estimate(now, this->model(), this->epoch_, this->ctx_);
    return true;
  }
#endif
  const Source &s = this->sources_[ref];
  if (!s.active() || s.samples() == 0)
    return false;
  *e = s.estimate(now, this->model(), this->epoch_);
  return true;
}

#if NTP_HAS_SERVED
void ClientCore::note_served(const ServedInfo &info, int64_t now) {
  const ServedInfo &last = this->served_[0];
  if (info.valid == last.valid && info.stratum == last.stratum && info.reference_id == last.reference_id &&
      info.reference_raw == last.reference_raw && info.root_delay_us == last.root_delay_us)
    return;  // the same as before: the older one keeps its time
  this->served_[1] = last;
  this->served_[0] = info;
  this->served_raw_ = now;
}

void ClientCore::keep_model_(int64_t now) {
  this->model_before_ = this->model();
  this->model_changed_raw_ = now;
}

void ClientCore::refresh_own_reply_(int64_t now) {
  // The reference timestamp: the published raw time's UTC on the model now, or on the one before for a reply built
  // just before the last clock update.
  const ModelSnapshot &m = this->model();
  const ModelSnapshot &b = this->model_before_;
  const bool before = this->model_changed_raw_ != 0 && now - this->model_changed_raw_ <= SERVED_OVERLAP_US;
  for (int k = 0; k < 2; k++) {
    const ServedInfo &s = this->served_[k];
    SourceContext::OwnReply &o = this->ctx_.own[k];
    o.valid = s.valid && (k == 0 || now - this->served_raw_ <= SERVED_OVERLAP_US);
    o.stratum = s.stratum;
    o.reference_id = s.reference_id;
    const bool ref = s.reference_raw != 0;
    o.reference_ts = ref ? unix_ns_to_ntp(to_unix_ns(m.raw_to_utc(s.reference_raw))) : NtpTimestamp{};
    o.before_valid = before && ref && b.valid;
    o.reference_ts_before = o.before_valid ? unix_ns_to_ntp(to_unix_ns(b.raw_to_utc(s.reference_raw))) : NtpTimestamp{};
    o.root_delay = s_to_ntp_short(double(s.root_delay_us) * 1e-6);
  }
}
#endif

ClientStatus ClientCore::status(int64_t now) const {
  ClientStatus st;
  const ModelSnapshot &m = this->model();
  st.state = this->state_;
  st.offset_us = this->discipline_.last_offset_us();
  st.offset_sd_us = this->discipline_.last_offset_sd_us();
  st.error_us = m.error_us(now);
  st.freq_ppm = m.freq * 1e6;
  st.skew_ppm = this->discipline_.freq_skew_ppm();
  st.leap = this->leap_announced_;
  st.leap_armed = this->leap_armed_;
  st.updates = this->discipline_.updates();
  st.refused_times = this->refused_times_;
  st.truechimers = this->truechimers_;
  st.generation = m.generation;
  st.last_update_raw = this->discipline_.last_update_raw();
  st.rms_offset_us = this->discipline_.rms_offset_us();
  st.residual_freq_ppm = this->discipline_.residual_freq() * 1e6;
  st.update_interval_us = this->discipline_.update_interval_us();

  SourceEstimate e;
  if (!this->reference_estimate_(now, &e))
    return st;
  const int ref = this->reference_;
  int stratum;
#if NTP_MAX_REFCLOCKS > 0
  if (is_refclock(ref)) {
    const RefclockSource &rc = this->refclocks_[ref - MAX_SOURCES];
    st.selected_refclock = ref - MAX_SOURCES;
    st.reference_id = rc.config().reference_id;
    st.poll = rc.config().poll;
    stratum = rc.config().stratum + 1;
  } else
#endif
  {
    const Source &s = this->sources_[ref];
    st.selected = ref;
    st.reference_id = this->source_refid_[ref];
    st.poll = s.poll();
    st.delay_us = e.delay_us;
    st.root_delay_us = e.best_root_delay_us;
    stratum = s.latest_stratum() + 1;
  }
  st.stratum = uint8_t(stratum < STRATUM_UNSYNCHRONIZED ? stratum : STRATUM_UNSYNCHRONIZED);
  st.jitter_us = e.jitter_us;
  // RFC 5905 11.2.3 for a server relaying this clock; no term for the last offset (a step would otherwise be
  // advertised as error for a long time), no fixed minimum per hop.
  const double since_newest = double(now - e.newest_raw);
  st.root_dispersion_us = e.best_root_dispersion_us + e.skew_ppm * double(e.newest_raw - e.best_raw) * 1e-6 +
                          e.offset_sd_us + m.err_rate * (since_newest > 0.0 ? since_newest : 0.0);
  return st;
}

}  // namespace esphome::ntp::core

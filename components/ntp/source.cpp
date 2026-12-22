#include "source.h"

#include <cmath>

#include "reset.h"

namespace esphome::ntp::core {

const char *rx_status_str(RxStatus s) {
  switch (s) {
    case RxStatus::RX_STATUS_SAMPLE_NEW:
      return "new sample";
    case RxStatus::RX_STATUS_SAMPLE_STORED:
      return "sample stored";
    case RxStatus::RX_STATUS_SAMPLE_SPIKE:
      return "delay spike";
    case RxStatus::RX_STATUS_BAD_LENGTH:
      return "bad length";
    case RxStatus::RX_STATUS_BAD_MODE:
      return "bad mode";
    case RxStatus::RX_STATUS_BAD_VERSION:
      return "bad version";
    case RxStatus::RX_STATUS_BAD_ORIGIN:
      return "bad origin timestamp";
    case RxStatus::RX_STATUS_NOT_SYNCHRONIZED:
      return "server not synchronised";
    case RxStatus::RX_STATUS_BAD_TIMESTAMPS:
      return "bad timestamps";
    case RxStatus::RX_STATUS_BAD_DISTANCE:
      return "root distance too large";
    case RxStatus::RX_STATUS_KOD_RATE:
      return "KoD RATE";
    case RxStatus::RX_STATUS_KOD_DENY:
      return "KoD DENY";
    case RxStatus::RX_STATUS_KOD_OTHER:
      return "KoD";
    case RxStatus::RX_STATUS_SYNC_LOOP:
      return "timing loop";
    case RxStatus::RX_STATUS_STAMPS_LATE:
      return "stamps held up";
    case RxStatus::RX_STATUS_NOT_ACTIVE:
      return "no such source";
  }
  return "?";
}

namespace {
// RFC 5905 MAXDISP: a server this far from its primary is no use.
constexpr double MAX_ROOT_DISTANCE_US = 16e6;
// SPEC 1.1: the prediction gate in units of the source's noise, and the level steps' scale: one octave takes
// 4 N_t / P well-predicted samples (RFC 5905 13: PGATE 4, LIMIT 30 at N_t = 8).
constexpr double POLL_GATE = 4.0;
// ... and the running mean of the signed misses (in jitters, each clipped at 4) under which the level may grow.
constexpr double BIAS_GAIN = 0.25;
constexpr double BIAS_CLIP = 4.0;
constexpr double MAX_BIAS = 1.5;
constexpr double POLL_LIMIT_PER_TARGET = 4.0;
}  // namespace

void Source::start(const SourceConfig &cfg, int64_t now, const SourceContext *ctx) {
  const bool online = this->poller_.online();
  reset_in_place(this);
  this->cfg_ = cfg;
  // SPEC 10: P_lo >= 4 and P_hi >= P_lo (forced), N_t >= 1, F 0 .. 16.
  if (this->cfg_.min_poll < NTP_MINPOLL)
    this->cfg_.min_poll = NTP_MINPOLL;
  if (this->cfg_.max_poll < this->cfg_.min_poll)
    this->cfg_.max_poll = this->cfg_.min_poll;
  if (this->cfg_.poll_target < 1)
    this->cfg_.poll_target = 1;
  this->cfg_.filter = this->cfg_.filter < 0                ? 0
                      : this->cfg_.filter > MAX_NTP_FILTER ? MAX_NTP_FILTER
                                                           : this->cfg_.filter;
  this->ctx_ = ctx;
  this->active_ = true;
  this->stats_.configure(this->cfg_.max_samples, this->cfg_.min_samples);
  if (this->cfg_.filter > 0)
    this->filter_.set_capacity(this->cfg_.filter);
  PollConfig pc;
  pc.min_poll = this->cfg_.min_poll;
  pc.max_poll = this->cfg_.max_poll;
  pc.burst = this->cfg_.iburst;
  this->poller_.set_online(online, now);
  this->poller_.start(pc, now);
}

void Source::make_request(int64_t now, uint8_t *out, RandomSource &rng) {
  const uint8_t reach_before = this->poller_.reach();
  const bool missed = this->poller_.on_send(now, rng);
  if (missed && this->cfg_.filter > 0 && this->count_filter_poll_())
    this->filter_due_ = true;
  if (reach_before != 0 && this->poller_.reach() == 0)
    this->ran_unreachable_ = true;
  // RFC 5905 7.3; a random transmit timestamp as the nonce hides our clock and makes an off-path spoof need a
  // 64-bit guess (SPEC 2.6). The lowest bit set: never zero.
  this->nonce_ = NtpTimestamp{rng.next_u64() | 1u};
  this->t1_ = now;
  this->sent_++;
  Packet p;
  p.leap = LEAP_NONE;
  p.version = 4;
  p.mode = Mode::MODE_CLIENT;
  p.poll = this->poller_.poll();
  p.transmit_ts = this->nonce_;
  encode(p, out);
}

RxStatus Source::on_response(const uint8_t *buf, size_t len, int64_t raw_rx, const ModelSnapshot &model, int64_t &epoch,
                             bool &epoch_set, int64_t build_time_unix_s, RandomSource &rng, bool stamps_late) {
  if (!this->active_)
    return RxStatus::RX_STATUS_NOT_ACTIVE;
  Packet p;
  // Exactly the header: no extension fields are sent, so none may come back (RFC 7822).
  if (len != NTP_PACKET_SIZE || !decode(buf, len, p))
    return RxStatus::RX_STATUS_BAD_LENGTH;
  if (p.mode != Mode::MODE_SERVER)
    return RxStatus::RX_STATUS_BAD_MODE;
  if (p.version != 3 && p.version != 4)
    return RxStatus::RX_STATUS_BAD_VERSION;
  if (!this->poller_.outstanding() || p.origin_ts != this->nonce_)
    return RxStatus::RX_STATUS_BAD_ORIGIN;  // bogus, duplicate, replayed or late (RFC 5905 8)
  if (p.receive_ts == NtpTimestamp{} || p.transmit_ts == NtpTimestamp{})
    return RxStatus::RX_STATUS_BAD_TIMESTAMPS;  // not a reply: the server's real one can still match

  this->poller_.on_reply(false);
  this->received_++;
  bool p_changed = false, burst_ended = false;
  RxStatus st =
      this->judge_reply_(p, raw_rx, model, epoch, epoch_set, build_time_unix_s, stamps_late, &p_changed, &burst_ended);
  if (st == RxStatus::RX_STATUS_KOD_RATE) {
    this->poller_.on_rate(raw_rx, rng);
  } else {
    this->poller_.reschedule_after_reply(p_changed, burst_ended, rng);
  }
  if (this->filter_due_)
    this->flush_filter(model, epoch);
  return st;
}

RxStatus Source::judge_reply_(const Packet &p, int64_t raw_rx, const ModelSnapshot &model, int64_t &epoch,
                              bool &epoch_set, int64_t build_time_unix_s, bool stamps_late, bool *p_changed,
                              bool *burst_ended) {
  if (p.stratum == STRATUM_KOD) {
    // No sample and no reach bit. DENY / RSTR don't demobilise the source, against RFC 5905 7.4's MUST (a deliberate
    // deviation, docs/standards.md): a server that recovers is used again as soon as it answers with the time.
    this->no_sample_(Poller::NO_SAMPLE, p_changed);
    if (p.reference_id == KISS_RATE)
      return RxStatus::RX_STATUS_KOD_RATE;
    if (p.reference_id == KISS_DENY || p.reference_id == KISS_RSTR)
      return RxStatus::RX_STATUS_KOD_DENY;
    return RxStatus::RX_STATUS_KOD_OTHER;
  }
  if (p.leap == LEAP_UNSYNCHRONIZED || p.stratum >= STRATUM_UNSYNCHRONIZED) {
    this->no_sample_(Poller::NO_SAMPLE, p_changed);
    return RxStatus::RX_STATUS_NOT_SYNCHRONIZED;
  }
  // A server answering within its precision may fuzz t2 and t3 in either order: t3 < t2 is not rejected.
  if (ntp_short_to_s(p.root_delay) * 1e6 / 2.0 + ntp_short_to_s(p.root_dispersion) * 1e6 >= MAX_ROOT_DISTANCE_US) {
    this->no_sample_(Poller::NO_SAMPLE, p_changed);
    return RxStatus::RX_STATUS_BAD_DISTANCE;
  }
  this->poller_.on_reply(true);
  this->leap_ = p.leap;
  this->stratum_ = p.stratum;
  this->reference_id_ = p.reference_id;
#if NTP_HAS_SERVED
  this->sync_loop_ = this->is_loop_(p);
  if (this->sync_loop_) {
    this->no_sample_(Poller::NO_SAMPLE, p_changed);
    return RxStatus::RX_STATUS_SYNC_LOOP;
  }
#endif
  // Test 11a: a valid reply (its reach bit is set above) whose stamps the glue knows were held up (an ESP32 flash
  // write while the request was out) is no sample, as one that fails the spike test.
  if (stamps_late) {
    this->no_sample_(Poller::SPIKE, p_changed);
    return RxStatus::RX_STATUS_STAMPS_LATE;
  }
  // Test 11b: received before its request was sent (impossible on the raw clock: a stamping fault). The server did
  // answer, so the reach bit stays set; only the sample, whose delay would be wrong, is dropped (SPEC 1.1, 2.5).
  if (raw_rx < this->t1_) {
    this->no_sample_(Poller::NO_SAMPLE, p_changed);
    return RxStatus::RX_STATUS_BAD_TIMESTAMPS;
  }
  // The era pivot: the model's time once it is set, else the firmware's build time.
  const int64_t pivot = model.valid ? model.raw_to_utc(raw_rx).us / 1000000 : build_time_unix_s;
  const Sample s = this->sample_from_(p, raw_rx, pivot, epoch, epoch_set);
  this->last_sample_ = s;
  this->has_sample_ = true;
  this->last_offset_us_ = sample_offset_us(s, model, epoch);
  if (this->stats_.is_spike(s, this->ctx_->max_clock_error_ppm)) {
    this->no_sample_(Poller::SPIKE, p_changed);
    return RxStatus::RX_STATUS_SAMPLE_SPIKE;
  }
  *burst_ended = this->poller_.on_good_sample();
  bool stored = false;
  this->take_good_(s, model, epoch, p_changed, &stored);
  return stored ? RxStatus::RX_STATUS_SAMPLE_STORED : RxStatus::RX_STATUS_SAMPLE_NEW;
}

bool Source::flush_filter(const ModelSnapshot &model, int64_t epoch) {
  if (!this->filter_due_)
    return false;
  this->filter_due_ = false;
  const int n = this->filter_.size();
  if (n == 0)
    return false;
  const Sample s = median_sample(this->filter_.samples(), n, model.freq);
  this->filter_.clear();
  bool p_changed = false;
  this->enter_statistics_(s, model, epoch, &p_changed, !this->ctx_->frequency_known);
  return true;
}

bool Source::take_new_sample() {
  const bool b = this->new_sample_;
  this->new_sample_ = false;
  return b;
}

bool Source::take_ran_unreachable() {
  const bool b = this->ran_unreachable_;
  this->ran_unreachable_ = false;
  return b;
}

void Source::shift(double us) {
  this->stats_.shift(us);
  this->filter_.shift(us);
  this->last_sample_.y_us += us;
  // Its warning was about this leap second: it is no vote for another one (SPEC 6.6, the announcement is cleared).
  this->leap_ = LEAP_NONE;
}

SourceEstimate Source::estimate(int64_t now, const ModelSnapshot &model, int64_t epoch) const {
  return this->stats_.estimate(now, model, epoch, *this->ctx_);
}

void Source::no_sample_(double a, bool *p_changed) {
  *p_changed |= this->poller_.adjust(a);
  if (this->cfg_.filter > 0 && this->count_filter_poll_())
    this->filter_due_ = true;
}

bool Source::count_filter_poll_() {
  if (++this->filter_polls_ < this->cfg_.filter)
    return false;
  this->filter_polls_ = 0;
  return true;
}

#if NTP_HAS_SERVED
// SPEC 2.3: only while this clock is served can a server be synchronised to this device.
bool Source::is_loop_(const Packet &p) const {
  const SourceContext &c = *this->ctx_;
  if (!c.serving)
    return false;
  if (p.stratum >= 2) {
    for (int i = 0; i < c.local_refid_count; i++) {
      if (c.local_refids[i] != 0 && c.local_refids[i] == p.reference_id)
        return true;  // synchronised to one of our addresses
    }
  }
  // Our server's reply, from its last publish or the one before, on the model as it is or as it was before.
  for (const SourceContext::OwnReply &o : c.own) {
    if (!o.valid)
      continue;
    const uint32_t d = p.root_delay > o.root_delay ? p.root_delay - o.root_delay : o.root_delay - p.root_delay;
    const bool ts = p.reference_ts == o.reference_ts || (o.before_valid && p.reference_ts == o.reference_ts_before);
    if (p.stratum == o.stratum && p.reference_id == o.reference_id && ts && d <= 1)
      return true;
  }
  return false;
}
#endif

// SPEC 2.2 (RFC 5905 8).
Sample Source::sample_from_(const Packet &p, int64_t t4, int64_t pivot_unix_s, int64_t &epoch, bool &epoch_set) const {
  const SourceContext &c = *this->ctx_;
  const int64_t t1 = this->t1_;
  const int64_t t2 = ntp_to_unix_ns(p.receive_ts, pivot_unix_s).ns;
  const int64_t t3 = ntp_to_unix_ns(p.transmit_ts, pivot_unix_s).ns;
  const int64_t server_mid_ns = t2 / 2 + t3 / 2;
  if (!epoch_set) {
    epoch = server_mid_ns / 1000 - (t1 + t4) / 2;
    epoch_set = true;
  }
  Sample s;
  s.raw = t1 + (t4 - t1) / 2;
  s.y_us = double(server_mid_ns - (s.raw + epoch) * 1000) / 1000.0;
  const double round_trip = double(t4 - t1);
  const double delay = std::fabs(round_trip - double(t3 - t2) / 1000.0);
  s.delay_us = delay > c.local_precision_us ? delay : c.local_precision_us;
  s.dispersion_us = c.local_precision_us + precision_to_s(p.precision) * 1e6 + c.phi * round_trip;
  s.root_delay_us = ntp_short_to_s(p.root_delay) * 1e6;
  s.root_dispersion_us = ntp_short_to_s(p.root_dispersion) * 1e6;
  s.stratum = p.stratum;
  s.reference_id = p.reference_id;
  return s;
}

void Source::take_good_(const Sample &s, const ModelSnapshot &model, int64_t epoch, bool *p_changed, bool *stored) {
  if (this->cfg_.filter == 0) {
    this->enter_statistics_(s, model, epoch, p_changed);
    return;
  }
  this->filter_.add(s);
  if (!this->count_filter_poll_()) {
    *stored = true;
    return;
  }
  const Sample f = median_sample(this->filter_.samples(), this->filter_.size(), model.freq);
  this->filter_.clear();
  this->enter_statistics_(f, model, epoch, p_changed, !this->ctx_->frequency_known);
}

void Source::enter_statistics_(const Sample &s, const ModelSnapshot &model, int64_t epoch, bool *p_changed,
                               bool provisional) {
  // SPEC 1.1 (after RFC 5905 13): the interval grows while the source is predictable and shrinks when it isn't.
  const double y_pred = this->stats_.predict_y(s.raw, model, epoch);
  const Regression &r = this->stats_.regression();
  // The jitter is the fit's residual sd: what a prediction scatters by. The sample's distance (half its delay)
  // would hide the oscillator's wander; it stands in only while the fit has fewer than 3 samples.
  const double jitter = r.size() >= 3 && r.fitted() ? r.sd_us() : s.dispersion_us + s.delay_us / 2.0;
  const double z = (this->stats_.adjusted_y(s) - y_pred) / jitter;
  // A running mean of the signed misses: noise averages out, a wandering oscillator keeps missing one way.
  const double clipped = z > BIAS_CLIP ? BIAS_CLIP : z < -BIAS_CLIP ? -BIAS_CLIP : z;
  this->prediction_bias_ += BIAS_GAIN * (clipped - this->prediction_bias_);
  const uint32_t drops = r.runs_drops();
  this->stats_.add(s, s.root_delay_us + s.delay_us, s.root_dispersion_us + s.dispersion_us, model.freq * 1e6,
                   this->ctx_->local_precision_us, provisional);
  const bool trimmed = r.runs_drops() != drops;  // the oscillator wandered within the window
  const bool full = r.size() >= this->cfg_.poll_target;
  const double step = double(this->poller_.poll()) / (POLL_LIMIT_PER_TARGET * double(this->cfg_.poll_target));
  double a;
  if (std::fabs(z) > POLL_GATE) {
    a = -(2.0 * step < 1.0 ? 2.0 * step : 1.0);  // missed: shorter, twice as fast as it grows
  } else if (trimmed) {
    a = full ? 0.0 : -(2.0 * step < 1.0 ? 2.0 * step : 1.0);  // cut short by wander: shorter; else hold
  } else {
    a = full && std::fabs(this->prediction_bias_) <= MAX_BIAS ? step : 0.0;
  }
  *p_changed |= this->poller_.adjust(a);
  this->new_sample_ = true;
}

}  // namespace esphome::ntp::core

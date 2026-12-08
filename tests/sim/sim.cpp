#include "sim.h"

#include <cstdio>
#include <queue>

#include "../../components/ntp/ntp_packet.h"

namespace sim {

namespace {
uint64_t splitmix(uint64_t &x) {
  uint64_t z = (x += 0x9E3779B97F4A7C15ULL);
  z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
  z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
  return z ^ (z >> 31);
}
constexpr int64_t TRUE_UTC0 = 1795780800LL * 1000000;  // 2026-11-27 12:00 UTC: true time at t = 0
constexpr double PI = 3.141592653589793;

// The --verbose trace's words for a selection and its sources.
const char *select_state_str(SelectState s) {
  switch (s) {
    case SelectState::SELECT_STATE_NOT_CANDIDATE:
      return "not a candidate";
    case SelectState::SELECT_STATE_WAITS_STATS:
      return "waits for statistics";
    case SelectState::SELECT_STATE_FALSETICKER:
      return "falseticker";
    case SelectState::SELECT_STATE_UNTRUSTED:
      return "untrusted";
    case SelectState::SELECT_STATE_NONPREFERRED:
      return "not preferred";
    case SelectState::SELECT_STATE_DISTANT:
      return "distant";
    case SelectState::SELECT_STATE_CANDIDATE:
      return "candidate";
    case SelectState::SELECT_STATE_SELECTED:
      return "selected";
  }
  return "?";
}

const char *selection_outcome_str(SelectionOutcome o) {
  switch (o) {
    case SelectionOutcome::SELECTION_OUTCOME_NONE:
      return "none";
    case SelectionOutcome::SELECTION_OUTCOME_NO_CANDIDATES:
      return "no candidates";
    case SelectionOutcome::SELECTION_OUTCOME_WAITS_STATS:
      return "waits for statistics";
    case SelectionOutcome::SELECTION_OUTCOME_NO_MAJORITY:
      return "no majority";
    case SelectionOutcome::SELECTION_OUTCOME_NO_REQUIRED:
      return "no required source";
    case SelectionOutcome::SELECTION_OUTCOME_TOO_FEW_SOURCES:
      return "too few sources";
    case SelectionOutcome::SELECTION_OUTCOME_WAITS_UPDATE:
      return "waits for an update";
    case SelectionOutcome::SELECTION_OUTCOME_SELECTED:
      return "selected";
  }
  return "?";
}

const char *source_status_str(SourceStatus s) {
  switch (s) {
    case SourceStatus::SOURCE_STATUS_BAD_STATS:
      return "bad stats";
    case SourceStatus::SOURCE_STATUS_BAD_DISTANCE:
      return "bad distance";
    case SourceStatus::SOURCE_STATUS_JITTERY:
      return "jittery";
    case SourceStatus::SOURCE_STATUS_UNREACHABLE:
      return "unreachable";
    case SourceStatus::SOURCE_STATUS_OK:
      return "ok";
  }
  return "?";
}
}  // namespace

Rng::Rng(uint64_t seed) {
  uint64_t x = seed;
  this->s0_ = splitmix(x);
  this->s1_ = splitmix(x);
}

uint64_t Rng::next64() {
  uint64_t a = this->s0_, b = this->s1_;
  this->s0_ = b;
  a ^= a << 23;
  this->s1_ = a ^ b ^ (a >> 17) ^ (b >> 26);
  return this->s1_ + b;
}

double Rng::normal() {
  double u1 = 1.0 - this->uniform();
  double u2 = this->uniform();
  return std::sqrt(-2.0 * std::log(u1)) * std::cos(2.0 * PI * u2);
}

double Oscillator::freq_at_(double t_s) {
  return (this->cfg_.freq_ppm + this->cfg_.temp_amp_ppm * std::sin(2.0 * PI * t_s / this->cfg_.temp_period_s) +
          this->walk_) *
         1e-6;
}

double Oscillator::raw_at(int64_t t) {
  // 1 s segments of constant frequency.
  while (t >= this->t_seg_ + 1000000) {
    this->raw_seg_ += 1e6 * (1.0 + this->f_seg_);
    this->t_seg_ += 1000000;
    this->walk_ += this->cfg_.walk_ppm_per_sqrt_s * this->rng_.normal();
    this->f_seg_ = this->freq_at_(double(this->t_seg_) * 1e-6);
  }
  return this->raw_seg_ + double(t - this->t_seg_) * (1.0 + this->f_seg_);
}

PathConfig ethernet_path() {
  PathConfig p;
  p.base_us = 100.0;
  p.jitter_sd_us = 15.0;
  p.stamp_noise_mean_us = 10.0;
  p.loss = 0.001;
  return p;
}

PathConfig wifi_path() {
  PathConfig p;
  p.base_us = 1000.0;
  p.jitter_sd_us = 100.0;
  p.lognormal_median_us = 1500.0;
  p.lognormal_sigma = 0.8;
  p.spike_prob = 0.10;
  p.spike_min_us = 10000.0;
  p.spike_max_us = 100000.0;
  p.forward_extra_us = 500.0;
  p.cap_us = 100000.0;
  p.loss = 0.02;
  p.stamp_noise_mean_us = 30.0;
  return p;
}

namespace {

double path_delay(const PathConfig &p, Rng &rng, bool forward) {
  double d = p.base_us + p.jitter_sd_us * rng.normal();
  if (p.lognormal_median_us > 0.0)
    d += p.lognormal_median_us * std::exp(p.lognormal_sigma * rng.normal());
  if (rng.chance(p.spike_prob))
    d += rng.uniform(p.spike_min_us, p.spike_max_us);
  if (forward)
    d += p.forward_extra_us;
  if (d > p.cap_us)
    d = p.cap_us;
  if (d < p.base_us * 0.5)
    d = p.base_us * 0.5;
  return d;
}

enum class EvType : uint8_t { TICK, AT_SERVER, AT_CLIENT };
struct Event {
  int64_t t;
  uint64_t seq;
  EvType type;
  int server;
  uint8_t pkt[NTP_PACKET_SIZE];
};
struct Later {
  bool operator()(const Event &a, const Event &b) const { return a.t != b.t ? a.t > b.t : a.seq > b.seq; }
};

bool in_window(double t_s, double from, double until) {
  return from >= 0.0 && t_s >= from && (until < 0.0 || t_s < until);
}

// The stalls of the client's link over the whole run.
class Stalls {
 public:
  Stalls(const LinkStalls &cfg, uint64_t seed, double duration_s) {
    if (cfg.mean_gap_s <= 0.0)
      return;
    Rng rng(seed);
    const double last = cfg.until_s >= 0.0 && cfg.until_s < duration_s ? cfg.until_s : duration_s;
    for (double t = rng.exponential(cfg.mean_gap_s); t <= last; t += rng.exponential(cfg.mean_gap_s)) {
      const double end = t + rng.uniform(cfg.min_s, cfg.max_s);
      this->windows_.push_back({int64_t(t * 1e6), int64_t(end * 1e6)});
      t = end;
    }
  }
  // When a packet that reaches the client's link at t gets through it.
  int64_t pass(int64_t t) const {
    for (const Window &w : this->windows_) {
      if (t < w.start)
        break;
      if (t < w.end)
        return w.end;
    }
    return t;
  }

 private:
  struct Window {
    int64_t start, end;
  };
  std::vector<Window> windows_;
};

}  // namespace

Result run(const Scenario &sc, bool verbose) {
  Rng rng(sc.seed);
  Rng osc_rng(sc.seed * 7919 + 1);
  Rng core_rng(sc.seed * 104729 + 3);
  Oscillator osc(sc.osc, osc_rng);
  const Stalls stalls(sc.stalls, sc.seed * 15485863 + 5, sc.duration_s);
  const int ns = int(sc.servers.size());

  ClientConfig cc = sc.client;
  cc.build_time_unix_s = (TRUE_UTC0 + int64_t(sc.initial_guess_error_s * 1e6)) / 1000000;
  ClientCore core(cc, core_rng, int64_t(osc.raw_at(0)));
  std::vector<int> idx(size_t(ns), -1);
  for (int i = 0; i < ns; i++) {
    SourceConfig s = sc.source;
    s.prefer = sc.servers[size_t(i)].prefer;
    idx[size_t(i)] = core.add_source(s, int64_t(osc.raw_at(0)));
  }

  Result res;
  res.ever_selected_after_settle.assign(size_t(ns), 0);
  res.sent_per_server.assign(size_t(ns), 0);
  res.polls_after_deny.assign(size_t(ns), -1);
  res.poll_at_rate.assign(size_t(ns), -1);
  res.gap_after_rate_s.assign(size_t(ns), -1.0);
  std::vector<int64_t> rate_rx_raw(size_t(ns), -1);
  std::vector<bool> kod_rate_done(size_t(ns), false), kod_deny_done(size_t(ns), false);

  std::priority_queue<Event, std::vector<Event>, Later> q;
  uint64_t seq = 0;
  auto push = [&](int64_t t, EvType type, int server, const uint8_t *pkt) {
    Event e{};
    e.t = t;
    e.seq = seq++;
    e.type = type;
    e.server = server;
    if (pkt != nullptr)
      for (size_t k = 0; k < NTP_PACKET_SIZE; k++)
        e.pkt[k] = pkt[k];
    q.push(e);
  };
  push(0, EvType::TICK, -1, nullptr);

  // --verbose: every selection whose outcome, or what it made of a source, differs from the one before.
  std::string last_selection;
  auto show_selection = [&](double t_s) {
    if (!verbose)
      return;
    const SelectionReport &rep = core.selection_report();
    std::string line = selection_outcome_str(rep.outcome);
    for (int k = 0; k < ns; k++) {
      const SourceReport &sr = rep.sources[idx[size_t(k)]];
      line += std::string("; ") + sc.servers[size_t(k)].name + ": " +
              (sr.state == SelectState::SELECT_STATE_NOT_CANDIDATE ? source_status_str(sr.status)
                                                                   : select_state_str(sr.state));
    }
    if (line == last_selection)
      return;
    last_selection = line;
    std::printf("  t=%9.3fs selection: %s\n", t_s, line.c_str());
    for (int k = 0; k < ns; k++) {
      const SourceReport &sr = rep.sources[idx[size_t(k)]];
      if (sr.status != SourceStatus::SOURCE_STATUS_BAD_STATS)
        std::printf("               %-6s offset %+.6f s +- %.6f s, jitter %.6f s\n", sc.servers[size_t(k)].name.c_str(),
                    sr.offset_us * 1e-6, sr.distance_us * 1e-6, sr.jitter_us * 1e-6);
    }
  };

  const int64_t end = int64_t(sc.duration_s * 1e6);
  int64_t prev_utc = INT64_MIN;
  uint32_t prev_gen = 0;
  const int limit = cc.discipline.step_limit;

  while (!q.empty()) {
    Event e = q.top();
    q.pop();
    if (e.t > end)
      break;
    const double t_s = double(e.t) * 1e-6;
    if (e.type == EvType::TICK) {
      int64_t raw = int64_t(osc.raw_at(e.t));
      core.tick(raw);
      int i;
      while ((i = core.next_due(raw)) >= 0) {
        int server = -1;
        for (int k = 0; k < ns; k++)
          if (idx[size_t(k)] == i)
            server = k;
        uint8_t req[NTP_PACKET_SIZE];
        // t1 stamped a little before the packet really leaves.
        const PathConfig &p = sc.servers[size_t(server)].path;
        core.make_request(i, raw, req);
        show_selection(t_s);
        res.requests++;
        res.sent_per_server[size_t(server)]++;
        if (res.polls_after_deny[size_t(server)] >= 0)
          res.polls_after_deny[size_t(server)]++;
        if (rate_rx_raw[size_t(server)] >= 0 && res.gap_after_rate_s[size_t(server)] < 0.0)
          res.gap_after_rate_s[size_t(server)] = double(raw - rate_rx_raw[size_t(server)]) / 1e6;
        if (rng.chance(p.loss))
          continue;
        double fwd = path_delay(p, rng, true) + rng.exponential(p.stamp_noise_mean_us);
        push(stalls.pass(e.t) + int64_t(fwd), EvType::AT_SERVER, server, req);
      }

      ModelSnapshot m = core.published().load();
      int64_t utc = m.raw_to_utc(raw).us;
      if (prev_utc != INT64_MIN && utc <= prev_utc)
        res.monotonic = false;
      prev_utc = utc;
      if (m.generation != prev_gen) {
        res.steps += int(m.generation - prev_gen);
        // updates counts the step's update; a step is allowed while updates-before-it < limit.
        if (limit >= 0 && core.discipline().updates() > limit)
          res.steps_after_limit++;
        prev_gen = m.generation;
      }
      ClientStatus st = core.status(raw);
      TickRecord r;
      r.t_s = t_s;
      r.err_us = m.utc_minus(raw, esphome::ntp::core::UtcUs{TRUE_UTC0 + e.t});
      r.bound_us = m.error_us(raw);
      r.state = st.state;
      r.generation = m.generation;
      r.updates = st.updates;
      r.selected = -1;
      for (int k = 0; k < ns; k++)
        if (idx[size_t(k)] == st.selected)
          r.selected = k;
      r.jitter_us = st.jitter_us;
      r.poll = st.poll;
      res.ticks.push_back(r);
      if (r.selected >= 0 && t_s >= sc.settle_s && core.source(st.selected).selected)
        res.ever_selected_after_settle[size_t(r.selected)]++;
      if (verbose && (e.t % (600LL * 1000000) == 0 || (t_s < 300.0 && e.t % (10LL * 1000000) == 0))) {
        const Regression *reg = st.selected >= 0 ? &core.source(st.selected).regression() : nullptr;
        std::printf("  t=%7.0fs %-8s err=%10.1fus bound=%10.1fus freq=%8.3fppm (osc %+.3f) skew=%.3f sel=%d poll=%d "
                    "jit=%.1fus reg n=%d span=%.0fs runs-drops=%u\n",
                    t_s, sync_state_str(st.state), r.err_us, r.bound_us, st.freq_ppm, osc.freq_ppm(), st.skew_ppm,
                    r.selected, int(st.poll), st.jitter_us, reg ? reg->size() : 0,
                    reg ? double(reg->newest_raw() - reg->oldest_raw()) * 1e-6 : 0.0, reg ? reg->runs_drops() : 0u);
      }
      push(e.t + 1000000, EvType::TICK, -1, nullptr);
    } else if (e.type == EvType::AT_SERVER) {
      const ServerConfig &sv = sc.servers[size_t(e.server)];
      if (in_window(t_s, sv.down_from_s, sv.down_until_s))
        continue;
      Packet req;
      decode(e.pkt, NTP_PACKET_SIZE, req);
      Packet p;
      p.version = req.version;
      p.mode = Mode::MODE_SERVER;
      p.stratum = sv.stratum;
      p.poll = req.poll;
      p.precision = -20;
      p.root_delay = s_to_ntp_short(0.0002);
      p.root_dispersion = s_to_ntp_short(0.0002);
      p.reference_id = make_refid('S', 'I', 'M', char('0' + e.server));
      p.origin_ts = req.transmit_ts;
      double now_us = double(TRUE_UTC0 + e.t) + sv.bias_us + sv.noise_sd_us * rng.normal();
      int64_t t2_ns = int64_t(now_us * 1000.0);
      int64_t t3_ns = t2_ns + int64_t(sv.proc_us * 1000.0);
      p.reference_ts = unix_ns_to_ntp(UnixNs{t2_ns - 16000000000LL});
      p.receive_ts = unix_ns_to_ntp(UnixNs{t2_ns});
      p.transmit_ts = unix_ns_to_ntp(UnixNs{t3_ns});
      if (sv.kod_rate_at_s >= 0.0 && t_s >= sv.kod_rate_at_s && !kod_rate_done[size_t(e.server)]) {
        kod_rate_done[size_t(e.server)] = true;
        p.stratum = 0;
        p.reference_id = KISS_RATE;
      }
      if (sv.kod_deny_at_s >= 0.0 && t_s >= sv.kod_deny_at_s && !kod_deny_done[size_t(e.server)]) {
        kod_deny_done[size_t(e.server)] = true;
        p.stratum = 0;
        p.reference_id = KISS_DENY;
      }
      uint8_t out[NTP_PACKET_SIZE];
      encode(p, out);
      if (rng.chance(sv.path.loss))
        continue;
      double back = path_delay(sv.path, rng, false) + rng.exponential(sv.path.stamp_noise_mean_us);
      push(stalls.pass(e.t + int64_t(sv.proc_us) + int64_t(back)), EvType::AT_CLIENT, e.server, out);
    } else {
      int64_t raw = int64_t(osc.raw_at(e.t));
      RxStatus st = core.on_response(idx[size_t(e.server)], e.pkt, NTP_PACKET_SIZE, raw);
      res.replies++;
      if (st == RxStatus::RX_STATUS_KOD_DENY)
        res.polls_after_deny[size_t(e.server)] = 0;
      if (st == RxStatus::RX_STATUS_KOD_RATE) {
        res.poll_at_rate[size_t(e.server)] = core.source(idx[size_t(e.server)]).poll();
        rate_rx_raw[size_t(e.server)] = raw;
      }
      if (st == RxStatus::RX_STATUS_SAMPLE_SPIKE)
        res.spikes++;
      if (res.selectable_s < 0.0 && core.source(idx[size_t(e.server)]).has_stats())
        res.selectable_s = t_s;
      show_selection(t_s);
    }
  }
  for (int k = 0; k < ns; k++)
    res.final_poll.push_back(core.source(idx[size_t(k)]).poll());
  return res;
}

}  // namespace sim

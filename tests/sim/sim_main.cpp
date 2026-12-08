// ntp_sim: runs the scenarios, prints the results table, checks the scenarios' targets.
//
//   ntp_sim                      all scenarios
//   ntp_sim --scenario wifi_1    one (substring match)
//   ntp_sim --verbose            a timeline per scenario
//   ntp_sim --seed N             a different seed for every scenario (the targets should still hold)
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "sim.h"

using namespace sim;

namespace {

struct Stats {
  double mean{0}, rms{0}, p50{0}, p95{0}, max{0};
  int n{0};
};

Stats stats(std::vector<double> v) {
  Stats s;
  s.n = int(v.size());
  if (v.empty())
    return s;
  double sum = 0, sq = 0;
  for (double x : v) {
    sum += x;
    sq += x * x;
  }
  s.mean = sum / double(v.size());
  s.rms = std::sqrt(sq / double(v.size()));
  for (double &x : v)
    x = std::fabs(x);
  std::sort(v.begin(), v.end());
  s.p50 = v[v.size() / 2];
  s.p95 = v[size_t(double(v.size() - 1) * 0.95)];
  s.max = v.back();
  return s;
}

struct Targets {
  double converge_s{-1};  // reach |err| < converge_us and stay there (until disturb_at) within this
  double converge_us{1000.0};
  double p95_us{-1};        // steady-state p95 |err|
  int never_selected{-1};   // this server must never be selected after settle
  bool holdover{false};     // error within the bound during holdover; HOLDOVER then UNSYNCED
  int kod_rate_server{-1};  // its next poll 4 intervals later than usual, once; its poll never above max_poll
  int kod_deny_server{-1};  // polled on after its one DENY (not RFC 5905 7.4's demobilization)
  double sync_s{-1};        // SYNCED for the first time within this long after a server became selectable
};

struct Case {
  Scenario sc;
  Targets tg;
};

ServerConfig server(const std::string &name, double bias_us, const PathConfig &path) {
  ServerConfig s;
  s.name = name;
  s.bias_us = bias_us;
  s.path = path;
  return s;
}

std::vector<Case> scenarios() {
  std::vector<Case> out;
  {
    Case c;
    c.sc.name = "eth_1";
    c.sc.description = "Ethernet, one server (on the LAN), +20 ppm crystal, boot 3 days off";
    c.sc.servers = {server("ha", 0.0, ethernet_path())};
    c.tg.converge_s = 120;
    c.tg.p95_us = 150;
    out.push_back(c);
  }
  {
    Case c;
    c.sc.name = "eth_3";
    c.sc.description = "Ethernet, three servers biased +15/-10/+5 us, -35 ppm crystal";
    c.sc.osc.freq_ppm = -35.0;
    c.sc.servers = {server("a", 15, ethernet_path()), server("b", -10, ethernet_path()),
                    server("c", 5, ethernet_path())};
    c.sc.seed = 2;
    c.tg.converge_s = 120;
    c.tg.p95_us = 150;
    out.push_back(c);
  }
  {
    Case c;
    c.sc.name = "wifi_1";
    c.sc.description = "Wi-Fi (lognormal 2-100 ms, 10 % spikes, 0.5 ms asymmetry, 2 % loss), one server";
    c.sc.servers = {server("ha", 0.0, wifi_path())};
    c.sc.seed = 3;
    c.sc.settle_s = 1800;
    c.tg.converge_us = 2000;  // reported, not a target (the Wi-Fi target is the p95)
    c.tg.p95_us = 2000;
    out.push_back(c);
  }
  {
    Case c;
    c.sc.name = "wifi_3";
    c.sc.description = "Wi-Fi, three servers; the third goes away after 3 h";
    c.sc.servers = {server("a", 15, wifi_path()), server("b", -10, wifi_path()), server("c", 5, wifi_path())};
    c.sc.servers[2].down_from_s = 3 * 3600;
    c.sc.seed = 4;
    c.sc.settle_s = 1800;
    c.tg.converge_us = 2000;  // reported, not a target (the Wi-Fi target is the p95)
    c.tg.p95_us = 2000;
    out.push_back(c);
  }
  {
    Case c;
    c.sc.name = "eth_falseticker";
    c.sc.description = "Ethernet, three servers, one lies by +50 ms (and is marked prefer)";
    c.sc.servers = {server("a", 0, ethernet_path()), server("liar", 50000, ethernet_path()),
                    server("c", 10, ethernet_path())};
    c.sc.servers[1].prefer = true;
    c.sc.seed = 5;
    c.tg.p95_us = 150;
    c.tg.never_selected = 1;
    out.push_back(c);
  }
  {
    Case c;
    c.sc.name = "eth_holdover";
    c.sc.description = "Ethernet, two servers, both gone after 3 h; 1.5 h of holdover";
    c.sc.servers = {server("a", 0, ethernet_path()), server("b", 5, ethernet_path())};
    for (auto &s : c.sc.servers)
      s.down_from_s = 3 * 3600;
    c.sc.duration_s = 4.5 * 3600;
    c.sc.disturb_at_s = 3 * 3600;
    c.sc.seed = 6;
    c.tg.converge_s = 120;
    c.tg.p95_us = 150;
    c.tg.holdover = true;
    out.push_back(c);
  }
  {
    Case c;
    c.sc.name = "wifi_holdover";
    c.sc.description = "Wi-Fi, one server, gone after 3 h; 1.5 h of holdover";
    c.sc.servers = {server("ha", 0, wifi_path())};
    c.sc.servers[0].down_from_s = 3 * 3600;
    c.sc.duration_s = 4.5 * 3600;
    c.sc.disturb_at_s = 3 * 3600;
    c.sc.settle_s = 1800;
    c.sc.seed = 7;
    c.tg.p95_us = 2000;
    c.tg.holdover = true;
    out.push_back(c);
  }
  {
    Case c;
    c.sc.name = "eth_kod";
    c.sc.description = "Ethernet, three servers: one sends KoD RATE at 1 h, another KoD DENY at 2 h";
    c.sc.servers = {server("a", 0, ethernet_path()), server("b", 5, ethernet_path()), server("c", -5, ethernet_path())};
    c.sc.servers[0].kod_rate_at_s = 3600;
    c.sc.servers[1].kod_deny_at_s = 7200;
    c.sc.source.max_poll = 5;
    c.sc.seed = 8;
    c.tg.p95_us = 150;
    c.tg.kod_rate_server = 0;
    c.tg.kod_deny_server = 1;
    out.push_back(c);
  }
  {
    Case c;
    c.sc.name = "eth_saved_freq";
    c.sc.description = "Ethernet, one server, frequency known from an earlier run (+20 ppm, 1 ppm skew)";
    c.sc.servers = {server("ha", 0.0, ethernet_path())};
    c.sc.client.initial_freq = -20e-6;  // UTC per raw: the crystal runs fast
    c.sc.client.initial_freq_skew = esphome::ntp::core::Ppm{1.0};
    c.sc.seed = 9;
    c.tg.converge_s = 60;
    c.tg.p95_us = 150;
    out.push_back(c);
  }
  {
    // A device booting on a bad Wi-Fi link.
    Case c;
    c.sc.name = "wifi_boot_stalls";
    c.sc.description = "Wi-Fi that stalls for seconds, boot 415 s off, three servers and one that never answers";
    c.sc.servers = {server("v4", 0, wifi_path()), server("v6", 0, wifi_path()), server("ha", 300, wifi_path()),
                    server("pool", 0, wifi_path())};
    c.sc.servers[0].stratum = c.sc.servers[1].stratum = 1;
    c.sc.servers[3].down_from_s = 0;
    c.sc.stalls.mean_gap_s = 3;
    c.sc.stalls.min_s = 4;
    c.sc.stalls.max_s = 16;
    c.sc.stalls.until_s = 1500;
    c.sc.initial_guess_error_s = -415;
    c.sc.client.discipline.max_step_us = 1000e6;
    c.sc.duration_s = 3600;
    c.sc.settle_s = 2400;
    c.sc.seed = 29;
    c.tg.sync_s = 45;         // a poll and a stall: the selection waits for the next sample too
    c.tg.converge_us = 5000;  // reported, not a target
    c.tg.p95_us = 3000;
    out.push_back(c);
  }
  return out;
}

struct Outcome {
  bool pass{true};
  std::string why;
  void fail(const char *fmt, double a, double b = 0) {
    char buf[200];
    std::snprintf(buf, sizeof(buf), fmt, a, b);
    if (!this->why.empty())
      this->why += "; ";
    this->why += buf;
    this->pass = false;
  }
};

bool run_case(const Case &c, bool verbose, uint64_t seed_override) {
  Scenario sc = c.sc;
  if (seed_override != 0)
    sc.seed = sc.seed * 1000003 + seed_override;
  std::printf("\n== %s: %s (seed %llu)\n", sc.name.c_str(), sc.description.c_str(), (unsigned long long) sc.seed);
  Result r = run(sc, verbose);
  const Targets &tg = c.tg;
  Outcome o;

  double steady_end = sc.disturb_at_s >= 0 ? sc.disturb_at_s : sc.duration_s + 1;
  std::vector<double> errs, jits;
  for (const auto &t : r.ticks) {
    if (t.t_s >= sc.settle_s && t.t_s < steady_end) {
      errs.push_back(t.err_us);
      jits.push_back(t.jitter_us);
    }
  }
  Stats es = stats(errs);
  double jit_mean = 0;
  for (double j : jits)
    jit_mean += j;
  jit_mean = jits.empty() ? 0 : jit_mean / double(jits.size());

  // Converged: the first time after which |err| stays below converge_us until steady_end.
  double conv = -1;
  for (size_t i = r.ticks.size(); i-- > 0;) {
    const auto &t = r.ticks[i];
    if (t.t_s >= steady_end)
      continue;
    if (std::fabs(t.err_us) >= tg.converge_us)
      break;
    conv = t.t_s;
  }
  double first_sync = -1;
  for (const auto &t : r.ticks)
    if (t.state == SyncState::SYNC_STATE_SYNCED) {
      first_sync = t.t_s;
      break;
    }

  std::printf("   first SYNCED at %.0f s; |err| < %.0f us from %.0f s on\n", first_sync, tg.converge_us, conv);
  std::printf("   steady state (%.0f s .. %.0f s): |err| p50 %.1f us, p95 %.1f us, max %.1f us; mean %+.1f us, "
              "rms %.1f us; reported jitter %.1f us\n",
              sc.settle_s, std::min(steady_end, sc.duration_s), es.p50, es.p95, es.max, es.mean, es.rms, jit_mean);
  std::printf("   %u requests, %u replies, %u delay spikes dropped, %d step(s), final poll", r.requests, r.replies,
              r.spikes, r.steps);
  for (size_t k = 0; k < r.final_poll.size(); k++)
    std::printf(" %s=%d", sc.servers[k].name.c_str(), int(r.final_poll[k]));
  std::printf("\n");

  if (!r.monotonic)
    o.fail("model UTC went backwards", 0);
  if (r.steps_after_limit > 0)
    o.fail("%.0f step(s) after the step limit", r.steps_after_limit);
  if (tg.converge_s >= 0 && (conv < 0 || conv > tg.converge_s))
    o.fail("converged at %.0f s, target %.0f s", conv, tg.converge_s);
  if (tg.sync_s >= 0) {
    std::printf("   a server was selectable (3 samples) from %.1f s on\n", r.selectable_s);
    if (r.selectable_s < 0 || first_sync < 0 || first_sync - r.selectable_s > tg.sync_s)
      o.fail("first SYNCED %.0f s after a server was selectable, target %.0f s", first_sync - r.selectable_s,
             tg.sync_s);
  }
  if (tg.p95_us >= 0 && !(es.p95 < tg.p95_us))
    o.fail("p95 %.1f us, target < %.0f us", es.p95, tg.p95_us);
  if (tg.never_selected >= 0) {
    int n = r.ever_selected_after_settle[size_t(tg.never_selected)];
    std::printf("   %s selected in %d ticks after settling\n", sc.servers[size_t(tg.never_selected)].name.c_str(), n);
    if (n > 0)
      o.fail("falseticker selected in %.0f ticks", n);
  }
  if (tg.holdover) {
    double t_h = sc.disturb_at_s;
    double worst_ratio = 0, err_1h = 0, bound_1h = 0, t_holdover = -1, t_unsynced = -1;
    bool within = true;
    for (const auto &t : r.ticks) {
      if (t.t_s < t_h)
        continue;
      if (std::fabs(t.err_us) > t.bound_us)
        within = false;
      double ratio = std::fabs(t.err_us) / t.bound_us;
      worst_ratio = std::max(worst_ratio, ratio);
      if (t_holdover < 0 && t.state == SyncState::SYNC_STATE_HOLDOVER)
        t_holdover = t.t_s;
      if (t_unsynced < 0 && t.state == SyncState::SYNC_STATE_UNSYNCED)
        t_unsynced = t.t_s;
      if (std::fabs(t.t_s - (t_h + 3600)) < 0.5) {
        err_1h = t.err_us;
        bound_1h = t.bound_us;
      }
    }
    double err_at_h = 0;
    for (const auto &t : r.ticks)
      if (std::fabs(t.t_s - t_h) < 0.5)
        err_at_h = t.err_us;
    std::printf("   holdover: HOLDOVER %.0f s and UNSYNCED %.0f s after the servers went; after 1 h: err %+.1f us "
                "(drift %+.1f us), bound %.1f us; worst |err|/bound %.2f\n",
                t_holdover - t_h, t_unsynced - t_h, err_1h, err_1h - err_at_h, bound_1h, worst_ratio);
    if (!within)
      o.fail("error outside its bound in holdover (worst ratio %.2f)", worst_ratio);
    if (t_holdover < 0 || t_holdover - t_h > 600)
      o.fail("no HOLDOVER within 10 min (%.0f s)", t_holdover - t_h);
    if (t_unsynced < 0 || t_unsynced - t_h > 3600 + 600)
      o.fail("no UNSYNCED after holdover (%.0f s)", t_unsynced - t_h);
  }
  if (tg.kod_rate_server >= 0) {
    int p = r.final_poll[size_t(tg.kod_rate_server)];
    int at = r.poll_at_rate[size_t(tg.kod_rate_server)];
    double gap = r.gap_after_rate_s[size_t(tg.kod_rate_server)];
    std::printf("   KoD RATE: %s at poll %d, next poll %.0f s later, ends at poll %d (max_poll %d)\n",
                sc.servers[size_t(tg.kod_rate_server)].name.c_str(), at, gap, p, int(sc.source.max_poll));
    // The usual interval plus 4 intervals, all made up to 2 % longer; the
    // oscillator's ppm don't matter.
    const double iv = at >= 0 ? std::ldexp(1.0, at) : 0.0;
    if (at < 0 || gap < 4.99 * iv - 1.0 || gap > 5.11 * iv + 1.0)
      o.fail("RATE'd source: next poll %.0f s after the RATE at poll %.0f (want 5-5.1 intervals)", gap, at);
    if (p > sc.source.max_poll)
      o.fail("RATE'd source at poll %.0f, above max_poll", p);
  }
  if (tg.kod_deny_server >= 0) {
    int after = r.polls_after_deny[size_t(tg.kod_deny_server)];
    std::printf("   KoD DENY: %s polled %d times after it (polled on)\n",
                sc.servers[size_t(tg.kod_deny_server)].name.c_str(), after);
    if (after <= 0)
      o.fail("DENY'd source: %.0f polls after the DENY (-1: no DENY seen)", after);
  }
  std::printf("   %s%s%s\n", o.pass ? "PASS" : "FAIL", o.pass ? "" : ": ", o.why.c_str());
  return o.pass;
}

}  // namespace

int main(int argc, char **argv) {
  const char *only = nullptr;
  bool verbose = false;
  uint64_t seed = 0;
  for (int i = 1; i < argc; i++) {
    if (std::strcmp(argv[i], "--scenario") == 0 && i + 1 < argc)
      only = argv[++i];
    else if (std::strcmp(argv[i], "--verbose") == 0)
      verbose = true;
    else if (std::strcmp(argv[i], "--seed") == 0 && i + 1 < argc)
      seed = std::strtoull(argv[++i], nullptr, 10);
    else {
      std::fprintf(stderr, "usage: ntp_sim [--scenario NAME] [--verbose] [--seed N]\n");
      return 2;
    }
  }
  int run = 0, failed = 0;
  for (const Case &c : scenarios()) {
    if (only != nullptr && c.sc.name.find(only) == std::string::npos)
      continue;
    run++;
    if (!run_case(c, verbose, seed))
      failed++;
  }
  std::printf("\n%d scenarios, %d failed\n", run, failed);
  return run > 0 && failed == 0 ? 0 : 1;
}

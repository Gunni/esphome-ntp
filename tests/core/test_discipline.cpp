// The clock discipline (SPEC 6.2-6.5, 6.8) and the client's states around it (6.2 build time, 6.7).
#include <cmath>

#include "../../components/ntp/client_core.h"
#include "../../components/ntp/discipline.h"
#include "mini_test.h"
#include "test_util.h"

using namespace esphome::ntp::core;

namespace {
constexpr int64_t S = 1000000;
constexpr int64_t UTC0 = 1795780800LL * S;

Combined estimate(double offset_us, double freq = 0.0, double skew_ppm = 1.0, double sd_us = 10.0) {
  Combined c;
  c.ok = true;
  c.offset_us = offset_us;
  c.freq = freq;
  c.freq_valid = true;
  c.freq_sd_ppm = skew_ppm / 3.0;
  c.skew_ppm = skew_ppm;
  c.distance_us = 500.0;
  c.offset_sd_us = sd_us;
  c.selected = 0;
  c.used = 1;
  return c;
}
}  // namespace

TEST_CASE("discipline: the first update steps, whatever the offset; later ones slew under S_thr") {
  Discipline d;
  d.init(DisciplineConfig{}, 0, UtcUs{UTC0}, 0.0, Ppm{1e6});
  CHECK(!d.model().valid && d.model().err0_us >= 1e9);
  double step = 0.0;
  CHECK(d.update(10 * S, estimate(30.0), &step) == UpdateResult::UPDATE_RESULT_STEPPED);
  CHECK(step == 30.0 && d.model().valid && d.model().generation == 1);
  CHECK(d.update(26 * S, estimate(500.0)) == UpdateResult::UPDATE_RESULT_SLEWED);
  CHECK(d.model().generation == 1);
  CHECK(d.update(42 * S, estimate(2e6)) == UpdateResult::UPDATE_RESULT_STEPPED);  // within S_lim = 3 updates
  CHECK(d.updates() == 3);
  CHECK(d.update(58 * S, estimate(2e6)) == UpdateResult::UPDATE_RESULT_SLEWED);  // the 4th: no more steps
  // S_lim = -1: always.
  DisciplineConfig always;
  always.step_limit = -1;
  Discipline a;
  a.init(always, 0, UtcUs{UTC0}, 0.0, Ppm{1e6});
  for (int k = 0; k < 10; k++)
    CHECK(a.update((k + 1) * 16 * S, estimate(k == 0 ? 0.0 : 2e6)) == UpdateResult::UPDATE_RESULT_STEPPED);
}

TEST_CASE("discipline: the slew's duration: max(1 s, K (sd / 2) dt / |theta|, |theta| / R_slew) (SPEC 6.4)") {
  DisciplineConfig cfg;
  Discipline d;
  d.init(cfg, 0, UtcUs{UTC0}, 0.0, Ppm{1e6});
  d.update(0, estimate(0.0));
  // dt 64 s, sd 100 µs, theta 200 µs: 3 * 50 * 64 / 200 = 48 s.
  d.update(64 * S, estimate(200.0, 0.0, 1.0, 100.0));
  CHECK_NEAR(double(d.model().slew_end - 64 * S) * 1e-6, 48.0, 1e-5);
  CHECK_NEAR(d.model().pending_slew_us(64 * S), 200.0, 1e-6);
  // A large, certain offset: as fast as R_slew allows (0.5 s at 1/12: 6 s).
  d.update(128 * S, estimate(5e5, 0.0, 1.0, 0.1));
  CHECK_NEAR(double(d.model().slew_end - 128 * S) * 1e-6, 6.0, 1e-5);
  // Small and certain: 1 s.
  d.update(192 * S, estimate(5.0, 0.0, 1.0, 0.01));
  CHECK_NEAR(double(d.model().slew_end - 192 * S) * 1e-6, 1.0, 1e-5);
  // Under 1 ns: at once.
  d.update(256 * S, estimate(1e-4));
  CHECK(d.model().slew_end == 256 * S && d.model().pending_slew_us(256 * S) == 0.0);
}

TEST_CASE("discipline: frequency by a scalar Kalman update with wander and spread (SPEC 6.3)") {
  DisciplineConfig cfg;
  Discipline d;
  d.init(cfg, 0, UtcUs{UTC0}, 0.0, Ppm{2.0});  // a saved frequency 0 +/- 2 ppm
  d.update(0, estimate(0.0, 10e-6, 1.0));
  // dt 0: prior 4, measurement 1: g = 0.8; f = 8 ppm; s^2 = 4 * 1 / 5 + 0.8 * 0.2 * 10^2 = 16.8.
  CHECK_NEAR(d.model().freq, 8e-6, 1e-12);
  CHECK_NEAR(d.freq_skew_ppm(), std::sqrt(16.8), 1e-9);
  CHECK_NEAR(d.residual_freq(), 2e-6, 1e-12);
  // 1000 s later the prior has grown by omega (1 ppm) in quadrature.
  const double sp2 = 16.8 + 1.0, sm2 = 0.25;
  d.update(1000 * S, estimate(0.0, 8e-6, 0.5));
  CHECK_NEAR(d.model().freq, 8e-6, 1e-12);
  CHECK_NEAR(d.freq_skew_ppm(), std::sqrt(sp2 * sm2 / (sp2 + sm2)), 1e-9);
  // A measurement bound over B_upd carries nothing.
  const double f = d.model().freq;
  d.update(1100 * S, estimate(0.0, 100e-6, 2000.0));
  CHECK(d.model().freq == f && d.residual_freq() == 0.0);
  // Over F_max: refused, the phase still corrected.
  Discipline e;
  e.init(cfg, 0, UtcUs{UTC0}, 0.0, Ppm{1e6});
  e.update(0, estimate(0.0, 600e-6, 1.0));
  CHECK(e.model().freq == 0.0 && e.frequency_refusals() == 1 && e.updates() == 1);
  // The new frequency applies from the update's anchor on.
  Discipline g2;
  g2.init(cfg, 0, UtcUs{UTC0}, 0.0, Ppm{1e6});
  g2.update(100 * S, estimate(0.0, 20e-6, 1.0));
  CHECK_NEAR(g2.model().utc_minus(200 * S, UtcUs{UTC0 + 200 * S}), 100e6 * 20e-6, 1e-6);
}

TEST_CASE("discipline: a start frequency beyond F_max starts at F_max, so an update within F_max is taken (SPEC 6.1)") {
  // A frequency saved under a larger max_frequency, with a small bound: the gain keeps the update near it.
  DisciplineConfig cfg;
  cfg.max_frequency = 100e-6;
  Discipline d;
  d.init(cfg, 0, UtcUs{UTC0}, 300e-6, Ppm{0.1});
  CHECK(d.model().freq == 100e-6);
  d.update(0, estimate(0.0, 50e-6, 1.0));
  CHECK(d.frequency_refusals() == 0 && d.model().freq < 100e-6 && d.model().freq > 50e-6);
  Discipline n;
  n.init(cfg, 0, UtcUs{UTC0}, -300e-6, Ppm{0.1});
  CHECK(n.model().freq == -100e-6);
  // Within F_max it is kept as it is.
  Discipline k;
  k.init(cfg, 0, UtcUs{UTC0}, 40e-6, Ppm{0.1});
  CHECK(k.model().freq == 40e-6);
}

TEST_CASE("discipline: the error bound grows at skew + residual + omega from the combination's distance") {
  Discipline d;
  d.init(DisciplineConfig{}, 0, UtcUs{UTC0}, 0.0, Ppm{1e6});
  d.update(0, estimate(0.0, 0.0, 1.0));
  const ModelSnapshot &m = d.model();
  CHECK_NEAR(m.err0_us, 500.0, 0.0);
  CHECK_NEAR(m.err_rate, (d.freq_skew_ppm() + std::fabs(d.residual_freq()) * 1e6 + 1.0) * 1e-6, 1e-15);
  CHECK_NEAR(m.error_us(1000 * S), 500.0 + m.err_rate * 1e9, 1e-6);
  // A later update with another frequency: the residual is not 0 and adds to the rate.
  d.update(1000 * S, estimate(0.0, 8e-6, 0.5));
  CHECK(std::fabs(d.residual_freq()) > 5e-7);
  CHECK_NEAR(m.err0_us, 500.0, 0.0);
  CHECK_NEAR(m.err_rate, (d.freq_skew_ppm() + std::fabs(d.residual_freq()) * 1e6 + 1.0) * 1e-6, 1e-15);
}

TEST_CASE("discipline: corrections over X are refused after X_start, and the X_ign+1-th starts over") {
  DisciplineConfig cfg;
  cfg.max_step_us = 1000.0;
  Discipline d;
  d.init(cfg, 0, UtcUs{UTC0}, 0.0, Ppm{1e6});
  CHECK(d.update(0, estimate(5e6)) == UpdateResult::UPDATE_RESULT_STEPPED);  // the first isn't checked
  CHECK(d.update(16 * S, estimate(2000.0)) == UpdateResult::UPDATE_RESULT_REFUSED_STEP);
  CHECK(d.update(32 * S, estimate(2000.0)) == UpdateResult::UPDATE_RESULT_REFUSED_STEP);
  CHECK(d.update(48 * S, estimate(2000.0)) == UpdateResult::UPDATE_RESULT_REFUSED_STEP_RESTART);
  CHECK(d.updates() == 0);
  CHECK(d.update(64 * S, estimate(2e6)) == UpdateResult::UPDATE_RESULT_STEPPED);  // taken, as after a fresh start
  // X_ign -1: refused without end.
  cfg.ignored_corrections = -1;
  Discipline e;
  e.init(cfg, 0, UtcUs{UTC0}, 0.0, Ppm{1e6});
  e.update(0, estimate(0.0));
  for (int k = 1; k < 20; k++)
    CHECK(e.update(k * 16 * S, estimate(-5000.0)) == UpdateResult::UPDATE_RESULT_REFUSED_STEP);
}

TEST_CASE("discipline: RMS offset over slewed updates: a plain mean for 10, then gain 0.1 (SPEC 6.8)") {
  Discipline d;
  d.init(DisciplineConfig{}, 0, UtcUs{UTC0}, 0.0, Ppm{1e6});
  d.update(0, estimate(1e6));  // a step: not counted
  CHECK(d.rms_offset_us() == 0.0);
  double mean = 0.0;
  for (int k = 1; k <= 14; k++) {
    const double o = double(k);
    d.update(k * 16 * S, estimate(o));
    mean += k <= 10 ? (o * o - mean) / k : 0.1 * (o * o - mean);
  }
  CHECK_NEAR(d.rms_offset_us(), std::sqrt(mean), 1e-9);
  CHECK(d.update_interval_us() == 16 * S && d.last_update_raw() == 14 * 16 * S);
}

TEST_CASE("discipline: a leap second steps the model without counting, and keeps a slew in progress") {
  Discipline d;
  d.init(DisciplineConfig{}, 0, UtcUs{UTC0}, 0.0, Ppm{1e6});
  d.update(0, estimate(0.0));
  d.update(64 * S, estimate(300.0, 0.0, 1.0, 100.0));
  const double pending = d.model().pending_slew_us(70 * S);
  const int64_t end = d.model().slew_end;
  d.leap(70 * S, -1e6);
  CHECK(d.updates() == 2 && d.model().generation == 2);
  CHECK_NEAR(d.model().pending_slew_us(70 * S), pending, 1e-3);
  CHECK(std::llabs(d.model().slew_end - end) <= 1);
}

TEST_CASE("client: an update before the build time is refused; holdover, then unsynced (SPEC 6.2, 6.7)") {
  struct Listener final : ClientListener {
    int refused{0};
    SyncState last{SyncState::SYNC_STATE_UNSYNCED};
    void on_refused_time(UtcUs) override { this->refused++; }
    void on_state(SyncState, SyncState to) override { this->last = to; }
  } l;
  test_util::TestRng rng(9);
  ClientConfig cfg;
  cfg.build_time_unix_s = UTC0 / S + 86400;  // built "tomorrow": the servers' time is before it
  cfg.holdover_us = 600 * S;
  ClientCore core(cfg, rng, 0);
  core.set_listener(&l);
  core.add_source(SourceConfig{}, 0);
  bool answer = true;
  for (int64_t raw = 0; raw < 2000 * S; raw += 10000) {
    if (raw % S == 0)
      core.tick(raw);
    int i;
    while ((i = core.next_due(raw)) >= 0) {
      uint8_t req[NTP_PACKET_SIZE], rep[NTP_PACKET_SIZE];
      core.make_request(i, raw, req);
      if (!answer)
        continue;
      test_util::make_reply(req, (UTC0 + raw + 1000) * 1000, (UTC0 + raw + 1050) * 1000, rep);
      core.on_response(i, rep, sizeof(rep), raw + 2050);
    }
    if (raw == 100 * S) {
      CHECK(core.state() == SyncState::SYNC_STATE_SYNCING && l.refused > 0);
      CHECK(core.status(raw).refused_times == uint32_t(l.refused));
      CHECK(core.selection_report().action == ClockAction::CLOCK_ACTION_REFUSED_BUILD_TIME);
      break;
    }
  }
  CHECK(core.discipline().updates() == 0 && !core.published().load().valid);

  // A good build time: synced, then the server goes silent: holdover, and unsynced after H.
  test_util::TestRng rng2(10);
  ClientConfig ok;
  ok.build_time_unix_s = UTC0 / S - 86400;
  ok.holdover_us = 600 * S;
  ClientCore c2(ok, rng2, 0);
  c2.set_listener(&l);
  c2.add_source(SourceConfig{}, 0);
  int64_t synced_at = -1, holdover_at = -1, unsynced_at = -1;
  int holdover_stratum = 0;
  for (int64_t raw = 0; raw < 3000 * S; raw += 10000) {
    if (raw % S == 0)
      c2.tick(raw);
    answer = raw < 300 * S;
    int i;
    while ((i = c2.next_due(raw)) >= 0) {
      uint8_t req[NTP_PACKET_SIZE], rep[NTP_PACKET_SIZE];
      c2.make_request(i, raw, req);
      if (!answer)
        continue;
      test_util::make_reply(req, (UTC0 + raw + 1000) * 1000, (UTC0 + raw + 1050) * 1000, rep);
      c2.on_response(i, rep, sizeof(rep), raw + 2050);
    }
    if (synced_at < 0 && c2.state() == SyncState::SYNC_STATE_SYNCED)
      synced_at = raw;
    if (holdover_at < 0 && c2.state() == SyncState::SYNC_STATE_HOLDOVER) {
      holdover_at = raw;
      holdover_stratum = c2.status(raw).stratum;
    }
    if (unsynced_at < 0 && holdover_at >= 0 && c2.state() == SyncState::SYNC_STATE_UNSYNCED)
      unsynced_at = raw;
  }
  CHECK(synced_at >= 0 && synced_at < 20 * S);
  CHECK(holdover_at > 300 * S);
  // Holdover keeps the reference: still stratum 3 while the clock runs on.
  CHECK(holdover_stratum == 3);
  CHECK(unsynced_at > holdover_at);
  CHECK(unsynced_at - c2.discipline().last_update_raw() >= 600 * S);
  CHECK(c2.status(3000 * S).stratum == 16 && c2.status(3000 * S).selected == -1);
}

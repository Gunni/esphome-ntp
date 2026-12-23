// gps_pps: pulse/NMEA pairing, validation and the reference clock, on simulated streams.
#include <cmath>

#include "../core/mini_test.h"
#include "gps_sim.h"

using namespace esphome::gps_pps::core;
using gps_sim::Second;
using gps_sim::Sim;

namespace {

NmeaTime at(int64_t unix_s) { return gps_sim::nmea_from_unix(unix_s); }

}  // namespace

// ---------------------------------------------------------------------------------------------------------------
// Labeler

TEST_CASE("gps_pps: civil dates to Unix time") {
  CHECK(days_from_civil(1970, 1, 1) == 0);
  CHECK(days_from_civil(2000, 3, 1) == 11017);
  NmeaTime t = at(1795780800);
  CHECK(t.year == 2026 && t.month == 11 && t.day == 27 && t.hour == 12 && t.minute == 0 && t.second == 0);
  CHECK(nmea_to_unix(t) == 1795780800);
  CHECK(nmea_to_unix(at(1798761599)) == 1798761599);  // 2026-12-31 23:59:59
  NmeaTime leap = at(1798761599);
  leap.second = 60;  // 23:59:60 maps onto the next 00
  CHECK(nmea_to_unix(leap) == 1798761600);
  for (int64_t s = 946684800; s < 4102444800; s += 86400 * 37 + 3601)
    CHECK(nmea_to_unix(at(s)) == s);
}

TEST_CASE("gps_pps: second 60 of a leap second names the edge of the 00 that follows; second 61 is refused") {
  Labeler l;
  l.init(LabelerConfig{});
  l.on_pulse(1000000);
  NmeaTime leap = at(1798761599);  // 2026-12-31 23:59:59
  leap.second = 60;
  CHECK(l.on_nmea(1100000, leap) == NmeaStatus::NMEA_STATUS_LABEL_SET);
  CHECK(l.on_pulse(2000000).utc_s == 1798761601);  // 23:59:60 counts as 00:00:00, so 00:00:01 comes next
  Labeler m;
  m.init(LabelerConfig{});
  m.on_pulse(1000000);
  leap.second = 61;
  CHECK(m.on_nmea(1100000, leap) == NmeaStatus::NMEA_STATUS_BAD_DATE);
  CHECK(!m.labelled());
}

TEST_CASE("gps_pps: the NMEA time after an edge names it, then the count runs") {
  Labeler l;
  LabelerConfig cfg;
  l.init(cfg);
  const int64_t T = 1795780800;
  PulseResult r = l.on_pulse(1000000);
  CHECK(r.status == PulseStatus::PULSE_STATUS_FIRST && !r.labelled);
  CHECK(l.on_nmea(1150000, at(T)) == NmeaStatus::NMEA_STATUS_LABEL_SET);
  CHECK(l.on_nmea(1170000, at(T)) == NmeaStatus::NMEA_STATUS_DUPLICATE);
  r = l.on_pulse(2000010);
  CHECK(r.status == PulseStatus::PULSE_STATUS_ACCEPTED && r.labelled && r.utc_s == T + 1 &&
        !r.trusted);  // 1 of 2 confirms
  CHECK(l.on_nmea(2300000, at(T + 1)) == NmeaStatus::NMEA_STATUS_AGREE);
  r = l.on_pulse(3000020);
  CHECK(r.trusted && r.utc_s == T + 2);
  // An NMEA time far from any edge names nothing.
  CHECK(l.on_nmea(3990000, at(T + 2)) == NmeaStatus::NMEA_STATUS_NO_PULSE);
}

TEST_CASE("gps_pps: edges must be whole seconds apart; gaps count missed edges") {
  Labeler l;
  l.init(LabelerConfig{});
  l.on_pulse(1000000);
  CHECK(l.on_pulse(1300000).status == PulseStatus::PULSE_STATUS_GLITCH);    // 300 ms: glitch
  CHECK(l.on_pulse(2000400).status == PulseStatus::PULSE_STATUS_ACCEPTED);  // 1 s + 400 µs: within 500 ppm
  CHECK(l.on_pulse(3001000).status == PulseStatus::PULSE_STATUS_GLITCH);    // 1 s + 600 µs after it: not
  PulseResult r = l.on_pulse(5000400);                                      // 3 s after the last accepted
  CHECK(r.status == PulseStatus::PULSE_STATUS_ACCEPTED && r.missed == 2);
  CHECK(l.glitches() == 2 && l.missed() == 2);
  // Three glitches in a row restart from the latest edge.
  l.on_pulse(5200000);
  l.on_pulse(5400000);
  CHECK(l.on_pulse(5600000).status == PulseStatus::PULSE_STATUS_FIRST);
  CHECK(l.restarts() == 1);
  // A gap above max_gap_s restarts too.
  CHECK(l.on_pulse(5600000 + 61000000).status == PulseStatus::PULSE_STATUS_FIRST);
}

TEST_CASE("gps_pps: NMEA validation (fix, satellites, week rollover, 5 Hz)") {
  Labeler l;
  LabelerConfig cfg;
  const int64_t T = 1795780800;
  cfg.min_unix_s = T - 86400;  // built the day before
  l.init(cfg);
  l.on_pulse(1000000);
  NmeaTime t = at(T);
  t.fix = false;
  CHECK(l.on_nmea(1100000, t) == NmeaStatus::NMEA_STATUS_NO_FIX);
  t = at(T);
  t.satellites = 3;
  CHECK(l.on_nmea(1100000, t) == NmeaStatus::NMEA_STATUS_NO_FIX);
  CHECK(l.satellites() == 3);
  t = at(T - 1024LL * 7 * 86400);  // 1024 weeks back: 2007
  CHECK(l.on_nmea(1100000, t) == NmeaStatus::NMEA_STATUS_BAD_DATE);
  t = at(T - 86401);  // a second before the build time, in the same year
  CHECK(l.on_nmea(1100000, t) == NmeaStatus::NMEA_STATUS_BAD_DATE);
  t = at(T);
  t.date_valid = false;
  CHECK(l.on_nmea(1100000, t) == NmeaStatus::NMEA_STATUS_BAD_DATE);
  t = at(T);
  t.centisecond = 20;
  CHECK(l.on_nmea(1100000, t) == NmeaStatus::NMEA_STATUS_FRACTION);
  CHECK(!l.labelled() && !l.fix_ok());
  CHECK(l.on_nmea(1100000, at(T)) == NmeaStatus::NMEA_STATUS_LABEL_SET);
  CHECK(l.fix_ok());
}

TEST_CASE("gps_pps: one odd NMEA second distrusts one edge; consistent ones relabel") {
  Labeler l;
  l.init(LabelerConfig{});
  const int64_t T = 1795780800;
  int64_t raw = 1000000;
  for (int k = 0; k < 4; k++, raw += 1000000) {
    l.on_pulse(raw);
    l.on_nmea(raw + 100000, at(T + k));
  }
  CHECK(l.confirmed());
  PulseResult r = l.on_pulse(raw);
  CHECK(r.trusted && r.utc_s == T + 4);
  CHECK(l.on_nmea(raw + 100000, at(T + 9)) == NmeaStatus::NMEA_STATUS_MISMATCH);  // one bad sentence
  raw += 1000000;
  r = l.on_pulse(raw);
  CHECK(!r.trusted);  // disputed
  CHECK(l.on_nmea(raw + 100000, at(T + 5)) == NmeaStatus::NMEA_STATUS_AGREE);
  raw += 1000000;
  CHECK(l.on_pulse(raw).trusted);
  CHECK(l.relabels() == 0);
  // Now the module is consistently one second behind (a leap second): relabel after 3.
  NmeaStatus st = NmeaStatus::NMEA_STATUS_AGREE;
  for (int k = 0; k < 3; k++) {
    st = l.on_nmea(raw + 100000, at(T + 6 - 1 + k));
    raw += 1000000;
    if (k < 2)
      l.on_pulse(raw);
  }
  CHECK(st == NmeaStatus::NMEA_STATUS_RELABEL);
  CHECK(l.relabels() == 1 && l.label_generation() == 1);
  r = l.on_pulse(raw);
  CHECK(r.trusted && r.utc_s == T + 8);  // (T + 9) - 1
}

TEST_CASE("gps_pps: an NMEA time that may have come in before the latest edge names nothing (a late loop)") {
  // The glue parses a sentence when the main loop gets to it, and drains the edges first. The third argument is
  // the earliest it can have come in (the loop last looked before then): before the window of the edge before the
  // latest one had ended, it may name either edge.
  const int64_t T = 1795780800;
  Labeler l;
  l.init(LabelerConfig{});
  int64_t raw = 1000000;
  for (int k = 0; k < 4; k++, raw += 1000000) {
    l.on_pulse(raw);
    CHECK(l.on_nmea(raw + 100000, at(T + k), raw + 80000) ==
          (k == 0 ? NmeaStatus::NMEA_STATUS_LABEL_SET : NmeaStatus::NMEA_STATUS_AGREE));
  }
  CHECK(l.confirmed());
  // A sentence that came in 10 ms after its edge while the loop ran 20 ms before: still the latest edge's.
  l.on_pulse(raw);
  CHECK(l.on_nmea(raw + 10000, at(T + 4), raw - 20000) == NmeaStatus::NMEA_STATUS_AGREE);
  raw += 1000000;
  // The loop stalls from 200 ms before edge 5 to 200 ms after edge 6: edge 5's sentence (100 ms after it) is
  // parsed after edge 6 was drained. Stamped at parse time it would name edge 6, one second off.
  l.on_pulse(raw);
  l.on_pulse(raw + 1000000);
  Labeler stamped_late = l;
  CHECK(stamped_late.on_nmea(raw + 1200000, at(T + 5)) == NmeaStatus::NMEA_STATUS_MISMATCH);
  CHECK(l.on_nmea(raw + 1200000, at(T + 5), raw - 200000) == NmeaStatus::NMEA_STATUS_LATE);
  CHECK(!l.disputed() && l.trusted(raw + 1200000));
  raw += 2000000;
  PulseResult r = l.on_pulse(raw);
  CHECK(r.trusted && r.utc_s == T + 7);
  CHECK(l.on_nmea(raw + 100000, at(T + 7), raw + 80000) == NmeaStatus::NMEA_STATUS_AGREE);

  // Before a label: a late sentence sets none (stamped at parse time it would label the newer edge wrong).
  Labeler fresh;
  fresh.init(LabelerConfig{});
  fresh.on_pulse(1000000);
  fresh.on_pulse(2000000);
  CHECK(fresh.on_nmea(2200000, at(T), 900000) == NmeaStatus::NMEA_STATUS_LATE);
  CHECK(!fresh.labelled());
  fresh.on_pulse(3000000);
  CHECK(fresh.on_nmea(3100000, at(T + 2), 3080000) == NmeaStatus::NMEA_STATUS_LABEL_SET);
  CHECK(fresh.on_pulse(4000000).utc_s == T + 3);
}

TEST_CASE("gps_pps: BEFORE_PULSE names the next edge") {
  Labeler l;
  LabelerConfig cfg;
  cfg.order = NmeaOrder::NMEA_ORDER_BEFORE_PULSE;
  l.init(cfg);
  const int64_t T = 1795780800;
  l.on_pulse(1000000);
  CHECK(l.on_nmea(1400000, at(T + 1)) == NmeaStatus::NMEA_STATUS_PENDING);
  CHECK(l.on_nmea(1420000, at(T + 1)) == NmeaStatus::NMEA_STATUS_DUPLICATE);
  PulseResult r = l.on_pulse(2000000);
  CHECK(r.labelled && r.utc_s == T + 1);
  l.on_nmea(2400000, at(T + 2));
  r = l.on_pulse(3000000);
  CHECK(r.trusted && r.utc_s == T + 2);
}

TEST_CASE("gps_pps: BEFORE_PULSE: a time parsed after the edge it announces was drained names nothing") {
  // The sentence for edge 2 came in half a second after edge 1, but the loop was held up until after edge 2 and
  // drained it first. Held for the edge after (edge 3, within nmea_window of the late parse) it would name edge 3
  // one second off.
  const int64_t T = 1795780800;
  LabelerConfig cfg;
  cfg.order = NmeaOrder::NMEA_ORDER_BEFORE_PULSE;
  Labeler l;
  l.init(cfg);
  l.on_pulse(1000000);
  l.on_pulse(2000000);
  CHECK(l.on_nmea(2200000, at(T + 2), 1400000) == NmeaStatus::NMEA_STATUS_LATE);
  PulseResult r = l.on_pulse(3000000);
  CHECK(!r.labelled);
  // In time again (the loop last looked after edge 3): names edge 4.
  CHECK(l.on_nmea(3400000, at(T + 4), 3380000) == NmeaStatus::NMEA_STATUS_PENDING);
  r = l.on_pulse(4000000);
  CHECK(r.labelled && r.utc_s == T + 4);

  // Once confirmed: a late one changes nothing, the count runs on right.
  for (int64_t k = 5; k < 8; k++) {
    CHECK(l.on_nmea(k * 1000000 - 600000, at(T + k), k * 1000000 - 620000) == NmeaStatus::NMEA_STATUS_PENDING);
    l.on_pulse(k * 1000000);
  }
  CHECK(l.confirmed());
  l.on_pulse(8000000);
  CHECK(l.on_nmea(8200000, at(T + 8), 7400000) == NmeaStatus::NMEA_STATUS_LATE);
  r = l.on_pulse(9000000);
  CHECK(r.trusted && r.utc_s == T + 9);
  CHECK(!l.disputed());
}

TEST_CASE("gps_pps: late NMEA times in a row are counted; one in time ends the run") {
  const int64_t T = 1795780800;
  Labeler l;
  l.init(LabelerConfig{});
  int64_t raw = 1000000;
  for (int k = 0; k < 12; k++, raw += 1000000) {
    l.on_pulse(raw);
    // The loop last looked 100 ms before the edge: every time may be the edge before's.
    CHECK(l.on_nmea(raw + 100000, at(T + k), raw - 100000) == NmeaStatus::NMEA_STATUS_LATE);
  }
  CHECK(l.late_streak() == 12);
  l.on_pulse(raw);
  CHECK(l.on_nmea(raw + 100000, at(T + 12), raw + 80000) == NmeaStatus::NMEA_STATUS_LABEL_SET);
  CHECK(l.late_streak() == 0);
}

TEST_CASE("gps_pps: counting on PPS alone until nmea_timeout") {
  Labeler l;
  LabelerConfig cfg;
  cfg.nmea_timeout_us = 10000000;
  l.init(cfg);
  const int64_t T = 1795780800;
  int64_t raw = 1000000;
  for (int k = 0; k < 3; k++, raw += 1000000) {
    l.on_pulse(raw);
    l.on_nmea(raw + 100000, at(T + k));
  }
  // NMEA silent from here: trusted until 10 s after the last good sentence.
  int trusted = 0;
  for (int k = 3; k < 20; k++, raw += 1000000)
    trusted += l.on_pulse(raw).trusted ? 1 : 0;
  CHECK(trusted == 10);
}

// ---------------------------------------------------------------------------------------------------------------
// The reference clock on simulated streams

TEST_CASE("gps_pps: clean stream locks within 15 s, error a few µs, frequency learned") {
  Sim sim;
  PpsClock c;
  PpsClockConfig cfg = gps_sim::default_config();
  gps_sim::boot(c, sim, cfg);
  sim.run(c, 0, 15);
  CHECK(c.state() == PpsState::PPS_STATE_LOCKED);
  sim.run(c, 15, 600, 30);
  CHECK(c.state() == PpsState::PPS_STATE_LOCKED);
  CHECK(sim.measured > 500);
  CHECK(sim.max_abs_err < 5.0);
  PpsStatus st = c.status(sim.raw_at(600e6));
  CHECK_NEAR(st.freq_correction_ppm, -20.0 / (1.0 + 20e-6), 0.3);  // raw runs 20 ppm fast: UTC = raw * (1 - ~20 ppm)
  CHECK(st.jitter_us < 4.0 && st.fix && st.pps_ok && st.satellites == 9);
  CHECK(st.steps == 1);  // the boot step only
  CHECK(c.model().generation == 1);
  std::printf("    clean: max |err| %.2f µs, freq %.3f ppm, jitter %.2f µs\n", sim.max_abs_err, st.freq_correction_ppm,
              st.jitter_us);
}

TEST_CASE("gps_pps: jitter spikes and glitch edges are rejected") {
  Sim sim;
  sim.jitter_us = 3.0;
  sim.script = [](int64_t k, Second &s) {
    s.spike = k % 37 == 5;
    s.glitch = k % 53 == 7;
  };
  PpsClock c;
  gps_sim::boot(c, sim, gps_sim::default_config());
  sim.run(c, 0, 900, 30);
  CHECK(c.state() == PpsState::PPS_STATE_LOCKED);
  CHECK(sim.max_abs_err < 8.0);
  CHECK(c.status(0).outliers >= 20);
  CHECK(c.labeler().glitches() >= 16);
  std::printf("    spikes: max |err| %.2f µs, outliers %u, glitches %u\n", sim.max_abs_err, c.status(0).outliers,
              c.labeler().glitches());
}

TEST_CASE("gps_pps: missing pulses and missing NMEA keep the lock") {
  Sim sim;
  sim.script = [](int64_t k, Second &s) {
    s.pulse = !(k >= 100 && k < 102) && k % 29 != 3;  // two in a row, and a stray one every 29 s
    s.nmea = k % 7 != 2;
  };
  PpsClock c;
  gps_sim::boot(c, sim, gps_sim::default_config());
  sim.run(c, 0, 400, 30);
  CHECK(c.state() == PpsState::PPS_STATE_LOCKED);
  CHECK(sim.max_abs_err < 5.0);
  CHECK(c.labeler().missed() >= 14);
}

TEST_CASE("gps_pps: NMEA before the pulse (BEFORE_PULSE modules)") {
  Sim sim;
  sim.order = NmeaOrder::NMEA_ORDER_BEFORE_PULSE;
  PpsClock c;
  gps_sim::boot(c, sim, gps_sim::default_config(NmeaOrder::NMEA_ORDER_BEFORE_PULSE));
  sim.run(c, 0, 200, 30);
  CHECK(c.state() == PpsState::PPS_STATE_LOCKED);
  CHECK(sim.max_abs_err < 5.0);
}

TEST_CASE("gps_pps: the wrong NMEA order is off by exactly one second (documented, not detectable)") {
  Sim sim;
  sim.order = NmeaOrder::NMEA_ORDER_BEFORE_PULSE;
  PpsClock c;
  gps_sim::boot(c, sim, gps_sim::default_config(NmeaOrder::NMEA_ORDER_AFTER_PULSE));
  sim.run(c, 0, 60);
  CHECK(c.state() == PpsState::PPS_STATE_LOCKED);
  CHECK_NEAR(sim.err_at(c, 59.9e6), 1e6, 10.0);  // names each edge with the next second
}

TEST_CASE("gps_pps: a leap second relabels and steps by one second") {
  Sim sim;
  // From k = 300 the module's seconds are one behind the count (POSIX time repeated a second).
  sim.script = [](int64_t k, Second &s) { s.nmea_offset_s = k >= 300 ? -1 : 0; };
  PpsClock c;
  gps_sim::boot(c, sim, gps_sim::default_config());
  sim.run(c, 0, 300);
  CHECK(c.state() == PpsState::PPS_STATE_LOCKED);
  // Second by second: while synced, the model is never whole seconds off the module's (new) time. It isn't
  // synced from the first disagreeing NMEA second until the relabelled count has stepped the model.
  int unsynced = 0;
  bool wrong_while_synced = false;
  for (int64_t k = 300; k < 330; k++) {
    sim.run(c, k, k + 1);
    const double err = sim.err_at(c, double(k) * 1e6 + 900e3) + 1e6;  // against the module's time
    if (c.synced() && std::fabs(err) > 1000.0)
      wrong_while_synced = true;
    unsynced += c.synced() ? 0 : 1;
  }
  CHECK(!wrong_while_synced);
  CHECK(unsynced >= 3 && unsynced <= 4);  // the 3 mismatches, and the edge that applies the relabel
  CHECK(c.labeler().relabels() == 1);
  CHECK(c.status(0).steps == 2);
  CHECK(c.state() == PpsState::PPS_STATE_LOCKED && c.synced());
  // Now the truth is the module's: one second behind the sim's UTC.
  CHECK_NEAR(sim.err_at(c, 329.9e6), -1e6, 5.0);
}

TEST_CASE("gps_pps: one odd NMEA second makes the clock unsynced for that second only") {
  Sim sim;
  sim.script = [](int64_t k, Second &s) { s.nmea_offset_s = k == 100 ? 5 : 0; };
  PpsClock c;
  gps_sim::boot(c, sim, gps_sim::default_config());
  sim.run(c, 0, 100);
  CHECK(c.synced());
  sim.run(c, 100, 101);
  CHECK(!c.synced() && c.labeler().disputed());
  sim.run(c, 101, 102);
  CHECK(c.synced() && !c.labeler().disputed());
  CHECK(c.labeler().relabels() == 0);
}

TEST_CASE("gps_pps: fix lost -> holdover -> no fix; the error stays within its bound") {
  Sim sim;
  sim.script = [](int64_t k, Second &s) { s.fix = k < 300; };
  PpsClock c;
  PpsClockConfig cfg = gps_sim::default_config();
  cfg.holdover_max_error_us = 200.0;
  gps_sim::boot(c, sim, cfg);
  sim.run(c, 0, 300);
  CHECK(c.state() == PpsState::PPS_STATE_LOCKED);
  sim.run(c, 300, 310);
  CHECK(c.state() == PpsState::PPS_STATE_HOLDOVER);
  CHECK(c.synced());
  // In holdover the actual error must stay inside the published bound.
  int64_t k = 310;
  bool within = true;
  for (; k < 2000 && c.state() == PpsState::PPS_STATE_HOLDOVER; k += 10) {
    sim.run(c, k, k + 10);
    double t = double(k + 10) * 1e6 - 100e3;
    if (std::fabs(sim.err_at(c, t)) > c.model().error_us(sim.raw_at(t)))
      within = false;
  }
  CHECK(within);
  CHECK(c.state() == PpsState::PPS_STATE_NO_FIX);
  CHECK(!c.synced());
  std::printf("    holdover: ended after %lld s at bound %.0f µs\n", (long long) (k - 300), cfg.holdover_max_error_us);
}

TEST_CASE("gps_pps: PPS wire lost with NMEA still valid -> holdover -> no pps; back -> locked") {
  Sim sim;
  sim.script = [](int64_t k, Second &s) { s.pulse = k < 200 || k >= 2500; };
  PpsClock c;
  gps_sim::boot(c, sim, gps_sim::default_config());
  sim.run(c, 0, 200);
  CHECK(c.state() == PpsState::PPS_STATE_LOCKED);
  sim.run(c, 200, 210);
  CHECK(c.state() == PpsState::PPS_STATE_HOLDOVER);
  sim.run(c, 210, 2500);
  CHECK(c.state() == PpsState::PPS_STATE_NO_PPS);
  // The first edge after the gap restarts the count; NMEA names it, it locks again.
  sim.run(c, 2500, 2530, 2520);
  CHECK(c.state() == PpsState::PPS_STATE_LOCKED);
  CHECK(sim.max_abs_err < 5.0);
}

TEST_CASE("gps_pps: the system clock follows the model after holdover ends, not before the first sync") {
  Sim sim;
  sim.script = [](int64_t k, Second &s) { s.pulse = k < 200; };
  PpsClock c;
  gps_sim::boot(c, sim, gps_sim::default_config());
  sim.run(c, 0, 5);
  CHECK(!c.synced() && !c.steers_system_clock());
  sim.run(c, 5, 200);
  CHECK(c.state() == PpsState::PPS_STATE_LOCKED && c.steers_system_clock());
  sim.run(c, 200, 210);
  CHECK(c.state() == PpsState::PPS_STATE_HOLDOVER && c.steers_system_clock());
  sim.run(c, 210, 2500);
  CHECK(c.state() == PpsState::PPS_STATE_NO_PPS && !c.synced());
  CHECK(c.steers_system_clock());
}

TEST_CASE("gps_pps: an old module's week-rollover date never labels") {
  Sim sim;
  sim.script = [](int64_t, Second &s) { s.nmea_offset_s = -1024LL * 7 * 86400; };
  PpsClock c;
  gps_sim::boot(c, sim, gps_sim::default_config());
  sim.run(c, 0, 60);
  CHECK(c.state() == PpsState::PPS_STATE_NO_FIX);
  CHECK(!c.labeler().labelled());
}

TEST_CASE("gps_pps: take_samples() hands the trusted edges to the ntp client (ntpc::Refclock)") {
  Sim sim;
  PpsClock c;
  gps_sim::boot(c, sim, gps_sim::default_config());
  sim.run(c, 0, 10);
  esphome::ntp::core::RefclockSample s[16];
  // Each trusted edge with the second it marks and the capture precision; the edge of second 9 is not handed
  // over yet, 500 ms after it: its NMEA time has 950 ms to arrive and dispute it.
  int n = c.take_samples(sim.raw_at(9.5e6), s, 16);
  REQUIRE(n >= 4);
  CHECK(s[n - 1].utc.us == (sim.utc_base_s + 8) * 1000000);
  for (int i = 0; i < n; i++) {
    const int64_t k = s[i].utc.us / 1000000 - sim.utc_base_s;
    CHECK(s[i].utc.us % 1000000 == 0 && k == 8 - (n - 1 - i));
    CHECK(std::llabs(s[i].raw - sim.raw_at(double(k) * 1e6)) < 20);
    CHECK(s[i].dispersion_us == 2.0);
    CHECK(s[i].generation == s[0].generation);
  }
  CHECK(c.take_samples(sim.raw_at(9.5e6), s, 16) == 0);
  n = c.take_samples(sim.raw_at(10.5e6), s, 16);
  CHECK(n == 1 && s[0].utc.us == (sim.utc_base_s + 9) * 1000000);
  const uint32_t generation = s[0].generation;
  // One odd NMEA second: while it disputes the count nothing is handed over, and the edges waiting are dropped.
  sim.script = [](int64_t k, Second &sec) { sec.nmea_offset_s = k == 11 ? 1 : 0; };
  sim.run(c, 10, 12);
  REQUIRE(c.labeler().disputed());
  CHECK(c.take_samples(sim.raw_at(12.5e6), s, 16) == 0);
  sim.run(c, 12, 15);
  n = c.take_samples(sim.raw_at(15.5e6), s, 16);
  REQUIRE(n >= 1);
  CHECK(s[0].utc.us > (sim.utc_base_s + 11) * 1000000);  // the edges of seconds 10 and 11 are gone
  CHECK(s[n - 1].utc.us == (sim.utc_base_s + 14) * 1000000 && s[n - 1].generation == generation);
  // The module renames its seconds for good: the samples after the relabel are of a new generation.
  sim.script = [](int64_t, Second &sec) { sec.nmea_offset_s = 1; };
  sim.run(c, 15, 25);
  n = c.take_samples(sim.raw_at(25.5e6), s, 16);
  REQUIRE(n >= 1);
  for (int i = 0; i < n; i++)
    CHECK(s[i].generation != generation);
  CHECK(s[n - 1].utc.us == (sim.utc_base_s + 24 + 1) * 1000000);
  // No fix: no samples.
  sim.script = [](int64_t, Second &sec) { sec.fix = false; };
  sim.run(c, 25, 35);
  c.take_samples(sim.raw_at(35.5e6), s, 16);
  sim.run(c, 35, 40);
  CHECK(c.take_samples(sim.raw_at(40.5e6), s, 16) == 0);
}

// A capture_precision of 1 µs is the smallest the config accepts. The fit weights divide by it, so nothing the
// clock publishes may be NaN or infinite.
TEST_CASE("gps_pps: the smallest capture_precision publishes a finite model") {
  Sim sim;
  PpsClock c;
  PpsClockConfig cfg = gps_sim::default_config();
  cfg.capture_precision_us = 1.0;
  CHECK(cfg.lock_max_jitter_us == 10.0);
  gps_sim::boot(c, sim, cfg);
  int finite = 0;
  for (int64_t k = 0; k < 120; k++) {
    sim.run(c, k, k + 1);
    const esphome::ntp::core::ModelSnapshot m = c.published().load();
    const double fields[] = {m.utc0_frac, m.freq, m.slew, m.err0_us, m.err_rate};
    bool ok = true;
    for (double f : fields)
      ok = ok && std::isfinite(f);
    finite += ok ? 1 : 0;
  }
  CHECK(finite == 120);
  CHECK(c.state() == PpsState::PPS_STATE_LOCKED);
}

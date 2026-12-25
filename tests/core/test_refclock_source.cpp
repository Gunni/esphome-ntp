// A reference clock as a source (SPEC 4): taking samples, dropping old and future ones, polls and the reach register,
// the generation, and the client following it.
#include <cmath>
#include <vector>

#include "../../components/ntp/client_core.h"
#include "mini_test.h"
#include "test_util.h"

#if NTP_MAX_REFCLOCKS > 0

using namespace esphome::ntp::core;

namespace {
constexpr int64_t S = 1000000;
constexpr int64_t UTC0 = 1795780800LL * S;

// Hands out the samples queued, in batches of what take_samples() asks for.
struct Queue final : Refclock {
  std::vector<RefclockSample> q;
  int calls{0};
  int take_samples(int64_t /*now*/, RefclockSample *out, int max) override {
    this->calls++;
    int n = 0;
    while (n < max && !this->q.empty()) {
      out[n++] = this->q.front();
      this->q.erase(this->q.begin());
    }
    return n;
  }
  void second(int64_t raw, double ahead_us = 0.0, uint32_t generation = 0) {
    this->q.push_back(RefclockSample{raw, UtcUs{UTC0 + raw + int64_t(ahead_us)}, 2.0, generation});
  }
};

ModelSnapshot model_at_utc0() {
  ClockModel m;
  m.init(0, UtcUs{UTC0}, 0.0);
  m.step(0, 0.0);
  return m.snapshot();
}
}  // namespace

TEST_CASE("refclock: samples are taken in batches; old, future and out-of-order ones are dropped") {
  Queue clock;
  RefclockSource rc;
  RefclockConfig cfg;
  cfg.poll = 4;
  rc.start(&clock, cfg, 100 * S);
  const ModelSnapshot m = model_at_utc0();
  int64_t epoch = 0;
  bool epoch_set = false;
  for (int k = 0; k < 20; k++)
    clock.second((80 + k) * S);  // 80 .. 99 s: within max(2 * 2^4 s, 4 s) = 32 s of now
  clock.second(60 * S);          // older than that: dropped
  clock.second(101 * S);         // from the future: dropped
  clock.second(99 * S);          // not after the newest held: dropped
  RefclockSource::TickResult r = rc.tick(100 * S, m, epoch, epoch_set, 1.0);
  CHECK(clock.calls >= 3);  // called again while it returned a full batch
  CHECK(rc.samples() == 23 && rc.dropped() == 3);
  CHECK(r.got_sample && epoch_set);
  // The first poll at once: the 20 samples become one, into the statistics.
  CHECK(r.new_sample && rc.has_filtered());
  CHECK(rc.reach() == 1 && rc.reach_size() == 1);
  CHECK(rc.last_filtered().raw == 89500000);
  CHECK(rc.last_filtered().delay_us == 0.0 && rc.last_filtered().stratum == 0);
}

TEST_CASE("refclock: filter is how many of the newest samples a poll takes") {
  for (const int filter : {1, 4, 64}) {
    Queue clock;
    RefclockSource rc;
    RefclockConfig cfg;
    cfg.poll = 4;
    cfg.filter = filter;
    rc.start(&clock, cfg, 100 * S);
    const ModelSnapshot m = model_at_utc0();
    int64_t epoch = 0;
    bool epoch_set = false;
    for (int k = 0; k < 20; k++)
      clock.second((80 + k) * S);  // 80 .. 99 s
    rc.tick(100 * S, m, epoch, epoch_set, 1.0);
    REQUIRE(rc.has_filtered());
    // The mean of the newest `filter` seconds, from 99 - filter + 1 to 99 (all 20 when the filter is longer).
    const int held = filter < 20 ? filter : 20;
    CHECK(rc.last_filtered().raw == (99 + (99 - held + 1)) * S / 2);
  }
}

TEST_CASE("refclock: a poll every 2^P s records whether the interval had a sample; empty: a selection runs") {
  Queue clock;
  RefclockSource rc;
  RefclockConfig cfg;
  cfg.poll = 2;
  rc.start(&clock, cfg, 0);
  const ModelSnapshot m = model_at_utc0();
  int64_t epoch = 0;
  bool epoch_set = false;
  int polls = 0, empties = 0;
  for (int64_t t = 0; t <= 60 * S; t += S) {
    if (t <= 20 * S)
      clock.second(t);
    const RefclockSource::TickResult r = rc.tick(t, m, epoch, epoch_set, 1.0);
    polls += r.new_sample ? 1 : 0;
    empties += r.ran_empty ? 1 : 0;
  }
  // Polls at 0, 4, 8, ...: samples until 20 s, then 8 empty polls empty the register.
  CHECK(polls == 6);
  CHECK(rc.reach() == 0 && rc.reach_size() == 8);
  CHECK(empties >= 1);
  CHECK(rc.statistics().size() == 6);
}

TEST_CASE("refclock: a new generation drops everything learned; a shift moves it (SPEC 4, 6.6)") {
  Queue clock;
  RefclockSource rc;
  rc.start(&clock, RefclockConfig{}, 0);
  const ModelSnapshot m = model_at_utc0();
  int64_t epoch = 0;
  bool epoch_set = false;
  for (int64_t t = 0; t <= 75 * S; t += S) {
    clock.second(t);
    rc.tick(t, m, epoch, epoch_set, 1.0);
  }
  CHECK(rc.statistics().size() >= 4);
  // Relabelled a second later, with the old samples of the open poll in the filter: both are dropped.
  clock.second(76 * S, 1e6, 1);
  rc.tick(76 * S, m, epoch, epoch_set, 1.0);
  CHECK(rc.statistics().size() == 0);
  for (int64_t t = 77 * S; t <= 121 * S; t += S) {
    clock.second(t, 1e6, 1);
    rc.tick(t, m, epoch, epoch_set, 1.0);
    if (t == 80 * S)
      CHECK_NEAR(rc.last_filtered().y_us, 1e6, 1e-6);  // the first poll of the new generation: none of the old
  }
  CHECK(rc.statistics().size() == 3);
  const int64_t raw = 121 * S;
  const double predicted = rc.statistics().regression().predict(raw);
  const double y = rc.last_filtered().y_us;
  rc.shift(-1e6);
  CHECK_NEAR(rc.last_filtered().y_us, y - 1e6, 0.0);
  CHECK_NEAR(rc.statistics().regression().predict(raw), predicted - 1e6, 1e-6);
  // The samples held for the next poll moved too: with new ones at the shifted label, the poll sees one offset.
  for (int64_t t = 122 * S; t <= 128 * S; t += S) {
    clock.second(t, 0.0, 1);
    rc.tick(t, m, epoch, epoch_set, 1.0);
  }
  CHECK_NEAR(rc.last_filtered().y_us, 0.0, 1e-6);
  // The fitted line moved with it, not only its offset: every sample sits at 0 now, so the line predicts 0.
  CHECK_NEAR(rc.statistics().regression().predict(128 * S), 0.0, 1e-3);
}

TEST_CASE("refclock: after a relabel the samples of the new generation are kept") {
  Queue clock;
  RefclockSource rc;
  rc.start(&clock, RefclockConfig{}, 0);
  const ModelSnapshot m = model_at_utc0();
  int64_t epoch = 0;
  bool epoch_set = false;
  for (int64_t t = 0; t <= 200 * S; t += S) {
    clock.second(t, 0.0, t < 100 * S ? 0 : 1);  // relabelled at 100 s
    rc.tick(t, m, epoch, epoch_set, 1.0);
  }
  // The polls after the relabel add up; only a change of the label clears the statistics.
  CHECK(rc.statistics().size() >= 4);
}

TEST_CASE("refclock: require is met by the clock being followed") {
  test_util::TestRng rng(4);
  ClientConfig cc;
  cc.build_time_unix_s = UTC0 / S - 86400;
  ClientCore core(cc, rng, 0);
  Queue clock;
  RefclockConfig cfg;
  cfg.reference_id = make_refid('P', 'P', 'S', 0);
  cfg.require = true;
  REQUIRE(core.add_refclock(&clock, cfg, 0) == 0);
  for (int64_t t = 0; t <= 120 * S; t += S) {
    clock.second(t, 0.0);
    core.tick(t);
  }
  CHECK(core.state() == SyncState::SYNC_STATE_SYNCED);
  CHECK(core.status(120 * S).selected_refclock == 0);
}

TEST_CASE("refclock: prefer decides which of two agreeing clocks is followed") {
  for (const bool prefer : {false, true}) {
    test_util::TestRng rng(4);
    ClientConfig cc;
    cc.build_time_unix_s = UTC0 / S - 86400;
    ClientCore core(cc, rng, 0);
    Queue first, second;
    RefclockConfig a, b;
    a.reference_id = make_refid('P', 'P', 'S', 0);
    b.reference_id = make_refid('P', 'P', 'S', 1);
    b.prefer = prefer;
    REQUIRE(core.add_refclock(&first, a, 0) == 0);
    REQUIRE(core.add_refclock(&second, b, 0) == 1);
    for (int64_t t = 0; t <= 120 * S; t += S) {
      first.second(t);
      second.second(t);
      core.tick(t);
    }
    REQUIRE(core.state() == SyncState::SYNC_STATE_SYNCED);
    CHECK(core.status(120 * S).selected_refclock == (prefer ? 1 : 0));
  }
}

TEST_CASE("refclock: followed by the client at stratum 1 with its refid; noselect is never followed") {
  for (const bool noselect : {false, true}) {
    test_util::TestRng rng(4);
    ClientConfig cc;
    cc.build_time_unix_s = UTC0 / S - 86400;
    ClientCore core(cc, rng, 0);
    Queue clock;
    RefclockConfig cfg;
    cfg.reference_id = make_refid('P', 'P', 'S', 0);
    cfg.noselect = noselect;
    REQUIRE(core.add_refclock(&clock, cfg, 0) == 0);
    for (int64_t t = 0; t <= 120 * S; t += S) {
      clock.second(t, 0.0);
      core.tick(t);
    }
    if (noselect) {
      CHECK(core.state() == SyncState::SYNC_STATE_SYNCING);  // its samples arrived, nothing followed
      CHECK(core.discipline().updates() == 0);
      continue;
    }
    CHECK(core.state() == SyncState::SYNC_STATE_SYNCED);
    const ClientStatus st = core.status(120 * S);
    CHECK(st.selected_refclock == 0 && st.selected == -1);
    CHECK(st.stratum == 1 && st.reference_id == cfg.reference_id && st.poll == 4);
    CHECK(st.root_delay_us == 0.0 && st.root_dispersion_us > 0.0 && st.root_dispersion_us < 100.0);
    CHECK(core.refclock_estimate(0, 120 * S).usable);
    CHECK(std::fabs(core.published().load().utc_minus(120 * S, UtcUs{UTC0 + 120 * S})) < 5.0);
  }
}

TEST_CASE("refclock: outputs made before a frequency estimate are provisional and go after 3 later ones (2.5 step 6)") {
  Queue clock;
  RefclockSource rc;
  RefclockConfig cfg;
  cfg.poll = 2;
  rc.start(&clock, cfg, 0);
  const ModelSnapshot m = model_at_utc0();
  int64_t epoch = 0;
  bool epoch_set = false;
  int64_t t = 0;
  auto poll_once = [&](bool known) {
    for (int k = 0; k < 4; k++, t += S) {
      clock.second(t, 50.0);  // this clock's samples are all 50 µs ahead
      rc.tick(t, m, epoch, epoch_set, 1.0, known);
    }
  };
  for (int k = 0; k < 3; k++)
    poll_once(false);
  CHECK(rc.statistics().size() == 3 && rc.statistics().regression().provisional_count() == 3);
  poll_once(true);
  poll_once(true);
  CHECK(rc.statistics().size() == 5);
  poll_once(true);  // the third settled sample: the provisional ones go
  CHECK(rc.statistics().size() == 3 && rc.statistics().regression().provisional_count() == 0);
  CHECK(rc.statistics().regression().fitted());
}

TEST_CASE("refclock: with a saved frequency nothing is provisional; without one, an update makes it known") {
  for (const double saved_skew : {2.0, 1e6}) {
    test_util::TestRng rng(5);
    ClientConfig cc;
    cc.build_time_unix_s = UTC0 / S - 86400;
    cc.initial_freq_skew = Ppm{saved_skew};
    ClientCore core(cc, rng, 0);
    Queue clock;
    RefclockConfig cfg;
    cfg.reference_id = make_refid('P', 'P', 'S', 0);
    core.add_refclock(&clock, cfg, 0);
    int64_t first_update = -1;
    int provisional_seen = 0;
    for (int64_t t = 0; t <= 200 * S; t += S) {
      clock.second(t);
      core.tick(t);
      provisional_seen += core.refclock(0).statistics().regression().provisional_count() > 0 ? 1 : 0;
      if (first_update < 0 && core.discipline().updates() > 0)
        first_update = t;
    }
    REQUIRE(first_update >= 0);
    if (saved_skew < 1000.0) {
      CHECK(provisional_seen == 0);
    } else {
      CHECK(provisional_seen > 0);
      CHECK(core.refclock(0).statistics().regression().provisional_count() == 0);  // gone by 200 s
    }
  }
}

#endif  // NTP_MAX_REFCLOCKS > 0

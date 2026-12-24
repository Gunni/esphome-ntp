// State and listener calls of the client after a correction is refused and after the selection is lost (SPEC 5.3, 6.2,
// 6.4, 6.7).
#include <memory>
#include <vector>

#include "../../components/ntp/client_core.h"
#include "mini_test.h"
#include "test_util.h"

using namespace esphome::ntp::core;
using test_util::make_reply;
using test_util::ReplyOptions;
using test_util::TestRng;

namespace {
constexpr int64_t S = 1000000;
constexpr int64_t UTC0 = 1795780800LL * S;
constexpr int64_t NEW_YEAR_2027 = 1798761600LL * S;

struct Events final : ClientListener {
  struct E {
    char what;
    SyncState from, to;
  };
  std::vector<E> log;
  int count(char w) const {
    int n = 0;
    for (const E &e : this->log)
      n += e.what == w ? 1 : 0;
    return n;
  }
  void add(char w) { this->log.push_back(E{w, SyncState::SYNC_STATE_UNSYNCED, SyncState::SYNC_STATE_UNSYNCED}); }
  void on_state(SyncState from, SyncState to) override { this->log.push_back(E{'S', from, to}); }
  void on_step(double) override { this->add('J'); }
  void on_refused_step(double) override { this->add('R'); }
  void on_discipline_restart() override { this->add('X'); }
  void on_refused_time(UtcUs) override { this->add('T'); }
};

struct Clock final : Refclock {
  std::vector<RefclockSample> q;
  int take_samples(int64_t /*now*/, RefclockSample *out, int max) override {
    int n = 0;
    while (n < max && !this->q.empty()) {
      out[n++] = this->q.front();
      this->q.erase(this->q.begin());
    }
    return n;
  }
};

struct World {
  TestRng rng{7};
  ClientConfig cfg;
  Events ev;
  std::unique_ptr<ClientCore> core;
  int64_t utc0{UTC0};
  int64_t ahead[MAX_SOURCES]{};
  int64_t one_way[MAX_SOURCES]{};
  bool up[MAX_SOURCES]{};
  ReplyOptions opt[MAX_SOURCES];
  uint8_t req[MAX_SOURCES][NTP_PACKET_SIZE]{};
  int64_t sent_at[MAX_SOURCES]{};
  // Run by run(): a clock that hands out one sample a second.
  Clock *clock{nullptr};
  bool clock_up{true};

  World() {
    for (int i = 0; i < MAX_SOURCES; i++) {
      this->one_way[i] = 1000;
      this->up[i] = true;
    }
  }
  void start(int n, const SourceConfig &sc = SourceConfig{}) {
    if (this->cfg.build_time_unix_s == 0)
      this->cfg.build_time_unix_s = this->utc0 / S - 86400;
    this->core = std::make_unique<ClientCore>(this->cfg, this->rng, 0);
    this->core->set_listener(&this->ev);
    for (int i = 0; i < n; i++)
      REQUIRE(this->core->add_source(sc, 0) == i);
  }
  int64_t server_utc(int64_t raw) const { return this->utc0 + raw; }
  void request(int i, int64_t raw) {
    this->core->make_request(i, raw, this->req[i]);
    this->sent_at[i] = raw;
  }
  RxStatus reply(int i) {
    uint8_t rep[NTP_PACKET_SIZE];
    const int64_t t2 = this->server_utc(this->sent_at[i] + this->one_way[i]) + this->ahead[i];
    make_reply(this->req[i], t2 * 1000, (t2 + 50) * 1000, rep, this->opt[i]);
    return this->core->on_response(i, rep, sizeof(rep), this->sent_at[i] + 2 * this->one_way[i] + 50);
  }
  RxStatus exchange(int i, int64_t raw) {
    this->request(i, raw);
    return this->reply(i);
  }
  void tick(int64_t raw) {
    if (this->clock != nullptr && this->clock_up && raw % S == 0) {
      this->clock->q.push_back(RefclockSample{raw, UtcUs{this->utc0 + raw}, 2.0, 0u});
    }
    this->core->tick(raw);
  }
  void run(int64_t from, int64_t to, int64_t step = S) {
    for (int64_t raw = from; raw < to; raw += step) {
      if (raw % S == 0 || raw >= this->core->leap_raw())
        this->tick(raw);
      int i;
      while ((i = this->core->next_due(raw)) >= 0) {
        this->request(i, raw);
        if (this->up[i])
          this->reply(i);
      }
    }
  }
  bool synced() const { return this->core->state() == SyncState::SYNC_STATE_SYNCED; }
};
// After a selection was lost, from the listener call at `from` on: one state change from SYNCED to HOLDOVER and no
// other call, and no time refused.
void check_lost(const World &w, size_t from) {
  REQUIRE(w.ev.log.size() == from + 1);
  CHECK(w.ev.log[from].what == 'S');
  CHECK(w.ev.log[from].from == SyncState::SYNC_STATE_SYNCED);
  CHECK(w.ev.log[from].to == SyncState::SYNC_STATE_HOLDOVER);
  CHECK(w.core->state() == SyncState::SYNC_STATE_HOLDOVER);
  CHECK(w.core->status(0).refused_times == 0);
}
}  // namespace

TEST_CASE("refusal: a correction over max_step ends in holdover; the listener hears it and the restart (SPEC 6.2)") {
  World w;
  w.cfg.discipline.max_step_us = 50000.0;
  w.start(1);
  w.run(0, 400 * S);
  REQUIRE(w.synced());
  const int updates = w.core->discipline().updates();
  w.ahead[0] = 400000;
  int64_t t = 400 * S;
  while (w.ev.count('R') == 0 && t < 2000 * S) {
    w.run(t, t + S);
    t += S;
  }
  REQUIRE(w.ev.count('R') == 1);
  CHECK(w.core->selection_report().action == ClockAction::CLOCK_ACTION_REFUSED_STEP);
  CHECK(w.core->state() == SyncState::SYNC_STATE_HOLDOVER);
  CHECK(w.ev.count('J') == 1 && w.core->discipline().updates() == updates);
  CHECK(w.ev.log.back().what == 'S' && w.ev.log.back().from == SyncState::SYNC_STATE_SYNCED &&
        w.ev.log.back().to == SyncState::SYNC_STATE_HOLDOVER);
  while (w.ev.count('R') < 3 && t < 4000 * S) {
    w.run(t, t + S);
    t += S;
  }
  REQUIRE(w.ev.count('R') == 3);
  CHECK(w.ev.count('X') == 1);  // the refusal after the ignored ones restarts the discipline
}

TEST_CASE("refusal: a time before the build time ends in holdover (SPEC 6.2)") {
  World w;
  w.cfg.source.max_jitter_us = 1e12;
  w.cfg.source.max_distance_us = 1e12;
  w.cfg.build_time_unix_s = UTC0 / S;
  w.start(1);
  w.run(0, 400 * S);
  REQUIRE(w.synced() && w.ev.count('T') == 0);
  const int updates = w.core->discipline().updates();
  w.ahead[0] = -100000 * S;
  int64_t t = 400 * S;
  while (w.ev.count('T') == 0 && t < 2000 * S) {
    w.run(t, t + S);
    t += S;
  }
  REQUIRE(w.ev.count('T') == 1);
  CHECK(w.core->state() == SyncState::SYNC_STATE_HOLDOVER);
  CHECK(w.core->status(t).refused_times == 1 && w.core->discipline().updates() == updates);
  CHECK(w.ev.log.back().what == 'S' && w.ev.log.back().to == SyncState::SYNC_STATE_HOLDOVER);
}

TEST_CASE("refusal: the listener hears of a step before the state change to SYNCED (SPEC 6.4)") {
  World w;
  w.start(1);
  w.run(0, 20 * S);
  REQUIRE(w.synced());
  int step_at = -1, synced_at = -1;
  for (size_t i = 0; i < w.ev.log.size(); i++) {
    if (w.ev.log[i].what == 'J' && step_at < 0)
      step_at = int(i);
    if (w.ev.log[i].what == 'S' && w.ev.log[i].to == SyncState::SYNC_STATE_SYNCED && synced_at < 0)
      synced_at = int(i);
  }
  CHECK(step_at >= 0 && synced_at > step_at);
}

TEST_CASE("lost: fewer survivors than min_sources: holdover, nothing followed (SPEC 5.3)") {
  World w;
  w.cfg.min_sources = 2;
  w.start(2);
  w.run(0, 300 * S);
  REQUIRE(w.synced());
  const size_t from = w.ev.log.size();
  w.up[1] = false;
  w.run(300 * S, 1500 * S);
  REQUIRE(w.core->selection_report().outcome == SelectionOutcome::SELECTION_OUTCOME_TOO_FEW_SOURCES);
  check_lost(w, from);
  CHECK(!w.core->source(0).selected);
}

#if NTP_MAX_REFCLOCKS > 0
TEST_CASE("lost: a required reference clock that stops: holdover, nothing followed (SPEC 5.3)") {
  World w;
  Clock pps;
  w.clock = &pps;
  w.start(1);
  RefclockConfig rc;
  rc.reference_id = make_refid('P', 'P', 'S', 0);
  rc.require = true;
  REQUIRE(w.core->add_refclock(&pps, rc, 0) == 0);
  w.run(0, 300 * S);
  REQUIRE(w.synced());
  const size_t from = w.ev.log.size();
  w.clock_up = false;
  w.run(300 * S, 900 * S);
  REQUIRE(w.core->selection_report().outcome == SelectionOutcome::SELECTION_OUTCOME_NO_REQUIRED);
  check_lost(w, from);
  CHECK(!w.core->source(0).selected && !w.core->refclock(0).selected);
}
#endif  // NTP_MAX_REFCLOCKS > 0

TEST_CASE("lost: no majority: no server is marked as selected; the leap announcement stays (SPEC 5.3, 5.7)") {
  World w;
  w.utc0 = NEW_YEAR_2027 - 40000 * S;
  w.opt[0].leap = w.opt[1].leap = LEAP_INSERT;
  w.start(2);
  w.run(0, 300 * S);
  REQUIRE(w.synced() && w.core->status(300 * S).leap == LEAP_INSERT);
  const size_t from = w.ev.log.size();
  w.core->restart_source(1, 300 * S);
  w.ahead[1] = 300000;
  w.run(300 * S, 330 * S);
  REQUIRE(w.core->selection_report().outcome == SelectionOutcome::SELECTION_OUTCOME_NO_MAJORITY);
  CHECK(!w.core->source(0).selected && !w.core->source(1).selected);
  check_lost(w, from);
  CHECK(w.core->status(330 * S).leap == LEAP_INSERT);
}

#if NTP_MAX_REFCLOCKS > 0
TEST_CASE("lost: a followed reference clock that stops: a selection at the poll that empties its register") {
  World w;
  Clock pps;
  w.clock = &pps;
  SourceConfig slow;
  slow.min_poll = slow.max_poll = 10;
  slow.iburst = false;
  w.start(1, slow);
  RefclockConfig rc;
  rc.reference_id = make_refid('P', 'P', 'S', 0);
  rc.poll = 2;
  REQUIRE(w.core->add_refclock(&pps, rc, 0) == 0);
  w.run(0, 200 * S);
  REQUIRE(w.synced() && w.core->status(200 * S).selected_refclock == 0);
  const size_t from = w.ev.log.size();
  w.clock_up = false;
  // The samples the clock gave before it stopped may still be taken; the tick that empties the register has none, and
  // it is the only thing there that can run the selection, which must run exactly once in it.
  int64_t t = 200 * S;
  uint32_t before = w.core->selection_report().count;
  while (w.core->refclock(0).reach() != 0 && t < 1200 * S) {
    before = w.core->selection_report().count;
    w.core->tick(t);
    t += S;
  }
  REQUIRE(w.core->refclock(0).reach() == 0);
  CHECK(w.core->selection_report().count == before + 1);
  CHECK(!w.core->refclock(0).selected);
  check_lost(w, from);
}
#endif  // NTP_MAX_REFCLOCKS > 0

TEST_CASE("lost: SYNCING with the first sample a filter stores; not again after a holdover that ran out (SPEC 6.7)") {
  World w;
  SourceConfig sc;
  sc.filter = 3;
  w.cfg.holdover_us = 600 * S;
  w.start(1, sc);
  REQUIRE(w.exchange(0, 0) == RxStatus::RX_STATUS_SAMPLE_STORED);
  CHECK(w.core->state() == SyncState::SYNC_STATE_SYNCING);
  w.run(S, 400 * S);
  REQUIRE(w.synced());
  w.up[0] = false;
  w.run(400 * S, 3000 * S);
  REQUIRE(w.core->state() == SyncState::SYNC_STATE_UNSYNCED);
  w.core->restart_source(0, 3000 * S);
  CHECK(w.exchange(0, 3000 * S) == RxStatus::RX_STATUS_SAMPLE_STORED);
  CHECK(w.core->state() == SyncState::SYNC_STATE_UNSYNCED);
}

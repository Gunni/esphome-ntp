// The rules for a leap second (SPEC 1.2, 2.3, 4, 5.7, 6.4, 6.6), one test each, so that removing or changing a rule
// fails a test. test_leap.cpp runs a whole leap second against servers that leap; these tests pin the single rules.
#include <cmath>
#include <cstdlib>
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
constexpr int64_t NEW_YEAR_2027 = 1798761600LL * S;  // 2027-01-01 00:00:00 UTC, in us

struct Events final : ClientListener {
  int leaps{0}, steps{0}, refused{0};
  void on_step(double) override { this->steps++; }
  void on_refused_step(double) override { this->refused++; }
  void on_leap(double /*us*/) override { this->leaps++; }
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

// Servers on a perfect clock whose UTC labels leap at raw = leap_at, each with the leap indicator that the test sets
// for it.
struct World {
  TestRng rng{7};
  ClientConfig cfg;
  Events ev;
  std::unique_ptr<ClientCore> core;
  int64_t utc0{UTC0};
  int64_t leap_at{INT64_MAX}, leap_step{0};
  int64_t one_way{1000};
  int64_t ahead{0};         // the servers are this far from UTC
  int64_t build_time_s{0};  // the build time of the firmware; 0: a day before utc0
  bool up[MAX_SOURCES]{};
  ReplyOptions opt[MAX_SOURCES];
  uint8_t req[MAX_SOURCES][NTP_PACKET_SIZE]{};
  int64_t sent_at[MAX_SOURCES]{};
  Clock *clock{nullptr};          // a reference clock that hands out one sample a second while run() ticks
  int64_t relabel_at{INT64_MAX};  // the clock labels its seconds by leap_step from here on, with a new generation
  double worst_offset_us{0.0};
  int updates_seen{0};

  World() {
    for (bool &u : this->up)
      u = true;
  }
  void start(int n, const SourceConfig &sc = SourceConfig{}) {
    this->cfg.build_time_unix_s = this->build_time_s != 0 ? this->build_time_s : this->utc0 / S - 86400;
    this->core = std::make_unique<ClientCore>(this->cfg, this->rng, 0);
    this->core->set_listener(&this->ev);
    for (int i = 0; i < n; i++)
      REQUIRE(this->core->add_source(sc, 0) == i);
  }
  int64_t server_utc(int64_t raw) const { return this->utc0 + raw + (raw >= this->leap_at ? this->leap_step : 0); }
  void request(int i, int64_t raw) {
    this->core->make_request(i, raw, this->req[i]);
    this->sent_at[i] = raw;
  }
  RxStatus reply(int i, int64_t arrive_after = -1) {
    uint8_t rep[NTP_PACKET_SIZE];
    const int64_t t2 = this->server_utc(this->sent_at[i] + this->one_way) + this->ahead;
    make_reply(this->req[i], t2 * 1000, (t2 + 50) * 1000, rep, this->opt[i]);
    const int64_t rtt = arrive_after >= 0 ? arrive_after : 2 * this->one_way + 50;
    return this->core->on_response(i, rep, sizeof(rep), this->sent_at[i] + rtt);
  }
  RxStatus exchange(int i, int64_t raw) {
    this->request(i, raw);
    return this->reply(i);
  }
  void tick(int64_t raw) {
    if (this->clock != nullptr && raw % S == 0) {
      const bool moved = raw >= this->relabel_at;
      this->clock->q.push_back(
          RefclockSample{raw, UtcUs{this->utc0 + raw + (moved ? this->leap_step : 0)}, 2.0, moved ? 1u : 0u});
    }
    this->core->tick(raw);
    this->note(raw);
  }
  void note(int64_t raw) {
    if (this->core->discipline().updates() > this->updates_seen && this->updates_seen > 0)
      this->worst_offset_us = std::fmax(this->worst_offset_us, std::fabs(this->core->status(raw).offset_us));
    this->updates_seen = this->core->discipline().updates();
  }
  // Like the glue: polls that are due, a tick every second and as soon as an armed leap is due.
  void run(int64_t from, int64_t to, int64_t step = S) {
    for (int64_t raw = from; raw < to; raw += step) {
      if (raw % S == 0 || raw >= this->core->leap_raw())
        this->tick(raw);
      int i;
      while ((i = this->core->next_due(raw)) >= 0) {
        this->request(i, raw);
        if (this->up[i])
          this->reply(i);
        this->note(raw);
      }
    }
  }
  bool synced() const { return this->core->state() == SyncState::SYNC_STATE_SYNCED; }
};

// n servers that announce an insertion, 300 s before the end of 2026.
void before_leap(World &w, int n, const SourceConfig &sc = SourceConfig{}) {
  w.utc0 = NEW_YEAR_2027 - 300 * S;
  w.leap_at = 300 * S;
  w.leap_step = -S;
  for (int i = 0; i < n; i++)
    w.opt[i].leap = LEAP_INSERT;
  w.start(n, sc);
}
}  // namespace

TEST_CASE("leap rules: no request from 5 s before the leap until 5 s after it (SPEC 1.2)") {
  World w;
  before_leap(w, 1);
  w.run(0, 290 * S);
  REQUIRE(w.synced() && w.core->status(290 * S).leap_armed);
  const int64_t at = w.core->leap_raw();
  w.core->resume_polling(at - 6 * S);  // due from now on
  CHECK(w.core->next_due(at - 5 * S - 100000) == 0);
  CHECK(w.core->next_due(at - 5 * S + 100000) == -1);
  CHECK(w.core->next_due(at - 500000) == -1);
  w.core->tick(at);
  REQUIRE(w.ev.leaps == 1);
  CHECK(w.core->next_due(at + 100000) == -1);
  CHECK(w.core->next_due(at + 5 * S - 100000) == -1);
  CHECK(w.core->next_due(at + 5 * S + 100000) == 0);
}

TEST_CASE("leap rules: a request that is out across the leap is given up, so its reply is refused (SPEC 6.6)") {
  World w;
  before_leap(w, 1);
  w.run(0, 290 * S);
  REQUIRE(w.synced() && w.core->status(290 * S).leap_armed);
  const int64_t at = w.core->leap_raw();
  w.request(0, at - 5500000);
  w.core->tick(at);
  REQUIRE(w.ev.leaps == 1);
  CHECK(w.reply(0, 6500000) == RxStatus::RX_STATUS_BAD_ORIGIN);  // 1 s after the leap
}

TEST_CASE(
    "leap rules: the stored samples of every source are shifted by the leap, so none shows an offset (SPEC 6.6)") {
  World w;
  before_leap(w, 3);
  w.run(0, 290 * S);
  REQUIRE(w.synced());
  const int64_t at = w.core->leap_raw();
  w.core->tick(at);
  REQUIRE(w.ev.leaps == 1);
  for (int i = 0; i < 3; i++) {
    CHECK(std::fabs(w.core->source_estimate(i, at + 1000).centre_us) < 1000.0);
    CHECK(std::fabs(w.core->source_estimate(i, at + 1000).offset_us) < 1000.0);
    CHECK(std::fabs(sample_offset_us(w.core->source(i).last_sample(), w.core->model(), w.core->epoch())) < 1000.0);
  }
}

TEST_CASE("leap rules: a filter that holds samples from before the leap gives no offset (SPEC 6.6)") {
  World w;
  SourceConfig sc;
  sc.filter = 4;
  sc.min_poll = sc.max_poll = 4;
  before_leap(w, 1, sc);
  w.run(0, 280 * S);
  REQUIRE(w.synced());
  const int64_t at = w.core->leap_raw();
  // Two of the four samples of the filter are from before the leap, two from after it.
  // The filter hands on a sample only when it has judged its last replies: send up to 8 requests at 281 s until it
  // hands on a new one, which then dates from after 280 s.
  for (int k = 0; k < 8 && w.core->source(0).last_sample().raw < 280 * S; k++) {
    if (w.exchange(0, 281 * S) == RxStatus::RX_STATUS_SAMPLE_NEW)
      break;
  }
  REQUIRE(w.core->source(0).last_sample().raw >= 280 * S);
  int64_t t = 282 * S;
  bool made = false;
  for (int k = 0; k < 8 && !made; k++, t += S)
    made = w.exchange(0, t) == RxStatus::RX_STATUS_SAMPLE_NEW;
  REQUIRE(made);
  t -= S;
  w.exchange(0, t + S);
  w.exchange(0, t + 2 * S);
  REQUIRE(t + 2 * S < at);
  w.core->tick(at);
  REQUIRE(w.ev.leaps == 1);
  w.exchange(0, at + 6 * S);
  const int before = w.core->discipline().updates();
  REQUIRE(w.exchange(0, at + 7 * S) == RxStatus::RX_STATUS_SAMPLE_NEW);
  CHECK(w.core->discipline().updates() == before + 1);
  CHECK(std::fabs(w.core->status(at + 8 * S).offset_us) < 1000.0);
  // The output of the filter, half of it from before the leap, moved with the time scale.
  const auto &r = w.core->source(0).regression();
  const double y0 = w.core->model().utc_minus(r.newest_raw(), UtcUs{r.newest_raw() + w.core->epoch()});
  CHECK(std::fabs(r.newest_y() - y0) < 1000.0);
}

#if NTP_MAX_REFCLOCKS > 0
TEST_CASE("leap rules: the samples of a reference clock beside the servers move with the leap (SPEC 6.6)") {
  World w;
  Clock pps;
  w.clock = &pps;
  before_leap(w, 2);
  RefclockConfig rc;
  rc.reference_id = make_refid('P', 'P', 'S', 0);
  rc.poll = 4;
  REQUIRE(w.core->add_refclock(&pps, rc, 0) == 0);
  w.run(0, 299 * S);
  REQUIRE(w.synced() && w.core->status(299 * S).selected_refclock == 0 && w.core->status(299 * S).leap_armed);
  const int64_t at = w.core->leap_raw();
  // The clock labels its seconds right from the leap on, without a new generation: its driver moved them.
  for (int64_t t = 299 * S; t < 400 * S; t += S) {
    if (t >= at && w.ev.leaps == 0)
      w.core->tick(at);
    pps.q.push_back(RefclockSample{t, UtcUs{w.server_utc(t)}, 2.0, 0});
    w.core->tick(t);
    w.note(t);
    if (w.ev.leaps == 1 && t == 300 * S)
      CHECK(std::fabs(w.core->refclock_estimate(0, t).centre_us) < 1000.0);
    if (w.ev.leaps == 1)
      CHECK(std::fabs(sample_offset_us(w.core->refclock(0).last_filtered(), w.core->model(), w.core->epoch())) <
            1000.0);
  }
  REQUIRE(w.ev.leaps == 1);
  CHECK(w.worst_offset_us < 1000.0);
}

TEST_CASE(
    "leap rules: a reference clock that relabels its seconds 3 s after the leap does not move the clock (SPEC 4)") {
  World w;
  Clock pps;
  w.clock = &pps;
  before_leap(w, 2);
  w.relabel_at = 303 * S;
  RefclockConfig rc;
  rc.reference_id = make_refid('P', 'P', 'S', 0);
  rc.poll = 0;
  REQUIRE(w.core->add_refclock(&pps, rc, 0) == 0);
  w.run(0, 400 * S, 10000);
  REQUIRE(w.ev.leaps == 1);
  CHECK(w.worst_offset_us < 1000.0);
  CHECK(w.ev.steps == 1);
}

TEST_CASE("leap rules: a reference clock votes for no leap second, and counts as a voter") {
  World w;
  Clock pps;
  w.clock = &pps;
  before_leap(w, 1);
  RefclockConfig rc;
  rc.reference_id = make_refid('P', 'P', 'S', 0);
  rc.poll = 4;
  REQUIRE(w.core->add_refclock(&pps, rc, 0) == 0);
  w.run(0, 290 * S);
  REQUIRE(w.synced() && w.core->source(0).leap() == LEAP_INSERT);
  // One of two votes is not more than half.
  CHECK(w.core->status(290 * S).leap == LEAP_NONE && !w.core->status(290 * S).leap_armed);
  CHECK(w.core->leap_raw() == INT64_MAX);
}
#endif  // NTP_MAX_REFCLOCKS > 0

TEST_CASE("leap rules: a leap second is applied once on its day, also when a server announces it again") {
  World w;
  before_leap(w, 1);
  w.run(0, 290 * S);
  REQUIRE(w.synced() && w.core->status(290 * S).leap_armed);
  const int64_t at = w.core->leap_raw();
  w.core->tick(at);
  REQUIRE(w.ev.leaps == 1);
  // The repeated 23:59:59 is still on the last day of December, and the server still says insert.
  REQUIRE(w.exchange(0, at + 300000) == RxStatus::RX_STATUS_SAMPLE_NEW);
  CHECK(w.core->source(0).leap() == LEAP_INSERT);
  CHECK(w.core->status(at + 400000).leap == LEAP_INSERT);
  CHECK(!w.core->status(at + 400000).leap_armed && w.core->leap_raw() == INT64_MAX);
  w.run(at + S, at + 20 * S, 10000);
  CHECK(w.ev.leaps == 1);
}

TEST_CASE("leap rules: the leap is a step at the raw time and nothing is smeared before it") {
  World w;
  before_leap(w, 1);
  w.run(0, 290 * S);
  REQUIRE(w.synced() && w.core->status(290 * S).leap_armed);
  const int64_t at = w.core->leap_raw();
  const ModelSnapshot before = w.core->published().load();
  // test_discipline.cpp owns the rule that a slew in progress goes on over its remaining time.
  // Before the leap the model counts at the rate of the servers: no part of the second is applied early.
  CHECK(std::fabs(w.core->published().load().utc_minus(at - 1000, UtcUs{w.server_utc(at - 1000)})) < 50.0);
  CHECK(std::fabs(w.core->published().load().utc_minus(at - S, UtcUs{w.server_utc(at - S)})) < 50.0);
  w.core->tick(at);
  REQUIRE(w.ev.leaps == 1);
  const ModelSnapshot after = w.core->published().load();
  // The whole second lies between the readings 2 ms apart, of the model from before the leap and from after it.
  const int64_t jump = after.raw_to_utc(at + 1000).us - before.raw_to_utc(at - 1000).us;
  CHECK(std::llabs(jump - (2000 - S)) < 50);
}

TEST_CASE("leap rules: when the client is not synchronised, an announced leap second is dropped and none is armed") {
  World w;
  w.utc0 = NEW_YEAR_2027 - 40000 * S;
  w.opt[0].leap = LEAP_INSERT;
  w.cfg.holdover_us = 600 * S;
  w.cfg.discipline.max_step_us = 10e6;
  w.cfg.discipline.ignored_corrections = -1;
  w.start(1);
  w.run(0, 300 * S);
  REQUIRE(w.synced() && w.core->status(300 * S).leap == LEAP_INSERT && w.core->status(300 * S).leap_armed);
  w.up[0] = false;
  w.run(300 * S, 3000 * S);
  REQUIRE(w.core->state() == SyncState::SYNC_STATE_UNSYNCED);
  CHECK(w.core->status(3000 * S).leap == LEAP_NONE && !w.core->status(3000 * S).leap_armed);
  CHECK(w.core->leap_raw() == INT64_MAX);
  // The server comes back 100 s off with the warning: the update is refused and the client stays unsynchronised.
  w.up[0] = true;
  w.ahead = 100 * S;
  w.core->restart_source(0, 3000 * S);
  w.run(3000 * S, 3300 * S);
  REQUIRE(w.core->state() == SyncState::SYNC_STATE_UNSYNCED && w.ev.refused > 0);
  // The announcement is back, so only the state keeps the leap from being armed.
  REQUIRE(w.core->status(3300 * S).leap == LEAP_INSERT);
  CHECK(!w.core->status(3300 * S).leap_armed && w.core->leap_raw() == INT64_MAX);
}

TEST_CASE("leap rules: an update arms the leap second at once, without waiting for a tick (SPEC 6.4)") {
  World w;
  before_leap(w, 1);
  for (int k = 0; k < 4; k++)
    w.exchange(0, k * 2 * S);
  REQUIRE(w.synced());
  CHECK(w.core->status(8 * S).leap == LEAP_INSERT && w.core->status(8 * S).leap_armed);
  CHECK(std::llabs(w.core->leap_raw() - 300 * S) < 100);
}

TEST_CASE("leap rules: the tick arms the leap second when the last day begins, between two polls") {
  World w;
  w.utc0 = NEW_YEAR_2027 - 86400 * S - 30 * S;  // 2026-12-30 23:59:30
  w.opt[0].leap = LEAP_INSERT;
  SourceConfig sc;
  sc.min_poll = sc.max_poll = 10;
  w.start(1, sc);
  w.run(0, 25 * S);
  REQUIRE(w.synced());
  CHECK(w.core->status(25 * S).leap == LEAP_INSERT && !w.core->status(25 * S).leap_armed);
  const uint32_t sent = w.core->source(0).sent();
  w.run(25 * S, 40 * S);
  CHECK(w.core->source(0).sent() == sent);
  CHECK(w.core->status(40 * S).leap_armed);
  CHECK(std::llabs(w.core->leap_raw() - (86400 + 30) * S) < 100000);
}

TEST_CASE("leap rules: a warning that the servers take back disarms the leap second") {
  World w;
  SourceConfig sc;
  sc.min_poll = sc.max_poll = 4;
  before_leap(w, 1, sc);
  w.leap_at = INT64_MAX;  // the servers do not leap
  w.run(0, 200 * S);
  REQUIRE(w.synced() && w.core->status(200 * S).leap_armed);
  w.opt[0].leap = LEAP_NONE;
  w.run(200 * S, 290 * S);
  CHECK(w.core->status(290 * S).leap == LEAP_NONE && !w.core->status(290 * S).leap_armed);
  CHECK(w.core->leap_raw() == INT64_MAX);
  w.run(290 * S, 400 * S);
  CHECK(w.ev.leaps == 0 && w.ev.steps == 1);
}

#if NTP_MAX_REFCLOCKS > 0
TEST_CASE("leap rules: a reference clock sample starts no selection in the 5 s after a leap (SPEC 4)") {
  World w;
  Clock pps;
  w.clock = &pps;
  before_leap(w, 2);
  RefclockConfig rc;
  rc.reference_id = make_refid('P', 'P', 'S', 0);
  rc.poll = 0;
  REQUIRE(w.core->add_refclock(&pps, rc, 0) == 0);
  w.run(0, 290 * S);
  REQUIRE(w.synced() && w.core->status(290 * S).leap_armed);
  w.run(290 * S, 300 * S + 500000, 10000);
  REQUIRE(w.ev.leaps == 1);
  const uint32_t selections = w.core->selection_report().count;
  w.run(300 * S + 500000, 305 * S - 10000, 10000);
  CHECK(w.core->selection_report().count == selections);
  w.run(305 * S - 10000, 308 * S, 10000);
  CHECK(w.core->selection_report().count > selections);
}
#endif  // NTP_MAX_REFCLOCKS > 0

TEST_CASE("leap rules: no leap second is armed while the model is not valid (SPEC 6.6)") {
  World w;
  w.utc0 = NEW_YEAR_2027 - 300 * S;
  w.build_time_s = NEW_YEAR_2027 / S - 100;  // the servers are before the build time: every update is refused
  w.opt[0].leap = LEAP_INSERT;
  w.start(1);
  w.run(0, 40 * S);
  REQUIRE(w.core->discipline().updates() == 0);
  REQUIRE(w.core->status(40 * S).refused_times > 0);
  // The vote has set the announcement and the client is not UNSYNCED, but no update has set the time.
  REQUIRE(w.core->state() == SyncState::SYNC_STATE_SYNCING);
  REQUIRE(w.core->status(40 * S).leap == LEAP_INSERT);
  CHECK(!w.core->model().valid);
  CHECK(!w.core->status(40 * S).leap_armed);
  CHECK(w.core->leap_raw() == INT64_MAX);
}

#if NTP_HAS_SERVED
TEST_CASE("leap rules: a reply that our server built just before the leap is still known as ours (SPEC 2.3, 6.6)") {
  World w;
  before_leap(w, 1);
  w.run(0, 290 * S);
  REQUIRE(w.synced() && w.core->status(290 * S).leap_armed);
  const int64_t at = w.core->leap_raw();
  const int64_t reference_raw = at - 2 * S;
  ServedInfo info;
  info.valid = true;
  info.stratum = 3;
  info.reference_id = 0x0A000007;
  info.reference_raw = reference_raw;
  info.root_delay_us = 5000;
  w.core->set_serving(true);
  w.core->note_served(info, at - S);
  // The reference time of that reply, on the model as it was before the leap.
  const ModelSnapshot before = w.core->published().load();
  w.core->tick(at);
  REQUIRE(w.ev.leaps == 1);
  const int64_t request_raw = at + 100000;
  w.request(0, request_raw);
  const int64_t t2_ns = w.server_utc(request_raw + w.one_way) * 1000;
  w.opt[0].stratum = 3;
  w.opt[0].reference_id = info.reference_id;
  w.opt[0].root_delay_s = 0.005;
  w.opt[0].reference_before_t2_ns = t2_ns - to_unix_ns(before.raw_to_utc(reference_raw)).ns;
  CHECK(w.reply(0) == RxStatus::RX_STATUS_SYNC_LOOP);
  // It is known only for as long as a reply built before the change can be on its way.
  w.request(0, request_raw);
  CHECK(w.reply(0, 2 * S) != RxStatus::RX_STATUS_SYNC_LOOP);
}
#endif

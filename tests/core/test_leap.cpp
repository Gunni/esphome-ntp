// Leap seconds (RFC 5905 7.3, A.5.5): the client takes the servers' leap indicator, arms it on the last day of
// June or December and applies it at the end of that UTC day as a step of the time scale, never as a clock offset.
#include <cmath>
#include <cstdlib>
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
constexpr int64_t NEW_YEAR_2027 = 1798761600LL * S;  // 2027-01-01 00:00:00 UTC, in µs

// Servers on a perfect clock whose UTC labels leap at raw = leap_at (the client's raw clock is perfect too).
struct LeapBench : ClientListener {
  TestRng rng{5};
  ClientConfig cfg;
  ClientCore *core{nullptr};
  int64_t utc_at_raw0{0};
  int64_t leap_at{INT64_MAX};  // raw time of the leap on the servers
  int64_t leap_step{0};        // -1 s (inserted) or +1 s (deleted)
  uint8_t li[MAX_SOURCES]{};   // what each server announces before the leap
  int steps{0}, leaps{0};
  double leap_step_seen{0.0};
  double worst_offset_us{0.0};  // largest combined offset after the first update
  std::vector<int64_t> requests;

  void on_step(double) override { this->steps++; }
  void on_leap(double step_us) override {
    this->leaps++;
    this->leap_step_seen = step_us;
  }
  int64_t server_utc(int64_t raw) const {
    return this->utc_at_raw0 + raw + (raw >= this->leap_at ? this->leap_step : 0);
  }
  void exchange(int i, int64_t raw) {
    uint8_t req[NTP_PACKET_SIZE], rep[NTP_PACKET_SIZE];
    this->core->make_request(i, raw, req);
    this->requests.push_back(raw);
    ReplyOptions o;
    o.leap = raw + 1000 >= this->leap_at ? LEAP_NONE : this->li[i];
    make_reply(req, this->server_utc(raw + 1000) * 1000, this->server_utc(raw + 1050) * 1000, rep, o);
    RxStatus st = this->core->on_response(i, rep, sizeof(rep), raw + 2050);
    if (st == RxStatus::RX_STATUS_SAMPLE_NEW && this->core->discipline().updates() > 1) {
      double o_us = std::fabs(this->core->status(raw + 2050).offset_us);
      this->worst_offset_us = o_us > this->worst_offset_us ? o_us : this->worst_offset_us;
    }
  }
  // Runs like the glue: polls that are due, a tick every second and as soon as an armed leap is due.
  void run(int64_t from, int64_t to) {
    for (int64_t raw = from; raw < to; raw += 10000) {
      if (raw % S == 0 || raw >= this->core->leap_raw())
        this->core->tick(raw);
      int d;
      while ((d = this->core->next_due(raw)) >= 0)
        this->exchange(d, raw);
    }
  }
  // Model minus the servers' UTC at raw, µs.
  double error_us(int64_t raw) const {
    return this->core->published().load().utc_minus(raw, UtcUs{this->server_utc(raw)});
  }
};
}  // namespace

TEST_CASE("leap: the last day of June or December, from a day count") {
  CHECK(is_leap_second_day(NEW_YEAR_2027 / S / 86400 - 1));   // 2026-12-31
  CHECK(!is_leap_second_day(NEW_YEAR_2027 / S / 86400 - 2));  // 2026-12-30
  CHECK(!is_leap_second_day(NEW_YEAR_2027 / S / 86400));      // 2027-01-01
  CHECK(is_leap_second_day(20634));                           // 2026-06-30
  CHECK(!is_leap_second_day(20633));                          // 2026-06-29
  CHECK(is_leap_second_day(19904));                           // 2024-06-30 (a leap year)
  CHECK(is_leap_second_day(0 + 364));                         // 1970-12-31
  // The last day of any other month is not one.
  CHECK(!is_leap_second_day(19782));       // 2024-02-29
  CHECK(!is_leap_second_day(19416));       // 2023-02-28
  CHECK(!is_leap_second_day(0 + 30));      // 1970-01-31
  CHECK(!is_leap_second_day(20634 - 30));  // 2026-05-31
  CHECK(!is_leap_second_day(20634 + 31));  // 2026-07-31
}

TEST_CASE("leap: only the last day of June and of December, in every day from 1900 to 2100") {
  // Walk the calendar from 1900-01-01 (day -25567) with the lengths of the months, apart from is_leap_second_day.
  int64_t day = -25567;
  int leap_days = 0;
  for (int year = 1900; year <= 2100; year++) {
    const bool leap_year = year % 4 == 0 && (year % 100 != 0 || year % 400 == 0);
    const int lengths[12] = {31, leap_year ? 29 : 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    for (int month = 1; month <= 12; month++) {
      for (int d = 1; d <= lengths[month - 1]; d++, day++) {
        const bool want = (month == 6 && d == 30) || (month == 12 && d == 31);
        leap_days += want ? 1 : 0;
        if (is_leap_second_day(day) != want)
          CHECK(is_leap_second_day(day) == want);  // reported once per wrong day
      }
    }
  }
  CHECK(leap_days == 2 * 201);
  CHECK(day == 47847);  // 2101-01-01: the calendar walk ended where it should
}

TEST_CASE("leap: an inserted second is announced, applied at the end of the day, and is not an offset") {
  LeapBench b;
  b.utc_at_raw0 = NEW_YEAR_2027 - 300 * S;  // 2026-12-31 23:55:00
  b.leap_at = 300 * S;                      // the servers repeat 23:59:59 from here
  b.leap_step = -S;
  b.li[0] = LEAP_INSERT;
  b.cfg.build_time_unix_s = b.utc_at_raw0 / S - 86400;
  ClientCore core(b.cfg, b.rng, 0);
  b.core = &core;
  core.set_listener(&b);
  core.add_source(SourceConfig{}, 0);

  b.run(0, 200 * S);
  CHECK(core.state() == SyncState::SYNC_STATE_SYNCED);
  ClientStatus st = core.status(200 * S);
  CHECK(st.leap == LEAP_INSERT && st.leap_armed);
  CHECK(std::llabs(core.leap_raw() - 300 * S) < 100);  // the end of the UTC day, on the raw clock
  CHECK(b.leaps == 0 && b.steps == 1);
  b.run(200 * S, 290 * S);
  // A second source starts 10 s before the leap: its burst of requests, 2 s apart, runs into the guard time.
  b.li[1] = LEAP_INSERT;
  core.add_source(SourceConfig{}, 290 * S);
  b.run(290 * S, 299990000);
  // At 290, 292 and 294 s. The fourth, due at 296 s, waits for the end of the guard time.
  CHECK(core.source(1).sent() == 3);
  CHECK(b.leaps == 0);
  const uint32_t gen = core.published().load().generation;
  const int updates = core.discipline().updates();
  CHECK_NEAR(b.error_us(299990000), 0.0, 50.0);
  b.run(299990000, 300020000);  // across the leap
  CHECK(b.leaps == 1);
  CHECK_NEAR(b.leap_step_seen, -1e6, 1e-9);
  // 20 ms after midnight the model reads 23:59:59.02, as the servers do: no second of error at any time.
  CHECK_NEAR(b.error_us(300020000), 0.0, 50.0);
  ModelSnapshot m = core.published().load();
  CHECK(m.raw_to_utc(300020000).us / S == NEW_YEAR_2027 / S - 1);
  CHECK(m.generation == gen + 1);                 // a step of the timeline for consumers ...
  CHECK(b.steps == 1);                            // ... but not a clock correction (on_step),
  CHECK(core.discipline().updates() == updates);  // ... and not an update that eats make_step's limit.
  st = core.status(300020000);
  CHECK(st.leap == LEAP_NONE && !st.leap_armed && core.leap_raw() == INT64_MAX);

  b.run(300020000, 600 * S);
  CHECK(b.leaps == 1);  // once: the repeated 23:59:59 doesn't arm it again
  CHECK(b.steps == 1);
  CHECK(core.state() == SyncState::SYNC_STATE_SYNCED);
  CHECK_NEAR(b.error_us(600 * S), 0.0, 50.0);
  // The servers' 1 s jump never showed up as an offset to correct.
  CHECK(b.worst_offset_us < 1000.0);
  // No request within the guard time around the leap (a reply straddling it would be 1 s off).
  for (int64_t r : b.requests)
    CHECK(std::llabs(r - 300 * S) >= 5 * S - 20000);
  CHECK(core.source(0).received() == core.source(0).sent());
  CHECK(core.source(1).received() == core.source(1).sent());
}

TEST_CASE("leap: a deleted second skips 23:59:59") {
  LeapBench b;
  b.utc_at_raw0 = NEW_YEAR_2027 - 300 * S;
  b.leap_at = 299 * S;  // 23:59:58 ends, 00:00:00 begins
  b.leap_step = S;
  b.li[0] = LEAP_DELETE;
  b.cfg.build_time_unix_s = b.utc_at_raw0 / S - 86400;
  ClientCore core(b.cfg, b.rng, 0);
  b.core = &core;
  core.set_listener(&b);
  core.add_source(SourceConfig{}, 0);
  b.run(0, 298 * S);
  CHECK(core.status(298 * S).leap == LEAP_DELETE && core.status(298 * S).leap_armed);
  CHECK(std::llabs(core.leap_raw() - 299 * S) < 100);
  b.run(298 * S, 299020000);
  CHECK(b.leaps == 1);
  CHECK_NEAR(b.leap_step_seen, 1e6, 1e-9);
  CHECK(core.published().load().raw_to_utc(299020000).us / S == NEW_YEAR_2027 / S);  // 00:00:00, 23:59:59 never was
  b.run(299020000, 600 * S);
  CHECK(b.leaps == 1 && b.steps == 1);
  CHECK_NEAR(b.error_us(600 * S), 0.0, 50.0);
  CHECK(b.worst_offset_us < 1000.0);
}

TEST_CASE("leap: a warning on the last day of a month other than June or December is not acted on") {
  LeapBench b;
  b.utc_at_raw0 = NEW_YEAR_2027 + 31 * 86400 * S - 300 * S;  // 2027-01-31 23:55:00
  b.li[0] = LEAP_INSERT;
  b.cfg.build_time_unix_s = b.utc_at_raw0 / S - 86400;
  ClientCore core(b.cfg, b.rng, 0);
  b.core = &core;
  core.set_listener(&b);
  core.add_source(SourceConfig{}, 0);
  b.run(0, 290 * S);
  CHECK(core.status(290 * S).leap == LEAP_INSERT && !core.status(290 * S).leap_armed);
  CHECK(core.leap_raw() == INT64_MAX);
  b.run(290 * S, 400 * S);  // across that midnight
  CHECK(b.leaps == 0 && !core.status(400 * S).leap_armed);
  CHECK_NEAR(b.error_us(400 * S), 0.0, 50.0);
}

TEST_CASE("leap: a warning before the last day of December is noted but not armed; a minority can't schedule one") {
  // One day early (2026-12-30 23:55): nothing happens at that midnight.
  {
    LeapBench b;
    b.utc_at_raw0 = NEW_YEAR_2027 - 86400 * S - 300 * S;
    b.li[0] = LEAP_INSERT;
    b.cfg.build_time_unix_s = b.utc_at_raw0 / S - 86400;
    ClientCore core(b.cfg, b.rng, 0);
    b.core = &core;
    core.set_listener(&b);
    core.add_source(SourceConfig{}, 0);
    b.run(0, 290 * S);
    CHECK(core.status(290 * S).leap == LEAP_INSERT && !core.status(290 * S).leap_armed);
    CHECK(core.leap_raw() == INT64_MAX);
    b.run(290 * S, 400 * S);
    CHECK(b.leaps == 0);
    // Past midnight it is the last day of December: armed for the coming midnight.
    CHECK(core.status(400 * S).leap_armed);
    CHECK(std::llabs(core.leap_raw() - (86400 + 300) * S) < 100000);
    CHECK_NEAR(b.error_us(400 * S), 0.0, 50.0);
  }
  // Three servers on the last day, one of them alone with a warning: no leap.
  {
    LeapBench b;
    b.utc_at_raw0 = NEW_YEAR_2027 - 300 * S;
    b.li[1] = LEAP_INSERT;
    b.cfg.build_time_unix_s = b.utc_at_raw0 / S - 86400;
    ClientCore core(b.cfg, b.rng, 0);
    b.core = &core;
    core.set_listener(&b);
    for (int i = 0; i < 3; i++)
      core.add_source(SourceConfig{}, 0);
    b.run(0, 400 * S);
    CHECK(core.source(1).leap() == LEAP_INSERT);
    CHECK(core.status(250 * S).leap == LEAP_NONE);
    CHECK(b.leaps == 0);
    CHECK_NEAR(b.error_us(400 * S), 0.0, 50.0);
    // Two of three: it is on.
    b.li[0] = LEAP_INSERT;
    b.run(400 * S, 500 * S);
    CHECK(core.status(500 * S).leap == LEAP_INSERT);
  }
}

TEST_CASE("leap: once applied, the sources' warnings from before it are used up: no second announcement (SPEC 6.6)") {
  LeapBench b;
  b.utc_at_raw0 = NEW_YEAR_2027 - 300 * S;
  b.leap_at = 300 * S;
  b.leap_step = -S;
  b.li[0] = b.li[1] = b.li[2] = LEAP_INSERT;
  b.cfg.build_time_unix_s = b.utc_at_raw0 / S - 86400;
  ClientCore core(b.cfg, b.rng, 0);
  b.core = &core;
  core.set_listener(&b);
  for (int i = 0; i < 3; i++)
    core.add_source(SourceConfig{}, 0);
  b.run(0, 300020000);  // across the leap
  REQUIRE(b.leaps == 1);
  CHECK(core.status(300020000).leap == LEAP_NONE);
  for (int i = 0; i < 3; i++)
    CHECK(core.source(i).leap() == LEAP_NONE);
  // The first server polled after the leap says LI 0. The other two have not been asked again: what they said
  // before the leap was about the second that has now been inserted, and is no majority for another one.
  const uint32_t selections = core.selection_report().count;
  b.exchange(0, 306 * S);
  CHECK(core.selection_report().count == selections + 1);
  CHECK(core.status(306 * S + 2050).leap == LEAP_NONE);
  b.run(306 * S + 10000, 600 * S);
  CHECK(b.leaps == 1 && core.status(600 * S).leap == LEAP_NONE);
}

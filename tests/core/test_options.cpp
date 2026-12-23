// The options of a server reach their effect (SPEC 10): iburst, min_samples, max_samples, prefer and filter, through
// the client core.
#include "../../components/ntp/client_core.h"
#include "mini_test.h"
#include "test_util.h"

using namespace esphome::ntp::core;
using test_util::make_reply;
using test_util::ReplyOptions;
using test_util::TestRng;
using test_util::TopRng;

namespace {
constexpr int64_t S = 1000000;
constexpr int64_t UTC0 = 1795780800LL * S;  // the time of the servers at raw 0 (the raw clock is perfect)

struct Bench {
  TestRng rng{7};
  ClientConfig cfg;
  uint8_t req[MAX_SOURCES][NTP_PACKET_SIZE]{};
  int64_t sent_at[MAX_SOURCES]{};

  Bench() { this->cfg.build_time_unix_s = UTC0 / S - 86400; }
  void request(ClientCore &core, int i, int64_t raw) {
    core.make_request(i, raw, this->req[i]);
    this->sent_at[i] = raw;
  }
  // The reply to the last request of source i: the server is `ahead_us` ahead of the client, each direction of the
  // path takes `one_way` µs and the server takes 50 µs to answer.
  RxStatus reply(ClientCore &core, int i, int64_t one_way, int64_t ahead_us = 0, const ReplyOptions &o = {}) {
    uint8_t rep[NTP_PACKET_SIZE];
    const int64_t t = UTC0 + this->sent_at[i] + ahead_us;
    make_reply(this->req[i], (t + one_way) * 1000, (t + one_way + 50) * 1000, rep, o);
    return core.on_response(i, rep, sizeof(rep), this->sent_at[i] + 2 * one_way + 50);
  }
};
}  // namespace

TEST_CASE("option: iburst starts a burst of requests about 2 s apart; without it the first poll is alone") {
  for (const bool iburst : {true, false}) {
    Bench b;
    TopRng rng;  // the longest jitter: anything above 2 percent shows
    ClientCore core(b.cfg, rng, 0);
    SourceConfig sc;
    sc.iburst = iburst;
    REQUIRE(core.add_source(sc, 0) == 0);
    CHECK(core.source(0).in_burst() == iburst);
    b.request(core, 0, 0);
    REQUIRE(b.reply(core, 0, 1000) == RxStatus::RX_STATUS_SAMPLE_NEW);
    // With iburst the next request is due 2 s after the last one, later by at most 2 percent of that (2.04 s).
    CHECK(core.next_due(S) == -1);
    CHECK((core.next_due(2 * S + 2 * S / 50) == 0) == iburst);
  }
}

TEST_CASE("option: max_samples is the most samples a fit holds") {
  for (const int cap : {5, 0}) {
    Bench b;
    ClientCore core(b.cfg, b.rng, 0);
    SourceConfig sc;
    sc.max_samples = cap;
    REQUIRE(core.add_source(sc, 0) == 0);
    for (int k = 0; k < 12; k++) {
      b.request(core, 0, k * 16 * S);
      b.reply(core, 0, 1000);
    }
    CHECK(core.source(0).samples() == (cap > 0 ? cap : 12));
  }
}

TEST_CASE("option: min_samples is the fewest samples the runs test leaves in the fit") {
  // The offsets fall away at 160 µs per poll for 20 polls, then hold: the old half of the fit does not match the new.
  for (const int floor : {6, 30}) {
    Bench b;
    ClientCore core(b.cfg, b.rng, 0);
    SourceConfig sc;
    sc.min_samples = floor;
    REQUIRE(core.add_source(sc, 0) == 0);
    TestRng noise(5);
    for (int k = 0; k < 40; k++) {
      b.request(core, 0, k * 16 * S);
      b.reply(core, 0, 1000, (k < 20 ? (19 - k) * 160 : 0) + int64_t(noise.normal() * 5.0));
    }
    CHECK(core.source(0).regression().runs_drops() > 0);
    if (floor == 6) {
      CHECK(core.source(0).samples() < 30);
    } else {
      CHECK(core.source(0).samples() >= 30);
    }
  }
}

TEST_CASE("option: prefer on a server far away is followed though another is much closer") {
  for (const bool prefer : {false, true}) {
    Bench b;
    ClientCore core(b.cfg, b.rng, 0);
    SourceConfig far;
    far.prefer = prefer;
    ReplyOptions distant;  // a long way from its primary
    distant.root_delay_s = 0.2;
    REQUIRE(core.add_source(far, 0) == 0);
    REQUIRE(core.add_source(SourceConfig{}, 0) == 1);
    for (int k = 0; k < 3; k++) {
      b.request(core, 0, k * 2 * S);
      b.request(core, 1, k * 2 * S);
      REQUIRE(b.reply(core, 0, 2500, 0, distant) == RxStatus::RX_STATUS_SAMPLE_NEW);
      REQUIRE(b.reply(core, 1, 1000) == RxStatus::RX_STATUS_SAMPLE_NEW);
    }
    core.tick(5 * S);
    REQUIRE(core.state() == SyncState::SYNC_STATE_SYNCED);
    CHECK(core.selection_report().selected == (prefer ? 0 : 1));
  }
}

TEST_CASE("option: filter on a server lets a poll without a reply complete the filter and start a selection") {
  Bench b;
  ClientCore core(b.cfg, b.rng, 0);
  SourceConfig sc;
  sc.filter = 3;
  REQUIRE(core.add_source(sc, 0) == 0);
  // Three polls make one filtered sample: two answered, the third not.
  b.request(core, 0, 0);
  REQUIRE(b.reply(core, 0, 1000) == RxStatus::RX_STATUS_SAMPLE_STORED);
  b.request(core, 0, 2 * S);
  REQUIRE(b.reply(core, 0, 1000) == RxStatus::RX_STATUS_SAMPLE_STORED);
  b.request(core, 0, 4 * S);
  CHECK(core.source(0).samples() == 0);
  // The fourth request finds the third unanswered: that completes the third poll, and its sample enters the fit.
  const uint32_t selections = core.selection_report().count;
  b.request(core, 0, 6 * S);
  CHECK(core.source(0).samples() == 1);
  CHECK(core.selection_report().count == selections + 1);
}

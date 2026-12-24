// The client core across its sources (SPEC 5, 6): what a reply's receive stamp may do to the clock model.
#include "../../components/ntp/client_core.h"
#include "mini_test.h"
#include "test_util.h"

using namespace esphome::ntp::core;
using test_util::make_reply;
using test_util::ReplyOptions;
using test_util::TestRng;

namespace {
constexpr int64_t S = 1000000;
constexpr int64_t UTC0 = 1795780800LL * S;  // the servers' time at raw 0 (the client's raw clock is perfect)

struct Bench {
  TestRng rng{7};
  ClientConfig cfg;
  uint8_t req[MAX_SOURCES][NTP_PACKET_SIZE]{};
  int64_t sent_at[MAX_SOURCES]{};

  void request(ClientCore &core, int i, int64_t raw) {
    core.make_request(i, raw, this->req[i]);
    this->sent_at[i] = raw;
  }
  // The reply to source i's last request, `one_way` µs each way and 50 µs in the server, handed to the core now.
  RxStatus reply(ClientCore &core, int i, int64_t one_way, const ReplyOptions &o = {}) {
    uint8_t rep[NTP_PACKET_SIZE];
    const int64_t t = UTC0 + this->sent_at[i];
    make_reply(this->req[i], (t + one_way) * 1000, (t + one_way + 50) * 1000, rep, o);
    return core.on_response(i, rep, sizeof(rep), this->sent_at[i] + 2 * one_way + 50);
  }
};
}  // namespace

TEST_CASE("client: a reply stamped before the last update, handed over after it, doesn't move the model's anchor "
          "back") {
  Bench b;
  b.cfg.build_time_unix_s = UTC0 / S - 86400;
  ClientCore core(b.cfg, b.rng, 0);
  REQUIRE(core.add_source(SourceConfig{}, 0) == 0);
  REQUIRE(core.add_source(SourceConfig{}, 0) == 1);
  ReplyOptions far;  // source 0: a long way from its primary, and 2.5 ms away
  far.root_delay_s = 0.2;
  // Source 0 alone answers at first, and is followed.
  for (int k = 0; k < 3; k++) {
    b.request(core, 0, k * 2 * S);
    REQUIRE(b.reply(core, 0, 2500, far) == RxStatus::RX_STATUS_SAMPLE_NEW);
  }
  REQUIRE(core.discipline().updates() == 1);
  REQUIRE(core.selection_report().selected == 0);
  // Source 1, 1 ms away, starts to answer: two samples, not selectable yet.
  for (int k = 0; k < 2; k++) {
    b.request(core, 1, (5 + 2 * k) * S);
    REQUIRE(b.reply(core, 1, 1000) == RxStatus::RX_STATUS_SAMPLE_NEW);
  }
  REQUIRE(core.discipline().updates() == 1);
  // Both are asked at 9 s. Source 1's reply arrives first (stamped 9.00205 s), source 0's later (9.00505 s), but
  // the later one is handed to the core first, as replies on two sockets can be.
  b.request(core, 0, 9 * S);
  b.request(core, 1, 9 * S);
  REQUIRE(b.reply(core, 0, 2500, far) == RxStatus::RX_STATUS_SAMPLE_NEW);
  REQUIRE(core.discipline().updates() == 2);
  const int64_t anchor = core.model().raw0;
  CHECK(anchor == 9 * S + 5050);
  // Source 1 is a hundred times closer and takes over at once, with a fresh sample: an update, stamped earlier
  // than the model's anchor.
  REQUIRE(b.reply(core, 1, 1000) == RxStatus::RX_STATUS_SAMPLE_NEW);
  REQUIRE(core.selection_report().selected == 1);
  REQUIRE(core.discipline().updates() == 3);
  // The model is only ever anchored forwards (clock_model.h, reanchor()), and no update comes before the last one.
  CHECK(core.model().raw0 >= anchor);
  CHECK(core.discipline().last_update_raw() >= anchor);
  CHECK(core.status(10 * S).update_interval_us >= 0);
  CHECK(core.published().load().raw0 == core.model().raw0);
}

namespace {
// Records every state change the core tells its listener.
struct StateLog final : ClientListener {
  int left_synced{0};  // SYNCED to anything else
  int64_t *now{nullptr};
  int64_t first_left_raw{-1};
  SyncState first_left_to{SyncState::SYNC_STATE_SYNCED};
  void on_state(SyncState from, SyncState to) override {
    if (from == SyncState::SYNC_STATE_SYNCED && this->left_synced++ == 0) {
      this->first_left_raw = *this->now;
      this->first_left_to = to;
    }
  }
};
}  // namespace

TEST_CASE("client: synced on a short burst stays synced while its source answers, and leaves only once it is "
          "unreachable") {
  Bench b;
  b.cfg.build_time_unix_s = UTC0 / S - 86400;
  ClientCore core(b.cfg, b.rng, 0);
  SourceConfig sc;
  sc.min_poll = 6;
  sc.max_poll = 6;
  for (int i = 0; i < 4; i++)
    REQUIRE(core.add_source(sc, 0) == i);  // source 0 answers; 1-3 never do
  int64_t now = 0;
  StateLog log;
  log.now = &now;
  core.set_listener(&log);
  TestRng jitter{11};
  bool answering = true;
  int64_t synced_at = -1;
  // One second at a time: the polls that are due go out, source 0's reply (2 ms each way, its time off by up to
  // ±20 ms, a busy Wi-Fi path) comes straight back, then the core's tick.
  auto second = [&]() {
    for (int i = core.next_due(now); i >= 0; i = core.next_due(now)) {
      b.request(core, i, now);
      if (i != 0 || !answering)
        continue;
      const int64_t e = int64_t((double(jitter.next_u32()) / 4294967296.0 - 0.5) * 40000.0);
      uint8_t rep[NTP_PACKET_SIZE];
      const int64_t t = UTC0 + now + e;
      make_reply(b.req[0], (t + 2000) * 1000, (t + 2050) * 1000, rep);
      core.on_response(0, rep, sizeof(rep), now + 4050);
    }
    core.tick(now);
    if (synced_at < 0 && core.state() == SyncState::SYNC_STATE_SYNCED)
      synced_at = now;
  };
  for (; now <= 120 * S; now += S)
    second();
  REQUIRE(synced_at >= 0);
  // Synced on the burst; updated by its third and fourth samples and the first 64 s poll. A distance test at every
  // tick would drop it at 7 s and again at 52 s.
  CHECK(synced_at <= 10 * S);
  CHECK(core.discipline().updates() == 3);
  CHECK(log.left_synced == 0);
  CHECK(core.state() == SyncState::SYNC_STATE_SYNCED);

  // The source goes silent: the clock stays synced on it until its reach register runs empty (8 polls), and then
  // leaves SYNCED for good.
  answering = false;
  int64_t empty_at = -1;
  for (; now <= 1200 * S; now += S) {
    second();
    if (empty_at < 0 && core.source(0).reach() == 0)
      empty_at = now;
    if (empty_at < 0)
      CHECK(core.state() == SyncState::SYNC_STATE_SYNCED);
    else
      CHECK(core.state() != SyncState::SYNC_STATE_SYNCED);
  }
  REQUIRE(empty_at > 0);
  CHECK(log.left_synced == 1);
  CHECK(log.first_left_raw == empty_at);
  CHECK(log.first_left_to == SyncState::SYNC_STATE_HOLDOVER);
  CHECK(core.selection_report().outcome == SelectionOutcome::SELECTION_OUTCOME_NO_CANDIDATES);
  CHECK(core.state() ==
        SyncState::SYNC_STATE_UNSYNCED);  // its bound was past max_error already: no holdover to speak of
}

TEST_CASE("client: synced on its only source, the clock leaves SYNCED once that source is removed") {
  Bench b;
  b.cfg.build_time_unix_s = UTC0 / S - 86400;
  ClientCore core(b.cfg, b.rng, 0);
  REQUIRE(core.add_source(SourceConfig{}, 0) == 0);
  for (int k = 0; k < 3; k++) {
    b.request(core, 0, k * 2 * S);
    REQUIRE(b.reply(core, 0, 1000) == RxStatus::RX_STATUS_SAMPLE_NEW);
  }
  core.tick(5 * S);
  REQUIRE(core.state() == SyncState::SYNC_STATE_SYNCED);
  // The selection the removal starts has no candidate; the next tick finds nothing reachable either.
  core.remove_source(0, 5 * S);
  CHECK(core.state() != SyncState::SYNC_STATE_SYNCED);
  core.tick(6 * S);
  CHECK(core.state() != SyncState::SYNC_STATE_SYNCED);
}

TEST_CASE("client: removing the followed source starts a selection at once, which follows the other one") {
  Bench b;
  b.cfg.build_time_unix_s = UTC0 / S - 86400;
  ClientCore core(b.cfg, b.rng, 0);
  REQUIRE(core.add_source(SourceConfig{}, 0) == 0);
  REQUIRE(core.add_source(SourceConfig{}, 0) == 1);
  // Both answer; source 0, 1 ms away, is closer than source 1 (3 ms) and is followed.
  for (int k = 0; k < 3; k++) {
    b.request(core, 0, k * 2 * S);
    b.request(core, 1, k * 2 * S);
    REQUIRE(b.reply(core, 0, 1000) == RxStatus::RX_STATUS_SAMPLE_NEW);
    REQUIRE(b.reply(core, 1, 3000) == RxStatus::RX_STATUS_SAMPLE_NEW);
  }
  core.tick(5 * S);
  REQUIRE(core.state() == SyncState::SYNC_STATE_SYNCED);
  // Source 1 answers once more: a sample the clock hasn't been updated from yet (SPEC 5.6), so it can be followed
  // at once.
  b.request(core, 1, 6 * S);
  REQUIRE(b.reply(core, 1, 3000) == RxStatus::RX_STATUS_SAMPLE_NEW);
  REQUIRE(core.source(0).selected);
  const uint32_t selections = core.selection_report().count;
  core.remove_source(0, 7 * S);
  // Not at the next tick or the next sample: the removal itself selects again, and source 1 is followed.
  CHECK(core.selection_report().count == selections + 1);
  CHECK(core.selection_report().selected == 1);
  CHECK(core.source(1).selected);
  // Never SYNCED with nothing followed.
  CHECK((core.state() != SyncState::SYNC_STATE_SYNCED || core.source(0).selected || core.source(1).selected));
}

TEST_CASE("client: after a failed selection nothing is followed until the chosen source has a new sample") {
  Bench b;
  b.cfg.build_time_unix_s = UTC0 / S - 86400;
  ClientCore core(b.cfg, b.rng, 0);
  REQUIRE(core.add_source(SourceConfig{}, 0) == 0);
  REQUIRE(core.add_source(SourceConfig{}, 0) == 1);
  // Both answer; source 0, 1 ms away, is closer than source 1 (3 ms) and is followed.
  for (int k = 0; k < 3; k++) {
    b.request(core, 0, k * 2 * S);
    b.request(core, 1, k * 2 * S);
    REQUIRE(b.reply(core, 0, 1000) == RxStatus::RX_STATUS_SAMPLE_NEW);
    REQUIRE(b.reply(core, 1, 3000) == RxStatus::RX_STATUS_SAMPLE_NEW);
  }
  core.tick(5 * S);
  REQUIRE(core.state() == SyncState::SYNC_STATE_SYNCED);
  REQUIRE(core.source(0).selected);

  // Source 1 answers a second off for a while: the two sources disagree, so neither is followed (SPEC 5.3).
  int64_t now = 6 * S;
  for (int k = 0; k < 8 && core.selection_report().outcome != SelectionOutcome::SELECTION_OUTCOME_NO_MAJORITY; k++) {
    b.request(core, 1, now);
    uint8_t rep[NTP_PACKET_SIZE];
    const int64_t t = UTC0 + now + S;
    make_reply(b.req[1], (t + 3000) * 1000, (t + 3050) * 1000, rep);
    core.on_response(1, rep, sizeof(rep), now + 6050);
    now += 2 * S;
  }
  REQUIRE(core.selection_report().outcome == SelectionOutcome::SELECTION_OUTCOME_NO_MAJORITY);
  CHECK(!core.source(0).selected);
  CHECK(!core.source(1).selected);

  // Source 1 is right again. The selection chooses source 0, the closer one; its sample is not new since the last
  // clock update, and source 0 is no longer the followed source, so the selection waits for a sample of it. A core
  // that still followed source 0 would carry on with it at once.
  b.request(core, 1, now);
  REQUIRE(b.reply(core, 1, 3000) == RxStatus::RX_STATUS_SAMPLE_NEW);
  CHECK(core.selection_report().outcome == SelectionOutcome::SELECTION_OUTCOME_WAITS_UPDATE);
  CHECK(core.selection_report().selected == -1);
  CHECK(!core.source(0).selected);
  CHECK(!core.source(1).selected);
  CHECK(core.state() != SyncState::SYNC_STATE_SYNCED);

  // Source 0 answers: it is followed again.
  b.request(core, 0, now + S);
  REQUIRE(b.reply(core, 0, 1000) == RxStatus::RX_STATUS_SAMPLE_NEW);
  CHECK(core.selection_report().outcome == SelectionOutcome::SELECTION_OUTCOME_SELECTED);
  CHECK(core.selection_report().selected == 0);
  CHECK(core.source(0).selected);
}

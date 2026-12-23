// Selection (SPEC 5): candidates and reachability, the start-up wait, agreement, trust, require, prefer, the
// hysteresis, waiting for a fresh sample, the leap vote and the combination.
#include <cmath>

#include "../../components/ntp/selection.h"
#include "mini_test.h"

using namespace esphome::ntp::core;

namespace {
constexpr int64_t S = 1000000;
constexpr int N = MAX_SELECTION;

// A selectable NTP source with its interval [centre - distance, centre + distance].
SelectInput source(double centre, double distance, uint8_t options = 0, uint8_t stratum = 2) {
  SelectInput s;
  s.active = true;
  s.ntp = true;
  s.options = options;
  s.est.usable = true;
  s.est.has_stats = true;
  s.est.status = SourceStatus::SOURCE_STATUS_OK;
  s.est.centre_us = centre;
  s.est.offset_us = centre;
  s.est.distance_us = distance;
  s.est.stratum = stratum;
  s.est.freq_valid = true;
  s.est.freq_ppm = 10.0;
  s.est.freq_sd_ppm = 0.1;
  s.est.skew_ppm = 0.3;
  s.est.offset_sd_us = 5.0;
  s.est.oldest_raw = 0;
  s.est.newest_raw = 1000 * S;
  s.reach = 0xFF;
  s.known_reach = 0xFF;
  s.reach_size = 8;
  return s;
}

struct Inputs {
  SelectInput in[N]{};
  SelectInput &operator[](int i) { return this->in[i]; }
};

// A selection of `in` started by a new sample of `updated` (fresh).
SelectionResult run(Selector &sel, Inputs &in, int updated, int min_sources = 1) {
  if (updated >= 0)
    sel.set_fresh(updated);
  return sel.select(in.in, updated, min_sources, 1.0);
}
}  // namespace

TEST_CASE("selection: a majority agrees; the one outside is a falseticker; the closest is chosen") {
  Selector sel;
  Inputs in;
  in[0] = source(0, 1000);
  in[1] = source(300, 500);
  in[2] = source(50000, 1000);
  const SelectionResult r = run(sel, in, 1);
  CHECK(r.outcome == SelectionOutcome::SELECTION_OUTCOME_SELECTED);
  CHECK(r.candidates == 3 && r.agree == 2 && !r.trusted && r.survivors == 2);
  CHECK(r.state[2] == SelectState::SELECT_STATE_FALSETICKER && !r.truechimer[2]);
  CHECK(r.chosen == 1 && r.state[1] == SelectState::SELECT_STATE_SELECTED);  // the smaller distance
  CHECK(r.state[0] == SelectState::SELECT_STATE_CANDIDATE);
  CHECK(r.update);  // its new sample started it
}

TEST_CASE("selection: two that disagree: no majority, both falsetickers, whichever is preferred") {
  Selector sel;
  Inputs in;
  in[0] = source(0, 100, SELECT_OPTION_PREFER);
  in[1] = source(5000, 100);
  const SelectionResult r = run(sel, in, 0);
  CHECK(r.outcome == SelectionOutcome::SELECTION_OUTCOME_NO_MAJORITY);
  CHECK(r.state[0] == SelectState::SELECT_STATE_FALSETICKER && r.state[1] == SelectState::SELECT_STATE_FALSETICKER);
  CHECK(r.agree == 1 && r.candidates == 2);
}

TEST_CASE("selection: trusted sources decide; an untrusted one must lie within their intersection") {
  Selector sel;
  Inputs in;
  in[0] = source(0, 100, SELECT_OPTION_TRUST);
  in[1] = source(1000, 100);  // outside: the untrusted majority doesn't matter
  in[2] = source(1000, 100);
  in[3] = source(10, 50);  // within the trusted interval
#if NTP_MAX_REFCLOCKS > 0  // a fifth input exists only with a reference clock slot
  in[4] = source(90, 50);  // overlaps the trusted point, but sticks out of [-100, 100]
#endif
  const SelectionResult r = run(sel, in, 3);
  CHECK(r.trusted && r.candidates == 1 && r.agree == 1);
  CHECK(r.outcome == SelectionOutcome::SELECTION_OUTCOME_SELECTED);
  CHECK(r.state[1] == SelectState::SELECT_STATE_FALSETICKER && r.state[2] == SelectState::SELECT_STATE_FALSETICKER);
  CHECK(r.truechimer[0] && r.truechimer[3]);
#if NTP_MAX_REFCLOCKS > 0
  CHECK(r.state[4] == SelectState::SELECT_STATE_UNTRUSTED);
  CHECK(!r.truechimer[4]);
#endif
  CHECK(r.chosen == 3);  // an untrusted survivor may be followed: it can't move the result out
}

TEST_CASE("selection: the fewest sources (SPEC 5.3)") {
  Selector sel;
  Inputs in;
  in[0] = source(0, 100);
  in[1] = source(10, 100);
  CHECK(run(sel, in, 0, 3).outcome == SelectionOutcome::SELECTION_OUTCOME_TOO_FEW_SOURCES);
  CHECK(run(sel, in, 0, 2).outcome == SelectionOutcome::SELECTION_OUTCOME_SELECTED);
}

#if NTP_MAX_REFCLOCKS > 0
TEST_CASE("selection: require (SPEC 5.3)") {
  Selector sel;
  Inputs in;
  in[0] = source(0, 100);
  in[1] = source(10, 100);
  SelectInput rc = source(5000, 10, SELECT_OPTION_REQUIRE, 0);  // a reference clock that requires, far off
  rc.ntp = false;
  in[MAX_SOURCES] = rc;
  in[MAX_SOURCES].est.usable = false;  // not even a candidate: it still requires
  in[MAX_SOURCES].est.status = SourceStatus::SOURCE_STATUS_BAD_STATS;
  CHECK(run(sel, in, 0).outcome == SelectionOutcome::SELECTION_OUTCOME_NO_REQUIRED);
}
#endif

TEST_CASE("selection: a preferred survivor leaves the others not preferred; stratum weighs 1 ms") {
  Selector sel;
  Inputs in;
  in[0] = source(0, 100);
  in[1] = source(10, 800, SELECT_OPTION_PREFER);
  in[2] = source(20, 100);
  const SelectionResult r = run(sel, in, 1);
  CHECK(r.chosen == 1);
  CHECK(r.state[0] == SelectState::SELECT_STATE_NONPREFERRED && r.state[2] == SelectState::SELECT_STATE_NONPREFERRED);
  // One stratum further needs to be more than 1 ms closer.
  Selector s2;
  Inputs st;
  st[0] = source(0, 1500, 0, 1);
  st[1] = source(0, 600, 0, 2);
  CHECK(run(s2, st, 0).chosen == 0);  // 1500 + 100 < 600 + 1000 + 100
#if NTP_MAX_REFCLOCKS > 0
  // A reference clock wins a tie with a server (the NTP margin).
  Selector s3;
  Inputs tie;
  tie[0] = source(0, 500, 0, 1);
  tie[MAX_SOURCES] = source(0, 500, 0, 1);
  tie[MAX_SOURCES].ntp = false;
  CHECK(run(s3, tie, MAX_SOURCES).chosen == MAX_SOURCES);
#endif
}

TEST_CASE("selection: a source whose reach register is empty is not selectable, however fresh its samples") {
  Inputs in;
  in[0] = source(0, 100);
  in[1] = source(0, 100);
  in[1].reach = 0;
  in[1].est.newest_raw = 2000 * S;  // newer than anything of source 0's
  SourceStatus status[N];
  bool cand[N];
  CHECK(Selector::classify(in.in, status, cand) == 1);
  CHECK(status[1] == SourceStatus::SOURCE_STATUS_UNREACHABLE && !cand[1] && cand[0]);
  // One valid reply in the last 8 polls is enough.
  in[1].reach = 0x80;
  CHECK(Selector::classify(in.in, status, cand) == 2);
  // A source failing tests 1-3 keeps that reason.
  in[0].est.usable = false;
  in[0].est.status = SourceStatus::SOURCE_STATUS_JITTERY;
  in[0].reach = 0;
  CHECK(Selector::classify(in.in, status, cand) == 1);
  CHECK(status[0] == SourceStatus::SOURCE_STATUS_JITTERY);
}

TEST_CASE("selection: a followed source whose register runs empty is dropped, by the selection that runs then") {
  Selector sel;
  Inputs in;
  in[0] = source(0, 100);
  in[1] = source(0, 1000);
  REQUIRE(run(sel, in, 0).chosen == 0);
  in[0].reach = 0;
  SelectionResult r = sel.select(in.in, -1, 1, 1.0);
  // Source 1 has no new sample yet: nothing is followed until it has (5.6).
  CHECK(r.outcome == SelectionOutcome::SELECTION_OUTCOME_WAITS_UPDATE && sel.followed() == -1);
  CHECK(r.status[0] == SourceStatus::SOURCE_STATUS_UNREACHABLE &&
        r.state[0] == SelectState::SELECT_STATE_NOT_CANDIDATE);
  // With nothing else answering: no candidates, nothing followed.
  in[1].reach = 0;
  r = sel.select(in.in, -1, 1, 1.0);
  CHECK(r.outcome == SelectionOutcome::SELECTION_OUTCOME_NO_CANDIDATES);
}

TEST_CASE("selection: at start-up it waits for a source that is answering but has too few samples (SPEC 5.2)") {
  Selector sel;
  Inputs in;
  in[0] = source(0, 100);
  in[0].reach_size = 4;
  in[1] = source(0, 100);
  in[1].est.usable = false;
  in[1].est.has_stats = false;
  in[1].est.status = SourceStatus::SOURCE_STATUS_BAD_STATS;
  in[1].known_reach = 0x2;  // answered the poll before the last
  in[1].reach_size = 4;
  SelectionResult r = run(sel, in, 0);
  CHECK(r.outcome == SelectionOutcome::SELECTION_OUTCOME_WAITS_STATS &&
        r.state[0] == SelectState::SELECT_STATE_WAITS_STATS);
  in[1].known_reach = 0x4;  // silent for its last two polls: holds nothing back
  CHECK(run(sel, in, 0).outcome == SelectionOutcome::SELECTION_OUTCOME_SELECTED);
  // Once something is followed, there is no waiting.
  in[1].known_reach = 0x1;
  CHECK(run(sel, in, 0).outcome == SelectionOutcome::SELECTION_OUTCOME_SELECTED);
  // A candidate with 8 polls of history ends the wait for good.
  Selector s2;
  in[0].reach_size = 8;
  CHECK(run(s2, in, 0).outcome == SelectionOutcome::SELECTION_OUTCOME_SELECTED);
}

TEST_CASE("selection: the followed source stays until another is closer repeatedly (SPEC 5.5)") {
  Selector sel;
  Inputs in;
  in[0] = source(0, 1000);
  in[1] = source(0, 1100);
  REQUIRE(run(sel, in, 0).chosen == 0);
  // Source 1 becomes 3 times closer: ln(1000 / (300 + 100)) = 0.92 per selection of its or 0's sample;
  // ln(10) = 2.30 is passed on the third.
  in[1].est.distance_us = 300;
  SelectionResult r = run(sel, in, 1);
  CHECK(r.chosen == 0 && r.score[1] > 1.0);
  r = run(sel, in, 0);
  CHECK(r.chosen == 0);
  CHECK_NEAR(std::log(r.score[1]), 2.0 * std::log(1000.0 / 400.0), 1e-9);
  r = run(sel, in, 1);
  CHECK(r.chosen == 1 && r.outcome == SelectionOutcome::SELECTION_OUTCOME_SELECTED && r.update);
  CHECK_NEAR(r.score[0], 1.0, 0.0);  // all restart at 0
  // Further away again for a moment: no switch back.
  in[1].est.distance_us = 1500;
  CHECK(run(sel, in, 0).chosen == 1);
  // A selection not started by a sample changes no score.
  in[1].est.distance_us = 300;
  in[0].est.distance_us = 30;
  for (int k = 0; k < 5; k++)
    CHECK(sel.select(in.in, -1, 1, 1.0).chosen == 1);
}

TEST_CASE("selection: a new choice without a fresh sample waits; the followed one without one doesn't update") {
  Selector sel;
  Inputs in;
  in[0] = source(0, 100);
  in[1] = source(0, 1000);
  // Source 1's sample started it, but source 0 is the one to follow and has none yet.
  SelectionResult r = sel.select(in.in, 1, 1, 1.0);
  CHECK(r.outcome == SelectionOutcome::SELECTION_OUTCOME_WAITS_UPDATE && sel.followed() == -1);
  r = run(sel, in, 0);
  CHECK(r.outcome == SelectionOutcome::SELECTION_OUTCOME_SELECTED && r.chosen == 0 && r.update);
  sel.clear_fresh();  // the clock was updated
  r = run(sel, in, 1);
  CHECK(r.outcome == SelectionOutcome::SELECTION_OUTCOME_SELECTED && r.chosen == 0 && !r.update);
}

TEST_CASE("selection: the leap vote: more than half of the survivors") {
  Selector sel;
  Inputs in;
  for (int i = 0; i < 3; i++)
    in[i] = source(0, 100);
  in[0].leap = LEAP_INSERT;
  SelectionResult r = run(sel, in, 0);
  CHECK(r.voted && r.leap == LEAP_NONE);
  in[1].leap = LEAP_INSERT;
  r = run(sel, in, 0);
  CHECK(r.leap == LEAP_INSERT);
  in[0].leap = in[1].leap = in[2].leap = LEAP_DELETE;
  CHECK(run(sel, in, 0).leap == LEAP_DELETE);
  // A falseticker's vote doesn't count.
  in[3] = source(90000, 100);
  in[3].leap = LEAP_INSERT;
  in[0].leap = in[1].leap = in[2].leap = LEAP_NONE;
  CHECK(run(sel, in, 0).leap == LEAP_NONE);
}

TEST_CASE("selection: when trusted sources decided, only they vote on the leap second (SPEC 5.7)") {
  Selector sel;
  Inputs in;
  in[0] = source(0, 100, SELECT_OPTION_TRUST);
  in[1] = source(0, 50);
  in[2] = source(0, 50);
  in[1].leap = in[2].leap = LEAP_INSERT;
  const SelectionResult r = run(sel, in, 0);
  REQUIRE(r.trusted && r.survivors == 3);
  CHECK(r.leap == LEAP_NONE);
  in[0].leap = LEAP_INSERT;
  in[1].leap = in[2].leap = LEAP_NONE;
  CHECK(run(sel, in, 0).leap == LEAP_INSERT);
}

TEST_CASE("selection: exactly half of the voters is no majority for a leap second (SPEC 5.7)") {
  for (const uint8_t leap : {uint8_t(LEAP_INSERT), uint8_t(LEAP_DELETE)}) {
    Selector sel;
    Inputs in;
    in[0] = source(0, 100);
    in[1] = source(0, 100);
    in[0].leap = leap;
    CHECK(run(sel, in, 0).leap == LEAP_NONE);
    in[1].leap = leap;
    CHECK(run(sel, in, 0).leap == leap);
  }
}

TEST_CASE("selection: a falseticker has no vote on the leap second (SPEC 5.7)") {
  Selector sel;
  Inputs in;
  in[0] = source(0, 100);
  in[1] = source(0, 100);
  in[2] = source(90000, 100);
  in[0].leap = in[2].leap = LEAP_INSERT;
  const SelectionResult r = run(sel, in, 0);
  REQUIRE(r.truechimer[0] && r.truechimer[1] && !r.truechimer[2]);
  CHECK(r.leap == LEAP_NONE);  // one of the two that vote
}

TEST_CASE("selection: insert and delete votes are counted apart (SPEC 5.7)") {
  Selector sel;
  Inputs in;
  for (int i = 0; i < 4; i++)
    in[i] = source(0, 100);
  in[0].leap = in[1].leap = LEAP_INSERT;
  in[2].leap = in[3].leap = LEAP_DELETE;
  CHECK(run(sel, in, 0).leap == LEAP_NONE);
  in[2].leap = LEAP_INSERT;
  CHECK(run(sel, in, 0).leap == LEAP_INSERT);
  in[0].leap = in[1].leap = in[2].leap = LEAP_DELETE;
  in[3].leap = LEAP_INSERT;
  CHECK(run(sel, in, 0).leap == LEAP_DELETE);
}

TEST_CASE("selection: the combination: 1 / distance weights, mixture sd, inverse-variance frequency (SPEC 5.8)") {
  Selector sel;
  Inputs in;
  in[0] = source(100, 200);
  in[1] = source(-50, 400);
  in[1].est.freq_ppm = 10.4;
  in[1].est.freq_sd_ppm = 0.2;
  in[1].est.newest_raw = 990 * S;
  const SelectionResult r = run(sel, in, 0);
  REQUIRE(r.chosen == 0 && r.combined.used == 2);
  const double w0 = 1.0 / 200, w1 = 1.0 / 400;
  const double o = (w0 * 100 + w1 * -50) / (w0 + w1);
  CHECK_NEAR(r.combined.offset_us, o, 1e-9);
  const double sd1 = 5.0 + 10.0 * 0.2;  // its sd_a carried 10 s at sd_b
  const double var = (w0 * (25.0 + (100 - o) * (100 - o)) + w1 * (sd1 * sd1 + (-50 - o) * (-50 - o))) / (w0 + w1);
  CHECK_NEAR(r.combined.offset_sd_us, std::sqrt(var), 1e-9);
  const double f0 = 1.0 / (0.1 * 0.1), f1 = 1.0 / (0.2 * 0.2);
  CHECK_NEAR(r.combined.freq, (f0 * 10.0 + f1 * 10.4) / (f0 + f1) * 1e-6, 1e-15);
  CHECK_NEAR(r.combined.freq_sd_ppm, 1.0 / std::sqrt(f0 + f1), 1e-12);
  CHECK_NEAR(r.combined.skew_ppm, 1.0 / std::sqrt(2.0 / (0.3 * 0.3)), 1e-12);
  CHECK_NEAR(r.combined.distance_us, 200.0, 0.0);
  CHECK(r.combined.ok && r.combined.freq_valid && r.combined.selected == 0);
}

TEST_CASE("selection: a source too far or with another frequency is not combined, and needs 32 passes back") {
  Selector sel;
  Inputs in;
  in[0] = source(0, 100);
  in[1] = source(0, 1000);  // 1000 > 3 * (100 + 100)
  SelectionResult r = run(sel, in, 0);
  CHECK(r.state[1] == SelectState::SELECT_STATE_DISTANT && r.combined.used == 1);
  // Close enough again: excluded until it has passed 32 times in a row.
  in[1].est.distance_us = 500;
  for (int k = 0; k < 31; k++)
    CHECK(run(sel, in, 0).state[1] == SelectState::SELECT_STATE_DISTANT);
  CHECK(run(sel, in, 0).state[1] == SelectState::SELECT_STATE_CANDIDATE);
  // Another frequency: |10 - 20| > 3 * (0.3 + 0.3 + 1).
  in[1].est.freq_ppm = 20.0;
  CHECK(run(sel, in, 0).state[1] == SelectState::SELECT_STATE_DISTANT);
  // During start-up (fewer than 8 polls of history) one pass is enough.
  in[1].est.freq_ppm = 10.0;
  in[1].reach_size = 5;
  CHECK(run(sel, in, 0).state[1] == SelectState::SELECT_STATE_CANDIDATE);
}

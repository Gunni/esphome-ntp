// Polling (SPEC 1): the poll level and exponent, the schedule and its randomisation, the burst, the reach register,
// KoD RATE, online and offline.
#include <cmath>

#include "../../components/ntp/poller.h"
#include "mini_test.h"
#include "test_util.h"

using namespace esphome::ntp::core;

namespace {
constexpr int64_t S = 1000000;

PollConfig config(int8_t lo = 4, int8_t hi = 6, bool burst = true) {
  PollConfig c;
  c.min_poll = lo;
  c.max_poll = hi;
  c.burst = burst;
  return c;
}

// A reply to the outstanding request, good or not.
void answer(Poller &p, bool good, test_util::TestRng &rng) {
  p.on_reply(true);
  const bool ended = good && p.on_good_sample();
  p.reschedule_after_reply(false, ended, rng);
}
}  // namespace

TEST_CASE("poll: the level starts at P_lo; P is floor(L) up to P_hi; the level is clamped to P_hi + 1") {
  Poller p;
  p.start(config(4, 6), 0);
  CHECK(p.poll() == 4 && p.level() == 4.0);
  CHECK(!p.adjust(0.75) && p.poll() == 4);
  CHECK(p.adjust(0.25) && p.poll() == 5);
  for (int i = 0; i < 20; i++)
    p.adjust(0.5);
  CHECK_NEAR(p.level(), 7.0, 0.0);  // one step of headroom above P_hi
  CHECK(p.poll() == 6);
  CHECK(!p.adjust(-0.125) && p.poll() == 6);  // a small step down at the top doesn't lower it
  for (int i = 0; i < 40; i++)
    p.adjust(-0.5);
  CHECK_NEAR(p.level(), 4.0, 0.0);
}

TEST_CASE("poll: due at once; the burst goes 2 s apart until 4 good samples, then the normal interval") {
  test_util::TestRng rng(1);
  Poller p;
  p.start(config(), 100 * S);
  CHECK(p.due(100 * S) && p.in_burst());
  int64_t t = 100 * S;
  for (int k = 0; k < 4; k++) {
    REQUIRE(p.due(t));
    p.on_send(t, rng);
    const int64_t gap = p.next_poll() - t;
    if (k < 3) {
      CHECK(gap >= 2 * S && gap < 2 * S + 40000);  // up to 2 % longer, never shorter
    }
    answer(p, true, rng);
    if (k < 3) {
      CHECK(p.in_burst());
      t = p.next_poll();
    }
  }
  // The 4th good sample ended it: rescheduled from that request at 2^4 s.
  CHECK(!p.in_burst());
  const int64_t gap = p.next_poll() - t;
  CHECK(gap >= 16 * S && gap < 16 * S + 320000);
}

TEST_CASE("poll: a burst without good samples ends after 8 requests; replies that are no sample don't count") {
  test_util::TestRng rng(2);
  Poller p;
  p.start(config(), 0);
  int64_t t = 0;
  for (int k = 0; k < 8; k++) {
    p.on_send(t, rng);
    answer(p, false, rng);
    if (k < 7) {
      CHECK(p.in_burst());
      t = p.next_poll();
    }
  }
  CHECK(!p.in_burst());
  CHECK(p.next_poll() - t >= 16 * S);
}

TEST_CASE("poll: the reach register, its known part, its size and the unreachable run (SPEC 1.4)") {
  test_util::TestRng rng(3);
  Poller p;
  p.start(config(4, 6, false), 0);
  p.on_send(0, rng);
  CHECK(p.reach() == 0 && p.reach_size() == 1 && p.unreach_run() == 1);
  p.on_reply(true);
  CHECK(p.reach() == 1 && p.reach_known() == 1 && p.unreach_run() == 0);
  p.on_send(16 * S, rng);
  CHECK(p.reach() == 2 && p.reach_known() == 1);  // the outstanding request's bit is not known yet
  int64_t t = 16 * S;
  for (int k = 0; k < 8; k++) {
    t += 64 * S;
    p.on_send(t, rng);  // never answered
  }
  CHECK(p.reach() == 0 && p.reach_size() == 8);
  CHECK(p.unreach_run() >= 1);
}

TEST_CASE("poll: a request still unanswered when the next goes out raises the level by 1/4") {
  test_util::TestRng rng(4);
  Poller p;
  p.start(config(4, 10, false), 0);
  CHECK(!p.on_send(0, rng));
  CHECK(p.on_send(16 * S, rng));
  CHECK_NEAR(p.level(), 4.25, 1e-12);
  CHECK(p.on_send(32 * S, rng));
  CHECK_NEAR(p.level(), 4.5, 1e-12);  // the same for the source the clock follows (SPEC 11.5)
  p.on_reply(true);
  CHECK(!p.on_send(48 * S, rng));
}

TEST_CASE("poll: the next poll follows a changed P from the last request; within a burst the spacing stays") {
  test_util::TestRng rng(5);
  Poller p;
  p.start(config(4, 8, false), 0);
  p.on_send(10 * S, rng);
  p.on_reply(true);
  p.adjust(1.0);
  p.reschedule_after_reply(true, false, rng);
  const int64_t gap = p.next_poll() - 10 * S;
  CHECK(gap >= 32 * S && gap < 32 * S + 640000);
}

TEST_CASE("poll: KoD RATE pushes the next poll back by 4 more intervals, once, from the reply (SPEC 1.8)") {
  test_util::TestRng rng(6);
  Poller p;
  p.start(config(5, 5, false), 0);
  p.on_send(0, rng);
  p.on_reply(false);
  p.on_rate(100000, rng);
  const int64_t gap = p.next_poll() - 100000;
  CHECK(gap >= 5 * 32 * S && gap < 5 * 32 * S + 3200000);
  CHECK(p.poll() == 5);
  // In a burst: the burst's spacing plus 4 intervals, and its next good sample ends it.
  Poller b;
  b.start(config(4, 6, true), 0);
  b.on_send(0, rng);
  b.on_reply(false);
  b.on_rate(50000, rng);
  CHECK(b.next_poll() - 50000 >= 2 * S + 4 * 16 * S);
  CHECK(b.in_burst());
  b.on_send(b.next_poll(), rng);
  b.on_reply(true);
  CHECK(b.on_good_sample() && !b.in_burst());
}

TEST_CASE("poll: offline clears the history and is never due; online again: due now with a burst (SPEC 1.5)") {
  test_util::TestRng rng(7);
  Poller p;
  p.start(config(), 0);
  p.on_send(0, rng);
  p.on_reply(true);
  p.set_online(false, 1 * S);
  CHECK(!p.due(1000 * S));
  CHECK(p.reach() == 0 && p.reach_size() == 1 && p.unreach_run() == 1 && !p.outstanding());
  p.set_online(true, 2000 * S);
  CHECK(p.due(2000 * S) && p.in_burst());
  // Online again before the old poll time (2 s after the first request): due now all the same.
  Poller q;
  q.start(config(), 0);
  q.on_send(0, rng);
  q.on_reply(true);
  q.set_online(false, S / 2);
  q.set_online(true, S);
  CHECK(q.next_poll() == S && q.due(S) && q.in_burst());
}

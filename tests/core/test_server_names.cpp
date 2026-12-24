// Server names (SPEC 7): lookups and their back-off, which address a slot takes, replacement of unreachable and bad
// sources with its rate limit, and the refresh.
#include <cstdio>
#include <cstring>

#include "../../components/ntp/server_names.h"
#include "mini_test.h"
#include "test_util.h"

using namespace esphome::ntp;
using namespace esphome::ntp::core;

namespace {
constexpr int64_t S = 1000000;

// A documentation address of a family that is built in, ending in d.
IpAddress v4(uint8_t d) {
  char text[48];
#if NTP_HAS_IPV4
  std::snprintf(text, sizeof(text), "192.0.2.%u", unsigned(d));
#else
  std::snprintf(text, sizeof(text), "2001:db8::%x", unsigned(d));
#endif
  IpAddress a;
  IpAddress::parse(text, &a);
  return a;
}
const char *const LITERAL_1 = NTP_HAS_IPV4 ? "192.0.2.1" : "2001:db8::1";

ResolvedAddresses answer(std::initializer_list<uint8_t> last_bytes) {
  ResolvedAddresses r;
  for (uint8_t d : last_bytes)
    r.add(v4(d));
  return r;
}

// Starts the next lookup at now and answers it; the outcome.
ServerNames::Outcome lookup(ServerNames &n, int64_t now, const ResolvedAddresses &r, int expect_slot,
                            ResolveState st = ResolveState::RESOLVE_STATE_DONE) {
  ServerNames::Lookup l;
  REQUIRE(n.next_lookup(now, true, true, &l));
  CHECK(l.slot == expect_slot);
  return n.on_result(st, r);
}
}  // namespace

TEST_CASE("names: one lookup at a time, in slot order, only while connected; the first free address is taken") {
  test_util::TestRng rng(1);
  ServerNames n;
  n.init(&rng, 0);
  n.add_name(0, "a.test", 0);
  n.add_name(1, "b.test", 0);
  ServerNames::Lookup l;
  CHECK(!n.next_lookup(0, false, true, &l));  // the network is down
  REQUIRE(n.next_lookup(0, true, true, &l));
  CHECK(l.slot == 0 && std::strcmp(l.name, "a.test") == 0 && l.prefer_ipv6);
  CHECK(!n.next_lookup(0, true, true, &l));  // busy
  ServerNames::Outcome o = n.on_result(ResolveState::RESOLVE_STATE_DONE, answer({1, 2}));
  CHECK(o.slot == 0 && o.changed && o.address == v4(1) && !o.previous.valid());
  // b.test gets the same answer: the address a.test has is skipped.
  o = lookup(n, 1, answer({1, 2}), 1);
  CHECK(o.changed && o.address == v4(2) && o.skipped == 1);
  CHECK(!n.next_lookup(2, true, true, &l));  // nothing pending
}

TEST_CASE("names: a first lookup that gives no address is retried at 32 s, doubling to 3600 s, from its start") {
  test_util::TestRng rng(2);
  ServerNames n;
  n.init(&rng, 0);
  n.add_name(0, "a.test", 0);
  ServerNames::Lookup l;
  int64_t started = 0;
  int64_t expect = 32 * S;
  for (int k = 0; k < 10; k++) {
    REQUIRE(n.next_lookup(started, true, false, &l));
    const ServerNames::Outcome o = n.on_result(ResolveState::RESOLVE_STATE_FAILED, ResolvedAddresses{});
    CHECK(o.failed && !o.changed);
    CHECK(o.log_failure == (k == 0));  // logged once, until it resolves
    CHECK(!n.next_lookup(started + expect - 1, true, false, &l));
    started += expect;
    expect = expect * 2 > 3600 * S ? 3600 * S : expect * 2;
  }
  CHECK(expect == 3600 * S);
  // Every address in use counts as a failure too (the slot still has none).
  ServerNames m;
  m.init(&rng, 0);
  m.add_address(0, v4(1));
  m.add_name(1, "b.test", 0);
  ServerNames::Outcome o = lookup(m, 0, answer({1}), 1);
  CHECK(o.failed && o.skipped == 1);
  CHECK(!m.next_lookup(31 * S, true, false, &l));
  CHECK(m.next_lookup(32 * S, true, false, &l));
}

TEST_CASE("names: an IP literal is looked up once and its address is never taken by a name") {
  test_util::TestRng rng(3);
  ServerNames n;
  n.init(&rng, 0);
  n.add_name(0, "ntp.test", 0);
  n.add_name(1, LITERAL_1, 0);
  // The name, first in order, resolves to the literal's address before the literal itself has looked up.
  ServerNames::Outcome o = lookup(n, 0, answer({1}), 0);
  CHECK(!o.changed && o.skipped == 1);
  o = lookup(n, 1, answer({1}), 1);
  CHECK(o.changed && n.address(1) == v4(1));
  // A literal is never replaced, however unreachable.
  n.on_poll(1, 0, 8, 100 * S);
  ServerNames::Lookup l;
  CHECK(!n.next_lookup(100 * S, true, true, &l) || l.slot != 1);
}

TEST_CASE("names: eight polls without an answer queue a replacement, with the other family first (SPEC 7.2)") {
  test_util::TestRng rng(4);
  ServerNames n;
  n.init(&rng, 0);
  n.add_name(0, "pool.test", 0);
  lookup(n, 0, answer({1}), 0);
  n.on_poll(0, 0, 7, 10 * S);  // seven polls of history: not yet
  ServerNames::Lookup l;
  CHECK(!n.next_lookup(10 * S, true, true, &l));
  n.on_poll(0, 0x01, 8, 11 * S);  // answered lately
  CHECK(!n.next_lookup(11 * S, true, true, &l));
  n.on_poll(0, 0, 8, 12 * S);
  REQUIRE(n.next_lookup(12 * S, true, true, &l));
  CHECK(l.slot == 0 && !l.prefer_ipv6);  // flipped
  // Another address: taken; the current one is skipped.
  ServerNames::Outcome o = n.on_result(ResolveState::RESOLVE_STATE_DONE, answer({1, 2}));
  CHECK(o.changed && o.replacement && o.previous == v4(1) && o.address == v4(2));
  // Tried once: a failure leaves the address, and nothing is pending.
  ServerNames m;
  m.init(&rng, 0);
  m.add_name(0, "pool.test", 0);
  lookup(m, 0, answer({1}), 0);
  m.on_poll(0, 0, 8, 5 * S);
  o = lookup(m, 5 * S, ResolvedAddresses{}, 0, ResolveState::RESOLVE_STATE_FAILED);
  CHECK(!o.changed && m.address(0) == v4(1));
  CHECK(!m.next_lookup(6 * S, true, true, &l));
}

TEST_CASE("names: at most one replacement per random window of up to an hour, across all slots") {
  test_util::TestRng rng;
  ServerNames n;
  n.init(&rng, 0);
  n.add_name(0, "a.test", 0);
  n.add_name(1, "b.test", 0);
  lookup(n, 0, answer({1}), 0);
  lookup(n, 0, answer({2}), 1);
  n.on_poll(0, 0, 8, 100 * S);
  ServerNames::Lookup l;
  REQUIRE(n.next_lookup(100 * S, true, true, &l));
  n.on_result(ResolveState::RESOLVE_STATE_DONE, answer({3}));
  // At once: inside the window, dropped. After an hour the window is surely over.
  n.on_poll(1, 0, 8, 100 * S);
  CHECK(!n.next_lookup(100 * S, true, true, &l));
  for (int64_t t = 101 * S; t <= 100 * S + 3600 * S; t += 60 * S) {
    n.on_poll(1, 0, 8, t);
    if (n.next_lookup(t, true, true, &l)) {
      n.on_result(ResolveState::RESOLVE_STATE_DONE, answer({4}));
      break;
    }
  }
  CHECK(n.address(1) == v4(4));
}

TEST_CASE("names: the window between two replacements is up to 3600 s (SPEC 7.2)") {
  test_util::TopRng rng;  // the longest window
  ServerNames n;
  n.init(&rng, 0);
  n.add_name(0, "a.test", 0);
  n.add_name(1, "b.test", 0);
  lookup(n, 0, answer({1}), 0);
  lookup(n, 0, answer({2}), 1);
  n.on_poll(0, 0, 8, 100 * S);
  lookup(n, 100 * S, answer({3}), 0);
  ServerNames::Lookup l;
  n.on_poll(1, 0, 8, 100 * S + 3599 * S);
  CHECK(!n.next_lookup(100 * S + 3599 * S, true, true, &l));
  n.on_poll(1, 0, 8, 100 * S + 3600 * S);
  CHECK(n.next_lookup(100 * S + 3600 * S, true, true, &l));
}

TEST_CASE("names: 4 bad selections in a row from its samples replace a name; anything else resets the count") {
  test_util::TestRng rng(6);
  ServerNames n;
  n.init(&rng, 0);
  n.add_name(0, "pool.test", 0);
  n.add_address(1, v4(9));  // DHCP: counted, never replaced
  lookup(n, 0, answer({1}), 0);
  ServerNames::Lookup l;
  for (int k = 0; k < 3; k++)
    n.on_selection(0, SelectState::SELECT_STATE_FALSETICKER, SourceStatus::SOURCE_STATUS_OK, k * S);
  CHECK(n.bad_count(0) == 3);
  n.on_selection(0, SelectState::SELECT_STATE_CANDIDATE, SourceStatus::SOURCE_STATUS_OK, 4 * S);
  CHECK(n.bad_count(0) == 0);
  n.on_selection(0, SelectState::SELECT_STATE_NOT_CANDIDATE, SourceStatus::SOURCE_STATUS_BAD_DISTANCE, 5 * S);
  n.on_selection(0, SelectState::SELECT_STATE_NOT_CANDIDATE, SourceStatus::SOURCE_STATUS_JITTERY, 6 * S);
  n.on_selection(0, SelectState::SELECT_STATE_FALSETICKER, SourceStatus::SOURCE_STATUS_OK, 7 * S);
  CHECK(!n.next_lookup(7 * S, true, true, &l));
  n.on_selection(0, SelectState::SELECT_STATE_FALSETICKER, SourceStatus::SOURCE_STATUS_OK, 8 * S);
  REQUIRE(n.next_lookup(8 * S, true, true, &l));
  CHECK(l.slot == 0 && l.prefer_ipv6);  // a bad source keeps the family order
  CHECK(n.bad_count(0) == 0);
  // The replacement starts at a random position and wraps; it never takes the current address.
  const ServerNames::Outcome o = n.on_result(ResolveState::RESOLVE_STATE_DONE, answer({1, 5}));
  CHECK(o.changed && o.address == v4(5));
  for (int k = 0; k < 6; k++)
    n.on_selection(1, SelectState::SELECT_STATE_FALSETICKER, SourceStatus::SOURCE_STATUS_OK, (10 + k) * S);
  CHECK(n.bad_count(1) == 6);
  n.remove(1);
  CHECK(n.bad_count(1) == 0);
}

TEST_CASE("names: every 14 days the name resolved longest ago is refreshed; it keeps an address still offered") {
  test_util::TestRng rng(7);
  ServerNames n;
  n.init(&rng, 0);
  n.add_name(0, "a.test", 0);
  n.add_name(1, "b.test", 0);
  lookup(n, 10 * S, answer({1}), 0);
  lookup(n, 20 * S, answer({2}), 1);
  ServerNames::Lookup l;
  const int64_t day = 86400 * S;
  n.on_reply(13 * day);
  CHECK(!n.next_lookup(13 * day, true, true, &l));
  n.on_reply(14 * day);
  REQUIRE(n.next_lookup(14 * day, true, true, &l));
  CHECK(l.slot == 0);  // looked up at 10 s, b.test at 20 s
  ServerNames::Outcome o = n.on_result(ResolveState::RESOLVE_STATE_DONE, answer({7, 1}));
  CHECK(!o.changed && n.address(0) == v4(1));
  // The next refresh, 14 days on, is b.test's; it isn't offered its address any more and takes another.
  n.on_reply(28 * day);
  REQUIRE(n.next_lookup(28 * day, true, true, &l));
  CHECK(l.slot == 1);
  o = n.on_result(ResolveState::RESOLVE_STATE_DONE, answer({8}));
  CHECK(o.changed && n.address(1) == v4(8));
}

#include <atomic>
#include <thread>
#include <vector>

#include "../../components/ntp/clock.h"
#include "mini_test.h"

using namespace esphome::ntp::core;

namespace {
constexpr int64_t T0 = 1795780800LL * 1000000;  // 2026-11-27 12:00 UTC in µs
}

TEST_CASE("model: linear map with frequency, inverse round trip") {
  ClockModel m;
  m.init(1000, UtcUs{T0}, 20e-6);
  const ModelSnapshot &s = m.snapshot();
  CHECK(s.raw_to_utc(1000).us == T0);
  CHECK_NEAR(s.utc_minus(1000 + 1000000, UtcUs{T0}), 1000020, 1e-6);  // +20 ppm
  CHECK_NEAR(s.utc_minus(1000 - 1000000, UtcUs{T0}), -1000020, 1e-6);
  for (int64_t u = T0 - 5000000; u < T0 + 50000000; u += 777777) {
    int64_t r = s.utc_to_raw(UtcUs{u});
    CHECK(s.raw_to_utc(r).us >= u);
    CHECK(s.raw_to_utc(r - 1).us < u);
  }
}

TEST_CASE("model: slew spreads a phase correction, stays monotonic") {
  ClockModel m;
  m.init(0, UtcUs{T0}, 0.0);
  m.slew(1000000, 5000.0, 2000000.0);  // +5 ms over 2 s, starting at raw 1 s
  const ModelSnapshot &s = m.snapshot();
  CHECK(s.raw_to_utc(1000000).us == T0 + 1000000);
  CHECK_NEAR(s.utc_minus(2000000, UtcUs{T0}), 2000000 + 2500, 1e-6);  // half way
  CHECK_NEAR(s.utc_minus(3000000, UtcUs{T0}), 3000000 + 5000, 1e-6);  // done
  CHECK_NEAR(s.utc_minus(4000000, UtcUs{T0}), 4000000 + 5000, 1e-6);
  CHECK_NEAR(s.pending_slew_us(2000000), 2500, 1e-6);
  int64_t prev = s.raw_to_utc(0).us;
  for (int64_t r = 0; r < 5000000; r += 1013) {
    int64_t u = s.raw_to_utc(r).us;
    CHECK(u >= prev);
    prev = u;
    int64_t back = s.utc_to_raw(UtcUs{u});
    CHECK(s.raw_to_utc(back).us >= u && s.raw_to_utc(back - 1).us < u);
  }
  // Negative slew too.
  m.slew(5000000, -8000.0, 1000000.0);
  CHECK_NEAR(m.snapshot().utc_minus(6000000, UtcUs{T0}), 6000000 + 5000 - 8000, 1e-6);
}

TEST_CASE("model: reanchor keeps the mapping and a pending slew") {
  ClockModel m;
  m.init(0, UtcUs{T0}, -15e-6);
  m.slew(0, 1000.0, 10000000.0);
  ModelSnapshot before = m.snapshot();
  m.reanchor(3000000);
  ModelSnapshot after = m.snapshot();
  for (int64_t r = 3000000; r < 20000000; r += 999983)
    CHECK_NEAR(after.utc_minus(r, UtcUs{T0}), before.utc_minus(r, UtcUs{T0}), 1e-6);
  CHECK(after.raw0 == 3000000);
}

TEST_CASE("model: step adds phase and bumps the generation") {
  ClockModel m;
  m.init(0, UtcUs{T0}, 0.0);
  CHECK(m.snapshot().valid == 0);
  m.step(500000, 3.5e6);
  CHECK(m.snapshot().generation == 1);
  CHECK(m.snapshot().valid == 1);
  CHECK(m.snapshot().raw_to_utc(500000).us == T0 + 500000 + 3500000);
  CHECK_NEAR(m.snapshot().utc_minus(500000, UtcUs{T0}), 4000000.0, 1e-9);
  // Sub-µs phase is kept.
  m.step(500000, 0.25);
  CHECK_NEAR(m.snapshot().utc_minus(500000, UtcUs{T0}), 4000000.25, 1e-9);
}

TEST_CASE("model: error bound grows with age and includes the pending slew") {
  ClockModel m;
  m.init(0, UtcUs{T0}, 0.0);
  m.slew(0, -2000.0, 1000000.0);
  m.set_error(100.0, 2e-6);
  const ModelSnapshot &s = m.snapshot();
  CHECK_NEAR(s.error_us(0), 100.0 + 2000.0, 1e-6);
  CHECK_NEAR(s.error_us(500000), 100.0 + 1.0 + 1000.0, 1e-6);
  CHECK_NEAR(s.error_us(10000000), 100.0 + 20.0, 1e-6);
}

namespace {
struct FakeRaw final : RawClock {
  int64_t now{0};
  int64_t raw_us() const override { return now; }
};
}  // namespace

TEST_CASE("model clock: PreciseClock view of a published snapshot") {
  ClockModel m;
  m.init(0, UtcUs{T0}, 10e-6);
  SeqLockWriter<ModelSnapshot> pub(m.snapshot());
  FakeRaw raw;
  raw.now = 2000000;
  ModelClock clock(pub, raw);
  CHECK(!clock.valid());
  CHECK(clock.now_utc_us() == T0 + 2000020);
  m.step(2000000, 1000.0);
  pub.store(m.snapshot());
  CHECK(clock.valid());
  CHECK(clock.generation() == 1);
  CHECK(clock.now_utc_us() == T0 + 2001020);
  CHECK(clock.raw_to_utc_us(clock.utc_to_raw_us(T0 + 3000000)) >= T0 + 3000000);
}

TEST_CASE("seqlock: readers never see a torn snapshot under a concurrent writer") {
  // The writer keeps fields in a fixed relation (utc0 == raw0 * 3, err0 == raw0, generation == raw0 & mask);
  // a torn read breaks it. A reader can take a store before its commit, so the next read can be one store older.
  // The plain shadow memory makes TSan see the happens-before edges: see docs/dev/testing.md for what each run proves.
  constexpr int64_t STORES = 300000;
  std::vector<int64_t> shadow(STORES + 1);
  auto shadow_of = [](int64_t i) { return i * 7 + 1; };
  shadow[0] = shadow_of(0);
  SeqLockWriter<ModelSnapshot> lock;
  std::atomic<bool> stop{false};
  std::atomic<long> torn{0}, reads{0};
  auto reader = [&] {
    int64_t last = 0;
    while (!stop.load(std::memory_order_relaxed)) {
      const uint32_t n = lock.sequence();  // stores completed before this read
      const int64_t n_shadow = shadow[n];  // plain: ordered after the fill by the store counter
      ModelSnapshot s = lock.load();
      if (s.utc0 != s.raw0 * 3 || s.err0_us != double(s.raw0) || s.generation != uint32_t(s.raw0 & 0xFFFF))
        torn++;
      else if (s.raw0 < int64_t(n) || s.raw0 + 1 < last || shadow[s.raw0] != shadow_of(s.raw0) ||
               n_shadow != shadow_of(n))
        torn++;  // stale, back by more than one store, or a plain value the writer did not write
      last = s.raw0;
      reads++;
    }
  };
  std::thread r1(reader), r2(reader);
  ModelSnapshot s{};
  for (int64_t i = 1; i <= STORES; i++) {
    shadow[i] = shadow_of(i);
    s.raw0 = i;
    s.utc0 = i * 3;
    s.err0_us = double(i);
    s.generation = uint32_t(i & 0xFFFF);
    lock.store(s);
  }
  // Keep the readers going until they've had a fair go.
  while (reads.load() < 100000)
    std::this_thread::yield();
  stop = true;
  r1.join();
  r2.join();
  CHECK(torn.load() == 0);
  CHECK(lock.load().raw0 == STORES);
}

namespace {
// store() stopped half way: what a reader sees when its task preempts the writer's.
struct StalledWriter : SeqLockWriter<ModelSnapshot> {
  using SeqLock<ModelSnapshot>::store_commit_;
  using SeqLock<ModelSnapshot>::store_prepare_;
};
}  // namespace

TEST_CASE("seqlock: a reader that preempts the writer in the middle of a store returns at once") {
  StalledWriter lock;
  ModelSnapshot s{};
  s.raw0 = 1;
  lock.store(s);
  // The writer has written the new value but not yet published it, and doesn't run again while the reader
  // does (same core, the reader's task has the higher priority). The reader gets the last published value.
  s.raw0 = 2;
  lock.store_prepare_(s);
  CHECK(lock.load().raw0 == 1);
  CHECK(lock.sequence() == 1);
  lock.store_commit_();
  CHECK(lock.load().raw0 == 2);
  CHECK(lock.sequence() == 2);
  // And again, on the other copy.
  s.raw0 = 3;
  lock.store_prepare_(s);
  CHECK(lock.load().raw0 == 2);
  lock.store_commit_();
  CHECK(lock.load().raw0 == 3);
}

TEST_CASE("model: the maps take any input and always return (far-away times, a model that doesn't increase)") {
  // utc_to_raw must not loop without bound or convert out-of-range doubles to int64.
  ClockModel m;
  m.init(1000000, UtcUs{T0}, 20e-6);
  m.slew(2000000, 500.0, 8e6);
  const ModelSnapshot s = m.snapshot();
  const int64_t limit = ModelSnapshot::LIMIT_US;
  for (int64_t v : {INT64_MAX, INT64_MIN, INT64_MAX - 1, INT64_MIN + 1, limit, -limit, int64_t(0), T0 * 1000}) {
    const int64_t r = s.utc_to_raw(UtcUs{v});
    const int64_t u = s.raw_to_utc(v).us;
    CHECK(r >= -limit && r <= limit);
    CHECK(u >= -limit && u <= limit);
  }
  CHECK(s.utc_to_raw(UtcUs{INT64_MAX}) > s.utc_to_raw(UtcUs{T0 + 3600LL * 1000000}));
  CHECK(s.utc_to_raw(UtcUs{INT64_MIN}) < s.utc_to_raw(UtcUs{T0}));
  // Within the model's working range it is still exact: the first raw µs at which UTC(raw) >= utc.
  for (int64_t u = T0 - 5000000; u < T0 + 20000000; u += 999983) {
    const int64_t r = s.utc_to_raw(UtcUs{u});
    CHECK(s.raw_to_utc(r).us >= u);
    CHECK(s.raw_to_utc(r - 1).us < u);
  }
  // A model that stands still or runs backwards (never published by the discipline, but it is plain data).
  ModelSnapshot bad = s;
  bad.freq = -1.0;
  bad.slew = 0.0;
  CHECK(bad.utc_to_raw(UtcUs{T0 + 1000000}) <= limit);
  bad.freq = -2.0;
  CHECK(bad.utc_to_raw(UtcUs{T0 + 1000000}) >= -limit);
  bad.freq = NAN;
  CHECK(bad.utc_to_raw(UtcUs{T0 + 1000000}) >= -limit);
  CHECK(bad.raw_to_utc(5000000).us >= -limit);
}

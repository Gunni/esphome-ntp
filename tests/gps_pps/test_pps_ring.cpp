// gps_pps's PPS ring (pps_ring.h): the edges in order, and a loop that fell behind by more than the ring loses
// the oldest, counted as overruns.
#include <atomic>
#include <chrono>
#include <cstdint>
#include <thread>

#include "../core/mini_test.h"
#include "../../components/gps_pps/pps_ring.h"

using esphome::gps_pps::PpsRing;

TEST_CASE("pps ring: drains in order; overwritten stamps count as overruns") {
  PpsRing ring;
  auto &isr = ring.producer();
  auto &loop = ring.consumer();
  int64_t out[PpsRing::N];
  CHECK(loop.empty());
  for (int64_t i = 1; i <= 3; i++)
    isr.push(i * 1000000);
  CHECK(!loop.empty());
  uint32_t n, overruns = 0;
  {
    esphome::ntp::IrqLock lock;
    n = loop.drain(out, &overruns);
  }
  REQUIRE(n == 3);
  CHECK(out[0] == 1000000 && out[1] == 2000000 && out[2] == 3000000);
  CHECK(loop.empty() && overruns == 0);
  // 11 edges without a drain: the 3 oldest are gone, the 8 newest come out in order.
  for (int64_t i = 4; i <= 14; i++)
    isr.push(i * 1000000);
  {
    esphome::ntp::IrqLock lock;
    n = loop.drain(out, &overruns);
  }
  REQUIRE(n == PpsRing::N);
  CHECK(out[0] == 7000000 && out[7] == 14000000);
  CHECK(overruns == 3);
}

TEST_CASE("pps ring: the stamp of one edge reaches the consumer through the head alone") {
  // The producer thread plays the ISR and waits for the consumer after each stamp, so only the head orders the plain
  // slot store before the slot read. See docs/dev/testing.md for what each run proves.
  constexpr int64_t EDGES = 1000;
  PpsRing ring;
  std::atomic<int64_t> taken{0};
  std::atomic<bool> timed_out{false};
  // A ring bug that loses a stamp or a hand-over stalls both loops, so a wait gives up after a minute. The minute is
  // for one wait and not for the test: on a busy machine a hand-over takes a few time slices of the scheduler.
  auto wait_until = [&](auto done) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (!done()) {
      if (std::chrono::steady_clock::now() > deadline)
        timed_out.store(true);
      if (timed_out.load())
        return false;
      std::this_thread::yield();
    }
    return true;
  };
  std::thread isr([&] {
    for (int64_t i = 1; i <= EDGES; i++) {
      ring.producer().push(i * 1000000 + 7);
      if (!wait_until([&] { return taken.load(std::memory_order_acquire) == i; }))
        return;
    }
  });
  int64_t wrong = 0;
  for (int64_t i = 1; i <= EDGES; i++) {
    if (!wait_until([&] { return !ring.consumer().empty(); }))
      break;
    int64_t out[PpsRing::N];
    uint32_t overruns = 0, n;
    {
      esphome::ntp::IrqLock lock;
      n = ring.consumer().drain(out, &overruns);
    }
    if (n != 1 || overruns != 0 || out[0] != i * 1000000 + 7)
      wrong++;
    taken.store(i, std::memory_order_release);
  }
  isr.join();
  CHECK(!timed_out.load());
  CHECK(wrong == 0);
}

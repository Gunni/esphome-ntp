// gps_pps's PPS ring (pps_ring.h): the edges in order, and a loop that fell behind by more than the ring loses
// the oldest, counted as overruns.
#include <cstdint>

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

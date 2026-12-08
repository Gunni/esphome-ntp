// The client transport's receive ring (spsc_ring.h): order, a full ring drops and counts, the indices wrap, and a
// producer thread beside the consumer (TSan: no data race, nothing lost or torn).
#include <atomic>
#include <cstdint>
#include <thread>

#include "mini_test.h"
#include "../../components/ntp/spsc_ring.h"

using esphome::ntp::SpscRing;

namespace {
struct Item {
  uint32_t a{0};
  uint32_t b{0};  // always ~a: a torn copy breaks it
};

bool push(esphome::ntp::SpscProducer<Item, 8> &p, uint32_t v) {
  return p.push([v](Item &slot) {
    slot.a = v;
    slot.b = ~v;
  });
}
}  // namespace

TEST_CASE("spsc ring: first in, first out; full drops and counts; the indices wrap") {
  SpscRing<Item, 8> ring;
  auto &p = ring.producer();
  auto &c = ring.consumer();
  Item out;
  CHECK(!c.pop(&out));
  uint32_t next_in = 0, next_out = 0;
  for (int round = 0; round < 100; round++) {  // 100 x 8 > 256: the 8-bit indices wrap several times
    for (int i = 0; i < 8; i++)
      CHECK(push(p, next_in++));
    CHECK(!push(p, 9999));  // full
    for (int i = 0; i < 8; i++) {
      REQUIRE(c.pop(&out));
      CHECK(out.a == next_out++ && out.b == ~out.a);
    }
    CHECK(!c.pop(&out));
  }
  CHECK(c.dropped() == 100);
}

TEST_CASE("spsc ring: a producer thread beside the consumer (TSan: no data race)") {
  SpscRing<Item, 8> ring;
  std::atomic<bool> done{false};
  std::atomic<uint32_t> sent{0};
  std::thread producer([&] {
    for (uint32_t v = 0; v < 200000; v++) {
      if (push(ring.producer(), v))
        sent.fetch_add(1, std::memory_order_relaxed);
    }
    done.store(true);
  });
  uint32_t got = 0, last = 0, bad = 0;
  Item out;
  for (;;) {
    const bool finished = done.load();
    while (ring.consumer().pop(&out)) {
      if (out.b != ~out.a || (got > 0 && out.a <= last))
        bad++;
      last = out.a;
      got++;
    }
    if (finished)
      break;
  }
  producer.join();
  CHECK(bad == 0);
  CHECK(got == sent.load());
  CHECK(got + ring.consumer().dropped() == 200000);
}

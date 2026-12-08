// RxStampMapper (components/ntp/rx_stamp.h): kernel receive stamps on CLOCK_REALTIME moved onto the raw clock, and
// not trusted across a step of the system clock until the queue has been empty once.
#include <cstdint>

#include "../core/mini_test.h"
#include "rx_stamp.h"

using esphome::ntp::RxStampMapper;

namespace {

// A host whose realtime clock is the raw clock plus an offset that a step changes.
struct Host {
  int64_t raw{5000000};
  int64_t offset{1795780800LL * 1000000};
  uint32_t steps{0};
  int64_t realtime() const { return this->raw + this->offset; }
};

}  // namespace

TEST_CASE("rx_stamp: a kernel stamp comes back as the raw time of the arrival") {
  Host h;
  RxStampMapper m;
  m.before_read(h.realtime(), h.raw, h.steps);
  const int64_t arrival = h.raw + 2000;
  const int64_t kernel = arrival + h.offset;
  h.raw += 9000;  // read 7 ms after it arrived
  CHECK(m.stamp(true, kernel, h.realtime(), h.raw, h.steps) == arrival);
  CHECK(!m.stale());
}

TEST_CASE("rx_stamp: no kernel stamp, or an implausible one, gives the read time") {
  Host h;
  RxStampMapper m;
  m.before_read(h.realtime(), h.raw, h.steps);
  h.raw += 1000;
  CHECK(m.stamp(false, 0, h.realtime(), h.raw, h.steps) == h.raw);
  CHECK(m.stamp(true, h.realtime() + 10, h.realtime(), h.raw, h.steps) == h.raw);  // in the future
  CHECK(m.stamp(true, h.realtime() - RxStampMapper::MAX_AGE_US, h.realtime(), h.raw, h.steps) == h.raw);
}

TEST_CASE("rx_stamp: a step between arrival and read is not taken into the stamp") {
  Host h;
  RxStampMapper m;
  m.before_read(h.realtime(), h.raw, h.steps);
  CHECK(!m.stale());
  m.drained();  // the queue was empty
  // A packet arrives, and before the next pass reads it, the system clock is stepped back by 300 ms by someone
  // that doesn't count steps (the counter stays).
  const int64_t arrival = h.raw + 1000;
  const int64_t kernel = arrival + h.offset;
  h.raw += 5000;
  h.offset -= 300000;
  h.raw += 11000;
  m.before_read(h.realtime(), h.raw, h.steps);
  CHECK(m.stale());
  // Without the check the age would be 16 ms - 300 ms < 0 (read time) or, for a forward step, 300 ms too old.
  const int64_t read = h.raw + 20;
  h.raw = read;
  CHECK(m.stamp(true, kernel, h.realtime(), h.raw, h.steps) == read);
  // The queue is empty: from now on the kernel stamps are good again.
  h.raw += 10;
  m.before_read(h.realtime(), h.raw, h.steps);
  m.drained();
  CHECK(!m.stale());
  m.before_read(h.realtime(), h.raw, h.steps);
  const int64_t arrival2 = h.raw + 100;
  const int64_t kernel2 = arrival2 + h.offset;
  h.raw += 4000;
  CHECK(m.stamp(true, kernel2, h.realtime(), h.raw, h.steps) == arrival2);
}

TEST_CASE("rx_stamp: a forward step this firmware made is seen by its counter, however small") {
  Host h;
  RxStampMapper m;
  m.before_read(h.realtime(), h.raw, h.steps);
  m.drained();
  const int64_t kernel = h.raw + 500 + h.offset;
  h.raw += 3000;
  h.offset += 20;  // below the tolerance
  h.steps++;
  m.before_read(h.realtime(), h.raw, h.steps);
  CHECK(m.stale());
  CHECK(m.stamp(true, kernel, h.realtime(), h.raw, h.steps) == h.raw);
}

TEST_CASE("rx_stamp: a step while a packet is read distrusts that packet") {
  Host h;
  RxStampMapper m;
  m.before_read(h.realtime(), h.raw, h.steps);
  const int64_t kernel = h.raw - 2000 + h.offset;
  h.offset += 500000;
  CHECK(m.stamp(true, kernel, h.realtime(), h.raw, h.steps) == h.raw);
  CHECK(m.stale());
}

TEST_CASE("rx_stamp: slewing is not a step") {
  Host h;
  RxStampMapper m;
  m.before_read(h.realtime(), h.raw, h.steps);
  // 500 ppm of slew over 16 ms loop passes, for a minute.
  for (int i = 0; i < 3750; i++) {
    h.raw += 16000;
    h.offset += 8;
    m.before_read(h.realtime(), h.raw, h.steps);
    m.drained();
  }
  // A pass after the loop stalled for 2 s, slewing all along.
  h.raw += 2000000;
  h.offset += 1000;
  m.before_read(h.realtime(), h.raw, h.steps);
  CHECK(!m.stale());
}

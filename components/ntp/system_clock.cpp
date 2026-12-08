#if defined(USE_ESP32) || defined(USE_HOST)

#include "system_clock.h"

#include <sys/time.h>

#include <atomic>

namespace esphome::ntp {

core::UtcUs system_now_us() {
  timeval tv{};
  gettimeofday(&tv, nullptr);
  return core::UtcUs{int64_t(tv.tv_sec) * 1000000 + tv.tv_usec};
}

namespace {
std::atomic<uint32_t> step_count{0};

timeval to_timeval(int64_t us) {
  timeval tv{};
  tv.tv_sec = time_t(us / 1000000);
  tv.tv_usec = suseconds_t(us % 1000000);
  if (tv.tv_usec < 0) {
    tv.tv_usec += 1000000;
    tv.tv_sec -= 1;
  }
  return tv;
}
}  // namespace

uint32_t system_step_count() { return step_count.load(std::memory_order_relaxed); }

void system_note_step() { step_count.fetch_add(1, std::memory_order_relaxed); }

bool system_step_to(const core::ModelSnapshot &m, const core::RawClock &raw) {
  // The step and its count as one, under the core lock: ntp_server's receive callback reads both, and a step between
  // them would let a reply out with its two stamps on either side of it. A no-op on the host.
  CoreLock lock;
  const timeval tv = to_timeval(m.raw_to_utc(raw.raw_us()).us);
  if (settimeofday(&tv, nullptr) != 0)
    return false;
  system_note_step();
  return true;
}

bool system_slew(int64_t delta_us) {
  // adjtime wants tv_sec and tv_usec of the same sign.
  timeval tv{};
  tv.tv_sec = time_t(delta_us / 1000000);
  tv.tv_usec = suseconds_t(delta_us % 1000000);
  return adjtime(&tv, nullptr) == 0;
}

SystemClockFollower::Result SystemClockFollower::follow(const core::ModelSnapshot &m, const core::RawClock &raw,
                                                        bool step, int64_t *error_us) {
  if (this->denied_)
    return Result::RESULT_OFF;
  const int64_t r1 = raw.raw_us();
  const core::UtcUs sys = system_now_us();
  const int64_t r2 = raw.raw_us();
  const int64_t e = m.raw_to_utc(r1 + (r2 - r1) / 2).us - sys.us;
  *error_us = e;
  bool ok;
  bool stepped = false;
  if (step || !this->set_ || e > STEP_US || e < -STEP_US) {
    ok = system_step_to(m, raw);
    stepped = true;
  } else {
    ok = system_slew(e);
  }
  if (!ok) {
    this->denied_ = true;
    return Result::RESULT_DENIED;
  }
  this->set_ = true;
  return stepped ? Result::RESULT_STEPPED : Result::RESULT_SLEWED;
}

}  // namespace esphome::ntp

#endif

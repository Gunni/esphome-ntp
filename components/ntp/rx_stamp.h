// Host transports only: moves a kernel receive stamp (CLOCK_REALTIME, SO_TIMESTAMPNS) onto the raw clock by the
// packet's age. A step of the realtime clock between arrival and read moves that age, so each read brackets both
// clocks: when their difference moved more than slewing explains, or the step counter moved, queued packets get
// the read time instead until a read finds the queue empty.
#pragma once

#include <cstdint>

namespace esphome::ntp {

class RxStampMapper {
 public:
  // A change of (realtime - raw) between reads above this plus SLEW_PPM of the raw time between is a step (Linux
  // slews up to 500 ppm on top of a correction of up to 500 ppm). A smaller step errs a stamp by less than this.
  static constexpr int64_t STEP_TOLERANCE_US = 50;
  static constexpr int64_t SLEW_PPM = 1000;
  // A kernel stamp older than this (or in the future) is not believed: the read time is used.
  static constexpr int64_t MAX_AGE_US = 1000000;

  // Right before a read of the socket(s): the realtime and raw clocks read together, and the step counter.
  void before_read(int64_t realtime_us, int64_t raw_us, uint32_t step_count) {
    const int64_t offset = realtime_us - raw_us;
    if (this->have_) {
      const int64_t moved = offset >= this->offset_ ? offset - this->offset_ : this->offset_ - offset;
      const int64_t elapsed = raw_us > this->raw_ ? raw_us - this->raw_ : 0;
      if (step_count != this->step_count_ || moved > STEP_TOLERANCE_US + elapsed * SLEW_PPM / 1000000)
        this->stale_ = true;
    }
    this->have_ = true;
    this->offset_ = offset;
    this->raw_ = raw_us;
    this->step_count_ = step_count;
  }

  // A read returned a packet: its raw receive time. has_stamp / kernel_realtime_us: its kernel stamp, if any; the
  // clocks and the counter as read right after the read (a step during the read counts too).
  int64_t stamp(bool has_stamp, int64_t kernel_realtime_us, int64_t realtime_us, int64_t raw_us, uint32_t step_count) {
    this->before_read(realtime_us, raw_us, step_count);
    if (!has_stamp || this->stale_)
      return raw_us;
    const int64_t age = realtime_us - kernel_realtime_us;
    return age >= 0 && age < MAX_AGE_US ? raw_us - age : raw_us;
  }

  // A read found every socket empty: whatever arrived before a step has been read by now.
  void drained() { this->stale_ = false; }

  // Kernel stamps are not used (a step was seen, the queue has not been empty since).
  bool stale() const { return this->stale_; }

 private:
  bool have_{false};
  bool stale_{false};
  int64_t offset_{0};
  int64_t raw_{0};
  uint32_t step_count_{0};
};

}  // namespace esphome::ntp

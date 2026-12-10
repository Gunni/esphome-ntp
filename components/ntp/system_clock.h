// The system clock (gettimeofday) as a follower of the model. ESP-IDF's newlib has no
// frequency adjustment, but adjtime() slews at 1/64 and a new call replaces the remainder, so a 1 Hz closed
// loop that states the whole remaining error each time keeps the system clock close to the model. Between two
// calls it runs at the crystal's raw rate, so it drifts off by up to one second of the crystal's error
// (27 µs at 27 ppm) and is pulled back at the next call.
// Larger errors (first sync, someone else moved the clock) are stepped with settimeofday().
#pragma once

#include <cstdint>

#include "clock.h"
#include "clock_model.h"
#include "thread_safety.h"

namespace esphome::ntp {

core::UtcUs system_now_us();
// Step the system clock to the model m's time now (raw: m's raw time base), read under the core lock, so a wait for
// the lock doesn't make the step late. False when not permitted (host without CAP_SYS_TIME) or failed.
bool system_step_to(const core::ModelSnapshot &m, const core::RawClock &raw);
// How many times the system clock has been stepped by system_step_to() (wraps): a clock that serves the system
// time uses it as its generation, so a step between two stamps can be told from none.
uint32_t system_step_count();
// Counts a step of the system clock; system_step_to() does it on success, under the core lock with the step itself.
// Public for tests, which cannot set the clock.
void system_note_step() NTP_REQUIRES(lwip_core);
// Slew by delta_us (replaces any slew in progress). False when not permitted or failed.
bool system_slew(int64_t delta_us);

// The follower, for the one component that owns the system clock; about once a second.
class SystemClockFollower {
 public:
  enum class Result : uint8_t { RESULT_OFF, RESULT_SLEWED, RESULT_STEPPED, RESULT_DENIED };
  // A step instead of a slew above this (8 s of slewing at 1/64).
  static constexpr int64_t STEP_US = 128000;

  // Brings the system clock to model m: a step when `step`, the first time, or more than STEP_US off; else a slew of
  // the whole error. *error_us: model minus system clock before. DENIED once when the OS refused; then OFF.
  Result follow(const core::ModelSnapshot &m, const core::RawClock &raw, bool step, int64_t *error_us);

 protected:
  bool set_{false};     // stepped once: from then on slewed unless far off
  bool denied_{false};  // not permitted: stop trying
};

}  // namespace esphome::ntp

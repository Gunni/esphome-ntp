// The build time of the firmware and of the simulator builds: the era pivot before the first sync and the earliest
// time the clock accepts. The simulator builds (tests/clknetsim, which build only ntp and ntp_server) define
// NTP_SIM_BUILD_TIME_UNIX_S, so that their results do not depend on the day they are built; no firmware config
// defines it. gps_pps reads App.get_build_time() itself.
#pragma once

#include <cstdint>

#include "esphome/core/application.h"

namespace esphome::ntp {

inline int64_t firmware_build_time_unix_s() {
#ifdef NTP_SIM_BUILD_TIME_UNIX_S
  return NTP_SIM_BUILD_TIME_UNIX_S;
#else
  return int64_t(App.get_build_time());
#endif
}

}  // namespace esphome::ntp

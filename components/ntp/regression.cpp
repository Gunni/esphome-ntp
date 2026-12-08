#include "regression.h"

namespace esphome::ntp::core {

// gps_pps fits its last 16 pulses; the client's sources keep up to 64 samples.
template class BasicRegression<16>;
template class BasicRegression<64>;

}  // namespace esphome::ntp::core

// The parts of the ntp core gps_pps builds on (the time platform AUTO_LOADs ntp).
#pragma once

#include "esphome/components/ntp/clock.h"
#include "esphome/components/ntp/clock_model.h"
#include "esphome/components/ntp/discipline.h"
#include "esphome/components/ntp/refclock.h"
#include "esphome/components/ntp/selection.h"
#include "esphome/components/ntp/seqlock.h"
#include "esphome/components/ntp/source.h"

namespace esphome::gps_pps {
namespace ntpc = esphome::ntp::core;
}  // namespace esphome::gps_pps

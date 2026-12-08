// The core's fixed sizes and left-out parts: from ESPHome's generated defines.h (cg.add_define) in an ESPHome build,
// else the defaults below or a test build's definitions.
#pragma once

#if defined(__has_include)
#if __has_include("esphome/core/defines.h")
#include "esphome/core/defines.h"
#define NTP_ESPHOME_BUILD 1  // NOLINT: used in #if
#endif
#endif

// The NTP source slots: set by the ntp platform's codegen to its servers plus DHCP's (the glue has up to 8).
#ifndef NTP_MAX_SOURCES
#define NTP_MAX_SOURCES 4  // NOLINT: used in constexpr
#endif

// The reference clock slots (gps_pps's codegen: 0 to 4); at 0 nothing only a reference clock needs is built. Not
// set: 0 in an ESPHome build, 4 for the core alone.
#ifndef NTP_MAX_REFCLOCKS
#ifdef NTP_ESPHOME_BUILD
#define NTP_MAX_REFCLOCKS 0  // NOLINT: used in #if
#else
#define NTP_MAX_REFCLOCKS 4  // NOLINT: used in #if
#endif
#endif

// Loop detection (SPEC 2.3) is built only when an ntp_server serves this client (USE_NTP_SERVER_NTP), and for the
// core alone. A test build's NTP_HAS_SERVED wins.
#ifndef NTP_HAS_SERVED
#if defined(USE_NTP_SERVER_NTP) || !defined(NTP_ESPHOME_BUILD)
#define NTP_HAS_SERVED 1  // NOLINT: used in #if
#else
#define NTP_HAS_SERVED 0  // NOLINT: used in #if
#endif
#endif

namespace esphome::ntp::core {

constexpr int MAX_SOURCES = NTP_MAX_SOURCES;
constexpr int MAX_REFCLOCKS = NTP_MAX_REFCLOCKS;
// Selection index: 0 .. MAX_SOURCES-1 are NTP source indexes, MAX_SOURCES + r is reference clock r.
constexpr int MAX_SELECTION = MAX_SOURCES + MAX_REFCLOCKS;
static_assert(MAX_SOURCES >= 1 && MAX_SELECTION <= 12, "sources + reference clocks <= 12 (SPEC 10)");
static_assert(MAX_REFCLOCKS >= 0 && MAX_REFCLOCKS <= 4, "0 to 4 reference clocks");

}  // namespace esphome::ntp::core

// ntp_info's plain C++ part (no ESPHome includes): reads the client core's state and changes nothing.
// Signs: an offset is this clock minus the servers' time (the core keeps the opposite); the frequency is the
// clock's error, positive when it runs fast (the opposite of the model's correction).
#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>

#include "esphome/components/ntp/client_core.h"

namespace esphome::ntp_info::core {

enum class LeapStatus : uint8_t {
  LEAP_STATUS_NORMAL,
  LEAP_STATUS_INSERT_SECOND,
  LEAP_STATUS_DELETE_SECOND,
  LEAP_STATUS_NOT_SYNCHRONISED,
};
const char *leap_status_str(LeapStatus s);

// The clock's tracking figures. A value that doesn't exist (yet) is NAN.
struct Tracking {
  bool synchronised{false};  // synced or in holdover, with a selected server
  uint32_t reference_id{0};  // the selected server's (ntp's address_refid(): what we would send as a server); 0: none
  uint8_t stratum{16};       // ours: the selected server's + 1; 16 while not synchronised
  bool has_ref_time{false};  // an update was accepted
  ntp::core::UtcUs ref_time_utc{};  // UTC of the last accepted update
  double system_time_us{NAN};       // this clock minus NTP time: what is still being slewed out (positive: fast)
  double last_offset_us{NAN};       // this clock minus the servers at the last update (positive: was ahead)
  double rms_offset_us{NAN};        // long-term average of the offset
  double frequency_ppm{NAN};        // the oscillator's rate error the model corrects (positive: fast)
  double residual_freq_ppm{NAN};    // measured at the last update minus the frequency taken (same sign)
  double skew_ppm{NAN};             // error bound of the frequency
  double root_delay_us{NAN};        // total delay to the stratum-1 source
  double root_dispersion_us{NAN};   // total dispersion to it
  double update_interval_s{NAN};    // between the last two updates
  double estimated_error_us{NAN};   // the clock's error bound now (once there was an update)
  double jitter_us{NAN};            // the selected server's (none selected: NAN)
  double delay_us{NAN};             // the round trip to the selected server
  double poll_interval_s{NAN};      // the selected server's poll interval
  LeapStatus leap{LeapStatus::LEAP_STATUS_NOT_SYNCHRONISED};
};

// selected_refid: the refid of the selected server's address (0 if unknown).
Tracking tracking(const ntp::core::ClientCore &client, int64_t raw_now, uint32_t selected_refid);

enum class SourceState : uint8_t {
  SOURCE_STATE_NONE,         // no server in this slot
  SOURCE_STATE_SELECTED,     // *: the one the clock follows
  SOURCE_STATE_CANDIDATE,    // +: agrees with the selected one
  SOURCE_STATE_FALSETICKER,  // x: usable, but disagrees with the others
  SOURCE_STATE_UNUSABLE,     // ?: too few samples (under 3) or too far away
  SOURCE_STATE_UNREACHABLE,  // ?: none of the last 8 polls was answered, and not selectable any more (its samples are
                             //   older than a reachable source's: stale); an unreachable one that still is shows as
                             //   selected, candidate or falseticker
  SOURCE_STATE_LOOP,         // it is synchronised to this device
};
const char *source_state_str(SourceState s);

struct SourceInfo {
  SourceState state{SourceState::SOURCE_STATE_NONE};
  bool reachable{false};        // at least one of the last 8 polls was answered
  uint8_t reach{0};             // the reach register: one bit per poll, the latest lowest (shown in octal)
  double poll{NAN};             // the poll interval's exponent: the interval is 2^poll s
  double poll_interval_s{NAN};  // 2^poll
  // From the server's last valid reply ("Last sample"); NAN before there is one.
  double stratum{NAN};             // the server's
  double last_rx_s{NAN};           // how long ago that reply came
  double offset_us{NAN};           // its offset, adjusted for what the clock was corrected by since
  double measured_offset_us{NAN};  // its offset as measured when it came
  double error_us{NAN};            // its margin of error: the root distance
};

// index: the source's index in the core (NTPClient::server_source); < 0 gives SourceState::SOURCE_STATE_NONE.
SourceInfo source_info(const ntp::core::ClientCore &client, int index, int64_t raw_now);

// "C0A80101 (ntp.example.com)"; "00000000 ()" without a reference. len >= 9 for the hex alone.
void format_reference_id(uint32_t refid, const char *name, char *buf, size_t len);
void format_refclock(uint32_t refid, char *buf, size_t len);
// "2026-11-29T12:34:56Z" (ISO 8601 UTC, whole seconds). len >= ISO_TIME_MAX.
constexpr size_t ISO_TIME_MAX = 32;
void format_utc_iso(ntp::core::UtcUs utc, char *buf, size_t len);

}  // namespace esphome::ntp_info::core

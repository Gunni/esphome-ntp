// The log's tables and tracking line (plain C++17, for the unit tests). Offsets are this clock minus the source.
#pragma once

#include <cstddef>
#include <cstdint>

#include "client_core.h"

namespace esphome::ntp::core {

// Whole seconds in 4 characters ("  23", " 21m", "  5h", " 12d", "  3y"); "   -" for none (a
// negative or NAN value).
void format_interval(char *buf, size_t len, double seconds);
// The magnitude of a duration in µs with its unit, 6 characters ("1234us", " 12ms").
void format_duration(char *buf, size_t len, double us);
// An offset in µs with sign and unit, 7 characters ("  +12us", "-1234ms"). A value that rounds to zero is "+0",
// never "-0".
void format_offset(char *buf, size_t len, double us);

// The selection table's state column for a source of the selection report:
// N noselect, M missing samples, d large distance, ~ jittery,
// w waits for the others' samples, S stale, T not trusted, x falseticker, W waits for sources (not enough, or no
// required one), P not preferred, U waits for an update, D not combined (distant), + combined,
// * selected.
char select_state_char(const SourceReport &sr, SelectionOutcome outcome);
// The sources table's S column for that state: * + - x ~ ?.
char sources_state_char(char select_state);

// The sources table: "MS Name/IP address  Stratum Poll Reach LastRx Last sample".
struct SourcesRow {
  char mode{'^'};  // '^' a server, '#' a reference clock
  char state{'?'};
  const char *name{""};
  int stratum{0};
  int poll{0};
  uint8_t reach{0};
  double last_rx_s{-1.0};  // since its last sample; negative or NAN: none
  double offset_us{0.0};   // its last sample, adjusted for the corrections since
  double measured_us{0.0};
  double error_us{0.0};
};
extern const char *const SOURCES_HEADER;
void format_sources_row(char *buf, size_t len, const SourcesRow &r);

// The selection table: "S Name/IP Address  Auth COpts EOpts Last Score  Interval  Leap".
struct SelectRow {
  char state{'?'};
  const char *name{""};
  uint8_t conf_options{0};  // SelectOption bits
  uint8_t eff_options{0};
  double last_s{-1.0};  // since its last sample
  double score{1.0};
  double lo_us{0.0};  // its interval in the selection
  double hi_us{0.0};
  char leap{'?'};  // N, + (insert), - (delete), ? (not synchronised, or no sample)
};
extern const char *const SELECT_HEADER;
void format_select_row(char *buf, size_t len, const SelectRow &r);

// The tracking report on one line, with its labels, units and words ("fast" / "slow"). NAN prints as 0.
struct TrackingLine {
  uint32_t reference_id{0};
  const char *name{""};  // the source's name ("ha.local", "PPS0"); "" without one
  int stratum{0};
  double system_time_us{0.0};  // this clock minus NTP time (positive: fast)
  double last_offset_us{0.0};  // this clock minus the source at the last update
  double rms_offset_us{0.0};
  double frequency_ppm{0.0};  // the oscillator's error (positive: fast)
  double residual_freq_ppm{0.0};
  double skew_ppm{0.0};
  double root_delay_us{0.0};
  double root_dispersion_us{0.0};
  double update_interval_s{0.0};
  const char *leap{"Not synchronised"};  // "Normal", "Insert second", "Delete second", "Not synchronised"
};
void format_tracking(char *buf, size_t len, const TrackingLine &t);

}  // namespace esphome::ntp::core

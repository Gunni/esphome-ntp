#include "table_format.h"

#include <cinttypes>
#include <cmath>
#include <cstdio>

namespace esphome::ntp::core {

void format_interval(char *buf, size_t len, double seconds) {
  if (!(seconds >= 0.0) || seconds >= 4294967295.0) {
    snprintf(buf, len, "   -");
    return;
  }
  const uint32_t s = uint32_t(seconds);
  if (s < 1200) {
    snprintf(buf, len, "%4u", unsigned(s));
  } else if (s < 36000) {
    snprintf(buf, len, "%3um", unsigned(s / 60));
  } else if (s < 345600) {
    snprintf(buf, len, "%3uh", unsigned(s / 3600));
  } else if (s / 86400 > 999) {
    snprintf(buf, len, "%3uy", unsigned(s / 86400 / 365));
  } else {
    snprintf(buf, len, "%3ud", unsigned(s / 86400));
  }
}

namespace {
// Durations and offsets: the value in the largest unit that keeps 4 digits.
struct Scaled {
  double value;
  const char *unit;
  int decimals;
};
Scaled scale(double s) {
  const double x = std::fabs(s);
  if (x < 9999.5e-9)
    return {s * 1e9, "ns", 0};
  if (x < 9999.5e-6)
    return {s * 1e6, "us", 0};
  if (x < 9999.5e-3)
    return {s * 1e3, "ms", 0};
  if (x < 999.5)
    return {s, "s", 1};
  if (x < 99999.5)
    return {s, "s", 0};
  if (x < 99999.5 * 60)
    return {s / 60, "m", 0};
  if (x < 99999.5 * 3600)
    return {s / 3600, "h", 0};
  if (x < 99999.5 * 3600 * 24)
    return {s / (3600 * 24), "d", 0};
  return {s / (3600 * 24 * 365), "y", 0};
}
}  // namespace

void format_duration(char *buf, size_t len, double us) {
  if (!std::isfinite(us))
    us = 0.0;
  const Scaled v = scale(std::fabs(us) * 1e-6);
  // Two-letter units 4 digits wide, one-letter ones 5: 6 characters in all.
  snprintf(buf, len, "%*.*f%s", v.unit[1] != '\0' ? 4 : 5, v.decimals, v.value, v.unit);
}

void format_offset(char *buf, size_t len, double us) {
  if (!std::isfinite(us))
    us = 0.0;
  Scaled v = scale(us * 1e-6);
  // Never "-0": a value that rounds to zero is printed as +0.
  const double unit = v.decimals > 0 ? 0.05 : 0.5;
  if (std::fabs(v.value) < unit)
    v.value = 0.0;
  snprintf(buf, len, "%+*.*f%s", v.unit[1] != '\0' ? 5 : 6, v.decimals, v.value, v.unit);
}

char select_state_char(const SourceReport &sr, SelectionOutcome outcome) {
  if (sr.options & SELECT_OPTION_NOSELECT)
    return 'N';
  switch (sr.state) {
    case SelectState::SELECT_STATE_WAITS_STATS:
      return 'w';
    case SelectState::SELECT_STATE_FALSETICKER:
      return 'x';
    case SelectState::SELECT_STATE_UNTRUSTED:
      return 'T';
    case SelectState::SELECT_STATE_NONPREFERRED:
      return 'P';
    case SelectState::SELECT_STATE_SELECTED:
      return '*';
    case SelectState::SELECT_STATE_DISTANT:
      return 'D';
    case SelectState::SELECT_STATE_CANDIDATE:
      // A selection that failed after the falsetickers were out: the rest are marked W (not enough sources,
      // or no required one) or U (the source to follow has no new sample).
      if (outcome == SelectionOutcome::SELECTION_OUTCOME_TOO_FEW_SOURCES ||
          outcome == SelectionOutcome::SELECTION_OUTCOME_NO_REQUIRED ||
          outcome == SelectionOutcome::SELECTION_OUTCOME_NO_CANDIDATES)
        return 'W';
      if (outcome == SelectionOutcome::SELECTION_OUTCOME_WAITS_UPDATE)
        return 'U';
      return '+';
    case SelectState::SELECT_STATE_NOT_CANDIDATE:
      break;
  }
  switch (sr.status) {
    case SourceStatus::SOURCE_STATUS_BAD_STATS:
      return 'M';
    case SourceStatus::SOURCE_STATUS_BAD_DISTANCE:
      return 'd';
    case SourceStatus::SOURCE_STATUS_JITTERY:
      return '~';
    case SourceStatus::SOURCE_STATUS_UNREACHABLE:
      return 'S';
    case SourceStatus::SOURCE_STATUS_OK:
      return 'N';  // usable, but left out (noselect)
  }
  return '?';
}

char sources_state_char(char select_state) {
  switch (select_state) {
    case '*':
      return '*';
    case '+':
      return '+';
    case 'W':
    case 'P':
    case 'U':
    case 'D':
      return '-';
    case 'x':
      return 'x';
    case '~':
      return '~';
    default:
      return '?';
  }
}

const char *const SOURCES_HEADER = "MS Name/IP address         Stratum Poll Reach LastRx Last sample";

void format_sources_row(char *buf, size_t len, const SourcesRow &r) {
  char last[8], off[12], meas[12], err[12];
  format_interval(last, sizeof(last), r.last_rx_s);
  format_offset(off, sizeof(off), r.offset_us);
  format_offset(meas, sizeof(meas), r.measured_us);
  format_duration(err, sizeof(err), r.error_us);
  snprintf(buf, len, "%c%c %-27s  %2d  %2d   %3o  %s  %s[%s] +/- %s", r.mode, r.state, r.name, r.stratum, r.poll,
           unsigned(r.reach), last, off, meas, err);
}

const char *const SELECT_HEADER = "S Name/IP Address        Auth COpts EOpts Last Score     Interval  Leap";

void format_select_row(char *buf, size_t len, const SelectRow &r) {
  char last[8], lo[12], hi[12];
  format_interval(last, sizeof(last), r.last_s);
  format_offset(lo, sizeof(lo), r.lo_us);
  format_offset(hi, sizeof(hi), r.hi_us);
  auto opts = [](uint8_t o, char *out) {
    out[0] = o & SELECT_OPTION_NOSELECT ? 'N' : '-';
    out[1] = o & SELECT_OPTION_PREFER ? 'P' : '-';
    out[2] = o & SELECT_OPTION_TRUST ? 'T' : '-';
    out[3] = o & SELECT_OPTION_REQUIRE ? 'R' : '-';
    out[4] = '-';
    out[5] = '\0';
  };
  char copts[6], eopts[6];
  opts(r.conf_options, copts);
  opts(r.eff_options, eopts);
  // The Auth column: always N (no authentication).
  snprintf(buf, len, "%c %-25s N %s %s %s %5.1f %s %s  %c", r.state, r.name, copts, eopts, last, r.score, lo, hi,
           r.leap);
}

namespace {
double finite(double v) { return std::isfinite(v) ? v : 0.0; }
// A signed fixed-point number that never prints as "-0.000...".
double no_negative_zero(double v, double unit) { return std::fabs(v) < unit / 2 ? 0.0 : v; }
}  // namespace

void format_tracking(char *buf, size_t len, const TrackingLine &t) {
  const double sys = finite(t.system_time_us) * 1e-6;
  const double freq = finite(t.frequency_ppm);
  // Magnitudes with words: the system time "fast" when this clock is ahead of NTP time, the frequency "fast"
  // when the oscillator runs fast.
  snprintf(buf, len,
           "Reference ID %08" PRIX32 " (%s), Stratum %d, System time %.9f seconds %s of NTP time, Last offset %+.9f "
           "seconds, RMS offset %.9f seconds, Frequency %.3f ppm %s, Residual freq %+.3f ppm, Skew %.3f ppm, Root "
           "delay %.9f seconds, Root dispersion %.9f seconds, Update interval %.1f seconds, Leap status %s",
           t.reference_id, t.name, t.stratum, std::fabs(sys), -sys > 0.0 ? "slow" : "fast",
           no_negative_zero(finite(t.last_offset_us) * 1e-6, 1e-9), finite(t.rms_offset_us) * 1e-6, std::fabs(freq),
           freq > 0.0 ? "fast" : "slow", no_negative_zero(finite(t.residual_freq_ppm), 1e-3), finite(t.skew_ppm),
           finite(t.root_delay_us) * 1e-6, finite(t.root_dispersion_us) * 1e-6, finite(t.update_interval_s), t.leap);
}

}  // namespace esphome::ntp::core

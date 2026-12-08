#include "info_core.h"

#include <cinttypes>
#include <cmath>
#include <cstdio>

namespace esphome::ntp_info::core {

using ntp::core::ClientStatus;
using ntp::core::Source;
using ntp::core::SourceEstimate;
using ntp::core::SyncState;

const char *leap_status_str(LeapStatus s) {
  switch (s) {
    case LeapStatus::LEAP_STATUS_NORMAL:
      return "Normal";
    case LeapStatus::LEAP_STATUS_INSERT_SECOND:
      return "Insert second";
    case LeapStatus::LEAP_STATUS_DELETE_SECOND:
      return "Delete second";
    case LeapStatus::LEAP_STATUS_NOT_SYNCHRONISED:
      return "Not synchronised";
  }
  return "?";
}

const char *source_state_str(SourceState s) {
  switch (s) {
    case SourceState::SOURCE_STATE_NONE:
      return "none";
    case SourceState::SOURCE_STATE_SELECTED:
      return "selected";
    case SourceState::SOURCE_STATE_CANDIDATE:
      return "candidate";
    case SourceState::SOURCE_STATE_FALSETICKER:
      return "falseticker";
    case SourceState::SOURCE_STATE_UNUSABLE:
      return "unusable";
    case SourceState::SOURCE_STATE_UNREACHABLE:
      return "unreachable";
    case SourceState::SOURCE_STATE_LOOP:
      return "loop";
  }
  return "?";
}

namespace {
bool synchronised(const ClientStatus &st) {
  return (st.state == SyncState::SYNC_STATE_SYNCED || st.state == SyncState::SYNC_STATE_HOLDOVER) &&
         (st.selected >= 0 || st.selected_refclock >= 0);
}
}  // namespace

Tracking tracking(const ntp::core::ClientCore &client, int64_t raw_now, uint32_t selected_refid) {
  Tracking t;
  const ClientStatus st = client.status(raw_now);
  const ntp::core::ModelSnapshot &m = client.model();
  t.synchronised = synchronised(st);
  // The model's freq is the correction applied; the reported frequency is the oscillator's error (opposite sign).
  t.frequency_ppm = -st.freq_ppm;
  if (st.updates > 0) {
    t.has_ref_time = true;
    t.ref_time_utc = m.raw_to_utc(st.last_update_raw);
    t.system_time_us = -m.pending_slew_us(raw_now);
    t.last_offset_us = -st.offset_us;
    t.rms_offset_us = st.rms_offset_us;
    t.residual_freq_ppm = -st.residual_freq_ppm;
    t.skew_ppm = st.skew_ppm;
    if (st.update_interval_us > 0)
      t.update_interval_s = double(st.update_interval_us) * 1e-6;
    t.estimated_error_us = st.error_us;
  }
  if (st.selected >= 0 || st.selected_refclock >= 0) {
    t.jitter_us = st.jitter_us;
    t.delay_us = st.delay_us;
    t.poll_interval_s = std::ldexp(1.0, st.poll);
  }
  if (t.synchronised) {
    t.reference_id = selected_refid;
    t.stratum = st.stratum;
    t.root_delay_us = st.root_delay_us;
    t.root_dispersion_us = st.root_dispersion_us;
    t.leap = st.leap == ntp::core::LEAP_INSERT   ? LeapStatus::LEAP_STATUS_INSERT_SECOND
             : st.leap == ntp::core::LEAP_DELETE ? LeapStatus::LEAP_STATUS_DELETE_SECOND
                                                 : LeapStatus::LEAP_STATUS_NORMAL;
  }
  return t;
}

SourceInfo source_info(const ntp::core::ClientCore &client, int index, int64_t raw_now) {
  SourceInfo info;
  if (index < 0 || index >= ntp::core::MAX_SOURCES)
    return info;
  const Source &s = client.source(index);
  if (!s.active())
    return info;
  const ClientStatus st = client.status(raw_now);
  const SourceEstimate e = client.source_estimate(index, raw_now);
  info.reach = s.reach();
  info.reachable = s.reach() != 0;
  info.poll = double(s.poll());
  info.poll_interval_s = std::ldexp(1.0, s.poll());
  if (s.has_sample()) {
    const ntp::core::Sample &last = s.last_sample();
    info.stratum = double(last.stratum);
    const int64_t age = raw_now - last.raw;
    info.last_rx_s = age > 0 ? double(age) * 1e-6 : 0.0;
    info.offset_us = -ntp::core::sample_offset_us(last, client.model(), client.epoch());
    info.measured_offset_us = -s.last_measured_offset_us();
    info.error_us = ntp::core::sample_error_bound_us(last);
  }
  // A KoD DENY/RSTR is no sample and no reach bit, so such a server ends up unusable or unreachable.
  if (s.sync_loop()) {
    info.state = SourceState::SOURCE_STATE_LOOP;
  } else if (!e.usable) {
    info.state = info.reachable ? SourceState::SOURCE_STATE_UNUSABLE : SourceState::SOURCE_STATE_UNREACHABLE;
  } else if (synchronised(st) && st.selected == index) {
    info.state = SourceState::SOURCE_STATE_SELECTED;
  } else if (s.truechimer) {
    info.state = SourceState::SOURCE_STATE_CANDIDATE;
  } else {
    info.state = SourceState::SOURCE_STATE_FALSETICKER;
  }
  return info;
}

void format_reference_id(uint32_t refid, const char *name, char *buf, size_t len) {
  snprintf(buf, len, "%08" PRIX32 " (%s)", refid, refid != 0 && name != nullptr ? name : "");
}

void format_refclock(uint32_t refid, char *buf, size_t len) {
  char name[5];
  ntp::core::refid_text(refid, name);
  snprintf(buf, len, "%s (reference clock)", name);
}

void format_utc_iso(ntp::core::UtcUs utc, char *buf, size_t len) {
  const int64_t utc_us = utc.us;
  // Days to a civil date (Howard Hinnant's algorithm): no time zone database, no locale, any year.
  int64_t s = utc_us >= 0 ? utc_us / 1000000 : -((-utc_us + 999999) / 1000000);
  int64_t days = s >= 0 ? s / 86400 : -((-s + 86399) / 86400);
  const int64_t rem = s - days * 86400;
  days += 719468;
  const int64_t era = (days >= 0 ? days : days - 146096) / 146097;
  const int64_t doe = days - era * 146097;
  const int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
  const int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
  const int64_t mp = (5 * doy + 2) / 153;
  const int64_t d = doy - (153 * mp + 2) / 5 + 1;
  const int64_t mo = mp < 10 ? mp + 3 : mp - 9;
  const int64_t y = yoe + era * 400 + (mo <= 2 ? 1 : 0);
  snprintf(buf, len, "%04" PRId64 "-%02d-%02dT%02d:%02d:%02dZ", y, int(mo), int(d), int(rem / 3600), int(rem / 60 % 60),
           int(rem % 60));
}

}  // namespace esphome::ntp_info::core

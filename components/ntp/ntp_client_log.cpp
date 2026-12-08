// The client's log: source names, the selection messages, the sources and selection tables, the tracking line.
#if defined(USE_ESP32) || defined(USE_HOST)

#include <cmath>
#include <cstdio>
#include <cstring>

#include "esphome/core/log.h"
#include "ntp_client.h"
#include "table_format.h"

namespace esphome::ntp {

ESPHOME_LOG_TAG(TAG, "ntp");

void NTPClient::source_name_(int index, char *buf, size_t len, bool with_address) const {
#if NTP_MAX_REFCLOCKS > 0
  if (index >= core::MAX_SOURCES) {
    const int r = index - core::MAX_SOURCES;
    char refid[5];  // up to the first NUL, printable characters only
    core::refid_text(r < this->refclock_count_ ? this->refclocks_[r].cfg.reference_id : 0, refid);
    snprintf(buf, len, "%s", refid);
    return;
  }
#endif
  const int s = this->server_of_core_(index);
  if (s < 0) {
    snprintf(buf, len, "?");
    return;
  }
  const Server &srv = this->servers_[s];
  char addr[core::IpAddress::TEXT_MAX] = "";
  if (srv.ep.valid())
    srv.ep.format(addr, sizeof(addr));
  if (srv.address == nullptr || std::strcmp(srv.address, addr) == 0) {
    snprintf(buf, len, "%s", addr);
  } else if (addr[0] == '\0' || !with_address) {
    snprintf(buf, len, "%s", srv.address);
  } else {
    snprintf(buf, len, "%s (%s)", addr, srv.address);
  }
}

// Each selection message is logged once per source until another source is selected; "Can't synchronise: ..." once
// per lost selection.

namespace {
// What was reported of a source since the last new selection (NTPClient::reported_).
enum : uint8_t { REPORTED_FALSETICKER = 1, REPORTED_SELECTED = 2, REPORTED_DISTANCE = 4, REPORTED_JITTER = 8 };

// The sources of a selection: how many there are, how many of them could be selected but are unreachable, and
// the fullest reach register.
struct SourceCounts {
  int active{0};
  int unreachable{0};
  int max_reach_size{0};
};

void count_sources(const core::ClientCore &client, const core::SelectionReport &rep, SourceCounts *n) {
  for (int i = 0; i < core::MAX_SELECTION; i++) {
    const core::SourceReport &sr = rep.sources[i];
    if (!sr.active)
      continue;
    n->active++;
#if NTP_MAX_REFCLOCKS > 0
    const bool refclock = i >= core::MAX_SOURCES;
    const int reach = refclock ? client.refclock(i - core::MAX_SOURCES).reach() : client.source(i).reach();
    const int size = refclock ? client.refclock(i - core::MAX_SOURCES).reach_size() : client.source(i).reach_size();
#else
    const int reach = client.source(i).reach();
    const int size = client.source(i).reach_size();
#endif
    if (!(sr.options & core::SELECT_OPTION_NOSELECT) && reach == 0)
      n->unreachable++;
    n->max_reach_size = size > n->max_reach_size ? size : n->max_reach_size;
  }
}
}  // namespace

ESPHOME_ALWAYS_INLINE inline void NTPClient::log_source_warnings_(const core::SelectionReport &rep) {
  char name[core::IpAddress::TEXT_MAX + 72];
  for (int i = 0; i < MAX_SELECTION; i++) {
    const core::SourceReport &sr = rep.sources[i];
    if (!sr.active)
      continue;
    const char c = core::select_state_char(sr, rep.outcome);
    if (c == '*')
      continue;  // log_selected_, once the selection is known to be a new one
    this->source_name_(i, name, sizeof(name));
    if (c == 'd' && !(this->reported_[i] & REPORTED_DISTANCE)) {
      ESP_LOGW(TAG, "Root distance of %s exceeds the limit of %.3f seconds", name,
               this->cfg_.source.max_distance_us / 1e6);
      this->reported_[i] |= REPORTED_DISTANCE;
    } else if (c == '~' && !(this->reported_[i] & REPORTED_JITTER)) {
      ESP_LOGW(TAG, "Jitter of %s exceeds the limit of %.3f seconds", name, this->cfg_.source.max_jitter_us / 1e6);
      this->reported_[i] |= REPORTED_JITTER;
    } else if (c == 'x' && rep.outcome != core::SelectionOutcome::SELECTION_OUTCOME_NO_MAJORITY &&
               !(this->reported_[i] & REPORTED_FALSETICKER)) {
      // With no majority every candidate is marked a falseticker, but not logged.
      ESP_LOGW(TAG, "Detected falseticker %s", name);
      this->reported_[i] |= REPORTED_FALSETICKER;
    }
  }
}

ESPHOME_ALWAYS_INLINE inline void NTPClient::log_selected_(const core::SelectionReport &rep) {
  if (rep.selected != this->logged_selected_) {
    this->logged_selected_ = rep.selected;
    for (uint8_t &r : this->reported_)
      r = 0;
    this->reported_no_majority_ = false;
    this->loss_report_due_ = false;
    this->first_failure_reported_ = true;
  }
  if (!(this->reported_[rep.selected] & REPORTED_SELECTED)) {
    char name[core::IpAddress::TEXT_MAX + 72];
    this->source_name_(rep.selected, name, sizeof(name));
    ESP_LOGI(TAG, "Selected source %s", name);
    this->reported_[rep.selected] |= REPORTED_SELECTED;
  }
}

ESPHOME_ALWAYS_INLINE inline void NTPClient::log_no_majority_(const core::SelectionReport &rep) {
  if (this->reported_no_majority_)
    return;
  const char *trusted = rep.trusted ? "trusted " : "";
  if (rep.agree < 2) {
    ESP_LOGW(TAG, "Can't synchronise: no majority (no agreement among %d %ssources)", rep.candidates, trusted);
  } else {
    ESP_LOGW(TAG, "Can't synchronise: no majority (only %d of %d %ssources agree)", rep.agree, rep.candidates, trusted);
  }
  this->reported_no_majority_ = true;
  this->loss_report_due_ = false;
}

// Nothing is selected. A message only when a selection was lost, or once when the first selection fails with a
// full reach register (so a client that never synchronises says why, once).
ESPHOME_ALWAYS_INLINE inline void NTPClient::log_selection_failure_(const core::SelectionReport &rep) {
  if (this->logged_selected_ >= 0) {
    this->logged_selected_ = -1;
    this->loss_report_due_ = true;
  }
  switch (rep.outcome) {
    case core::SelectionOutcome::SELECTION_OUTCOME_NONE:
    case core::SelectionOutcome::SELECTION_OUTCOME_WAITS_STATS:
    case core::SelectionOutcome::SELECTION_OUTCOME_WAITS_UPDATE:
    case core::SelectionOutcome::SELECTION_OUTCOME_SELECTED:
      return;  // transient: no message
    default:
      break;
  }
  SourceCounts n;
  count_sources(*this->core_, rep, &n);
  if (!this->first_failure_reported_ && n.max_reach_size == 8) {
    this->loss_report_due_ = true;
    this->first_failure_reported_ = true;
  }
  if (rep.outcome == core::SelectionOutcome::SELECTION_OUTCOME_NO_MAJORITY) {
    this->log_no_majority_(rep);
    return;
  }
  if (!this->loss_report_due_)
    return;
  this->loss_report_due_ = false;
  if (n.active == 0) {
    ESP_LOGW(TAG, "Can't synchronise: no sources");
  } else if (rep.outcome == core::SelectionOutcome::SELECTION_OUTCOME_NO_REQUIRED) {
    ESP_LOGW(TAG, "Can't synchronise: no required source in selectable sources");
  } else if (rep.outcome == core::SelectionOutcome::SELECTION_OUTCOME_TOO_FEW_SOURCES) {
    ESP_LOGW(TAG, "Can't synchronise: not enough selectable sources");
  } else if (rep.candidates == 0) {
    ESP_LOGW(TAG, "Can't synchronise: no selectable sources (%d unreachable sources)", n.unreachable);
  } else {
    ESP_LOGW(TAG, "Can't synchronise: no selectable sources");
  }
}

ESPHOME_ALWAYS_INLINE inline void NTPClient::log_selection_messages_(const core::SelectionReport &rep) {
  this->log_source_warnings_(rep);
  if (rep.outcome == core::SelectionOutcome::SELECTION_OUTCOME_SELECTED) {
    this->log_selected_(rep);
  } else {
    this->log_selection_failure_(rep);
  }
}

// The last selection in the log: its messages, then the tables at DEBUG when a state or the followed source changed,
// else at VERBOSE, with a tracking line. Several selections within one loop() show as the last one.
void NTPClient::log_selection_() {
  const core::SelectionReport &rep = this->core_->selection_report();
  if (rep.count != this->logged_selection_) {
    this->logged_selection_ = rep.count;
    this->log_selection_messages_(rep);
#if NTP_LOG_TABLES
    bool changed = false;
    for (int i = 0; i < MAX_SELECTION; i++) {
      const char c = rep.sources[i].active ? core::select_state_char(rep.sources[i], rep.outcome) : '\0';
      changed |= c != this->logged_state_[i];
      this->logged_state_[i] = c;
    }
    // Formatted only where the level they log at is compiled in.
    if (changed ? ESPHOME_LOG_LEVEL >= ESPHOME_LOG_LEVEL_DEBUG : ESPHOME_LOG_LEVEL >= ESPHOME_LOG_LEVEL_VERBOSE) {
      this->table_debug_ = changed || (this->table_line_ >= 0 && this->table_debug_);
      this->table_line_ = 0;
    }
#endif
    // An update that corrects more than 1 s is logged, before the step's line.
    if ((rep.action == core::ClockAction::CLOCK_ACTION_STEPPED ||
         rep.action == core::ClockAction::CLOCK_ACTION_SLEWED) &&
        std::fabs(rep.offset_us) > 1e6) {
      ESP_LOGW(TAG, "System clock wrong by %.6f seconds", rep.offset_us / 1e6);
    }
  }
  if (this->step_pending_) {
    this->step_pending_ = false;
    ESP_LOGW(TAG, "System clock was stepped by %.6f seconds", this->step_us_ / 1e6);
  }
#if NTP_LOG_TABLES
  if (this->table_line_ >= 0)
    this->log_table_line_(rep);
#endif
}

#if NTP_LOG_TABLES
#define NTP_LOG_ROW(debug, ...) \
  do { \
    if (debug) { \
      ESP_LOGD(TAG, __VA_ARGS__); \
    } else { \
      ESP_LOGV(TAG, __VA_ARGS__); \
    } \
  } while (0)

// The sources and selection tables (table_format.h), then the tracking line: the line table_line_ names,
// skipping the rows of sources not in the selection.
void NTPClient::log_table_line_(const core::SelectionReport &rep) {
  const bool debug = this->table_debug_;
  while (this->table_line_ >= 0) {
    const int line = this->table_line_++;
    if (line == 0) {
      NTP_LOG_ROW(debug, "%s", core::SOURCES_HEADER);
      return;
    }
    if (line <= MAX_SELECTION) {
      if (rep.sources[line - 1].active) {
        this->log_table_row_(rep, line - 1, false, debug);
        return;
      }
      continue;
    }
    if (line == MAX_SELECTION + 1) {
      NTP_LOG_ROW(debug, "%s", core::SELECT_HEADER);
      return;
    }
    if (line <= 2 * MAX_SELECTION + 1) {
      if (rep.sources[line - MAX_SELECTION - 2].active) {
        this->log_table_row_(rep, line - MAX_SELECTION - 2, true, debug);
        return;
      }
      continue;
    }
    this->table_line_ = -1;
    this->log_tracking_(false);
  }
}

void NTPClient::log_table_row_(const core::SelectionReport &rep, int i, bool select, bool debug) const {
  char name[core::IpAddress::TEXT_MAX + 72];
  char row[192];
  this->source_name_(i, name, sizeof(name));
  if (select) {
    core::SelectRow r;
    r.name = name;
    this->select_row_(rep, i, &r);
    core::format_select_row(row, sizeof(row), r);
  } else {
    core::SourcesRow r;
    r.name = name;
    this->sources_row_(rep, i, &r);
    core::format_sources_row(row, sizeof(row), r);
  }
  NTP_LOG_ROW(debug, "%s", row);
}

#undef NTP_LOG_ROW

// The tracking line: at DEBUG from update(), at VERBOSE after every selection.
void NTPClient::log_tracking_(bool debug) const {
  if (!debug && ESPHOME_LOG_LEVEL < ESPHOME_LOG_LEVEL_VERBOSE)
    return;  // not formatted for nothing
  const int64_t raw = raw_now_us();
  const core::ClientStatus st = this->core_->status(raw);
  const int sel = st.selected_refclock >= 0 ? core::MAX_SOURCES + st.selected_refclock : st.selected;
  const bool synchronised =
      (st.state == core::SyncState::SYNC_STATE_SYNCED || st.state == core::SyncState::SYNC_STATE_HOLDOVER) && sel >= 0;
  char name[core::IpAddress::TEXT_MAX + 72] = "";
  core::TrackingLine t;
  // The tables' signs (as ntp_info's): this clock minus the source; the frequency the oscillator's error.
  t.frequency_ppm = -st.freq_ppm;
  if (st.updates > 0) {
    t.system_time_us = -this->core_->model().pending_slew_us(raw);
    t.last_offset_us = -st.offset_us;
    t.rms_offset_us = st.rms_offset_us;
    t.residual_freq_ppm = -st.residual_freq_ppm;
    t.skew_ppm = st.skew_ppm;
    t.update_interval_s = double(st.update_interval_us) * 1e-6;
  }
  if (synchronised) {
    source_name_(sel, name, sizeof(name), false);
    t.reference_id = this->selected_refid_(st);
    t.stratum = st.stratum;
    t.root_delay_us = st.root_delay_us;
    t.root_dispersion_us = st.root_dispersion_us;
    t.leap = st.leap == core::LEAP_INSERT ? "Insert second" : st.leap == core::LEAP_DELETE ? "Delete second" : "Normal";
  }
  t.name = name;
  char line[384];
  core::format_tracking(line, sizeof(line), t);
  if (debug) {
    ESP_LOGD(TAG, "%s", line);
  } else {
    ESP_LOGV(TAG, "%s", line);
  }
}
#endif  // NTP_LOG_TABLES

}  // namespace esphome::ntp

#endif

// The log's tables (table_format.h): the number formats, state characters, rows and the tracking line.
#include <cmath>
#include <cstring>
#include <string>

#include "../../components/ntp/table_format.h"
#include "mini_test.h"

using namespace esphome::ntp::core;

namespace {

std::string interval(double s) {
  char b[16];
  format_interval(b, sizeof(b), s);
  return b;
}
std::string duration(double us) {
  char b[16];
  format_duration(b, sizeof(b), us);
  return b;
}
std::string offset(double us) {
  char b[16];
  format_offset(b, sizeof(b), us);
  return b;
}

}  // namespace

TEST_CASE("table format: intervals (LastRx and Last)") {
  CHECK(interval(0) == "   0");
  CHECK(interval(23.7) == "  23");
  CHECK(interval(1199) == "1199");
  CHECK(interval(1200) == " 20m");
  CHECK(interval(36000) == " 10h");
  CHECK(interval(345600) == "  4d");
  CHECK(interval(1000.0 * 86400) == "  2y");
  CHECK(interval(-1) == "   -");
  CHECK(interval(NAN) == "   -");
}

TEST_CASE("table format: durations (the error)") {
  CHECK(duration(0) == "   0ns");
  CHECK(duration(0.5) == " 500ns");
  CHECK(duration(-1234) == "1234us");
  CHECK(duration(12345) == "  12ms");
  CHECK(duration(12.5e6) == " 12.5s");
  CHECK(duration(2000e6) == " 2000s");
}

TEST_CASE("table format: offsets, never -0") {
  CHECK(offset(12) == "  +12us");
  CHECK(offset(-12) == "  -12us");
  CHECK(offset(-0.0001) == "   +0ns");
  CHECK(offset(-0.0) == "   +0ns");
  CHECK(offset(0) == "   +0ns");
  CHECK(offset(-0.0004) == "   +0ns");  // -0.4 ns
  CHECK(offset(415.123e6) == "+415.1s");
  CHECK(offset(-415.123e6) == "-415.1s");
  CHECK(offset(-3.2e6) == "-3200ms");
  CHECK(offset(NAN) == "   +0ns");
}

TEST_CASE("table format: state characters from the selection report") {
  SourceReport sr;
  sr.active = true;
  sr.status = SourceStatus::SOURCE_STATUS_BAD_STATS;
  CHECK(select_state_char(sr, SelectionOutcome::SELECTION_OUTCOME_NO_CANDIDATES) == 'M');
  CHECK(sources_state_char('M') == '?');
  sr.status = SourceStatus::SOURCE_STATUS_UNREACHABLE;
  CHECK(select_state_char(sr, SelectionOutcome::SELECTION_OUTCOME_SELECTED) == 'S');
  sr.status = SourceStatus::SOURCE_STATUS_JITTERY;
  CHECK(select_state_char(sr, SelectionOutcome::SELECTION_OUTCOME_SELECTED) == '~');
  CHECK(sources_state_char('~') == '~');
  sr.status = SourceStatus::SOURCE_STATUS_OK;
  sr.state = SelectState::SELECT_STATE_CANDIDATE;
  CHECK(select_state_char(sr, SelectionOutcome::SELECTION_OUTCOME_SELECTED) == '+');
  CHECK(select_state_char(sr, SelectionOutcome::SELECTION_OUTCOME_TOO_FEW_SOURCES) == 'W');
  CHECK(select_state_char(sr, SelectionOutcome::SELECTION_OUTCOME_WAITS_UPDATE) == 'U');
  CHECK(sources_state_char('W') == '-');
  sr.state = SelectState::SELECT_STATE_FALSETICKER;
  CHECK(select_state_char(sr, SelectionOutcome::SELECTION_OUTCOME_NO_MAJORITY) == 'x');
  sr.state = SelectState::SELECT_STATE_SELECTED;
  CHECK(select_state_char(sr, SelectionOutcome::SELECTION_OUTCOME_SELECTED) == '*');
  sr.options = SELECT_OPTION_NOSELECT;
  CHECK(select_state_char(sr, SelectionOutcome::SELECTION_OUTCOME_SELECTED) == 'N');
}

TEST_CASE("table format: sources and selection rows") {
  char buf[160];
  SourcesRow r;
  r.state = '*';
  r.name = "192.0.2.1 (ha.local)";
  r.stratum = 2;
  r.poll = 6;
  r.reach = 0377;
  r.last_rx_s = 23;
  r.offset_us = 12;
  r.measured_us = 15;
  r.error_us = 1234;
  format_sources_row(buf, sizeof(buf), r);
  CHECK(std::string(buf) == "^* 192.0.2.1 (ha.local)          2   6   377    23    +12us[  +15us] +/- 1234us");
  // Never answered: no sample, an empty reach register.
  SourcesRow n;
  n.name = "10.0.0.9";
  n.poll = 6;
  format_sources_row(buf, sizeof(buf), n);
  CHECK(std::string(buf) == "^? 10.0.0.9                      0   6     0     -     +0ns[   +0ns] +/-    0ns");

  SelectRow s;
  s.state = '*';
  s.name = "192.0.2.1 (ha.local)";
  s.conf_options = SELECT_OPTION_PREFER;
  s.eff_options = SELECT_OPTION_PREFER | SELECT_OPTION_TRUST | SELECT_OPTION_REQUIRE;
  s.last_s = 23;
  s.score = 1.0;
  s.lo_us = -1234;
  s.hi_us = 1258;
  s.leap = 'N';
  format_select_row(buf, sizeof(buf), s);
  CHECK(std::string(buf) == "* 192.0.2.1 (ha.local)      N -P--- -PTR-   23   1.0 -1234us +1258us  N");
}

TEST_CASE("table format: tracking on one line") {
  char buf[512];
  TrackingLine t;
  t.reference_id = 0xC0000201;
  t.name = "ha.local";
  t.stratum = 3;
  t.system_time_us = 1.234;
  t.last_offset_us = -0.0001;  // rounds to zero: never "-0.000000000"
  t.rms_offset_us = 10;
  t.frequency_ppm = -12.345;
  t.residual_freq_ppm = -0.0001;
  t.skew_ppm = 0.05;
  t.root_delay_us = 1234.567;
  t.root_dispersion_us = 123.456;
  t.update_interval_s = 64.2;
  t.leap = "Normal";
  format_tracking(buf, sizeof(buf), t);
  CHECK(std::string(buf) ==
        "Reference ID C0000201 (ha.local), Stratum 3, System time 0.000001234 seconds fast of NTP time, Last offset "
        "+0.000000000 seconds, RMS offset 0.000010000 seconds, Frequency 12.345 ppm slow, Residual freq +0.000 ppm, "
        "Skew 0.050 ppm, Root delay 0.001234567 seconds, Root dispersion 0.000123456 seconds, Update interval 64.2 "
        "seconds, Leap status Normal");
}

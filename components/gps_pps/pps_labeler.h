// Pairs PPS edges with the NMEA time that names them, and decides which edges are trusted. Plain C++17,
// deterministic, no allocation. Both inputs are stamped on the raw clock: NMEA times when parsed, with the
// earliest they can have come in.
// A time that may have come in while another edge's window was still open names nothing (LATE). Once named, the
// count runs on by itself; relabel_after agreeing mismatches in a row relabel it. An edge is trusted with a
// confirmed label, a fix, fresh NMEA and no dispute.
#pragma once

#include <cstdint>

namespace esphome::gps_pps::core {

// A time as parsed from one NMEA sentence. Fields not in the sentence: leave the *_valid flags false.
struct NmeaTime {
  bool time_valid{false};
  bool date_valid{false};
  bool fix{false};  // RMC status A / GGA quality > 0
  uint16_t year{0};
  uint8_t month{0}, day{0};
  uint8_t hour{0}, minute{0}, second{0};
  uint8_t centisecond{0};  // must be 0: a time between edges (5 Hz output) names no edge
  int16_t satellites{-1};  // -1: not known (sentence without it)
};

// Days since 1970-01-01 of a proleptic Gregorian date (Howard Hinnant's days_from_civil).
int64_t days_from_civil(int64_t y, unsigned m, unsigned d);
// Unix seconds of an NmeaTime (needs time_valid and date_valid). Second 60 (a leap second) maps onto the
// following 00 second.
int64_t nmea_to_unix(const NmeaTime &t);

enum class NmeaOrder : uint8_t {
  NMEA_ORDER_AFTER_PULSE,   // the NMEA time names the edge before it (u-blox, MediaTek, most modules)
  NMEA_ORDER_BEFORE_PULSE,  // the NMEA time names the edge after it
};

struct LabelerConfig {
  NmeaOrder order{NmeaOrder::NMEA_ORDER_AFTER_PULSE};
  int64_t nmea_window_us{950000};      // how far an NMEA time may be from the edge it names
  double tolerance_us_per_s{500.0};    // accepted edge: n s +- n * this (500 ppm)
  int max_gap_s{60};                   // a longer gap restarts the count
  int64_t min_unix_s{0};               // times before this are week-rollover bugs (the glue: the build time)
  int min_satellites{4};               // 0: don't check
  int confirm{2};                      // agreeing NMEA times before a label is trusted
  int relabel_after{3};                // consistent mismatches in a row before relabelling
  int fix_lost_after{2};               // NMEA times without a fix in a row before edges are distrusted
  int64_t nmea_timeout_us{600000000};  // count on PPS alone for this long without valid NMEA
};

enum class PulseStatus : uint8_t {
  PULSE_STATUS_ACCEPTED,  // a whole number of seconds after the previous edge
  PULSE_STATUS_FIRST,     // the first edge, or a restart (labels are gone)
  PULSE_STATUS_GLITCH,    // not 1 s (or n s) after the previous edge: dropped
};

struct PulseResult {
  PulseStatus status{PulseStatus::PULSE_STATUS_GLITCH};
  bool labelled{false};          // utc_s is set (maybe not trusted yet)
  bool trusted{false};           // usable as a reference sample
  int64_t utc_s{0};              // the UTC second this edge marks
  uint32_t missed{0};            // edges missed just before this one
  uint32_t label_generation{0};  // +1 on every relabel: the reference jumped by whole seconds
};

enum class NmeaStatus : uint8_t {
  NMEA_STATUS_LABEL_SET,  // first (or tentative) label for the edge
  NMEA_STATUS_AGREE,      // matches the running count
  NMEA_STATUS_MISMATCH,   // disagrees (not acted on yet)
  NMEA_STATUS_RELABEL,    // relabel_after consistent mismatches: the count was moved
  NMEA_STATUS_PENDING,    // BEFORE_PULSE: waits for its edge
  NMEA_STATUS_DUPLICATE,  // a second sentence for an edge already named: ignored
  NMEA_STATUS_NO_PULSE,   // no edge in the window: names nothing
  // Parsed too late to tell which edge it names (AFTER_PULSE: it may have come before the latest; BEFORE_PULSE: the
  // edge it announces may have been drained already).
  NMEA_STATUS_LATE,
  NMEA_STATUS_FRACTION,  // not on a whole second: ignored
  NMEA_STATUS_NO_FIX,    // no fix, too few satellites
  NMEA_STATUS_BAD_DATE,  // no date, or before min_unix_s
};
const char *nmea_status_str(NmeaStatus s);

class Labeler {
 public:
  void init(const LabelerConfig &cfg);
  PulseResult on_pulse(int64_t raw);
  // raw: when the sentence was parsed; earliest_raw: the earliest it can have come in (<= raw).
  NmeaStatus on_nmea(int64_t raw, const NmeaTime &t, int64_t earliest_raw);
  NmeaStatus on_nmea(int64_t raw, const NmeaTime &t) { return this->on_nmea(raw, t, raw); }  // stamped on arrival

  // Whether an edge at raw would be trusted (fix, NMEA fresh, label confirmed, no dispute).
  bool trusted(int64_t raw) const;
  bool fix_ok() const { return this->have_good_nmea_ && this->no_fix_streak_ < this->cfg_.fix_lost_after; }
  bool nmea_fresh(int64_t raw) const {
    return this->have_good_nmea_ && raw - this->last_good_nmea_raw_ <= this->cfg_.nmea_timeout_us;
  }
  bool has_fix(int64_t raw) const { return this->fix_ok() && this->nmea_fresh(raw); }
  bool labelled() const { return this->label_valid_; }
  bool confirmed() const { return this->label_valid_ && this->confirmations_ >= this->cfg_.confirm; }
  // NMEA disagrees with the confirmed count (the first mismatch of a possible relabel, e.g. at a leap second).
  bool disputed() const { return this->label_valid_ && this->mismatch_streak_ > 0; }
  int64_t last_pulse_raw() const { return this->last_pulse_raw_; }
  int satellites() const { return this->satellites_; }
  const LabelerConfig &config() const { return this->cfg_; }

  uint32_t glitches() const { return this->glitches_; }
  uint32_t missed() const { return this->missed_; }
  uint32_t restarts() const { return this->restarts_; }
  uint32_t relabels() const { return this->relabels_; }
  uint32_t label_generation() const { return this->label_generation_; }
  // NMEA times in a row that came too late to name an edge (LATE); 0 after one that came in time.
  uint32_t late_streak() const { return this->late_streak_; }

 private:
  void restart_(int64_t raw);
  // on_pulse: where the edge at raw stands to the previous accepted one. *missed: the edges missed before it.
  PulseStatus advance_(int64_t raw, uint32_t *missed);
  NmeaStatus apply_label_(int64_t utc_s);
  // on_nmea: whether t can name an edge. True: *utc_s is its second. False: *refusal says why not.
  bool check_time_(const NmeaTime &t, NmeaStatus *refusal, int64_t *utc_s);
  // BEFORE_PULSE: the time waits for the edge it names.
  NmeaStatus hold_for_edge_(int64_t raw, int64_t earliest_raw, int64_t utc_s);
  // AFTER_PULSE: the time names the edge before it.
  NmeaStatus pair_with_edge_(int64_t raw, int64_t earliest_raw, int64_t utc_s);

  LabelerConfig cfg_{};
  bool have_pulse_{false};
  int64_t last_pulse_raw_{0};
  uint32_t pulse_index_{0};  // +n per accepted edge (identifies "this edge" for DUPLICATE)
  int glitch_streak_{0};

  bool label_valid_{false};
  int64_t label_s_{0};    // UTC second of the last accepted edge
  int confirmations_{0};  // NMEA times that agreed with the label, up to cfg_.confirm
  int mismatch_streak_{0};
  int64_t disputed_label_s_{0};  // what the mismatching NMEA times say the last edge is
  bool paired_{false};           // the last edge has been named by an NMEA time
  uint32_t paired_index_{0};

  bool pending_{false};  // BEFORE_PULSE: an NMEA time waiting for its edge
  int64_t pending_utc_s_{0};
  int64_t pending_raw_{0};

  bool have_good_nmea_{false};
  int64_t last_good_nmea_raw_{0};
  int no_fix_streak_{0};
  int satellites_{-1};

  uint32_t glitches_{0}, missed_{0}, restarts_{0}, relabels_{0};
  uint32_t label_generation_{0};
  uint32_t late_streak_{0};  // LATE times in a row
};

}  // namespace esphome::gps_pps::core

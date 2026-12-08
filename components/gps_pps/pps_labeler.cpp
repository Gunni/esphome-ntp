#include "pps_labeler.h"

namespace esphome::gps_pps::core {

int64_t days_from_civil(int64_t y, unsigned m, unsigned d) {
  y -= m <= 2 ? 1 : 0;
  const int64_t era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = unsigned(y - era * 400);
  const unsigned doy = (153 * (m + (m > 2 ? unsigned(-3) : 9)) + 2) / 5 + d - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + int64_t(doe) - 719468;
}

int64_t nmea_to_unix(const NmeaTime &t) {
  // Second 60 becomes 60 s after the minute: the same value as the next 00 (POSIX time has no leap seconds).
  return days_from_civil(t.year, t.month, t.day) * 86400 + int64_t(t.hour) * 3600 + int64_t(t.minute) * 60 +
         int64_t(t.second);
}

const char *nmea_status_str(NmeaStatus s) {
  switch (s) {
    case NmeaStatus::NMEA_STATUS_LABEL_SET:
      return "label set";
    case NmeaStatus::NMEA_STATUS_AGREE:
      return "agrees";
    case NmeaStatus::NMEA_STATUS_MISMATCH:
      return "mismatch";
    case NmeaStatus::NMEA_STATUS_RELABEL:
      return "relabelled";
    case NmeaStatus::NMEA_STATUS_PENDING:
      return "pending";
    case NmeaStatus::NMEA_STATUS_DUPLICATE:
      return "duplicate";
    case NmeaStatus::NMEA_STATUS_NO_PULSE:
      return "no pulse";
    case NmeaStatus::NMEA_STATUS_LATE:
      return "too late to pair";
    case NmeaStatus::NMEA_STATUS_FRACTION:
      return "not on a second";
    case NmeaStatus::NMEA_STATUS_NO_FIX:
      return "no fix";
    case NmeaStatus::NMEA_STATUS_BAD_DATE:
      return "bad date";
  }
  return "?";
}

void Labeler::init(const LabelerConfig &cfg) {
  *this = Labeler{};
  this->cfg_ = cfg;
}

void Labeler::restart_(int64_t raw) {
  this->have_pulse_ = true;
  this->last_pulse_raw_ = raw;
  this->pulse_index_++;
  this->glitch_streak_ = 0;
  this->label_valid_ = false;
  this->confirmations_ = 0;
  this->mismatch_streak_ = 0;
  this->paired_ = false;
}

bool Labeler::trusted(int64_t raw) const {
  return this->confirmed() && this->mismatch_streak_ == 0 && this->fix_ok() && this->nmea_fresh(raw);
}

inline PulseStatus Labeler::advance_(int64_t raw, uint32_t *missed) {
  if (!this->have_pulse_) {
    this->restart_(raw);
    return PulseStatus::PULSE_STATUS_FIRST;
  }
  const int64_t dt = raw - this->last_pulse_raw_;
  const int64_t n = dt > 0 ? (dt + 500000) / 1000000 : 0;
  const double err = double(dt - n * 1000000);
  const bool whole = n >= 1 && (err < 0 ? -err : err) <= this->cfg_.tolerance_us_per_s * double(n);
  if (!whole) {
    this->glitches_++;
    if (++this->glitch_streak_ < 3)
      return PulseStatus::PULSE_STATUS_GLITCH;
    // Three in a row: the reference edge was the odd one (or the module jumped). Start over from this one.
    this->restarts_++;
    this->restart_(raw);
    return PulseStatus::PULSE_STATUS_FIRST;
  }
  if (n > this->cfg_.max_gap_s) {
    this->restarts_++;
    this->restart_(raw);
    return PulseStatus::PULSE_STATUS_FIRST;
  }
  this->glitch_streak_ = 0;
  this->last_pulse_raw_ = raw;
  this->pulse_index_ += uint32_t(n);
  this->missed_ += uint32_t(n - 1);
  *missed = uint32_t(n - 1);
  if (this->label_valid_)
    this->label_s_ += n;
  if (this->mismatch_streak_ > 0)
    this->disputed_label_s_ += n;
  return PulseStatus::PULSE_STATUS_ACCEPTED;
}

PulseResult Labeler::on_pulse(int64_t raw) {
  PulseResult r;
  r.status = this->advance_(raw, &r.missed);
  if (r.status == PulseStatus::PULSE_STATUS_GLITCH) {
    r.labelled = this->label_valid_;
    r.label_generation = this->label_generation_;
    return r;
  }

  if (this->cfg_.order == NmeaOrder::NMEA_ORDER_BEFORE_PULSE && this->pending_) {
    this->pending_ = false;
    int64_t age = raw - this->pending_raw_;
    if (age >= 0 && age <= this->cfg_.nmea_window_us) {
      this->paired_ = true;
      this->paired_index_ = this->pulse_index_;
      this->apply_label_(this->pending_utc_s_);
    }
  }

  r.labelled = this->label_valid_;
  r.utc_s = this->label_s_;
  r.trusted = this->trusted(raw);
  r.label_generation = this->label_generation_;
  return r;
}

NmeaStatus Labeler::apply_label_(int64_t utc_s) {
  if (!this->label_valid_) {
    this->label_valid_ = true;
    this->label_s_ = utc_s;
    this->confirmations_ = 1;
    this->mismatch_streak_ = 0;
    return NmeaStatus::NMEA_STATUS_LABEL_SET;
  }
  if (utc_s == this->label_s_) {
    this->mismatch_streak_ = 0;
    if (this->confirmations_ < this->cfg_.confirm)
      this->confirmations_++;
    return NmeaStatus::NMEA_STATUS_AGREE;
  }
  if (this->confirmations_ < this->cfg_.confirm) {
    this->label_s_ = utc_s;
    this->confirmations_ = 1;
    this->mismatch_streak_ = 0;
    return NmeaStatus::NMEA_STATUS_LABEL_SET;
  }
  if (this->mismatch_streak_ == 0 || utc_s != this->disputed_label_s_) {
    this->disputed_label_s_ = utc_s;
    this->mismatch_streak_ = 1;
  } else {
    this->mismatch_streak_++;
  }
  if (this->mismatch_streak_ >= this->cfg_.relabel_after) {
    this->label_s_ = utc_s;
    this->mismatch_streak_ = 0;
    this->relabels_++;
    this->label_generation_++;
    return NmeaStatus::NMEA_STATUS_RELABEL;
  }
  return NmeaStatus::NMEA_STATUS_MISMATCH;
}

namespace {
bool fields_in_range(const NmeaTime &t) {
  return t.date_valid && t.month >= 1 && t.month <= 12 && t.day >= 1 && t.day <= 31 && t.hour <= 23 && t.minute <= 59 &&
         t.second <= 60;
}
}  // namespace

inline bool Labeler::check_time_(const NmeaTime &t, NmeaStatus *refusal, int64_t *utc_s) {
  if (!t.time_valid) {
    *refusal = NmeaStatus::NMEA_STATUS_NO_FIX;
    return false;
  }
  if (t.satellites >= 0)
    this->satellites_ = t.satellites;
  if (t.centisecond != 0) {
    *refusal = NmeaStatus::NMEA_STATUS_FRACTION;
    return false;
  }
  if (!t.fix || (this->cfg_.min_satellites > 0 && t.satellites >= 0 && t.satellites < this->cfg_.min_satellites)) {
    this->no_fix_streak_++;
    *refusal = NmeaStatus::NMEA_STATUS_NO_FIX;
    return false;
  }
  const bool dated = fields_in_range(t);
  if (dated)
    *utc_s = nmea_to_unix(t);
  if (!dated || *utc_s < this->cfg_.min_unix_s) {
    this->no_fix_streak_++;
    *refusal = NmeaStatus::NMEA_STATUS_BAD_DATE;
    return false;
  }
  return true;
}

inline NmeaStatus Labeler::hold_for_edge_(int64_t raw, int64_t earliest_raw, int64_t utc_s) {
  // The edge it announces may already have been drained (the loop was held up past it): held for the edge after,
  // it would name that one, a second off.
  if (this->have_pulse_ && earliest_raw < this->last_pulse_raw_) {
    this->late_streak_++;
    return NmeaStatus::NMEA_STATUS_LATE;
  }
  this->late_streak_ = 0;
  if (this->pending_ && raw - this->pending_raw_ <= this->cfg_.nmea_window_us)
    return NmeaStatus::NMEA_STATUS_DUPLICATE;
  this->pending_ = true;
  this->pending_utc_s_ = utc_s;
  this->pending_raw_ = raw;
  return NmeaStatus::NMEA_STATUS_PENDING;
}

inline NmeaStatus Labeler::pair_with_edge_(int64_t raw, int64_t earliest_raw, int64_t utc_s) {
  const int64_t since = raw - this->last_pulse_raw_;
  if (!this->have_pulse_ || since < 0 || since > this->cfg_.nmea_window_us)
    return NmeaStatus::NMEA_STATUS_NO_PULSE;
  // The edge before is 1 s (or more) earlier: a sentence that may have come in before its window ended may be its.
  if (earliest_raw < this->last_pulse_raw_ - 1000000 + this->cfg_.nmea_window_us) {
    this->late_streak_++;
    return NmeaStatus::NMEA_STATUS_LATE;
  }
  this->late_streak_ = 0;
  if (this->paired_ && this->paired_index_ == this->pulse_index_)
    return NmeaStatus::NMEA_STATUS_DUPLICATE;
  this->paired_ = true;
  this->paired_index_ = this->pulse_index_;
  return this->apply_label_(utc_s);
}

NmeaStatus Labeler::on_nmea(int64_t raw, const NmeaTime &t, int64_t earliest_raw) {
  NmeaStatus refusal = NmeaStatus::NMEA_STATUS_NO_FIX;
  int64_t utc_s = 0;
  if (!this->check_time_(t, &refusal, &utc_s))
    return refusal;
  this->no_fix_streak_ = 0;
  this->have_good_nmea_ = true;
  this->last_good_nmea_raw_ = raw;
  if (this->cfg_.order == NmeaOrder::NMEA_ORDER_BEFORE_PULSE)
    return this->hold_for_edge_(raw, earliest_raw, utc_s);
  return this->pair_with_edge_(raw, earliest_raw, utc_s);
}

}  // namespace esphome::gps_pps::core

#include "gps_pps_time.h"

#if defined(USE_ESP32)

#include <cinttypes>
#include <cmath>

#include "esphome/components/ntp/system_clock.h"
#include "esp_attr.h"
#include "esp_timer.h"
#include "esphome/core/application.h"
#include "esphome/core/helpers.h"
#include "esphome/core/log.h"

namespace esphome::gps_pps {

ESPHOME_LOG_TAG(TAG, "gps_pps");

namespace {
#ifdef USE_SENSOR
void publish(sensor::Sensor *s, double v) {
  if (s != nullptr)
    s->publish_state(float(v));
}
#endif
#ifdef USE_BINARY_SENSOR
void publish(binary_sensor::BinarySensor *s, bool v) {
  if (s != nullptr)
    s->publish_state(v);
}
#endif
#ifdef USE_TEXT_SENSOR
void publish(text_sensor::TextSensor *s, const char *v) {
  if (s != nullptr)
    s->publish_state(v);
}
#endif
}  // namespace

// Only the stamp and a release store: esp_timer_get_time() is in IRAM, the ring is in DRAM (this object).
void IRAM_ATTR GpsPpsTime::pps_isr(PpsRingProducer *ring) { ring->push(esp_timer_get_time()); }

int64_t GpsPpsTime::raw_us() const { return esp_timer_get_time(); }

void GpsPpsTime::setup() {
  const int64_t raw = this->raw_us();
  const ntp::core::UtcUs guess = ntp::system_now_us();
  // A GPS time before this firmware was built is a week-rollover bug (RFC 8633 5.2, as the ntp client's check).
  this->cfg_.labeler.min_unix_s = int64_t(App.get_build_time());
  this->pps_.init(this->cfg_, raw, guess);
  this->next_tick_raw_ = raw + 1000000;
  this->pps_pin_->setup();
  this->pps_pin_->attach_interrupt(&GpsPpsTime::pps_isr, &this->ring_.producer(), gpio::INTERRUPT_RISING_EDGE);
}

void GpsPpsTime::drain_pulses_() {
  PpsRingConsumer &ring = this->ring_.consumer();
  if (ring.empty())
    return;
  // Copied out with interrupts masked, so no 64-bit slot is read while the ISR rewrites it (it can after an
  // overrun). The PPS ISR runs on this core: ESPHome installs the GPIO ISR service from setup().
  int64_t stamps[PpsRing::N];
  uint32_t n;
  {
    ntp::IrqLock lock;
    n = ring.drain(stamps, &this->ring_overruns_);
  }
  for (uint32_t i = 0; i < n; i++) {
    const int64_t raw = stamps[i];
    core::PulseResult r = this->pps_.on_pulse(raw);
    if (r.status == core::PulseStatus::PULSE_STATUS_GLITCH) {
      ESP_LOGV(TAG, "PPS glitch at %" PRId64, raw);
    } else if (r.missed > 0) {
      ESP_LOGD(TAG, "PPS: %" PRIu32 " edge(s) missed", r.missed);
    }
  }
}

bool GpsPpsTime::read_nmea_(const gps::GPSData &d, core::NmeaTime &t) {
  if (d.is_updated(gps::GPS_FIELD_TIME) && d.is_updated(gps::GPS_FIELD_DATE)) {
    // An RMC with status A. GGA updates the time alone: without the date of the same sentence a midnight could be
    // named with yesterday's date, so it is skipped. The parser drops a sentence with a malformed field.
    t.time_valid = true;
    t.date_valid = true;
    t.fix = d.has(gps::GPS_FIELD_LOCATION) && this->get_age(gps::GPS_FIELD_LOCATION) < 1500;
    t.hour = d.hour;
    t.minute = d.minute;
    t.second = d.second;
    t.centisecond = uint8_t(d.millisecond / 10);
    t.year = d.year;
    t.month = d.month;
    t.day = d.day;
  } else if (d.updated == 0) {
    // An RMC without a fix (status V): the parser keeps none of its fields, so it updates nothing. It still counts
    // as a time without a fix, so that a lost fix distrusts the edges after fix_lost_after sentences rather than
    // after nmea_timeout. A GGA without a fix updates its satellite count and is skipped like any GGA.
    t.time_valid = true;
  } else {
    return false;
  }
  if (d.has(gps::GPS_FIELD_SATELLITES) && this->get_age(gps::GPS_FIELD_SATELLITES) < 3000)
    t.satellites = int16_t(d.satellites);
  return true;
}

void GpsPpsTime::on_update(const gps::GPSData &d) {
  const int64_t raw = this->raw_us();
  this->drain_pulses_();  // an edge that came in just before this sentence must be seen first
  core::NmeaTime t;
  if (this->read_nmea_(d, t))
    this->handle_nmea_(raw, t);
}

void GpsPpsTime::handle_nmea_(int64_t raw, const core::NmeaTime &t) {
  // The sentence came in after the gps component's last read of the UART, in the loop pass after loop_raw_[1]
  // (whichever of the two components runs first in a pass).
  core::NmeaStatus st = this->pps_.on_nmea(raw, t, this->loop_raw_[1]);
  if (st == core::NmeaStatus::NMEA_STATUS_RELABEL) {
    ESP_LOGW(TAG, "NMEA relabelled the PPS count (leap second, or the module changed its mind)");
  } else if (st == core::NmeaStatus::NMEA_STATUS_MISMATCH) {
    ESP_LOGD(TAG, "NMEA second disagrees with the PPS count");
  } else if (st == core::NmeaStatus::NMEA_STATUS_LATE) {
    ESP_LOGD(TAG, "NMEA parsed too late to tell which PPS edge it names (the loop was held up): ignored");
    // Late every second: the loop is slower than nmea_window allows, and no edge gets a label.
    const uint32_t n = this->pps_.labeler().late_streak();
    if (n >= LATE_WARN_STREAK && raw - this->late_warned_raw_ >= LATE_WARN_INTERVAL_US) {
      this->late_warned_raw_ = raw;
      ESP_LOGW(TAG,
               "NMEA came too late to name a PPS edge %" PRIu32 " times in a row: the main loop is too slow for "
               "nmea_window (%" PRId64 " ms); a smaller nmea_window widens the margin",
               n, this->cfg_.labeler.nmea_window_us / 1000);
    }
  } else {
    ESP_LOGVV(TAG, "NMEA %02u:%02u:%02u: %s", t.hour, t.minute, t.second, core::nmea_status_str(st));
  }
}

void GpsPpsTime::second_tick_(int64_t raw_now) {
  this->pps_.tick(raw_now);
  const core::PpsState s = this->pps_.state();
  if (s != this->last_state_) {
    ESP_LOGI(TAG, "State: %s -> %s", core::pps_state_str(this->last_state_), core::pps_state_str(s));
    this->last_state_ = s;
  }
  if (!this->pps_.steers_system_clock())
    return;
  const ntp::core::ModelSnapshot &m = this->pps_.model();
  if (this->set_system_time_) {
    const bool followed_step = m.generation != this->followed_generation_;
    this->followed_generation_ = m.generation;
    int64_t e = 0;
    switch (this->system_clock_.follow(m, *this, followed_step, &e)) {
      case ntp::SystemClockFollower::Result::RESULT_STEPPED:
        ESP_LOGW(TAG, "System clock was stepped by %.6f seconds", double(e) / 1e6);  // as the ntp client logs it
        break;
      case ntp::SystemClockFollower::Result::RESULT_DENIED:
        ESP_LOGW(TAG, "Can't set the system clock; the GPS time is still available");
        break;
      default:
        break;
    }
  }
  if (!this->pps_.synced())
    return;
  const bool stepped = m.generation != this->last_generation_;
  this->last_generation_ = m.generation;
  // After the system clock was stepped, so on_time_sync automations see the new time.
  if (stepped || !this->sync_announced_) {
    this->sync_announced_ = true;
    this->time_sync_callback_.call();
  }
}

void GpsPpsTime::loop() {
  this->drain_pulses_();
  const int64_t raw = this->raw_us();
  this->loop_raw_[1] = this->loop_raw_[0];
  this->loop_raw_[0] = raw;
  if (raw >= this->next_tick_raw_) {
    this->next_tick_raw_ += 1000000;
    if (this->next_tick_raw_ <= raw)
      this->next_tick_raw_ = raw + 1000000;
    this->second_tick_(raw);
  }
}

time_t GpsPpsTime::timestamp_now() {
  const ntp::core::ModelSnapshot &m = this->pps_.model();
  if (m.valid == 0)
    return ::time(nullptr);
  int64_t us = m.raw_to_utc(this->raw_us()).us;
  return time_t(us >= 0 ? us / 1000000 : (us - 999999) / 1000000);
}

// At VERBOSE every publish logs two lines and can block on the logger's UART for 60-80 ms ("took a long time").
// ESPHome components publish from update(), so this one does too.
void GpsPpsTime::update() {
  const core::PpsStatus st = this->pps_.status(this->raw_us());
#ifdef USE_SENSOR
  if (st.satellites >= 0)
    publish(this->satellites_sensor_, st.satellites);
  // The tables' sign: this clock minus GPS, positive when it was ahead (st.last_offset_us is GPS minus the model).
  if (st.trusted_pulses > 0)
    publish(this->last_offset_sensor_, -st.last_offset_us);
  if (st.fit_samples > 2)
    publish(this->jitter_sensor_, st.jitter_us);
  if (st.error_us < 1e9)
    publish(this->error_sensor_, st.error_us);
  if (st.trusted_pulses > 0)
    publish(this->frequency_sensor_, -st.freq_correction_ppm);
#endif
#ifdef USE_BINARY_SENSOR
  publish(this->fix_binary_sensor_, st.fix);
  publish(this->pps_binary_sensor_, st.pps_ok);
  publish(this->synced_binary_sensor_, st.synced);
#endif
#ifdef USE_TEXT_SENSOR
  publish(this->state_text_sensor_, core::pps_state_str(st.state));
#endif
  const double freq = -st.freq_correction_ppm;
  ESP_LOGD(TAG,
           "State %s, Last offset %+.9f seconds, Std dev %.9f seconds, Frequency %.3f ppm %s, Estimated error %.9f "
           "seconds, Satellites %d, PPS pulses %" PRIu32 ", Glitches %" PRIu32 ", Missed %" PRIu32 ", Outliers %" PRIu32
           ", Ring overruns %" PRIu32,
           core::pps_state_str(st.state), std::fabs(st.last_offset_us) < 0.0005 ? 0.0 : -st.last_offset_us / 1e6,
           st.jitter_us / 1e6, std::fabs(freq), freq > 0.0 ? LOG_STR_LITERAL("fast") : LOG_STR_LITERAL("slow"),
           st.error_us < 1e9 ? st.error_us / 1e6 : 0.0, st.satellites, st.trusted_pulses,
           this->pps_.labeler().glitches(), this->pps_.labeler().missed(), st.outliers, this->ring_overruns_);
}

void GpsPpsTime::dump_config() {
  const core::LabelerConfig &l = this->cfg_.labeler;
  ESP_LOGCONFIG(TAG,
                "GPS PPS time:\n"
                "  NMEA order: %s (window %" PRId64 " ms, timeout %" PRId64 " s)\n"
                "  Min satellites: %d\n"
                "  Capture: GPIO interrupt (precision %.1f µs)\n"
                "  Lock: jitter <= %.1f µs\n"
                "  Holdover: %" PRId64 " s, max error %.0f µs\n"
                "  Set system time: %s",
                l.order == core::NmeaOrder::NMEA_ORDER_AFTER_PULSE ? LOG_STR_LITERAL("after pulse")
                                                                   : LOG_STR_LITERAL("before pulse"),
                l.nmea_window_us / 1000, l.nmea_timeout_us / 1000000, l.min_satellites, this->cfg_.capture_precision_us,
                this->cfg_.lock_max_jitter_us, this->cfg_.holdover_us / 1000000, this->cfg_.holdover_max_error_us,
                YESNO(this->set_system_time_));
  if (this->refclock_) {
    ESP_LOGCONFIG(TAG, "  Reference clock of the ntp client (its selection decides what the node follows)");
  }
  LOG_PIN("  PPS pin: ", this->pps_pin_);
  time::RealTimeClock::dump_config();
}

}  // namespace esphome::gps_pps

#endif  // USE_ESP32

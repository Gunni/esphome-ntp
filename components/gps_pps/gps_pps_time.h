// `time: - platform: gps_pps`: the ESPHome glue around core::PpsClock. A GPIO ISR (IRAM) stamps PPS edges into a
// ring the main loop drains; NMEA RMC times come from the gps component, as a GPSListener.
#pragma once

#if defined(USE_ESP32)

#include <atomic>

#include "esphome/components/gps/gps.h"
#include "esphome/components/ntp/system_clock.h"
#include "esphome/components/time/real_time_clock.h"
#include "esphome/core/component.h"
#include "esphome/core/defines.h"
#include "esphome/core/gpio.h"
#include "pps_clock.h"
#include "pps_ring.h"

#ifdef USE_SENSOR
#include "esphome/components/sensor/sensor.h"
#endif
#ifdef USE_BINARY_SENSOR
#include "esphome/components/binary_sensor/binary_sensor.h"
#endif
#ifdef USE_TEXT_SENSOR
#include "esphome/components/text_sensor/text_sensor.h"
#endif

namespace esphome::gps_pps {

class GpsPpsTime final : public time::RealTimeClock, public gps::GPSListener, public ntp::core::RawClock {
 public:
  void set_pps_pin(InternalGPIOPin *pin) { this->pps_pin_ = pin; }
  void set_nmea_order(core::NmeaOrder order) { this->cfg_.labeler.order = order; }
  void set_nmea_window_us(int64_t us) { this->cfg_.labeler.nmea_window_us = us; }
  void set_nmea_timeout_us(int64_t us) { this->cfg_.labeler.nmea_timeout_us = us; }
  void set_min_satellites(int n) { this->cfg_.labeler.min_satellites = n; }
  void set_capture_precision_us(double us) { this->cfg_.capture_precision_us = us; }
  void set_lock_max_jitter_us(double us) { this->cfg_.lock_max_jitter_us = us; }
  void set_holdover_us(int64_t us) { this->cfg_.holdover_us = us; }
  void set_holdover_max_error_us(double us) { this->cfg_.holdover_max_error_us = us; }
  void set_set_system_time(bool b) { this->set_system_time_ = b; }
  // RFC 5905 refid (e.g. "PPS0" packed big-endian): its name in the ntp client, or what ntp_server sends.
  void set_refid(uint32_t refid) { this->refid_ = refid; }
  uint32_t refid() const { return this->refid_; }
  double capture_precision_us() const { return this->cfg_.capture_precision_us; }

#ifdef USE_SENSOR
  void set_satellites_sensor(sensor::Sensor *s) { this->satellites_sensor_ = s; }
  void set_last_offset_sensor(sensor::Sensor *s) { this->last_offset_sensor_ = s; }
  void set_jitter_sensor(sensor::Sensor *s) { this->jitter_sensor_ = s; }
  void set_error_sensor(sensor::Sensor *s) { this->error_sensor_ = s; }
  void set_frequency_sensor(sensor::Sensor *s) { this->frequency_sensor_ = s; }
#endif
#ifdef USE_BINARY_SENSOR
  void set_fix_binary_sensor(binary_sensor::BinarySensor *s) { this->fix_binary_sensor_ = s; }
  void set_pps_binary_sensor(binary_sensor::BinarySensor *s) { this->pps_binary_sensor_ = s; }
  void set_synced_binary_sensor(binary_sensor::BinarySensor *s) { this->synced_binary_sensor_ = s; }
#endif
#ifdef USE_TEXT_SENSOR
  void set_state_text_sensor(text_sensor::TextSensor *s) { this->state_text_sensor_ = s; }
#endif

  void setup() override;
  void loop() override;
  void update() override;
  void dump_config() override;
  float get_setup_priority() const override { return setup_priority::HARDWARE; }

  void on_update(const gps::GPSData &data) override;
  time_t timestamp_now() override;
  int64_t raw_us() const override;

  // The precise clock (raw <-> UTC, error bound, step generation), lock-free from any task.
  const ntp::core::PreciseClock &precise_clock() const { return this->precise_; }
  ntp::core::Refclock *refclock() { return &this->pps_; }
  void set_refclock(bool b) { this->refclock_ = b; }
  bool is_synchronized() const { return this->pps_.synced(); }
  core::PpsState state() const { return this->pps_.state(); }
  core::PpsStatus status() const { return this->pps_.status(this->raw_us()); }

 protected:
  // The GPIO interrupt: it gets the ring's producer end only.
  static void pps_isr(PpsRingProducer *ring);
  void drain_pulses_();
  void second_tick_(int64_t raw_now);
  // The NMEA time of the sentence the gps component just parsed; false when the sentence carries none to use.
  bool read_nmea_(const gps::GPSData &d, core::NmeaTime &t);
  void handle_nmea_(int64_t raw, const core::NmeaTime &t);

  PpsRing ring_{};  // GPIO ISR (producer) -> main loop (consumer)
  uint32_t ring_overruns_{0};

  InternalGPIOPin *pps_pin_{nullptr};
  core::PpsClockConfig cfg_{};
  core::PpsClock pps_{};
  core::PpsPreciseClock precise_{pps_, *this};
  bool set_system_time_{true};
  uint32_t refid_{0x50505330};  // PPS0
  bool refclock_{false};
  ntp::SystemClockFollower system_clock_;
  int64_t next_tick_raw_{0};
  // LATE NMEA times in a row before the warning, and at most one warning a minute.
  static constexpr uint32_t LATE_WARN_STREAK = 10;
  static constexpr int64_t LATE_WARN_INTERVAL_US = 60 * 1000000LL;
  int64_t late_warned_raw_{-LATE_WARN_INTERVAL_US};  // when the last was given
  // When loop() ran last and the time before: the gps component read the UART after loop_raw_[1].
  int64_t loop_raw_[2]{};
  core::PpsState last_state_{core::PpsState::PPS_STATE_NO_FIX};
  uint32_t last_generation_{0};
  uint32_t followed_generation_{0};
  bool sync_announced_{false};

#ifdef USE_SENSOR
  sensor::Sensor *satellites_sensor_{nullptr};
  sensor::Sensor *last_offset_sensor_{nullptr};
  sensor::Sensor *jitter_sensor_{nullptr};
  sensor::Sensor *error_sensor_{nullptr};
  sensor::Sensor *frequency_sensor_{nullptr};
#endif
#ifdef USE_BINARY_SENSOR
  binary_sensor::BinarySensor *fix_binary_sensor_{nullptr};
  binary_sensor::BinarySensor *pps_binary_sensor_{nullptr};
  binary_sensor::BinarySensor *synced_binary_sensor_{nullptr};
#endif
#ifdef USE_TEXT_SENSOR
  text_sensor::TextSensor *state_text_sensor_{nullptr};
#endif
};

}  // namespace esphome::gps_pps

#endif  // USE_ESP32

// `platform: ntp_info`: the NTP client's statistics as entities, published every update_interval and when the
// client's state changes. Read-only: it changes nothing in the client.
#pragma once

#if defined(USE_ESP32) || defined(USE_HOST)

#include "esphome/components/ntp/ntp_client.h"
#include "esphome/core/component.h"
#include "esphome/core/defines.h"
#include "esphome/core/helpers.h"
#include "info_core.h"

#ifdef USE_SENSOR
#include "esphome/components/sensor/sensor.h"
#endif
#ifdef USE_TEXT_SENSOR
#include "esphome/components/text_sensor/text_sensor.h"
#endif
#ifdef USE_BINARY_SENSOR
#include "esphome/components/binary_sensor/binary_sensor.h"
#endif

namespace esphome::ntp_info {

enum class SourceSensorKind : uint8_t {
  SOURCE_SENSOR_KIND_STRATUM,
  SOURCE_SENSOR_KIND_POLL,
  SOURCE_SENSOR_KIND_POLL_INTERVAL,
  SOURCE_SENSOR_KIND_REACH,
  SOURCE_SENSOR_KIND_LAST_RX,
  SOURCE_SENSOR_KIND_OFFSET,
  SOURCE_SENSOR_KIND_MEASURED_OFFSET,
  SOURCE_SENSOR_KIND_ERROR,
};
enum class SourceTextKind : uint8_t {
  SOURCE_TEXT_KIND_MODE,
  SOURCE_TEXT_KIND_STATE,
  SOURCE_TEXT_KIND_ADDRESS,
  SOURCE_TEXT_KIND_REACH,
};
enum class SourceBinaryKind : uint8_t { SOURCE_BINARY_KIND_REACHABLE, SOURCE_BINARY_KIND_SELECTED };

class NTPInfo final : public PollingComponent {
#ifdef USE_SENSOR
  SUB_SENSOR(stratum)
  SUB_SENSOR(system_time)
  SUB_SENSOR(last_offset)
  SUB_SENSOR(rms_offset)
  SUB_SENSOR(frequency)
  SUB_SENSOR(residual_frequency)
  SUB_SENSOR(skew)
  SUB_SENSOR(root_delay)
  SUB_SENSOR(root_dispersion)
  SUB_SENSOR(clock_update_interval)
  SUB_SENSOR(estimated_error)
  SUB_SENSOR(jitter)
  SUB_SENSOR(delay)
  SUB_SENSOR(poll_interval)
#endif
#ifdef USE_TEXT_SENSOR
  SUB_TEXT_SENSOR(reference_id)
  SUB_TEXT_SENSOR(reference_time)
  SUB_TEXT_SENSOR(leap_status)
  SUB_TEXT_SENSOR(state)
  SUB_TEXT_SENSOR(source)
#endif
#ifdef USE_BINARY_SENSOR
  SUB_BINARY_SENSOR(synchronized)
  SUB_BINARY_SENSOR(paused)
#endif

 public:
  explicit NTPInfo(ntp::NTPClient *ntp) : ntp_(ntp) {}

  void setup() override;
  void update() override;
  void dump_config() override;

#ifdef USE_SENSOR
  void init_source_sensors(size_t n) { this->source_sensors_.init(n); }
  void add_source_sensor(uint8_t server, SourceSensorKind kind, sensor::Sensor *s) {
    this->source_sensors_.push_back({s, server, kind});
  }
#endif
#ifdef USE_TEXT_SENSOR
  void init_source_text_sensors(size_t n) { this->source_texts_.init(n); }
  void add_source_text_sensor(uint8_t server, SourceTextKind kind, text_sensor::TextSensor *s) {
    this->source_texts_.push_back({s, server, kind});
  }
#endif
#ifdef USE_BINARY_SENSOR
  void init_source_binary_sensors(size_t n) { this->source_binaries_.init(n); }
  void add_source_binary_sensor(uint8_t server, SourceBinaryKind kind, binary_sensor::BinarySensor *s) {
    this->source_binaries_.push_back({s, server, kind});
  }
#endif

 protected:
  template<typename E, typename K> struct SourceEntity {
    E *entity;
    uint8_t server;  // the slot: the index in the client's `servers:`, DHCP servers after them
    K kind;
  };

  // state, source, synchronized, paused: on every update and whenever the client's state changes.
  void publish_status_();
#ifdef USE_SENSOR
  void publish_sensors_(const ntp::core::ClientCore &client, const core::Tracking &t, int64_t raw);
#endif
#ifdef USE_TEXT_SENSOR
  void publish_reference_texts_(const ntp::core::ClientCore &client, const core::Tracking &t, int64_t raw);
  void publish_source_texts_(const ntp::core::ClientCore &client, int64_t raw);
#endif
#ifdef USE_BINARY_SENSOR
  void publish_source_binaries_(const ntp::core::ClientCore &client, int64_t raw);
#endif
  void dump_server_entities_();
  int last_server_() const;

  ntp::NTPClient *ntp_;

#ifdef USE_SENSOR
  FixedVector<SourceEntity<sensor::Sensor, SourceSensorKind>> source_sensors_;
#endif
#ifdef USE_TEXT_SENSOR
  FixedVector<SourceEntity<text_sensor::TextSensor, SourceTextKind>> source_texts_;
#endif
#ifdef USE_BINARY_SENSOR
  FixedVector<SourceEntity<binary_sensor::BinarySensor, SourceBinaryKind>> source_binaries_;
#endif
};

}  // namespace esphome::ntp_info

#endif

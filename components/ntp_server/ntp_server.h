// `ntp_server:`: answers NTP clients (RFC 5905 server mode) from the best synchronized clock: a gps_pps (stratum 1),
// else the ntp client (its stratum + 1), else the local clock at a fixed stratum if configured, else
// unsynchronized (LI 3, stratum 16). The main loop publishes the choice once a second; the transport answers.
#pragma once

#if defined(USE_ESP32) || defined(USE_HOST)

#include <memory>

#include "esphome/core/component.h"
#include "esphome/core/defines.h"
#include "esphome/core/helpers.h"
#include "server_core.h"
#include "server_transport.h"

#ifdef USE_NTP_SERVER_GPS
#include "esphome/components/gps_pps/gps_pps_time.h"
#endif
#ifdef USE_NTP_SERVER_NTP
#include "esphome/components/ntp/ntp_client.h"
#endif
#ifdef USE_SENSOR
#include "esphome/components/sensor/sensor.h"
#endif
#ifdef USE_OTA_STATE_LISTENER
#include "esphome/components/ota/ota_backend.h"
#endif

namespace esphome::ntp_server {

class SystemClock final : public ntp::core::PreciseClock {
 public:
  int64_t raw_now_us() const override;
  int64_t raw_to_utc_us(int64_t raw) const override;
  int64_t utc_to_raw_us(int64_t utc) const override;
  uint32_t error_us(int64_t) const override { return 0; }
  uint32_t generation() const override;
  bool valid() const override { return true; }
};

class SystemRandom final : public ntp::core::RandomSource {
 public:
  // random_bytes() is thread safe, and this runs on the tcpip thread. A failure returns a value that does not pick the
  // request.
  uint32_t next_u32() override {
    uint32_t v;
    return random_bytes(reinterpret_cast<uint8_t *>(&v), sizeof(v)) ? v : 1;
  }
};

class NTPServer final : public Component
#ifdef USE_OTA_STATE_LISTENER
    ,
                        public ota::OTAGlobalStateListener
#endif
{
#ifdef USE_SENSOR
  SUB_SENSOR(requests)
  SUB_SENSOR(clients)
  SUB_SENSOR(stratum)
#endif

 public:
  NTPServer() = default;
#ifdef USE_NTP_SERVER_NTP
  explicit NTPServer(ntp::NTPClient *ntp) : ntp_(ntp) {}
#endif
#ifdef USE_NTP_SERVER_GPS
  void set_gps(gps_pps::GpsPpsTime *gps) { this->gps_ = gps; }
#endif
  void set_local_stratum(int s) { this->local_stratum_ = s; }
  void set_port(uint16_t port) { this->port_ = port; }
  void set_answer_when_unsynchronized(bool b) { this->cfg_.answer_when_unsynchronized = b; }
  void set_rate_limit(uint32_t interval_ms, int burst) {
    this->cfg_.rate_interval_us = int64_t(interval_ms) * 1000;
    this->cfg_.rate_burst = burst;
  }
  void set_max_clients(int n) { this->cfg_.max_clients = n; }

  void setup() override;
  void loop() override;
  void dump_config() override;
  // After the time sources (ntp client: AFTER_WIFI) so their clocks exist.
  float get_setup_priority() const override { return setup_priority::AFTER_CONNECTION; }

  const core::Responder &responder() const { return this->responder_; }

#ifdef USE_OTA_STATE_LISTENER
  // Silent while an OTA runs (a reboot follows); answering again after an error or abort.
  void on_ota_global_state(ota::OTAState state, float progress, uint8_t error, ota::OTAComponent *comp) override;
  bool paused() const { return this->transport_ != nullptr && this->transport_->paused(); }
#endif

 protected:
  core::SourceInfo pick_source_(int64_t raw) const;
  // Notes whether the system clock has been set, for the local clock (`local_stratum`).
  void check_clock_set_();
  void publish_stats_(int64_t raw);

#ifdef USE_NTP_SERVER_GPS
  gps_pps::GpsPpsTime *gps_{nullptr};
#endif
#ifdef USE_NTP_SERVER_NTP
  ntp::NTPClient *ntp_{nullptr};
#endif
  int local_stratum_{0};             // 0: no local clock
  core::ClockSetLatch clock_set_{};  // the local clock is served once this is set
  uint16_t port_{123};
  core::ServerConfig cfg_{};
  core::Responder responder_{};
  SystemClock system_clock_{};
  SystemRandom random_{};
  std::unique_ptr<ServerTransport> transport_;
  bool open_{false};
  int64_t next_info_raw_{0};
  int64_t next_stats_raw_{0};
  uint8_t last_clock_{255};
  core::RatePerSecond request_rate_{};
};

}  // namespace esphome::ntp_server

#endif

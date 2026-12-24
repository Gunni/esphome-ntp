#include "ntp_server.h"

#if defined(USE_ESP32) || defined(USE_HOST)

#include <cinttypes>

#include "esphome/components/ntp/build_time.h"
#include "esphome/components/ntp/system_clock.h"
#include "esphome/components/ntp/transport.h"
#include "esphome/core/application.h"
#include "esphome/core/log.h"

namespace esphome::ntp_server {

ESPHOME_LOG_TAG(TAG, "ntp_server");

int64_t SystemClock::raw_now_us() const { return ntp::raw_now_us(); }
int64_t SystemClock::raw_to_utc_us(int64_t raw) const {
  const int64_t r = ntp::raw_now_us();
  return ntp::system_now_us().us + (raw - r);
}
int64_t SystemClock::utc_to_raw_us(int64_t utc) const {
  const int64_t r = ntp::raw_now_us();
  return r + (utc - ntp::system_now_us().us);
}

uint32_t SystemClock::generation() const { return ntp::system_step_count(); }

namespace {
#ifdef USE_NTP_SERVER_NTP
uint32_t sat_u32(double v) { return v <= 0 ? 0 : v >= 4294967295.0 ? 0xFFFFFFFFu : uint32_t(v); }
#endif
}  // namespace

void NTPServer::setup() {
  ntp::assert_main_loop();
  const ntp::core::PreciseClock *c1 = nullptr, *c2 = nullptr, *c3 = nullptr;
#ifdef USE_NTP_SERVER_GPS
  if (this->gps_ != nullptr)
    c1 = &this->gps_->precise_clock();
#endif
#ifdef USE_NTP_SERVER_NTP
  if (this->ntp_ != nullptr) {
    c2 = this->ntp_->precise_clock();
    this->ntp_->set_served(true);  // its loop detection is only needed, and only on, when it is served
  }
#endif
  if (this->local_stratum_ > 0)
    c3 = &this->system_clock_;
  // The clock counts as set once it reads at or after the build time, as the ntp client and gps_pps judge a time.
  this->clock_set_.set_min_utc_us(ntp::firmware_build_time_unix_s() * 1000000);
  this->check_clock_set_();
  this->responder_.init(this->cfg_, &this->random_, c1, c2, c3);
  this->responder_.publish(this->pick_source_(ntp::raw_now_us()));
  this->transport_.reset(make_server_transport());
  this->open_ = this->transport_->open(this->port_, &this->responder_);
  if (!this->open_) {
    ESP_LOGE(TAG, "Could not bind UDP port %u", this->port_);
    this->mark_failed(LOG_STR("UDP bind failed"));
  }
#ifdef USE_OTA_STATE_LISTENER
  ota::get_global_ota_callback()->add_global_state_listener(this);
#endif
}

#ifdef USE_OTA_STATE_LISTENER
// The OTA writes the flash, which stalls the receive context (late stamps), and ends in a reboot: silence rather
// than wrong time.
void NTPServer::on_ota_global_state(ota::OTAState state, float /*progress*/, uint8_t /*error*/,
                                    ota::OTAComponent * /*comp*/) {
  ntp::assert_main_loop();
  if (state == ota::OTA_STARTED) {
    ESP_LOGD(TAG, "OTA started: not answering");
    this->transport_->set_paused(true);
  } else if (state == ota::OTA_ERROR || state == ota::OTA_ABORT) {
    ESP_LOGD(TAG, "OTA failed: answering again");
    this->transport_->set_paused(false);
  }
  // OTA_COMPLETED: still silent; the reboot follows.
}
#endif

void NTPServer::check_clock_set_() {
  if (this->local_stratum_ > 0 && !this->clock_set_.is_set())
    this->clock_set_.update(ntp::system_now_us().us);
}

core::SourceInfo NTPServer::pick_source_(int64_t raw) const {
  core::SourceInfo i;
  i.precision = core::RAW_CLOCK_PRECISION;  // the ntp client's model and the local clock; gps_pps has a different one
#ifdef USE_NTP_SERVER_GPS
  if (this->gps_ != nullptr && this->gps_->is_synchronized()) {
    i.clock = 1;
    i.stratum = 1;
    i.leap = ntp::core::LEAP_NONE;  // NMEA carries no leap warning (v1)
    i.precision = core::precision_from_us(this->gps_->capture_precision_us());
    i.reference_id = this->gps_->refid();
    i.reference_raw = this->gps_->status().last_pulse_raw;
    return i;
  }
#endif
#ifdef USE_NTP_SERVER_NTP
  if (this->ntp_ != nullptr && this->ntp_->is_synchronized() && this->ntp_->precise_clock() != nullptr) {
    ntp::core::ClientStatus st = this->ntp_->status();
    if (st.stratum < ntp::core::STRATUM_UNSYNCHRONIZED) {
      i.clock = 2;
      i.stratum = st.stratum;
      // The upstream's leap warning, once armed (last day of June or December) until the client has applied it.
      i.leap = st.leap_armed ? st.leap : ntp::core::LEAP_NONE;
      // RFC 5905 7.3: for stratum >= 2 the refid is the upstream's IPv4 address, or the first 4 bytes of the
      // MD5 of its IPv6 address; at stratum 1 (the client follows a reference clock) that clock's name.
      i.reference_id = this->ntp_->reference_id();
      // RFC 5905 11.2.3: the totals to the primary source (the upstream's plus this hop), from the client.
      i.root_delay_us = sat_u32(st.root_delay_us);
      i.root_dispersion_us = sat_u32(st.root_dispersion_us);
      i.clock_error_in_dispersion = false;
      i.reference_raw = this->ntp_->last_update_raw();
      return i;
    }
  }
#endif
  // Not before a time source has set the system clock: after a boot without an RTC it says 1970.
  if (this->local_stratum_ > 0 && this->clock_set_.is_set()) {
    i.clock = 3;
    i.stratum = uint8_t(this->local_stratum_);
    i.leap = ntp::core::LEAP_NONE;
    i.reference_id = ntp::core::make_refid('L', 'O', 'C', 'L');
    i.reference_raw = raw;
    return i;
  }
  return i;  // unsynchronized
}

void NTPServer::loop() {
  ntp::assert_main_loop();
  if (!this->open_)
    return;
  this->transport_->poll();
  const int64_t raw = ntp::raw_now_us();
  if (raw >= this->next_info_raw_) {
    this->next_info_raw_ = raw + 1000000;
    this->check_clock_set_();
    core::SourceInfo i = this->pick_source_(raw);
    this->responder_.publish(i);
#ifdef USE_NTP_SERVER_NTP
    // The client knows the local server's replies by what they carry (a timing loop when it polls this device).
    if (this->ntp_ != nullptr) {
      ntp::core::ServedInfo s;
      s.valid = i.clock == 2;
      s.stratum = i.stratum;
      s.reference_id = i.reference_id;
      s.reference_raw = i.reference_raw;
      s.root_delay_us = i.root_delay_us;
      this->ntp_->note_served(s, raw);
    }
#endif
    if (i.clock != this->last_clock_) {
      static const char *const NAMES[] = {"unsynchronized", "gps_pps", "ntp", "local"};
      ESP_LOGI(TAG, "Serving %s (stratum %u)", NAMES[i.clock < 4 ? i.clock : 0], unsigned(i.stratum));
      this->last_clock_ = i.clock;
    }
  }
  if (raw >= this->next_stats_raw_) {
    this->next_stats_raw_ = raw + 10000000;
    this->publish_stats_(raw);
  }
}

// At VERBOSE the status line and the publishes can block on the UART log buffer: see GpsPpsTime::update().
void NTPServer::publish_stats_(int64_t raw) {
  const core::ServerStats &s = this->responder_.stats();
  const uint32_t req = s.requests.load(std::memory_order_relaxed);
  const int clients = this->responder_.active_clients(raw);
  const core::SourceInfo info = this->responder_.info();
  ESP_LOGD(TAG,
           "NTP packets received %" PRIu32 ", NTP packets dropped %" PRIu32 ", Client log records dropped %" PRIu32
           ", NTP replies %" PRIu32 ", KoD replies %" PRIu32 ", Active clients %d, Stratum %u",
           req, s.dropped.load(std::memory_order_relaxed), s.evicted.load(std::memory_order_relaxed),
           s.replies.load(std::memory_order_relaxed), s.kods.load(std::memory_order_relaxed), clients,
           unsigned(info.stratum));
#ifdef USE_SENSOR
  double rate;
  if (this->request_rate_.update(req, raw, &rate))
    PUBLISH_STATE(this->requests_sensor_, float(rate));
  PUBLISH_STATE(this->clients_sensor_, float(clients));
  PUBLISH_STATE(this->stratum_sensor_, float(info.stratum));
#endif
}

void NTPServer::dump_config() {
  ESP_LOGCONFIG(TAG,
                "NTP server:\n"
                "  Port: %u (%s)\n"
                "  Rate limit: 1 per %" PRId64 " ms, burst %d; max clients %d\n"
                "  Answer when unsynchronized: %s",
                this->port_,
                NTP_HAS_IPV4 && NTP_HAS_IPV6 ? LOG_STR_LITERAL("IPv4 + IPv6")
                : NTP_HAS_IPV6               ? LOG_STR_LITERAL("IPv6")
                                             : LOG_STR_LITERAL("IPv4"),
                this->cfg_.rate_interval_us / 1000, this->cfg_.rate_burst, this->cfg_.max_clients,
                YESNO(this->cfg_.answer_when_unsynchronized));
#ifdef USE_NTP_SERVER_GPS
  if (this->gps_ != nullptr) {
    const uint32_t r = this->gps_->refid();
    const char refid[5] = {char(r >> 24), char(r >> 16), char(r >> 8), char(r), '\0'};
    ESP_LOGCONFIG(TAG, "  Source 1: gps_pps (stratum 1, refid %s)", refid);
  }
#endif
#ifdef USE_NTP_SERVER_NTP
  if (this->ntp_ != nullptr) {
    ESP_LOGCONFIG(TAG, "  Source 2: ntp client (its stratum and reference)");
  }
#endif
  if (this->local_stratum_ > 0) {
    ESP_LOGCONFIG(TAG, "  Source 3: local system clock (stratum %d), once the clock is set", this->local_stratum_);
  }
}

}  // namespace esphome::ntp_server

#endif

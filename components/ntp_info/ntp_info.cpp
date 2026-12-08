#if defined(USE_ESP32) || defined(USE_HOST)

#include "ntp_info.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "esphome/core/log.h"

namespace esphome::ntp_info {

ESPHOME_LOG_TAG(TAG, "ntp_info");

namespace {
#ifdef USE_SENSOR
constexpr double US = 1e-6;

double source_value(const core::SourceInfo &info, SourceSensorKind kind) {
  switch (kind) {
    case SourceSensorKind::SOURCE_SENSOR_KIND_STRATUM:
      return info.stratum;
    case SourceSensorKind::SOURCE_SENSOR_KIND_POLL:
      return info.poll;
    case SourceSensorKind::SOURCE_SENSOR_KIND_POLL_INTERVAL:
      return info.poll_interval_s;
    case SourceSensorKind::SOURCE_SENSOR_KIND_REACH:
      return info.state == core::SourceState::SOURCE_STATE_NONE ? NAN : double(info.reach);
    case SourceSensorKind::SOURCE_SENSOR_KIND_LAST_RX:
      return info.last_rx_s;
    case SourceSensorKind::SOURCE_SENSOR_KIND_OFFSET:
      return info.offset_us * US;
    case SourceSensorKind::SOURCE_SENSOR_KIND_MEASURED_OFFSET:
      return info.measured_offset_us * US;
    case SourceSensorKind::SOURCE_SENSOR_KIND_ERROR:
      return info.error_us * US;
  }
  return NAN;
}
#endif

#ifdef USE_TEXT_SENSOR
void publish_if_changed(text_sensor::TextSensor *s, const char *text) {
  if (s != nullptr && (!s->has_state() || s->get_raw_state() != text))
    s->publish_state(text);
}

// The server's configured name, or its address when it has none (a DHCP server); "" for an empty slot.
void server_text(const ntp::NTPClient &ntp, int slot, char *buf, size_t len) {
  buf[0] = '\0';
  if (ntp.server_source(slot) < 0)
    return;
  const char *name = ntp.server_name(slot);
  if (name != nullptr) {
    snprintf(buf, len, "%s", name);
  } else if (ntp.server_address(slot).valid()) {
    ntp.server_address(slot).format(buf, len);
  }
}

// The server slot whose source in the core is `source`; -1 if no slot's is (or source < 0: none selected).
int slot_of(const ntp::NTPClient &ntp, int source) {
  for (int slot = 0; source >= 0 && slot < ntp::NTPClient::SERVER_SLOTS; slot++) {
    if (ntp.server_source(slot) == source)
      return slot;
  }
  return -1;
}
#endif
}  // namespace

void NTPInfo::setup() {
  bool status = false;
#ifdef USE_TEXT_SENSOR
  status |= this->state_text_sensor_ != nullptr || this->source_text_sensor_ != nullptr;
#endif
#ifdef USE_BINARY_SENSOR
  status |= this->synchronized_binary_sensor_ != nullptr || this->paused_binary_sensor_ != nullptr;
#endif
  if (status)
    this->ntp_->add_on_state_callback([this]() { this->publish_status_(); });
}

void NTPInfo::publish_status_() {
#ifdef USE_TEXT_SENSOR
  publish_if_changed(this->state_text_sensor_, this->ntp_->state_str());
  if (this->source_text_sensor_ != nullptr) {
    char buf[80] = "none";
    const ntp::core::ClientCore *client = this->ntp_->client_core();
    const ntp::core::ClientStatus st =
        client != nullptr ? client->status(ntp::raw_now_us()) : ntp::core::ClientStatus{};
    if (st.selected_refclock >= 0)
      core::format_refclock(st.reference_id, buf, sizeof(buf));
    const int slot = slot_of(*this->ntp_, st.selected);
    if (slot >= 0 && this->ntp_->server_name(slot) != nullptr) {
      server_text(*this->ntp_, slot, buf, sizeof(buf));
    } else if (slot >= 0) {
      char ip[ntp::core::IpAddress::TEXT_MAX];
      this->ntp_->server_address(slot).format(ip, sizeof(ip));
      snprintf(buf, sizeof(buf), "%s (DHCP)", ip);
    }
    publish_if_changed(this->source_text_sensor_, buf);
  }
#endif
#ifdef USE_BINARY_SENSOR
  PUBLISH_STATE(this->synchronized_binary_sensor_, this->ntp_->is_synchronized());
  PUBLISH_STATE(this->paused_binary_sensor_, this->ntp_->is_paused());
#endif
}

#ifdef USE_SENSOR
ESPHOME_ALWAYS_INLINE inline void NTPInfo::publish_sensors_(const ntp::core::ClientCore &client,
                                                            const core::Tracking &t, int64_t raw) {
  PUBLISH_STATE(this->stratum_sensor_, float(t.stratum));
  PUBLISH_STATE(this->system_time_sensor_, float(t.system_time_us * US));
  PUBLISH_STATE(this->last_offset_sensor_, float(t.last_offset_us * US));
  PUBLISH_STATE(this->rms_offset_sensor_, float(t.rms_offset_us * US));
  PUBLISH_STATE(this->frequency_sensor_, float(t.frequency_ppm));
  PUBLISH_STATE(this->residual_frequency_sensor_, float(t.residual_freq_ppm));
  PUBLISH_STATE(this->skew_sensor_, float(t.skew_ppm));
  PUBLISH_STATE(this->root_delay_sensor_, float(t.root_delay_us * US));
  PUBLISH_STATE(this->root_dispersion_sensor_, float(t.root_dispersion_us * US));
  PUBLISH_STATE(this->clock_update_interval_sensor_, float(t.update_interval_s));
  PUBLISH_STATE(this->estimated_error_sensor_, float(t.estimated_error_us * US));
  PUBLISH_STATE(this->jitter_sensor_, float(t.jitter_us * US));
  PUBLISH_STATE(this->delay_sensor_, float(t.delay_us * US));
  PUBLISH_STATE(this->poll_interval_sensor_, float(t.poll_interval_s));
  for (const auto &e : this->source_sensors_) {
    const core::SourceInfo info = core::source_info(client, this->ntp_->server_source(e.server), raw);
    e.entity->publish_state(float(source_value(info, e.kind)));
  }
}
#endif

#ifdef USE_TEXT_SENSOR
ESPHOME_ALWAYS_INLINE inline void NTPInfo::publish_reference_texts_(const ntp::core::ClientCore &client,
                                                                    const core::Tracking &t, int64_t raw) {
  char buf[80];
  if (this->reference_id_text_sensor_ != nullptr) {
    char name[64] = "";
    if (t.synchronised) {
      const ntp::core::ClientStatus st = client.status(raw);
      if (st.selected_refclock >= 0)
        ntp::core::refid_text(t.reference_id, name);
      const int slot = slot_of(*this->ntp_, st.selected);
      if (slot >= 0)
        server_text(*this->ntp_, slot, name, sizeof(name));
    }
    core::format_reference_id(t.reference_id, name, buf, sizeof(buf));
    publish_if_changed(this->reference_id_text_sensor_, buf);
  }
  if (this->reference_time_text_sensor_ != nullptr && t.has_ref_time) {  // unknown until the first update
    core::format_utc_iso(t.ref_time_utc, buf, sizeof(buf));
    publish_if_changed(this->reference_time_text_sensor_, buf);
  }
  publish_if_changed(this->leap_status_text_sensor_, core::leap_status_str(t.leap));
}

ESPHOME_ALWAYS_INLINE inline void NTPInfo::publish_source_texts_(const ntp::core::ClientCore &client, int64_t raw) {
  char buf[80];
  for (const auto &e : this->source_texts_) {
    if (e.kind == SourceTextKind::SOURCE_TEXT_KIND_ADDRESS) {
      server_text(*this->ntp_, e.server, buf, sizeof(buf));
      publish_if_changed(e.entity, buf);
      continue;
    }
    const core::SourceInfo info = core::source_info(client, this->ntp_->server_source(e.server), raw);
    if (e.kind == SourceTextKind::SOURCE_TEXT_KIND_STATE) {
      publish_if_changed(e.entity, core::source_state_str(info.state));
    } else if (info.state == core::SourceState::SOURCE_STATE_NONE) {
      publish_if_changed(e.entity, "");
    } else if (e.kind == SourceTextKind::SOURCE_TEXT_KIND_MODE) {
      // The `sources:` are servers: the client has no peers, and its reference clocks are not among them.
      publish_if_changed(e.entity, "server");
    } else {
      snprintf(buf, sizeof(buf), "%o", unsigned(info.reach));  // octal (377: the last 8)
      publish_if_changed(e.entity, buf);
    }
  }
}
#endif

#ifdef USE_BINARY_SENSOR
ESPHOME_ALWAYS_INLINE inline void NTPInfo::publish_source_binaries_(const ntp::core::ClientCore &client, int64_t raw) {
  for (const auto &e : this->source_binaries_) {
    const core::SourceInfo info = core::source_info(client, this->ntp_->server_source(e.server), raw);
    e.entity->publish_state(e.kind == SourceBinaryKind::SOURCE_BINARY_KIND_REACHABLE
                                ? info.reachable
                                : info.state == core::SourceState::SOURCE_STATE_SELECTED);
  }
}
#endif

// At VERBOSE the publishes can block on the UART log buffer: see GpsPpsTime::update().
void NTPInfo::update() {
  this->publish_status_();
  const ntp::core::ClientCore *client = this->ntp_->client_core();
  if (client == nullptr)  // disabled, or its setup hasn't run
    return;
  const int64_t raw = ntp::raw_now_us();

#if defined(USE_SENSOR) || defined(USE_TEXT_SENSOR)
  const core::Tracking t = core::tracking(*client, raw, this->ntp_->reference_id());
#endif
#ifdef USE_SENSOR
  this->publish_sensors_(*client, t, raw);
#endif
#ifdef USE_TEXT_SENSOR
  this->publish_reference_texts_(*client, t, raw);
  this->publish_source_texts_(*client, raw);
#endif
#ifdef USE_BINARY_SENSOR
  this->publish_source_binaries_(*client, raw);
#endif
}

// The highest server slot that has an entity (-1: none has).
ESPHOME_ALWAYS_INLINE inline int NTPInfo::last_server_() const {
  int last = -1;
#ifdef USE_SENSOR
  for (const auto &e : this->source_sensors_)
    last = std::max(last, int(e.server));
#endif
#ifdef USE_TEXT_SENSOR
  for (const auto &e : this->source_texts_)
    last = std::max(last, int(e.server));
#endif
#ifdef USE_BINARY_SENSOR
  for (const auto &e : this->source_binaries_)
    last = std::max(last, int(e.server));
#endif
  return last;
}

ESPHOME_ALWAYS_INLINE inline void NTPInfo::dump_server_entities_() {
  const int last = this->last_server_();
  for (int server = 0; server <= last; server++) {
    bool header = false;
    auto heading = [&]() {
      if (!header) {
        ESP_LOGCONFIG(TAG, "  Server %d:", server);
      }
      header = true;
    };
#ifdef USE_SENSOR
    for (const auto &e : this->source_sensors_) {
      if (e.server == server) {
        heading();
        LOG_SENSOR("    ", "Sensor", e.entity);
      }
    }
#endif
#ifdef USE_TEXT_SENSOR
    for (const auto &e : this->source_texts_) {
      if (e.server == server) {
        heading();
        LOG_TEXT_SENSOR("    ", "Text sensor", e.entity);
      }
    }
#endif
#ifdef USE_BINARY_SENSOR
    for (const auto &e : this->source_binaries_) {
      if (e.server == server) {
        heading();
        LOG_BINARY_SENSOR("    ", "Binary sensor", e.entity);
      }
    }
#endif
  }
}

void NTPInfo::dump_config() {
  ESP_LOGCONFIG(TAG, "NTP info:");
  LOG_UPDATE_INTERVAL(this);
#ifdef USE_SENSOR
  LOG_SENSOR("  ", "Stratum", this->stratum_sensor_);
  LOG_SENSOR("  ", "System time", this->system_time_sensor_);
  LOG_SENSOR("  ", "Last offset", this->last_offset_sensor_);
  LOG_SENSOR("  ", "RMS offset", this->rms_offset_sensor_);
  LOG_SENSOR("  ", "Frequency", this->frequency_sensor_);
  LOG_SENSOR("  ", "Residual frequency", this->residual_frequency_sensor_);
  LOG_SENSOR("  ", "Skew", this->skew_sensor_);
  LOG_SENSOR("  ", "Root delay", this->root_delay_sensor_);
  LOG_SENSOR("  ", "Root dispersion", this->root_dispersion_sensor_);
  LOG_SENSOR("  ", "Clock update interval", this->clock_update_interval_sensor_);
  LOG_SENSOR("  ", "Estimated error", this->estimated_error_sensor_);
  LOG_SENSOR("  ", "Jitter", this->jitter_sensor_);
  LOG_SENSOR("  ", "Delay", this->delay_sensor_);
  LOG_SENSOR("  ", "Poll interval", this->poll_interval_sensor_);
#endif
#ifdef USE_TEXT_SENSOR
  LOG_TEXT_SENSOR("  ", "Reference ID", this->reference_id_text_sensor_);
  LOG_TEXT_SENSOR("  ", "Reference time", this->reference_time_text_sensor_);
  LOG_TEXT_SENSOR("  ", "Leap status", this->leap_status_text_sensor_);
  LOG_TEXT_SENSOR("  ", "State", this->state_text_sensor_);
  LOG_TEXT_SENSOR("  ", "Source", this->source_text_sensor_);
#endif
#ifdef USE_BINARY_SENSOR
  LOG_BINARY_SENSOR("  ", "Synchronized", this->synchronized_binary_sensor_);
  LOG_BINARY_SENSOR("  ", "Paused", this->paused_binary_sensor_);
#endif
  this->dump_server_entities_();
}

}  // namespace esphome::ntp_info

#endif

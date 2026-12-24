#if defined(USE_ESP32) || defined(USE_HOST)

#include "ntp_client.h"

#include <cinttypes>
#include <cmath>

#include "build_time.h"
#include "table_format.h"
#include "esphome/core/application.h"
#include "esphome/core/log.h"
#include "system_clock.h"

#if NTP_HAS_IPV6
#include "esphome/components/md5/md5.h"
#endif
#ifdef USE_NETWORK
#include "esphome/components/network/util.h"
#endif
#ifdef USE_NTP_DHCP
#if !NTP_HAS_IPV4
#error "ntp: dhcp (option 42, DHCPv4) needs ipv4"
#endif
#include "esp_sntp.h"  // lwIP's SNTP server table, where DHCP option 42 lands
#include "lwip/dhcp.h"
#include "lwip/netif.h"
#include "lwip/tcpip.h"
#endif

namespace esphome::ntp {

ESPHOME_LOG_TAG(TAG, "ntp");

namespace {
#ifdef USE_NTP_DHCP
// tcpip thread: renew every bound DHCP lease. A lease taken before esp_sntp_servermode_dhcp(true) had its option 42
// servers dropped by lwIP; the renewal's ACK brings them again.
void renew_dhcp_leases(void * /*ctx*/) {
  for (struct netif *nif = netif_list; nif != nullptr; nif = nif->next) {
    if (dhcp_supplied_address(nif))
      dhcp_renew(nif);
  }
}
#endif

constexpr int64_t SECOND_US = 1000000;
constexpr int64_t DRIFT_MIN_SYNCED_US = 3600 * SECOND_US;        // saved frequency: synced at least 1 h ...
constexpr int64_t DRIFT_MIN_INTERVAL_US = 6 * 3600 * SECOND_US;  // ... at most every 6 h ...
constexpr float DRIFT_MIN_CHANGE_PPM = 0.5f;                     // ... and only when it moved by 0.5 ppm
constexpr uint32_t DRIFT_MAGIC = 0x4E545031;                     // "NTP1"

struct DriftFile {
  float freq_ppm;
  float skew_ppm;
  uint32_t magic;
};
}  // namespace

uint32_t address_refid(const core::IpAddress &addr) {
  const uint8_t *b = addr.bytes;
  if (!addr.is_v4() && !addr.is_v6())
    return 0;
#if NTP_HAS_IPV6
  uint8_t digest[16];
  if (addr.is_v6()) {
    md5::MD5Digest md5;
    md5.init();
    md5.add(addr.bytes, 16);
    md5.calculate();
    md5.get_bytes(digest);
    b = digest;
  }
#endif
  return uint32_t(b[0]) << 24 | uint32_t(b[1]) << 16 | uint32_t(b[2]) << 8 | b[3];
}

void NTPClient::add_server(const char *address, uint16_t port, bool prefer, int8_t min_poll, int8_t max_poll,
                           bool iburst, int poll_target, int filter, int min_samples, int max_samples) {
  if (this->server_count_ >= MAX_SERVERS)
    return;
  Server &s = this->servers_[this->server_count_++];
  s.address = address;
  s.port = port;
  s.cfg.prefer = prefer;
  s.cfg.min_poll = min_poll;
  s.cfg.max_poll = max_poll;
  s.cfg.iburst = iburst;
  s.cfg.poll_target = poll_target;
  s.cfg.filter = filter;
  s.cfg.min_samples = min_samples;
  s.cfg.max_samples = max_samples;
  s.used = true;
}

#if NTP_MAX_REFCLOCKS > 0
void NTPClient::add_refclock(core::Refclock *clock, bool prefer, bool trust, bool require, bool noselect,
                             uint32_t reference_id, int8_t poll, int filter) {
  if (this->refclock_count_ >= core::MAX_REFCLOCKS)
    return;  // the codegen checks the count
  Refclock &r = this->refclocks_[this->refclock_count_++];
  r.clock = clock;
  r.cfg.prefer = prefer;
  r.cfg.trust = trust;
  r.cfg.require = require;
  r.cfg.noselect = noselect;
  r.cfg.reference_id = reference_id;
  r.cfg.poll = poll;
  r.cfg.filter = filter;
}
#endif

ESPHOME_ALWAYS_INLINE inline void NTPClient::load_drift_() {
  this->drift_pref_ = global_preferences->make_preference<DriftFile>(fnv1_hash("ntp_driftfile"));
  DriftFile drift{};
  if (this->save_frequency_ && this->drift_pref_.load(&drift) && drift.magic == DRIFT_MAGIC &&
      std::isfinite(drift.freq_ppm) && std::fabs(drift.freq_ppm) < 2000.0f) {
    this->cfg_.initial_freq = double(drift.freq_ppm) * 1e-6;
    this->cfg_.initial_freq_skew =
        core::Ppm{std::isfinite(drift.skew_ppm) && drift.skew_ppm > 0 ? double(drift.skew_ppm) : 2.0};
    this->saved_freq_ppm_ = drift.freq_ppm;
    // Logged with the oscillator's sign (positive: fast), the opposite of the model's correction.
    ESP_LOGI(TAG, "Saved frequency %.3f +/- %.3f ppm read", -drift.freq_ppm, this->cfg_.initial_freq_skew.ppm);
    const double max_ppm = this->cfg_.discipline.max_frequency * 1e6;
    if (std::fabs(drift.freq_ppm) > max_ppm) {  // the discipline clamps it (SPEC 6.1)
      ESP_LOGW(TAG, "Saved frequency is beyond max_frequency (%.0f ppm): starting at %.0f ppm", max_ppm,
               drift.freq_ppm > 0 ? -max_ppm : max_ppm);
    }
  }
}

ESPHOME_ALWAYS_INLINE inline void NTPClient::add_configured_servers_(int64_t raw) {
  for (int i = 0; i < this->server_count_; i++) {
    Server &s = this->servers_[i];
    s.ep.port = s.port;  // the address is taken from loop(), once the network is up
    // An IP literal another server has already is not added: the slot stays empty.
    core::IpAddress lit;
    if (core::IpAddress::parse(s.address, &lit) && this->address_in_use_(i, lit)) {
      ESP_LOGE(TAG, "Could not add source %s", s.address);
      continue;
    }
    s.core_index = this->core_->add_source(s.cfg, raw);
    if (s.core_index >= 0)
      this->names_.add_name(i, s.address, raw);
  }
}

#ifdef USE_NTP_DHCP
ESPHOME_ALWAYS_INLINE inline void NTPClient::request_dhcp_servers_() {
  esp_sntp_servermode_dhcp(true);
  // Queued after the line above (both run in the tcpip thread, in order): a lease that is already there
  // gets its NTP servers on renewal.
  if (tcpip_callback(renew_dhcp_leases, nullptr) != ERR_OK) {
    ESP_LOGW(TAG, "Can't renew the DHCP lease; its NTP servers come with the next renewal");
  }
}
#endif

void NTPClient::setup() {
  if (this->enabled_.has_value() && !this->enabled_.value()) {
    this->disabled_ = true;
    ESP_LOGI(TAG, "Disabled (enabled: false); not touching the network or the clock");
    this->disable_loop();
    this->notify_state_();
    return;
  }
  const int64_t raw = raw_now_us();

  this->load_drift_();
  this->cfg_.build_time_unix_s = firmware_build_time_unix_s();

  this->core_ = std::make_unique<core::ClientCore>(this->cfg_, *this, raw);
  this->core_->set_listener(this);
#if NTP_HAS_SERVED
  this->core_->set_serving(this->served_);
#endif
  this->clock_ = std::make_unique<core::ModelClock>(this->core_->published(), *this);
  this->transport_.reset(make_transport());
  this->transport_->set_random(this);

  this->names_.init(this, raw);  // the names count as looked up now (the refresh)
  this->add_configured_servers_(raw);
#if NTP_MAX_REFCLOCKS > 0
  for (int i = 0; i < this->refclock_count_; i++)
    this->core_->add_refclock(this->refclocks_[i].clock, this->refclocks_[i].cfg, raw);
#endif

#ifdef USE_NTP_DHCP
  this->request_dhcp_servers_();
#endif
  this->update_local_refids_();
  this->last_tick_raw_ = raw;
#ifdef USE_OTA_STATE_LISTENER
  ota::get_global_ota_callback()->add_global_state_listener(this);
#endif
  this->notify_state_();
}

#ifdef USE_OTA_STATE_LISTENER
// An OTA ends in a reboot, so requests wait meanwhile (stamps taken while the flash is written are late anyway); the
// ones that came due go out as soon as it fails.
void NTPClient::on_ota_global_state(ota::OTAState state, float /*progress*/, uint8_t /*error*/,
                                    ota::OTAComponent * /*comp*/) {
  if (state == ota::OTA_STARTED) {
    ESP_LOGD(TAG, "OTA started: no lookups or requests until it ends");
    this->ota_running_ = true;
  } else if (state == ota::OTA_ERROR || state == ota::OTA_ABORT) {
    ESP_LOGD(TAG, "OTA failed: lookups and requests resume");
    this->ota_running_ = false;
  }
  // OTA_COMPLETED: no more requests; the reboot follows.
}
#endif

// A source is only polled while its request can leave: the network is up and the address is known. The core
// counts no poll otherwise (no burnt iburst, no back-off while offline), and bursts when it can again.
void NTPClient::update_online_(int64_t raw, bool connected) {
  for (const Server &s : this->servers_) {
    if (s.used && s.core_index >= 0)
      this->core_->set_online(s.core_index, connected && s.ep.valid(), raw);
  }
}

bool NTPClient::address_in_use_(int self, const core::IpAddress &addr) const {
  for (int j = 0; j < MAX_SERVERS; j++) {
    const Server &o = this->servers_[j];
    if (j == self || !o.used || o.core_index < 0)  // no source: not added (yet)
      continue;
    core::IpAddress lit;
    if (o.ep.addr == addr || (o.address != nullptr && core::IpAddress::parse(o.address, &lit) && lit == addr))
      return true;
  }
  return false;
}

int NTPClient::server_of_core_(int core_index) const {
  for (int i = 0; i < MAX_SERVERS; i++)
    if (this->servers_[i].used && this->servers_[i].core_index == core_index)
      return i;
  return -1;
}

void NTPClient::handle_names_(int64_t raw, bool connected) {
  if (this->names_.busy()) {
    ResolvedAddresses res;
    const ResolveState st = this->transport_->resolve_result(&res);
    if (st == ResolveState::RESOLVE_STATE_DONE || st == ResolveState::RESOLVE_STATE_FAILED)
      this->apply_name_outcome_(this->names_.on_result(st, res), raw);
  }
  core::ServerNames::Lookup lookup;
  if (!this->names_.busy() && this->names_.next_lookup(raw, connected, this->prefer_ipv6_, &lookup))
    this->transport_->resolve(lookup.name, lookup.prefer_ipv6);
}

void NTPClient::apply_name_outcome_(const core::ServerNames::Outcome &o, int64_t raw) {
  if (o.slot < 0)
    return;
  Server &s = this->servers_[o.slot];
  if (o.log_failure) {
    ESP_LOGW(TAG, "Can't resolve %s; trying again later", s.address);
  }
  if (o.skipped > 0) {
    ESP_LOGD(TAG, "%s: skipped %d address(es) another source has", s.address, o.skipped);
  }
  if (!o.changed)
    return;
  char addr[core::IpAddress::TEXT_MAX];
  o.address.format(addr, sizeof(addr));
  if (o.previous.valid()) {
    char old[core::IpAddress::TEXT_MAX];
    o.previous.format(old, sizeof(old));
    ESP_LOGI(TAG, "Source %s (%s) replaced with %s", old, s.address, addr);
  } else {
    ESP_LOGD(TAG, "%s resolved to %s", s.address, addr);
  }
  // Another server: a new source port (RFC 9109), and nothing of the old one's statistics.
  s.ep.addr = o.address;
  this->transport_->release(o.slot);
  if (s.core_index >= 0) {
    this->core_->restart_source(s.core_index, raw);
    this->core_->set_source_refid(s.core_index, this->server_refid_(o.slot));
  }
  this->forget_logged_(o.slot, s.core_index);
}

void NTPClient::tell_names_of_selection_(int64_t raw) {
  const core::SelectionReport &rep = this->core_->selection_report();
  if (rep.count == this->names_told_selection_)
    return;
  this->names_told_selection_ = rep.count;
  if (rep.updated < 0 || rep.updated >= core::MAX_SOURCES)
    return;
  const int slot = this->server_of_core_(rep.updated);
  if (slot >= 0)
    this->names_.on_selection(slot, rep.sources[rep.updated].state, rep.sources[rep.updated].status, raw);
}

void NTPClient::receive_() {
  RxPacket pkt;
  while (this->transport_->receive(&pkt)) {
    // A reply counts only on its server's socket, from its server's address and port.
    const int match = pkt.slot;
    if (match < 0 || match >= MAX_SERVERS || !this->servers_[match].used || this->servers_[match].core_index < 0) {
      char from[core::IpAddress::TEXT_MAX];
      pkt.from.format(from, sizeof(from));
      ESP_LOGD(TAG, "NTP packet from %s:%u discarded: received by socket %d, which has no server", from, pkt.from.port,
               match);
      continue;
    }
    if (!(this->servers_[match].ep == pkt.from)) {
      char from[core::IpAddress::TEXT_MAX], want[core::IpAddress::TEXT_MAX];
      pkt.from.format(from, sizeof(from));
      this->servers_[match].ep.format(want, sizeof(want));
      ESP_LOGD(TAG, "NTP packet from %s:%u discarded: server %d's socket expects %s:%u", from, pkt.from.port, match,
               want, this->servers_[match].ep.port);
      continue;
    }
    const int index = this->servers_[match].core_index;
#ifdef NTP_WATCH_FLASH_OPS
    // A flash write or erase while the request was out (flash_ops.h) may have made either stamp late: the reply
    // counts as received (reach), its sample is not used.
    const bool stamps_late = last_flash_op_end_us() >= this->servers_[match].sent_raw;
#else
    const bool stamps_late = false;
#endif
    core::RxStatus st = this->core_->on_response(index, pkt.data, pkt.len, pkt.raw_rx, stamps_late);
    this->names_.on_reply(pkt.raw_rx);
    this->tell_names_of_selection_(pkt.raw_rx);
    if (st == core::RxStatus::RX_STATUS_SAMPLE_NEW || st == core::RxStatus::RX_STATUS_SAMPLE_STORED)
      continue;
    char name[core::IpAddress::TEXT_MAX + 72];
    this->source_name_(index, name, sizeof(name));
    if (st == core::RxStatus::RX_STATUS_KOD_RATE) {
      ESP_LOGW(TAG, "Received KoD RATE from %s", name);
    } else if (st == core::RxStatus::RX_STATUS_KOD_DENY) {
      // The server is polled on (no demobilization, unlike RFC 5905 7.4).
      ESP_LOGW(TAG, "Received KoD DENY/RSTR from %s: not used until it answers with the time", name);
    } else if (st == core::RxStatus::RX_STATUS_STAMPS_LATE) {
      ESP_LOGD(TAG, "NTP packet from %s: sample not used, the flash was written while its request was out", name);
    } else {
      ESP_LOGD(TAG, "NTP packet from %s: %s", name, core::rx_status_str(st));
    }
  }
}

void NTPClient::send_due_(int64_t raw) {
  int i;
  while ((i = this->core_->next_due(raw)) >= 0) {
    uint8_t buf[core::NTP_PACKET_SIZE];
    // Only sources that can be sent to are due (update_online_), so this request counts as a poll.
    this->core_->make_request(i, raw, buf);
    const int s = this->server_of_core_(i);
    if (s < 0)
      continue;
    if (!this->transport_open_)
      this->transport_open_ = this->transport_->open();
    int64_t t1 = 0;
    if (this->transport_open_ && this->transport_->send(s, this->servers_[s].ep, buf, sizeof(buf), &t1)) {
      this->core_->set_transmit_raw(i, t1);
#ifdef NTP_WATCH_FLASH_OPS
      this->servers_[s].sent_raw = t1;
#endif
    }
    this->tell_names_of_selection_(raw);
    const core::Source &src = this->core_->source(i);
    this->names_.on_poll(s, src.reach_known(), src.reach_size(), raw);
  }
}

void NTPClient::loop() {
  if (this->core_ == nullptr)
    return;
  int64_t raw = raw_now_us();
  if (this->transport_open_)
    this->receive_();
#ifdef USE_NETWORK
  const bool connected = network::is_connected();
#else
  const bool connected = true;
#endif
#ifdef USE_OTA_STATE_LISTENER
  const bool ota = this->ota_running_;
#else
  constexpr bool ota = false;
#endif
  if (!ota)
    this->handle_names_(raw, connected);
  this->update_online_(raw, connected);
  if (!this->paused_ && !ota)
    this->send_due_(raw);
  // Every second, and at once when an armed leap second is due (so it lands on the second).
  if (raw - this->last_tick_raw_ >= SECOND_US || raw >= this->core_->leap_raw()) {
    this->last_tick_raw_ = raw;
    this->tick_(raw);
  }
  // The time was set: bring the system clock there now, then tell on_time_sync once, so ::time() shows the new time.
  const bool synced = this->sync_pending_;
  if (synced) {
    this->sync_pending_ = false;
    this->follow_system_clock_(true);
  }
  this->fire_events_();
  if (synced)
    this->time_sync_callback_.call();
  this->log_selection_();
}

void NTPClient::fire_events_() {
  // Taken first: a callback may call back into the client and latch new ones, fired at the next loop().
  const bool step = this->step_event_, lost = this->sync_lost_event_, state = this->state_event_;
  const double step_us = this->step_event_us_;
  this->step_event_ = this->sync_lost_event_ = this->state_event_ = false;
  this->step_event_us_ = 0.0;
  if (step)
    this->step_callback_.call(int64_t(std::llround(step_us)));
  if (lost)
    this->sync_lost_callback_.call();
  if (state)
    this->notify_state_();
}

ESPHOME_ALWAYS_INLINE inline void NTPClient::log_leap_status_(const core::ClientStatus &st) {
  const uint8_t leap = st.leap_armed ? st.leap : uint8_t(st.leap | 0x80);  // announced only: not armed yet
  if (leap == this->last_leap_logged_)
    return;
  this->last_leap_logged_ = leap;
  if (st.leap != core::LEAP_NONE && st.leap_armed) {
    ESP_LOGI(TAG, "System clock status %s leap second",
             st.leap == core::LEAP_INSERT ? LOG_STR_LITERAL("set to insert") : LOG_STR_LITERAL("set to delete"));
    this->leap_set_ = true;
    return;
  }
  if (st.leap != core::LEAP_NONE) {
    ESP_LOGD(TAG, "Leap second announced by the sources; not applied: today is not the last day of June or "
                  "December (UTC)");
  }
  if (this->leap_set_) {
    ESP_LOGI(TAG, "System clock status %s leap second",
             this->leap_applied_ ? LOG_STR_LITERAL("reset after") : LOG_STR_LITERAL("set to not insert/delete"));
  }
  this->leap_set_ = false;
  this->leap_applied_ = false;
}

void NTPClient::tick_(int64_t raw) {
  this->core_->tick(raw);  // applies a due leap second; the system clock follows right below
  this->log_leap_status_(this->core_->status(raw));
  this->follow_system_clock_(false);
  if (raw - this->last_dhcp_scan_raw_ >= 10 * SECOND_US) {
    this->last_dhcp_scan_raw_ = raw;
    this->scan_dhcp_(raw);
    this->update_local_refids_();
  }
#if NTP_HAS_SERVED
  this->check_loops_();
#endif
  this->save_frequency_if_due_(raw);
}

// The system clock follows the model from the first sync on, whatever the state: past `holdover` it runs on at the
// last frequency.
bool NTPClient::owns_clock_() const { return !this->paused_ && this->core_->model().valid != 0; }

// step: the model itself was just stepped, so the system clock is set outright, however small the difference.
void NTPClient::follow_system_clock_(bool step) {
  if (!this->set_system_time_ || !this->owns_clock_())
    return;
  const core::ModelSnapshot m = this->core_->published().load();
  if (!m.valid)
    return;
  int64_t e = 0;
  switch (this->system_clock_.follow(m, *this, step, &e)) {
    case SystemClockFollower::Result::RESULT_STEPPED:
      ESP_LOGD(TAG, "System time stepped by %.6f seconds to follow the clock", double(e) / 1e6);
      break;
    case SystemClockFollower::Result::RESULT_DENIED:
      ESP_LOGW(TAG, "Can't set the system clock (not permitted?); the model is still available");
      break;
    default:
      break;
  }
}

void NTPClient::scan_dhcp_(int64_t raw) {
#ifdef USE_NTP_DHCP
  core::IpAddress seen[SNTP_MAX_SERVERS]{};
  int n = 0;
  {
    LwIPLock lock;
    for (int i = 0; i < SNTP_MAX_SERVERS && i < this->dhcp_max_; i++) {
      if (esp_sntp_getservername(i) != nullptr)
        continue;  // set by name (stock sntp), not by DHCP
      const ip_addr_t *a = esp_sntp_getserver(i);
      if (a == nullptr)
        continue;
      core::IpAddress c;
      // dhcp needs ipv4 (option 42 is DHCPv4; the codegen checks it).
      if (IP_IS_V4(a))
        c = core::IpAddress::v4(ip4_addr_get_u32(ip_2_ip4(a)));
#if NTP_HAS_IPV6
      // lwIP fills this table from DHCPv4 option 42 only (see README.md); IPv6 entries are taken if they appear.
      if (IP_IS_V6(a))
        c = core::IpAddress::v6(reinterpret_cast<const uint8_t *>(ip_2_ip6(a)->addr));
#endif
      if (c.valid())
        seen[n++] = c;
    }
  }
  this->update_dhcp_servers_(seen, n, raw);
#else
  (void) raw;
#endif
}

#if defined(USE_NTP_DHCP) || defined(NTP_TEST_TRANSPORT)
ESPHOME_ALWAYS_INLINE inline void NTPClient::drop_gone_dhcp_servers_(const core::IpAddress *seen, int n, int64_t raw) {
  for (int i = 0; i < MAX_SERVERS; i++) {
    Server &s = this->servers_[i];
    if (!s.used || !s.dhcp)
      continue;
    bool still = false;
    for (int k = 0; k < n; k++)
      still |= seen[k] == s.ep.addr;
    if (!still) {
      char buf[core::IpAddress::TEXT_MAX];
      s.ep.format(buf, sizeof(buf));
      ESP_LOGI(TAG, "DHCP server %s gone", buf);
      this->core_->remove_source(s.core_index, raw);
      this->forget_logged_(i, s.core_index);
      this->transport_->release(i);
      this->names_.remove(i);
      s = Server{};
    }
  }
}

// Each new one goes to the first free slot: not an address another server has, nor a configured IP literal.
ESPHOME_ALWAYS_INLINE inline void NTPClient::add_new_dhcp_servers_(const core::IpAddress *seen, int n, int64_t raw) {
  for (int k = 0; k < n; k++) {
    if (this->address_in_use_(-1, seen[k]))
      continue;
    for (int i = 0; i < MAX_SERVERS; i++) {
      Server &s = this->servers_[i];
      if (s.used)
        continue;
      s = Server{};
      s.used = true;
      s.dhcp = true;
      s.ep.addr = seen[k];
      s.ep.port = core::NTP_PORT;
      s.cfg.min_poll = this->min_poll_;
      s.cfg.max_poll = this->max_poll_;
      s.core_index = this->core_->add_source(s.cfg, raw);
      char buf[core::IpAddress::TEXT_MAX];
      s.ep.format(buf, sizeof(buf));
      if (s.core_index < 0) {
        ESP_LOGW(TAG, "DHCP server %s: no free source slot", buf);
        s = Server{};
      } else {
        this->names_.add_address(i, s.ep.addr);
        ESP_LOGI(TAG, "DHCP server %s added", buf);
      }
      break;
    }
  }
}

void NTPClient::update_dhcp_servers_(const core::IpAddress *seen, int n, int64_t raw) {
  this->drop_gone_dhcp_servers_(seen, n, raw);
  this->add_new_dhcp_servers_(seen, n, raw);
}
#endif

void NTPClient::update_local_refids_() {
#if NTP_HAS_SERVED
  constexpr int MAX = core::SourceContext::MAX_LOCAL_REFIDS;
  core::IpAddress addrs[MAX];
  uint32_t ids[MAX];
  const int n = this->transport_->local_addresses(addrs, MAX);
  for (int i = 0; i < n; i++) {
    ids[i] = 0;
    bool known = false;
    for (int k = 0; k < this->local_count_ && !known; k++) {
      if (this->local_addrs_[k] == addrs[i]) {
        ids[i] = this->local_refids_[k];
        known = true;
      }
    }
    if (!known)
      ids[i] = address_refid(addrs[i]);
  }
  for (int i = 0; i < n; i++) {
    this->local_addrs_[i] = addrs[i];
    this->local_refids_[i] = ids[i];
  }
  this->local_count_ = n;
  this->core_->set_local_refids(ids, n);
#endif
  // What a server synchronized to each of our servers would show (ours, when that one is selected).
  for (int i = 0; i < MAX_SERVERS; i++) {
    const Server &s = this->servers_[i];
    if (s.used && s.core_index >= 0)
      this->core_->set_source_refid(s.core_index, this->server_refid_(i));
  }
}

uint32_t NTPClient::server_refid_(int slot) const {
  const Server &s = this->servers_[slot];
  if (!(s.refid_addr == s.ep.addr)) {
    s.refid_addr = s.ep.addr;
    s.refid = address_refid(s.ep.addr);
  }
  return s.refid;
}

uint32_t NTPClient::selected_refid_(const core::ClientStatus &st) const {
  if (st.selected_refclock >= 0)
    return st.reference_id;
  const int s = st.selected >= 0 ? this->server_of_core_(st.selected) : -1;
  return s >= 0 ? this->server_refid_(s) : 0;
}

void NTPClient::forget_logged_(int slot, int core_index) {
#if NTP_HAS_SERVED
  this->loop_logged_ = uint8_t(this->loop_logged_ & ~(1u << slot));
#else
  (void) slot;
#endif
  if (core_index < 0 || core_index >= MAX_SELECTION)
    return;
#if NTP_LOG_TABLES
  this->logged_state_[core_index] = '\0';
#endif
  this->reported_[core_index] = 0;
}

#if NTP_HAS_SERVED
void NTPClient::check_loops_() {
  for (int i = 0; i < MAX_SERVERS; i++) {
    const Server &s = this->servers_[i];
    if (!s.used || s.core_index < 0)
      continue;
    const bool loop = this->core_->source(s.core_index).sync_loop();
    const uint8_t bit = uint8_t(1u << i);
    if (loop != bool(this->loop_logged_ & bit)) {
      char name[core::IpAddress::TEXT_MAX + 72];
      this->source_name_(s.core_index, name, sizeof(name));
      if (loop) {
        ESP_LOGW(TAG,
                 "Source %s is synchronised to this device, or is this device (its reference ID is one of our "
                 "addresses, or its reference is ours): not used while that lasts (timing loop)",
                 name);
      } else {
        ESP_LOGI(TAG, "Source %s no longer synchronised to this device", name);
      }
    }
    this->loop_logged_ = loop ? uint8_t(this->loop_logged_ | bit) : uint8_t(this->loop_logged_ & ~bit);
  }
}
#endif

void NTPClient::save_frequency_if_due_(int64_t raw) {
  if (!this->save_frequency_)
    return;
  if (this->core_->state() != core::SyncState::SYNC_STATE_SYNCED) {
    this->synced_since_raw_ = -1;
    return;
  }
  if (this->synced_since_raw_ < 0)
    this->synced_since_raw_ = raw;
  if (raw - this->synced_since_raw_ < DRIFT_MIN_SYNCED_US)
    return;
  if (this->last_save_raw_ >= 0 && raw - this->last_save_raw_ < DRIFT_MIN_INTERVAL_US)
    return;
  float f = float(this->core_->model().freq * 1e6);
  if (std::isfinite(this->saved_freq_ppm_) && std::fabs(f - this->saved_freq_ppm_) < DRIFT_MIN_CHANGE_PPM)
    return;
  DriftFile d{f, float(this->core_->discipline().freq_skew_ppm()), DRIFT_MAGIC};
  if (this->drift_pref_.save(&d)) {
    this->saved_freq_ppm_ = f;
    this->last_save_raw_ = raw;
    ESP_LOGD(TAG, "Frequency %.3f +/- %.3f ppm saved", -f, d.skew_ppm);
  }
}

void NTPClient::on_state(core::SyncState from, core::SyncState to) {
  ESP_LOGI(TAG, "%s -> %s", core::sync_state_str(from), core::sync_state_str(to));
  if (to == core::SyncState::SYNC_STATE_SYNCED && from != core::SyncState::SYNC_STATE_HOLDOVER)
    this->sync_pending_ = true;  // on_time_sync, from loop() once the system clock is there
  if (to == core::SyncState::SYNC_STATE_UNSYNCED && from == core::SyncState::SYNC_STATE_HOLDOVER)
    this->sync_lost_event_ = true;
  this->state_event_ = true;
}

void NTPClient::on_step(double step_us) {
  // Logged after the selection's "System clock wrong by" (log_selection_): the offset first, then the step.
  this->step_pending_ = true;
  this->step_us_ = step_us;
  this->step_event_ = true;
  this->step_event_us_ += step_us;
  this->sync_pending_ = true;
}

void NTPClient::on_leap(double step_us) {
  ESP_LOGW(TAG, "System clock was stepped for leap second");
  this->leap_applied_ = true;
  // A step for consumers of the timeline (generation changed), though not a correction of the clock.
  this->step_event_ = true;
  this->step_event_us_ += step_us;
  this->sync_pending_ = true;
}

void NTPClient::on_refused_time(core::UtcUs utc) {
  ESP_LOGW(TAG, "Refusing the servers' time: %.0f s before this firmware's build date (RFC 8633)",
           double(this->cfg_.build_time_unix_s) - double(utc.us) / 1e6);
}

void NTPClient::on_refused_step(double offset_us) {
  ESP_LOGW(TAG, "Adjustment of %.3f seconds exceeds the allowed maximum of %.3f seconds (ignored)", offset_us / 1e6,
           this->cfg_.discipline.max_step_us / 1e6);
}

void NTPClient::on_discipline_restart() {
  ESP_LOGW(TAG, "Too many corrections over max_step: starting over as after a restart; the next update is taken");
}

void NTPClient::pause() {
  if (this->core_ == nullptr || this->paused_)
    return;
  this->paused_ = true;
  ESP_LOGI(TAG, "Paused");
  this->notify_state_();
}

void NTPClient::resume() {
  if (this->core_ == nullptr || !this->paused_)
    return;
  this->paused_ = false;
  ESP_LOGI(TAG, "Resumed");
  this->core_->resume_polling(raw_now_us());
  this->notify_state_();
}

bool NTPClient::is_synchronized() const {
  core::SyncState s = this->sync_state();
  return s == core::SyncState::SYNC_STATE_SYNCED || s == core::SyncState::SYNC_STATE_HOLDOVER;
}

const char *NTPClient::state_str() const { return core::sync_state_str(this->sync_state()); }

// Without a model (before setup, or disabled) the maps go by the system clock, clamped as the model's are
// (ModelSnapshot::LIMIT_US), so no time a consumer passes overflows.
int64_t NTPClient::raw_to_utc_us(int64_t raw_us) const {
  if (this->clock_ == nullptr) {
    using core::ModelSnapshot;
    return ModelSnapshot::clamp(system_now_us().us + (ModelSnapshot::clamp(raw_us) - raw_now_us()));
  }
  return this->clock_->raw_to_utc_us(raw_us);
}

int64_t NTPClient::utc_to_raw_us(int64_t utc_us) const {
  if (this->clock_ == nullptr) {
    using core::ModelSnapshot;
    return ModelSnapshot::clamp(raw_now_us() + (ModelSnapshot::clamp(utc_us) - system_now_us().us));
  }
  return this->clock_->utc_to_raw_us(utc_us);
}

uint32_t NTPClient::estimated_error_us() const {
  return this->clock_ == nullptr ? 0xFFFFFFFFu : this->clock_->error_us(raw_now_us());
}

core::ClientStatus NTPClient::status() const {
  return this->core_ ? this->core_->status(raw_now_us()) : core::ClientStatus{};
}

core::IpAddress NTPClient::selected_address() const {
  if (!this->core_)
    return {};
  int sel = this->core_->status(raw_now_us()).selected;
  int s = sel >= 0 ? this->server_of_core_(sel) : -1;
  return s >= 0 ? this->servers_[s].ep.addr : core::IpAddress{};
}

uint32_t NTPClient::reference_id() const {
  if (!this->core_)
    return 0;
  return this->selected_refid_(this->core_->status(raw_now_us()));
}

#if NTP_MAX_REFCLOCKS > 0
const char *NTPClient::refclock_state_str(int i) const {
  if (!this->core_ || i < 0 || i >= this->refclock_count_)
    return nullptr;
  const core::RefclockSource &rc = this->core_->refclock(i);
  if (rc.config().noselect)
    return "not selectable";
  if (!this->core_->refclock_estimate(i, raw_now_us()).usable)
    return "unusable";
  return rc.selected ? "selected" : rc.truechimer ? "candidate" : "falseticker";
}
#endif

#if NTP_LOG_TABLES
// Source i of the last selection as a row of the sources table (table_format.h): everything but its name.
void NTPClient::sources_row_(const core::SelectionReport &rep, int i, core::SourcesRow *r) const {
  const int64_t raw = raw_now_us();
  r->state = core::sources_state_char(core::select_state_char(rep.sources[i], rep.outcome));
#if NTP_MAX_REFCLOCKS > 0
  if (i >= core::MAX_SOURCES) {
    const core::RefclockSource &rc = this->core_->refclock(i - core::MAX_SOURCES);
    r->mode = '#';
    r->stratum = rc.config().stratum;
    r->poll = rc.config().poll;
    r->reach = rc.reach();
    if (rc.has_filtered()) {
      const core::Sample &last = rc.last_filtered();
      r->last_rx_s = double(raw - last.raw) * 1e-6;
      r->offset_us = -core::sample_offset_us(last, this->core_->model(), this->core_->epoch());
      r->measured_us = r->offset_us;
      r->error_us = last.root_dispersion_us + last.dispersion_us;
    }
  } else
#endif
  {
    const core::Source &s = this->core_->source(i);
    r->mode = '^';
    r->poll = s.poll();
    r->reach = s.reach();
    if (s.has_sample()) {  // as ntp_info's (info_core.cpp source_info())
      const core::Sample &last = s.last_sample();
      r->stratum = last.stratum;
      r->last_rx_s = double(raw - last.raw) * 1e-6;
      r->offset_us = -core::sample_offset_us(last, this->core_->model(), this->core_->epoch());
      r->measured_us = -s.last_measured_offset_us();
      r->error_us = core::sample_error_bound_us(last);
    }
  }
}

void NTPClient::select_row_(const core::SelectionReport &rep, int i, core::SelectRow *r) const {
  const int64_t raw = raw_now_us();
  const core::SourceReport &sr = rep.sources[i];
  r->state = core::select_state_char(sr, rep.outcome);
  r->eff_options = sr.options;
  r->score = sr.score;
  // The interval with the tables' sign: this clock minus the source.
  r->lo_us = -sr.offset_us - sr.distance_us;
  r->hi_us = -sr.offset_us + sr.distance_us;
#if NTP_MAX_REFCLOCKS > 0
  if (i >= core::MAX_SOURCES) {
    const core::RefclockSource &rc = this->core_->refclock(i - core::MAX_SOURCES);
    r->conf_options = rc.config().select_options();
    if (rc.has_filtered()) {
      r->last_s = double(raw - rc.last_filtered().raw) * 1e-6;
      r->leap = 'N';  // NMEA announces no leap second
    }
  } else
#endif
  {
    const core::Source &s = this->core_->source(i);
    r->conf_options = s.config().prefer ? core::SELECT_OPTION_PREFER : 0;
    if (s.has_sample()) {
      r->last_s = double(raw - s.last_sample().raw) * 1e-6;
      r->leap = s.leap() == core::LEAP_INSERT ? '+' : s.leap() == core::LEAP_DELETE ? '-' : 'N';
    }
  }
}
#endif

uint32_t NTPClient::step_generation() const { return this->clock_ == nullptr ? 0 : this->clock_->generation(); }

time_t NTPClient::timestamp_now() {
  if (this->clock_ != nullptr && this->clock_->valid()) {
    int64_t us = this->clock_->now_utc_us();
    return time_t(us >= 0 ? us / 1000000 : (us - 999999) / 1000000);
  }
  return ::time(nullptr);
}

void NTPClient::update() {
#if NTP_LOG_TABLES
  if (this->core_ == nullptr)
    return;
  this->log_tracking_(true);
#endif
}

void NTPClient::dump_config() {
  ESP_LOGCONFIG(TAG, "NTP client:");
  if (this->disabled_) {
    ESP_LOGCONFIG(TAG, "  Disabled");
    return;
  }
  for (int i = 0; i < MAX_SERVERS; i++) {
    const Server &s = this->servers_[i];
    if (!s.used || s.address == nullptr || s.core_index < 0)  // not added (an IP literal already in use)
      continue;
    ESP_LOGCONFIG(TAG, "  Server: %s:%u%s, poll %d..%d, poll target %d, filter %d, samples %d..%d%s", s.address, s.port,
                  s.cfg.prefer ? LOG_STR_LITERAL(" (prefer)") : LOG_STR_LITERAL(""), s.cfg.min_poll, s.cfg.max_poll,
                  s.cfg.poll_target, s.cfg.filter, s.cfg.min_samples, s.cfg.max_samples,
                  s.cfg.iburst ? LOG_STR_LITERAL(", iburst") : LOG_STR_LITERAL(""));
  }
#if NTP_MAX_REFCLOCKS > 0
  for (int i = 0; i < this->refclock_count_; i++) {
    const core::RefclockConfig &rc = this->refclocks_[i].cfg;
    const char refid[5] = {char(rc.reference_id >> 24), char(rc.reference_id >> 16), char(rc.reference_id >> 8),
                           char(rc.reference_id), '\0'};
    ESP_LOGCONFIG(TAG, "  Reference clock: %s, poll %d, filter %d%s%s%s%s", refid, rc.poll, rc.filter,
                  rc.prefer ? LOG_STR_LITERAL(", prefer") : LOG_STR_LITERAL(""),
                  rc.trust ? LOG_STR_LITERAL(", trust") : LOG_STR_LITERAL(""),
                  rc.require ? LOG_STR_LITERAL(", require") : LOG_STR_LITERAL(""),
                  rc.noselect ? LOG_STR_LITERAL(", noselect") : LOG_STR_LITERAL(""));
  }
#endif
  ESP_LOGCONFIG(TAG,
                "  Poll: %d..%d (log2 s); min sources: %d\n"
                "  DHCP servers: %u\n"
                "  Make step: %.3f s, first %d updates; max step: %.3f s\n"
                "  Max slew rate: %.0f ppm; max frequency: %.0f ppm\n"
                "  Holdover: %" PRId64 " s; max error: %.3f s\n"
                "  Set system time: %s",
                this->min_poll_, this->max_poll_, this->cfg_.min_sources, this->dhcp_max_,
                this->cfg_.discipline.step_threshold_us / 1e6, this->cfg_.discipline.step_limit,
                this->cfg_.discipline.max_step_us / 1e6, this->cfg_.discipline.max_slew_rate * 1e6,
                this->cfg_.discipline.max_frequency * 1e6, this->cfg_.holdover_us / SECOND_US,
                this->cfg_.max_error_us / 1e6, YESNO(this->set_system_time_));
  // Only when turned off: it is on by default.
  if (!this->save_frequency_) {
    ESP_LOGCONFIG(TAG, "  Save frequency: NO");
  }
  LOG_UPDATE_INTERVAL(this);
  for (int i = 0; i < MAX_SERVERS; i++) {
    const Server &s = this->servers_[i];
    if (!s.used || !s.dhcp)
      continue;
    char buf[core::IpAddress::TEXT_MAX];
    s.ep.format(buf, sizeof(buf));
    ESP_LOGCONFIG(TAG, "  From DHCP: %s", buf);
  }
  RealTimeClock::dump_config();
}

}  // namespace esphome::ntp

#endif

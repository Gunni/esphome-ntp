// `time: - platform: ntp`: the ESPHome glue around core::ClientCore (transport, loop(), the system clock, the saved
// frequency, DHCP option 42 servers). With set_system_time it owns the system clock from its first sync on and
// undoes another platform's writes within a second: only one component may do that (gps_pps then sets it false).
// Other components use the precise API (now_utc_us() ... step_generation(), or the lock-free precise_clock()).
#pragma once

#if defined(USE_ESP32) || defined(USE_HOST)

#include <memory>

#include "client_core.h"
#include "clock.h"
#include "esphome/components/time/real_time_clock.h"
#include "esphome/core/automation.h"
#include "esphome/core/component.h"
#include "esphome/core/defines.h"
#include "esphome/core/helpers.h"
#include "esphome/core/log.h"
#include "esphome/core/preferences.h"
#include "flash_ops.h"
#include "server_names.h"
#include "system_clock.h"
#include "transport.h"

#ifdef USE_OTA_STATE_LISTENER
#include "esphome/components/ota/ota_backend.h"
#endif

// The log tables are built at DEBUG and VERBOSE only.
#if ESPHOME_LOG_LEVEL >= ESPHOME_LOG_LEVEL_DEBUG
#define NTP_LOG_TABLES 1  // NOLINT: used in #if
#else
#define NTP_LOG_TABLES 0  // NOLINT: used in #if
#endif

namespace esphome::ntp {

namespace core {
struct SourcesRow;  // table_format.h
struct SelectRow;
}  // namespace core

// RFC 5905 7.3 refid of a server synchronized to addr: the IPv4 address, or MD5(IPv6)[0:4]. Host order; 0 if unset.
uint32_t address_refid(const core::IpAddress &addr);

class NTPClient final : public time::RealTimeClock,
                        public core::ClientListener,
                        public core::RawClock,
                        public core::RandomSource
#ifdef USE_OTA_STATE_LISTENER
    ,
                        public ota::OTAGlobalStateListener
#endif
{
 public:
  void add_server(const char *address, uint16_t port, bool prefer, int8_t min_poll, int8_t max_poll, bool iburst,
                  int poll_target = core::DEFAULT_POLL_TARGET, int filter = 0,
                  int min_samples = core::DEFAULT_MIN_SAMPLES, int max_samples = 0);
#if NTP_MAX_REFCLOCKS > 0
  // A reference clock beside the servers (gps_pps's `ntp_id`); it must outlive the client. A clock beyond the
  // NTP_MAX_REFCLOCKS slots is not added.
  void add_refclock(core::Refclock *clock, bool prefer, bool trust, bool require, bool noselect, uint32_t reference_id,
                    int8_t poll = 4, int filter = core::SampleFilter::MAX_SAMPLES);
#endif
  void set_poll_range(int8_t min_poll, int8_t max_poll) {
    this->min_poll_ = min_poll;
    this->max_poll_ = max_poll;
  }
  void set_dhcp_max_servers(uint8_t n) { this->dhcp_max_ = n; }
  void set_make_step(double threshold_us, int limit) {
    this->cfg_.discipline.step_threshold_us = threshold_us;
    this->cfg_.discipline.step_limit = limit;
  }
  void set_max_step(double us) { this->cfg_.discipline.max_step_us = us; }
  void set_max_slew_rate(double rate) { this->cfg_.discipline.max_slew_rate = rate; }
  void set_max_frequency(double f) { this->cfg_.discipline.max_frequency = f; }
  void set_holdover(uint32_t ms) { this->cfg_.holdover_us = int64_t(ms) * 1000; }
  void set_max_error(double us) { this->cfg_.max_error_us = us; }
  void set_min_sources(int n) { this->cfg_.min_sources = n; }
  void set_save_frequency(bool b) { this->save_frequency_ = b; }
  void set_set_system_time(bool b) { this->set_system_time_ = b; }
  void set_prefer_ipv6(bool b) { this->prefer_ipv6_ = b; }
  template<typename V> void set_enabled(V v) { this->enabled_ = v; }

  template<typename F> void add_on_sync_lost_callback(F &&cb) { this->sync_lost_callback_.add(std::forward<F>(cb)); }
  template<typename F> void add_on_step_callback(F &&cb) { this->step_callback_.add(std::forward<F>(cb)); }

  // Called whenever state_str(), is_synchronized(), is_paused() or the selected server may have
  // changed (ntp_info's event-driven entities).
  template<typename F> void add_on_state_callback(F &&cb) { this->state_callback_.add(std::forward<F>(cb)); }

  void setup() override;
  void loop() override;
  void update() override;  // logs the status line (update_interval); the entities are ntp_info's
  void dump_config() override;
  float get_setup_priority() const override { return setup_priority::AFTER_WIFI; }
  time_t timestamp_now() override;

  void pause();
  void resume();

  bool is_synchronized() const;  // SYNCED or HOLDOVER
  core::SyncState sync_state() const {
    return this->core_ ? this->core_->state() : core::SyncState::SYNC_STATE_UNSYNCED;
  }
  // The sync state only (unsynced while disabled); the operating mode is is_paused().
  const char *state_str() const;
  bool is_paused() const { return this->paused_; }
  int64_t now_utc_us() const { return this->raw_to_utc_us(raw_now_us()); }
  int64_t raw_to_utc_us(int64_t raw_us) const;
  int64_t utc_to_raw_us(int64_t utc_us) const;
  uint32_t estimated_error_us() const;
  // For ntp_server: the core's status (stratum is upstream + 1), the selected server's address (unset: none, or a
  // reference clock), the refid a server synced to this clock sends (0: none) and the raw time of the last update.
  core::ClientStatus status() const;
  core::IpAddress selected_address() const;
  uint32_t reference_id() const;
#if NTP_MAX_REFCLOCKS > 0
  // Reference clock i's standing in the selection, in ntp_info's words; nullptr: no such clock.
  const char *refclock_state_str(int i) const;
#endif
  int64_t last_update_raw() const { return this->core_ ? this->core_->model().raw0 : 0; }
#if NTP_HAS_SERVED
  // An ntp_server serves this clock: servers that follow this device, or are it, are then not used.
  void set_served(bool served) {
    this->served_ = served;
    if (this->core_)
      this->core_->set_serving(served);
  }
  // What the ntp_server published about this clock, each time it publishes: its replies are known by it.
  void note_served(const core::ServedInfo &info, int64_t raw) {
    if (this->core_)
      this->core_->note_served(info, raw);
  }
#endif
  uint32_t step_generation() const;
  // Read-only, for ntp_info: the core (nullptr when disabled or before setup) and the servers by slot (`servers:` in
  // order, then DHCP's). A slot's core index is -1 when empty, its name nullptr for a DHCP server.
  static constexpr int SERVER_SLOTS = Transport::SLOTS;
  const core::ClientCore *client_core() const { return this->core_.get(); }
  int server_source(int slot) const {
    return slot >= 0 && slot < SERVER_SLOTS && this->servers_[slot].used ? this->servers_[slot].core_index : -1;
  }
  core::IpAddress server_address(int slot) const {
    return slot >= 0 && slot < SERVER_SLOTS ? this->servers_[slot].ep.addr : core::IpAddress{};
  }
  const char *server_name(int slot) const {
    return slot >= 0 && slot < SERVER_SLOTS ? this->servers_[slot].address : nullptr;
  }
  // Lock-free for any task; valid after setup() (nullptr when disabled).
  const core::PreciseClock *precise_clock() const { return this->clock_.get(); }

  int64_t raw_us() const override { return raw_now_us(); }
  uint32_t next_u32() override { return random_uint32(); }

  void on_state(core::SyncState from, core::SyncState to) override;
  void on_step(double step_us) override;
  void on_refused_step(double offset_us) override;
  void on_discipline_restart() override;
  void on_leap(double step_us) override;
  void on_refused_time(core::UtcUs utc) override;

#ifdef USE_OTA_STATE_LISTENER
  // No lookups or requests while an OTA runs; after an error or abort the overdue ones go at once.
  void on_ota_global_state(ota::OTAState state, float progress, uint8_t error, ota::OTAComponent *comp) override;
#endif

 protected:
  struct Server {
    const char *address{nullptr};  // nullptr for a DHCP server
    uint16_t port{123};
    core::SourceConfig cfg{};
    Endpoint ep{};
    int core_index{-1};
    bool dhcp{false};
    bool used{false};
#ifdef NTP_WATCH_FLASH_OPS
    int64_t sent_raw{0};  // when the last request left (its T1): a flash write that ended since spoils the reply
#endif
    // address_refid() of refid_addr: worked out again only when the address changes (an MD5 for IPv6).
    mutable core::IpAddress refid_addr{};
    mutable uint32_t refid{0};
  };
  static constexpr int MAX_SERVERS = Transport::SLOTS;

  // One-caller helpers are `ESPHOME_ALWAYS_INLINE inline` in the .cpp files, so splitting them costs no flash.
  void load_drift_();
  void add_configured_servers_(int64_t raw);
#ifdef USE_NTP_DHCP
  void request_dhcp_servers_();
#endif
  void tick_(int64_t raw);
  void log_leap_status_(const core::ClientStatus &st);
  void update_online_(int64_t raw, bool connected);
  void receive_();
  void send_due_(int64_t raw);
  void follow_system_clock_(bool step);
  void scan_dhcp_(int64_t raw);
#if defined(USE_NTP_DHCP) || defined(NTP_TEST_TRANSPORT)
  void update_dhcp_servers_(const core::IpAddress *seen, int n, int64_t raw);
  void drop_gone_dhcp_servers_(const core::IpAddress *seen, int n, int64_t raw);
  void add_new_dhcp_servers_(const core::IpAddress *seen, int n, int64_t raw);
#endif
#ifdef NTP_TEST_TRANSPORT
  friend struct DhcpLease;  // the glue tests hand in a lease
#endif
  void handle_names_(int64_t raw, bool connected);
  void apply_name_outcome_(const core::ServerNames::Outcome &o, int64_t raw);
  // The latest selection, when an NTP source's new sample started it, for the replacement of bad sources.
  void tell_names_of_selection_(int64_t raw);
  void update_local_refids_();
  uint32_t server_refid_(int slot) const;
  uint32_t selected_refid_(const core::ClientStatus &st) const;
#if NTP_HAS_SERVED
  void check_loops_();
#endif
  void save_frequency_if_due_(int64_t raw);
  bool owns_clock_() const;
  int server_of_core_(int core_index) const;
  // Whether a server other than slot `self` (-1: none) already has `addr`: its address, or the IP literal it is
  // configured with (taken before any name resolves: a literal is added at once).
  bool address_in_use_(int self, const core::IpAddress &addr) const;
  void notify_state_() { this->state_callback_.call(); }

  core::ClientConfig cfg_{};
  int8_t min_poll_{6};
  int8_t max_poll_{10};
  uint8_t dhcp_max_{0};
  bool save_frequency_{true};
  bool set_system_time_{true};
  bool prefer_ipv6_{true};
  TemplatableFn<bool> enabled_{};

  Server servers_[MAX_SERVERS]{};
  int server_count_{0};
  core::ServerNames names_{};
  uint32_t names_told_selection_{0};  // SelectionReport::count of the last selection the names were told of
  // Per source (core index): the bad selections in a row the name handling has counted (the glue tests read it).
  struct BadCounts {
    const NTPClient *client;
    int operator[](int core_index) const {
      const int slot = this->client->server_of_core_(core_index);
      return slot >= 0 ? this->client->names_.bad_count(slot) : 0;
    }
  } bad_{this};
#if NTP_MAX_REFCLOCKS > 0
  struct Refclock {
    core::Refclock *clock{nullptr};
    core::RefclockConfig cfg{};
  };
#endif
  static constexpr int MAX_SELECTION = core::MAX_SOURCES + core::MAX_REFCLOCKS;
  void log_selection_();
  void log_selection_messages_(const core::SelectionReport &rep);
  void log_source_warnings_(const core::SelectionReport &rep);
  void log_selected_(const core::SelectionReport &rep);
  void log_selection_failure_(const core::SelectionReport &rep);
  void log_no_majority_(const core::SelectionReport &rep);
#if NTP_LOG_TABLES
  // The tables, one line per loop() (a full table is up to 2 * MAX_SELECTION + 3 lines: logged at once they would
  // block on the logger's UART). table_line_: the next line (-1: none); a new selection starts them over.
  void log_table_line_(const core::SelectionReport &rep);
  void log_table_row_(const core::SelectionReport &rep, int i, bool select, bool debug) const;
  void sources_row_(const core::SelectionReport &rep, int i, core::SourcesRow *r) const;
  void select_row_(const core::SelectionReport &rep, int i, core::SelectRow *r) const;
  int table_line_{-1};
  bool table_debug_{false};
  void log_tracking_(bool debug) const;
#endif
  // A slot's source is a new one (a DHCP server left, or its name moved): forget what was logged of the old one.
  void forget_logged_(int slot, int core_index);
  // A source as the log names it: "192.0.2.1 (ha.local)", "10.0.0.2" (a DHCP server, or a
  // literal), "ha.local" (not resolved yet), or a reference clock's reference ID ("PPS0"). index: in the selection.
  void source_name_(int index, char *buf, size_t len, bool with_address = true) const;
  uint32_t logged_selection_{0};  // SelectionReport::count of the last one looked at
  int logged_selected_{-1};
#if NTP_LOG_TABLES
  char logged_state_[MAX_SELECTION]{};  // the selection table's state character, as last logged
#endif
  uint8_t reported_[MAX_SELECTION]{};
  bool reported_no_majority_{false};
  bool loss_report_due_{false};  // a selection was lost, and why has not been logged yet
  // The first selection's failure was logged, or there was a selection: no "never selected" message is owed.
  bool first_failure_reported_{false};
  bool step_pending_{false};  // on_step's line comes after the selection's "System clock wrong by"
  double step_us_{0.0};
#if NTP_MAX_REFCLOCKS > 0
  Refclock refclocks_[core::MAX_REFCLOCKS]{};
  int refclock_count_{0};
#endif
  std::unique_ptr<core::ClientCore> core_;
  std::unique_ptr<core::ModelClock> clock_;
  std::unique_ptr<Transport> transport_;
  bool disabled_{false};
  bool paused_{false};
#ifdef USE_OTA_STATE_LISTENER
  bool ota_running_{false};
#endif
#if NTP_HAS_SERVED
  bool served_{false};
#endif
  bool transport_open_{false};
  SystemClockFollower system_clock_;
  bool sync_pending_{false};  // on_time_sync is owed (fired from loop() after the system clock is set)
  // The listener's events, latched while the core runs and fired from loop() once it has returned (an automation
  // may call back into the client, and ntp_info reads the state the core ended in).
  bool step_event_{false};  // on_step: steps (and leap seconds) since, summed in step_event_us_
  double step_event_us_{0.0};
  bool sync_lost_event_{false};
  bool state_event_{false};
  void fire_events_();
  int64_t last_tick_raw_{0};
  uint8_t last_leap_logged_{0};
  bool leap_set_{false};      // "System clock status set to insert/delete leap second" was logged
  bool leap_applied_{false};  // ... and the leap second was applied since
#if NTP_HAS_SERVED
  core::IpAddress local_addrs_[core::SourceContext::MAX_LOCAL_REFIDS]{};
  uint32_t local_refids_[core::SourceContext::MAX_LOCAL_REFIDS]{};
  int local_count_{0};
  uint8_t loop_logged_{0};  // one bit per server slot
  static_assert(MAX_SERVERS <= 8, "loop_logged_ has 8 bits");
#endif
  int64_t last_dhcp_scan_raw_{0};
  int64_t synced_since_raw_{-1};
  int64_t last_save_raw_{-1};
  float saved_freq_ppm_{NAN};

  ESPPreferenceObject drift_pref_;
  LazyCallbackManager<void()> sync_lost_callback_;
  LazyCallbackManager<void(int64_t)> step_callback_;
  LazyCallbackManager<void()> state_callback_;
};

}  // namespace esphome::ntp

#endif

// The NTP responder's core (plain C++17, no allocation). handle() and stamp_transmit() run in the transport's
// receive context (lwip_core), publish() in the main loop; what handle() reads that changes is lock-free
// (PreciseClocks, a SeqLock<SourceInfo>, atomic last-seen seconds).
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

#include "esphome/components/ntp/clock.h"
#include "esphome/components/ntp/ip_address.h"
#include "esphome/components/ntp/ntp_packet.h"
#include "esphome/components/ntp/random_source.h"
#include "esphome/components/ntp/seqlock.h"
#include "esphome/components/ntp/thread_safety.h"

namespace esphome::ntp_server::core {

namespace ntpc = esphome::ntp::core;

struct Address : ntpc::IpAddress {
  uint16_t port{0};

  static Address v4(uint32_t ipv4_network_order, uint16_t port);
  // For rate limiting: the IPv4 address, or the IPv6 /64 (a host usually owns its whole /64).
  bool same_client(const Address &o) const;
};

// 1 µs rounded up to a power of two: 2^-19 s, as precision_from_us(1.0) gives it.
constexpr int8_t RAW_CLOCK_PRECISION = -19;

struct SourceInfo {
  uint8_t clock{0};  // which clock to read: 0 none (unsynchronized), else 1..MAX_CLOCKS (init order)
  uint8_t stratum{ntpc::STRATUM_UNSYNCHRONIZED};
  uint8_t leap{ntpc::LEAP_UNSYNCHRONIZED};  // LEAP_NONE, or the source's leap warning (LEAP_INSERT / LEAP_DELETE)
  int8_t precision{RAW_CLOCK_PRECISION};
  uint32_t reference_id{0};
  // RFC 5905's totals to the primary source. A reference clock: delay 0, its error bound added per request. An ntp
  // client: ClientStatus's, without its error bound (a root distance, which would count the delays twice).
  uint32_t root_delay_us{0};
  uint32_t root_dispersion_us{0};
  bool clock_error_in_dispersion{true};
  int64_t reference_raw{0};  // raw time of the clock's last update (-> reference timestamp)
};

struct ServerConfig {
  bool answer_when_unsynchronized{true};  // false: stay silent until synced
  int64_t rate_interval_us{2000000};      // a client earns one request per interval ...
  int rate_burst{8};                      // ... and may save up this many
  int max_clients{32};                    // clients tracked at the same time, <= MAX_CLIENTS; when full, the one
                                          // seen longest ago gives up its slot
  int64_t client_idle_us{64000000};       // a client silent this long no longer counts as active
};

constexpr int MAX_CLIENTS = 64;
// A request over the limit is answered with probability 1 / 2^RATE_LEAK_SHIFT, so that a host that spoofs the address
// of a client cannot keep that client from getting the time.
constexpr int RATE_LEAK_SHIFT = 2;
// A request stamped less than this after a flash write or erase ended may carry a late receive stamp
// (ntp/flash_ops.h): it is not answered.
constexpr int64_t FLASH_OP_SETTLE_US = 5000;
constexpr int64_t NO_FLASH_OP = INT64_MIN;
constexpr int MAX_CLOCKS = 3;  // e.g. GPS, an ntp client, the local system clock

enum class Action : uint8_t { ACTION_REPLY, ACTION_KOD, ACTION_DROP };

enum class DropReason : uint8_t {
  DROP_REASON_NONE,
  DROP_REASON_BAD_LENGTH,   // not 48 bytes: nothing after the header
  DROP_REASON_BAD_VERSION,  // not 1..4
  DROP_REASON_NOT_CLIENT,   // mode other than 3 (no symmetric, control or private modes: no state, no amplification)
  DROP_REASON_UNSYNCED,     // not synchronized and answer_when_unsynchronized is false
  DROP_REASON_RATE,         // over the limit, KoD already sent this interval
  DROP_REASON_NO_CLOCK,     // the selected clock isn't there (setup not done)
  DROP_REASON_FLASH_OP,     // stamped right after a flash write or erase, which held the stamp up (ESP32)
};

struct ServerStats {
  std::atomic<uint32_t> requests{0}, replies{0}, kods{0}, dropped{0};
  std::atomic<uint32_t> evicted{0};  // clients that lost their slot (and rate-limit state) to a new one
};

class RateLimiter {
 public:
  // In setup(), before the transport delivers requests (it registers its callback afterwards). rng must outlive
  // the limiter.
  void init(const ServerConfig &cfg, ntpc::RandomSource *rng) NTP_NO_THREAD_SAFETY_ANALYSIS;
  // REPLY: within the limit, or over it and picked at random (RATE_LEAK_SHIFT). KOD: over it, send a RATE kiss.
  // DROP: over it (kiss already sent). *evicted: a known client lost its slot to this one.
  Action check(const Address &a, int64_t raw, DropReason *why, bool *evicted = nullptr) NTP_REQUIRES(ntp::lwip_core);
  // Clients seen within client_idle; safe to call from another thread than check() (it reads only seen_s_).
  int active(int64_t raw) const;

 private:
  struct Entry {
    Address addr{};
    bool used{false};
    double tokens{0.0};
    int64_t last_raw{0};
    int64_t last_kod_raw{INT64_MIN / 2};
  };
  Entry &slot_for_(const Address &address, int64_t raw, bool *evicted) NTP_REQUIRES(ntp::lwip_core);
  Action take_token_(Entry &entry, int64_t raw, DropReason *why) NTP_REQUIRES(ntp::lwip_core);

  ServerConfig cfg_{};
  ntpc::RandomSource *rng_{nullptr};
  Entry table_[MAX_CLIENTS] NTP_GUARDED_BY(ntp::lwip_core){};
  // Per slot: the second (of raw) it was last used in, plus 1; 0 = free. Written by check(), read by active().
  std::atomic<uint32_t> seen_s_[MAX_CLIENTS]{};
};

class Responder {
 public:
  // The clocks SourceInfo::clock 1, 2, 3 refers to (any may be null). In setup(), as RateLimiter::init().
  void init(const ServerConfig &cfg, ntpc::RandomSource *rng, const ntpc::PreciseClock *c1,
            const ntpc::PreciseClock *c2 = nullptr,
            const ntpc::PreciseClock *c3 = nullptr) NTP_NO_THREAD_SAFETY_ANALYSIS;
  void publish(const SourceInfo &info) NTP_REQUIRES(ntp::main_loop) { this->info_.store(info); }
  SourceInfo info() const { return this->info_.load(); }

  // Builds the reply into out (NTP_PACKET_SIZE bytes) for REPLY and KOD, without the transmit stamp. A request
  // stamped before raw_flash_end + FLASH_OP_SETTLE_US (ntp::last_flash_op_end_us()) is dropped first.
  Action handle(const uint8_t *req, size_t len, int64_t raw_rx, const Address &from, uint8_t *out,
                DropReason *why = nullptr, int64_t raw_flash_end = NO_FLASH_OP) NTP_REQUIRES(ntp::lwip_core);
  // Writes the transmit timestamp. False (the reply counts as dropped) when the clock was stepped since handle()
  // read the receive stamp: the two stamps would be on two timelines.
  bool stamp_transmit(uint8_t *out, int64_t raw_tx) NTP_REQUIRES(ntp::lwip_core);
  // For a reply that handle() returned and the transport then could not send (no buffer, or the send failed): it
  // counts as dropped, as in stamp_transmit().
  void reply_not_sent() NTP_REQUIRES(ntp::lwip_core);

  const ServerStats &stats() const { return this->stats_; }
  int active_clients(int64_t raw) const { return this->limiter_.active(raw); }

 private:
  const ntpc::PreciseClock *clock_for_(uint8_t which) const;
  // The clock a request is answered from, and whether it is synchronized. A reason other than NONE: no reply.
  DropReason pick_clock_(const SourceInfo &info, const ntpc::PreciseClock **clock, bool *synced) const;
  void fill_reply_(ntpc::Packet *p, Action action, const SourceInfo &info, const ntpc::PreciseClock &clock,
                   int64_t raw_rx, bool synced);

  ServerConfig cfg_{};
  const ntpc::PreciseClock *clocks_[MAX_CLOCKS]{};
  ntpc::SeqLockWriter<SourceInfo> info_{};
  RateLimiter limiter_{};
  ServerStats stats_{};
  // The reply being built (handle and stamp_transmit run on the same thread).
  const ntpc::PreciseClock *last_clock_ NTP_GUARDED_BY(ntp::lwip_core){nullptr};
  uint32_t last_generation_ NTP_GUARDED_BY(ntp::lwip_core){0};  // last_clock_'s generation before the receive stamp
  Action last_action_ NTP_GUARDED_BY(ntp::lwip_core){Action::ACTION_DROP};
};

// Events per second between two calls, for a count that only grows.
class RatePerSecond {
 public:
  // Sets *rate to the rate since the previous call. False, with *rate unchanged, for the first call (there is no
  // previous one) and when no time passed or raw went backwards.
  bool update(uint32_t count, int64_t raw, double *rate) {
    const bool first = !this->primed_;
    const double seconds = double(raw - this->last_raw_) * 1e-6;
    const uint32_t events = count - this->last_count_;
    this->primed_ = true;
    this->last_count_ = count;
    this->last_raw_ = raw;
    if (first || seconds <= 0)
      return false;
    *rate = double(events) / seconds;
    return true;
  }

 private:
  bool primed_{false};
  uint32_t last_count_{0};
  int64_t last_raw_{0};
};

// Whether the system clock has been set. A device without an RTC boots at 1970, and that clock must not be served as
// synchronized. The clock counts as set once it reads at or after min_utc_us (the firmware's build time, the same
// floor the ntp client and gps_pps use), and stays set from then on. Main loop only.
class ClockSetLatch {
 public:
  explicit ClockSetLatch(int64_t min_utc_us = 0) : min_utc_us_(min_utc_us) {}
  void set_min_utc_us(int64_t min_utc_us) { this->min_utc_us_ = min_utc_us; }
  // utc_us: the system clock now. True once it has read min_utc_us or later.
  bool update(int64_t utc_us) {
    if (!this->set_ && utc_us >= this->min_utc_us_)
      this->set_ = true;
    return this->set_;
  }
  bool is_set() const { return this->set_; }

 private:
  int64_t min_utc_us_;
  bool set_{false};
};

// log2 of a precision in µs, rounded up, as the packet's precision field (e.g. 0.9 µs -> -20, 1 µs -> -19, 4 µs ->
// -17); 0 or less -> -20.
int8_t precision_from_us(double us);

}  // namespace esphome::ntp_server::core

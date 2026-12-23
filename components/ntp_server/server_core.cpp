#include "server_core.h"

#include <cmath>
#include <cstring>

namespace esphome::ntp_server::core {

Address Address::v4(uint32_t ipv4_network_order, uint16_t port) {
  Address a;
  a.family = 4;
  std::memcpy(a.bytes, &ipv4_network_order, 4);
  a.port = port;
  return a;
}

bool Address::same_client(const Address &o) const {
  if (this->family != o.family)
    return false;
  return std::memcmp(this->bytes, o.bytes, this->family == 4 ? 4 : 8) == 0;
}

int8_t precision_from_us(double us) {
  if (!(us > 0.0))
    return -20;
  double l = std::ceil(std::log2(us * 1e-6));
  if (l < -30)
    l = -30;
  if (l > 0)
    l = 0;
  return int8_t(l);
}

void RateLimiter::init(const ServerConfig &cfg, ntpc::RandomSource *rng) {
  this->cfg_ = cfg;
  this->rng_ = rng;
  if (this->cfg_.max_clients < 1)
    this->cfg_.max_clients = 1;
  if (this->cfg_.max_clients > MAX_CLIENTS)
    this->cfg_.max_clients = MAX_CLIENTS;
  for (auto &e : this->table_)
    e = Entry{};
  for (auto &s : this->seen_s_)
    s.store(0, std::memory_order_relaxed);
}

namespace {
// raw (µs, >= 0) in whole seconds, plus 1 so that 0 can mean "never".
uint32_t seen_stamp(int64_t raw) { return uint32_t((raw > 0 ? raw : 0) / 1000000) + 1; }
}  // namespace

int RateLimiter::active(int64_t raw) const {
  const uint32_t now = seen_stamp(raw);
  const int64_t idle_s = this->cfg_.client_idle_us / 1000000;
  int n = 0;
  for (int i = 0; i < this->cfg_.max_clients; i++) {
    const uint32_t seen = this->seen_s_[i].load(std::memory_order_relaxed);
    if (seen != 0 && int64_t(now) - int64_t(seen) <= idle_s)
      n++;
  }
  return n;
}

inline RateLimiter::Entry &RateLimiter::slot_for_(const Address &address, int64_t raw, bool *evicted) {
  Entry *free_slot = nullptr;
  Entry *oldest = nullptr;
  for (int i = 0; i < this->cfg_.max_clients; i++) {
    Entry &entry = this->table_[i];
    if (!entry.used) {
      if (free_slot == nullptr)
        free_slot = &entry;
      continue;
    }
    if (entry.addr.same_client(address))
      return entry;
    if (oldest == nullptr || entry.last_raw < oldest->last_raw)
      oldest = &entry;
  }
  // The evicted client only loses its rate-limit state; it is served as a new one.
  Entry &entry = free_slot != nullptr ? *free_slot : *oldest;
  if (evicted != nullptr)
    *evicted = free_slot == nullptr && raw - entry.last_raw <= this->cfg_.client_idle_us;
  entry = Entry{};
  entry.used = true;
  entry.addr = address;
  entry.tokens = double(this->cfg_.rate_burst);
  entry.last_raw = raw;
  return entry;
}

inline Action RateLimiter::take_token_(Entry &entry, int64_t raw, DropReason *why) {
  if (this->cfg_.rate_interval_us > 0) {
    double earned = double(raw - entry.last_raw) / double(this->cfg_.rate_interval_us);
    if (earned > 0)
      entry.tokens += earned;
    if (entry.tokens > double(this->cfg_.rate_burst))
      entry.tokens = double(this->cfg_.rate_burst);
  } else {
    entry.tokens = 1.0;
  }
  entry.last_raw = raw;
  if (entry.tokens >= 1.0) {
    entry.tokens -= 1.0;
    return Action::ACTION_REPLY;
  }
  if ((this->rng_->next_u32() & ((1u << RATE_LEAK_SHIFT) - 1)) == 0)
    return Action::ACTION_REPLY;
  if (raw - entry.last_kod_raw >= this->cfg_.rate_interval_us) {
    entry.last_kod_raw = raw;
    return Action::ACTION_KOD;
  }
  *why = DropReason::DROP_REASON_RATE;
  return Action::ACTION_DROP;
}

Action RateLimiter::check(const Address &a, int64_t raw, DropReason *why, bool *evicted) {
  Entry &entry = this->slot_for_(a, raw, evicted);
  entry.addr.port = a.port;
  this->seen_s_[&entry - this->table_].store(seen_stamp(raw), std::memory_order_relaxed);
  return this->take_token_(entry, raw, why);
}

void Responder::init(const ServerConfig &cfg, ntpc::RandomSource *rng, const ntpc::PreciseClock *c1,
                     const ntpc::PreciseClock *c2, const ntpc::PreciseClock *c3) {
  this->cfg_ = cfg;
  this->clocks_[0] = c1;
  this->clocks_[1] = c2;
  this->clocks_[2] = c3;
  this->limiter_.init(cfg, rng);
  this->info_.store(SourceInfo{});
}

const ntpc::PreciseClock *Responder::clock_for_(uint8_t which) const {
  return which >= 1 && which <= MAX_CLOCKS ? this->clocks_[which - 1] : nullptr;
}

namespace {
ntpc::NtpTimestamp utc_us_to_ntp(int64_t utc_us) { return ntpc::unix_ns_to_ntp(ntpc::to_unix_ns(ntpc::UtcUs{utc_us})); }
}  // namespace

namespace {
// Cheap checks first: nothing about a malformed packet costs a rate-limit slot. NONE: *q is the request.
DropReason check_request(const uint8_t *req, size_t len, ntpc::Packet *q) {
  if (len != ntpc::NTP_PACKET_SIZE)
    return DropReason::DROP_REASON_BAD_LENGTH;
  ntpc::decode(req, len, *q);
  if (q->version < 1 || q->version > 4)
    return DropReason::DROP_REASON_BAD_VERSION;
  if (q->mode != ntpc::Mode::MODE_CLIENT)
    return DropReason::DROP_REASON_NOT_CLIENT;
  return DropReason::DROP_REASON_NONE;
}
}  // namespace

inline DropReason Responder::pick_clock_(const SourceInfo &info, const ntpc::PreciseClock **clock, bool *synced) const {
  *clock = this->clock_for_(info.clock);
  *synced = *clock != nullptr && info.stratum < ntpc::STRATUM_UNSYNCHRONIZED;
  if (!*synced && !this->cfg_.answer_when_unsynchronized)
    return DropReason::DROP_REASON_UNSYNCED;
  if (*clock == nullptr) {
    // Unsynchronized: answer from whichever clock exists (the time is a hint only; LI 3 says so).
    for (const auto *c : this->clocks_) {
      if (*clock == nullptr)
        *clock = c;
    }
    if (*clock == nullptr)
      return DropReason::DROP_REASON_NO_CLOCK;
  }
  return DropReason::DROP_REASON_NONE;
}

inline void Responder::fill_reply_(ntpc::Packet *p, Action action, const SourceInfo &info,
                                   const ntpc::PreciseClock &clock, int64_t raw_rx, bool synced) {
  if (action == Action::ACTION_KOD) {
    // RFC 5905 7.4: stratum 0, the kiss code in the refid, LI 3; timestamps as in a normal reply.
    p->leap = ntpc::LEAP_UNSYNCHRONIZED;
    p->stratum = ntpc::STRATUM_KOD;
    p->reference_id = ntpc::KISS_RATE;
    p->precision = info.precision;
    this->stats_.kods.fetch_add(1, std::memory_order_relaxed);
  } else if (synced) {
    p->leap = info.leap;
    p->stratum = info.stratum;
    p->precision = info.precision;
    p->reference_id = info.reference_id;
    p->root_delay = ntpc::s_to_ntp_short(double(info.root_delay_us) * 1e-6);
    double disp_us = double(info.root_dispersion_us);
    if (info.clock_error_in_dispersion)
      disp_us += double(clock.error_us(raw_rx));
    p->root_dispersion = ntpc::s_to_ntp_short(disp_us * 1e-6);
    // Never later than this request's receive time: a reference timestamp after the transmit timestamp is
    // something clients reject (RFC 5905 packet test 7).
    const int64_t ref_raw = info.reference_raw < raw_rx ? info.reference_raw : raw_rx;
    p->reference_ts = info.reference_raw != 0 ? utc_us_to_ntp(clock.raw_to_utc_us(ref_raw)) : ntpc::NtpTimestamp{};
    this->stats_.replies.fetch_add(1, std::memory_order_relaxed);
  } else {
    p->leap = ntpc::LEAP_UNSYNCHRONIZED;
    p->stratum = ntpc::STRATUM_UNSYNCHRONIZED;
    p->precision = info.precision;
    p->reference_id = 0;
    p->root_dispersion = ntpc::s_to_ntp_short(16.0);
    this->stats_.replies.fetch_add(1, std::memory_order_relaxed);
  }
}

Action Responder::handle(const uint8_t *req, size_t len, int64_t raw_rx, const Address &from, uint8_t *out,
                         DropReason *why, int64_t raw_flash_end) {
  DropReason dummy = DropReason::DROP_REASON_NONE;
  if (why == nullptr)
    why = &dummy;
  *why = DropReason::DROP_REASON_NONE;
  this->stats_.requests.fetch_add(1, std::memory_order_relaxed);
  auto drop = [&](DropReason r) {
    *why = r;
    this->stats_.dropped.fetch_add(1, std::memory_order_relaxed);
    return Action::ACTION_DROP;
  };

  ntpc::Packet q;
  const DropReason malformed = check_request(req, len, &q);
  if (malformed != DropReason::DROP_REASON_NONE)
    return drop(malformed);
  // A receive stamp late by a flash operation: no reply, and no rate-limit token spent.
  if (raw_flash_end > raw_rx - FLASH_OP_SETTLE_US)
    return drop(DropReason::DROP_REASON_FLASH_OP);

  const SourceInfo info = this->info_.load();
  const ntpc::PreciseClock *clock = nullptr;
  bool synced = false;
  const DropReason no_clock = this->pick_clock_(info, &clock, &synced);
  if (no_clock != DropReason::DROP_REASON_NONE)
    return drop(no_clock);

  DropReason rl = DropReason::DROP_REASON_NONE;
  bool evicted = false;
  Action act = this->limiter_.check(from, raw_rx, &rl, &evicted);
  if (evicted)
    this->stats_.evicted.fetch_add(1, std::memory_order_relaxed);
  if (act == Action::ACTION_DROP)
    return drop(rl);
  ntpc::Packet p;
  p.version = q.version;
  p.mode = ntpc::Mode::MODE_SERVER;
  p.poll = q.poll;
  p.origin_ts = q.transmit_ts;
  // Before the receive stamp: a step from here on shows in stamp_transmit(), which then drops the reply.
  const uint32_t generation = clock->generation();
  p.receive_ts = utc_us_to_ntp(clock->raw_to_utc_us(raw_rx));
  p.transmit_ts = ntpc::NtpTimestamp{};
  this->fill_reply_(&p, act, info, *clock, raw_rx, synced);
  ntpc::encode(p, out);
  this->last_clock_ = clock;
  this->last_generation_ = generation;
  this->last_action_ = act;
  return act;
}

void Responder::reply_not_sent() {
  (this->last_action_ == Action::ACTION_KOD ? this->stats_.kods : this->stats_.replies)
      .fetch_sub(1, std::memory_order_relaxed);
  this->stats_.dropped.fetch_add(1, std::memory_order_relaxed);
  this->last_clock_ = nullptr;
}

bool Responder::stamp_transmit(uint8_t *out, int64_t raw_tx) {
  if (this->last_clock_ == nullptr)
    return false;
  const int64_t utc = this->last_clock_->raw_to_utc_us(raw_tx);
  if (this->last_clock_->generation() != this->last_generation_) {
    // Stepped between the two stamps (generation read after the transmit stamp, so a step during it counts too).
    this->reply_not_sent();
    return false;
  }
  const uint64_t ts = utc_us_to_ntp(utc).bits;
  for (int i = 0; i < 8; i++)
    out[40 + i] = uint8_t(ts >> (56 - 8 * i));
  return true;
}

}  // namespace esphome::ntp_server::core

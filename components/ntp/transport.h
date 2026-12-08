// UDP transport for the NTP client: requests, replies with receive stamps on the raw clock, name lookups. Not
// ESPHome's socket component: the receive stamp is the measurement, and a socket read from the main loop would
// carry the loop's latency. lwIP's raw API stamps in the tcpip thread (ESP-IDF); on the host the kernel stamps.
#pragma once

#include <cstddef>
#include <cstdint>

#include "core_config.h"
#include "ip_address.h"
#include "random_source.h"

struct msghdr;  // <sys/socket.h>, for kernel_rx_stamp_us() (host)

namespace esphome::ntp {

struct Endpoint {
  core::IpAddress addr{};
  uint16_t port{0};
  bool valid() const { return this->addr.valid() && this->port != 0; }
  bool operator==(const Endpoint &o) const { return this->addr == o.addr && this->port == o.port; }
  // The address only ("a.b.c.d" or RFC 5952 IPv6), into buf (core::IpAddress::TEXT_MAX bytes).
  void format(char *buf, size_t len) const { this->addr.format(buf, len); }
};

struct RxPacket {
  static constexpr size_t MAX = 96;  // more than the header, so a longer packet shows as one
  Endpoint from{};
  int8_t slot{-1};  // the server slot whose socket (source port) it arrived on
  int64_t raw_rx{0};
  uint8_t len{0};
  uint8_t data[MAX]{};
};

enum class ResolveState : uint8_t {
  RESOLVE_STATE_IDLE,
  RESOLVE_STATE_PENDING,
  RESOLVE_STATE_DONE,
  RESOLVE_STATE_FAILED
};

// The lookups of one name, one family at a time: the preferred, then the other when it gives nothing. Not lwIP's
// two-family lookups: they answer from the cache with the other family's address (dns_gethostbyname_addrtype), so
// "prefer IPv6" got a cached IPv4 address until its TTL ran out.
class FamilyOrder {
 public:
  void start(bool v6_first) {
    this->n_ = 0;
    this->i_ = 0;
    const uint8_t order[2] = {uint8_t(v6_first ? 6 : 4), uint8_t(v6_first ? 4 : 6)};
    for (uint8_t f : order) {
      if ((f == 4 && NTP_HAS_IPV4) || (f == 6 && NTP_HAS_IPV6))
        this->fam_[this->n_++] = f;
    }
  }
  // The family to ask next (4 or 6); 0 when both have been asked.
  uint8_t next() { return this->i_ < this->n_ ? this->fam_[this->i_++] : 0; }
  bool more() const { return this->i_ < this->n_; }

 private:
  uint8_t fam_[2]{};
  uint8_t n_{0};
  uint8_t i_{0};
};

// The addresses one name resolved to, in the resolver's order, up to MAX (one with today's resolvers).
struct ResolvedAddresses {
  static constexpr int MAX = 16;
  core::IpAddress addr[MAX]{};
  uint8_t count{0};
  // Appends a, unless it is unset, already in the list, or the list is full.
  void add(const core::IpAddress &a) {
    if (!a.valid() || this->count >= MAX || this->contains(a))
      return;
    this->addr[this->count++] = a;
  }
  bool contains(const core::IpAddress &a) const {
    for (int i = 0; i < this->count; i++) {
      if (this->addr[i] == a)
        return true;
    }
    return false;
  }
};

class Transport {
 public:
  static constexpr int SLOTS = 8;

  virtual ~Transport() = default;
  // The source of the ephemeral ports (before open(); must outlive the transport).
  virtual void set_random(core::RandomSource *rng) = 0;
  virtual bool open() = 0;
  virtual void close() = 0;
  // Sends from the slot's socket; *raw_t1: the raw clock right before the packet goes to the stack. RFC 9109:
  // each slot binds a separate random source port (core::pick_ephemeral_port), never 123, never shared.
  virtual bool send(int slot, const Endpoint &to, const uint8_t *buf, size_t len, int64_t *raw_t1) = 0;
  // Closes the slot's socket (the server went away or changed address): the next send takes a new port.
  virtual void release(int slot) = 0;
  // The slot's source port (0: no socket yet).
  virtual uint16_t local_port(int slot) const = 0;
  // Pops one received packet (main loop); false when none.
  virtual bool receive(RxPacket *out) = 0;
  // Starts resolving name (IP literals finish at once), one name at a time. prefer_ipv6 takes effect only when this
  // host has a usable non-link-local IPv6 address.
  virtual void resolve(const char *name, bool prefer_ipv6) = 0;
  // DONE / FAILED are reported once (then IDLE again); *out is filled on DONE (at least one address).
  virtual ResolveState resolve_result(ResolvedAddresses *out) = 0;
#if NTP_HAS_SERVED
  // This device's addresses, for loop detection (loopback left out: as a refid it says nothing); the count.
  virtual int local_addresses(core::IpAddress *out, int max) = 0;
#endif
};

Transport *make_transport();

// The raw clock: esp_timer_get_time() on ESP-IDF, CLOCK_MONOTONIC_RAW on the host, µs.
int64_t raw_now_us();

// Host only (transport_bsd.cpp, also used by ntp_server's host transport): a non-blocking, close-on-exec UDP socket
// of the family (AF_INET / AF_INET6), or -1.
int open_udp_socket(int family);
// ... the system clock (CLOCK_REALTIME), µs ...
int64_t realtime_us();
// ... and when the kernel received a datagram, on that clock: from recvmsg()'s control data (SO_TIMESTAMPNS) into
// *us. False, and *us untouched, when the message carries no stamp.
bool kernel_rx_stamp_us(const msghdr &msg, int64_t *us);

}  // namespace esphome::ntp

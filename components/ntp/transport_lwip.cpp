// ESP-IDF transport: raw lwIP udp_pcbs, one per server, each on a random source port (RFC 9109). The receive callback
// stamps the raw clock first thing in the tcpip thread and hands packets to the main loop through an SPSC ring.
// Sends and DNS run under the lwIP core lock (CONFIG_LWIP_TCPIP_CORE_LOCKING, required).
#ifdef USE_ESP32

#include <atomic>
#include <cinttypes>
#include <cstdio>
#include <cstring>

#include "esp_timer.h"
#include "esphome/core/helpers.h"
#include "esphome/core/log.h"
#include "flash_ops.h"
#include "lwip/dns.h"
#include "lwip/ip_addr.h"
#include "lwip/netif.h"
#include "lwip/pbuf.h"
#include "lwip/udp.h"
#include "sdkconfig.h"
#include "spsc_ring.h"
#include "thread_safety.h"
#include "transport.h"

#ifndef CONFIG_LWIP_TCPIP_CORE_LOCKING
#error "ntp needs CONFIG_LWIP_TCPIP_CORE_LOCKING (esp32: framework: advanced: enable_lwip_tcpip_core_locking: true)"
#endif
#if NTP_HAS_IPV4 && !LWIP_IPV4
#error "ntp: ipv4 is on, but lwIP has no IPv4 (network: enable_ipv4: false)"
#endif
#if NTP_HAS_IPV6 && !LWIP_IPV6
#error "ntp: ipv6 is on, but lwIP has no IPv6 (network: enable_ipv6: true is needed)"
#endif

namespace esphome::ntp {

ESPHOME_LOG_TAG(TAG, "ntp.lwip");

int64_t raw_now_us() { return esp_timer_get_time(); }

namespace {

bool to_core(const ip_addr_t *a, core::IpAddress *out) {
#if NTP_HAS_IPV4
  if (IP_IS_V4(a)) {
    *out = core::IpAddress::v4(ip4_addr_get_u32(ip_2_ip4(a)));
    return true;
  }
#endif
#if NTP_HAS_IPV6
  if (IP_IS_V6(a)) {
    *out = core::IpAddress::v6(reinterpret_cast<const uint8_t *>(ip_2_ip6(a)->addr));
    return true;
  }
#endif
  return false;
}

// Under the core lock (netif_default).
bool to_lwip(const core::IpAddress &a, ip_addr_t *out) {
#if NTP_HAS_IPV4
  if (a.is_v4()) {
    ip_addr_set_ip4_u32(out, a.ipv4());
    return true;
  }
#endif
#if NTP_HAS_IPV6
  if (a.is_v6()) {
    IP_SET_TYPE(out, IPADDR_TYPE_V6);
    std::memcpy(ip_2_ip6(out)->addr, a.bytes, 16);
    ip6_addr_clear_zone(ip_2_ip6(out));
    // A link-local server (fe80::/10) needs a zone; take the default interface's.
    if (ip6_addr_islinklocal(ip_2_ip6(out)) && netif_default != nullptr)
      ip6_addr_assign_zone(ip_2_ip6(out), IP6_UNICAST, netif_default);
    return true;
  }
#endif
  return false;
}

#if NTP_HAS_IPV4 && NTP_HAS_IPV6
// Under the core lock: does any interface have a valid IPv6 address beyond link-local (global or ULA)?
bool has_routable_ipv6() {
  for (netif *n = netif_list; n != nullptr; n = n->next) {
    if (!netif_is_up(n))
      continue;
    for (int i = 0; i < LWIP_IPV6_NUM_ADDRESSES; i++) {
      const ip6_addr_t *a = netif_ip6_addr(n, i);
      if (ip6_addr_isvalid(netif_ip6_addr_state(n, i)) && !ip6_addr_islinklocal(a) && !ip6_addr_isloopback(a))
        return true;
    }
  }
  return false;
}
#endif

class LwipTransport final : public Transport {
 public:
  void set_random(core::RandomSource *rng) override { this->rng_ = rng; }

  bool open() override {
    for (int i = 0; i < SLOTS; i++) {
      this->slots_[i].rx = &this->rx_.producer(), this->slots_[i].slot = int8_t(i);
    }
#ifdef NTP_WATCH_FLASH_OPS
    watch_flash_ops();  // the client drops the replies a flash write made late (NTPClient::receive_)
#endif
    return true;  // the sockets are per server, opened at their first send
  }

  void close() override {
    for (int i = 0; i < SLOTS; i++)
      this->release(i);
  }

  void release(int slot) override {
    if (slot < 0 || slot >= SLOTS)
      return;
    CoreLock lock;
    if (this->slots_[slot].pcb != nullptr) {
      udp_remove(this->slots_[slot].pcb);
      this->slots_[slot].pcb = nullptr;
    }
  }

  uint16_t local_port(int slot) const override {
    if (slot < 0 || slot >= SLOTS)
      return 0;
    CoreLock lock;
    return this->slots_[slot].pcb != nullptr ? this->slots_[slot].pcb->local_port : 0;
  }

  bool send(int slot, const Endpoint &to, const uint8_t *buf, size_t len, int64_t *raw_t1) override {
    if (slot < 0 || slot >= SLOTS)
      return false;
    SendOutcome o;
    this->send_locked_(slot, to, buf, len, raw_t1, &o);
    // Logged once the core lock is released: without a task log buffer (`logger: task_log_buffer_size: 0`) a line
    // goes to an API log client at once, through lwIP, which takes the core lock again (not recursive).
    if (o.new_port != 0 && o.lwip_port) {
      ESP_LOGW(TAG,
               "Server slot %d: no random source port could be bound in %d tries; using lwIP's port %u (not random, "
               "RFC 9109)",
               slot, PORT_TRIES, o.new_port);
    } else if (o.new_port != 0) {
      ESP_LOGD(TAG, "Server slot %d: source port %u", slot, o.new_port);
    }
    if (o.fail != nullptr)
      this->log_send_failure_(slot, o);
    return o.fail == nullptr;
  }

  bool receive(RxPacket *out) override {
    const uint32_t dropped = this->rx_.consumer().dropped();
    if (dropped != this->rx_dropped_logged_) {
      ESP_LOGW(TAG, "Receive queue full: %" PRIu32 " packet(s) dropped", dropped - this->rx_dropped_logged_);
      this->rx_dropped_logged_ = dropped;
    }
    return this->rx_.consumer().pop(out);
  }

  void resolve(const char *name, bool prefer_ipv6) override {
    DnsSlot &d = this->dns_;
    d.state.store(ResolveState::RESOLVE_STATE_PENDING, std::memory_order_relaxed);
    core::IpAddress lit;
    if (core::IpAddress::parse(name, &lit)) {
      d.addr = lit;
      d.state.store(ResolveState::RESOLVE_STATE_DONE, std::memory_order_release);
      return;
    }
    d.name = name;
    CoreLock lock;
#if NTP_HAS_IPV4 && NTP_HAS_IPV6
    d.order.start(prefer_ipv6 && has_routable_ipv6());
#else
    d.order.start(NTP_HAS_IPV6);
    (void) prefer_ipv6;
#endif
    ask_(d);
  }

  ResolveState resolve_result(ResolvedAddresses *out) override {
    DnsSlot &d = this->dns_;
    ResolveState s = d.state.load(std::memory_order_acquire);
    if (s == ResolveState::RESOLVE_STATE_FAILED && d.order.more()) {
      d.state.store(ResolveState::RESOLVE_STATE_PENDING, std::memory_order_relaxed);
      CoreLock lock;
      ask_(d);
      s = d.state.load(std::memory_order_acquire);
      if (s == ResolveState::RESOLVE_STATE_PENDING)
        return s;
    }
    if (s == ResolveState::RESOLVE_STATE_DONE || s == ResolveState::RESOLVE_STATE_FAILED) {
      if (s == ResolveState::RESOLVE_STATE_DONE) {
        out->count = 0;
        out->add(d.addr);
      }
      d.state.store(ResolveState::RESOLVE_STATE_IDLE, std::memory_order_relaxed);
    }
    return s;
  }

#if NTP_HAS_SERVED
  int local_addresses(core::IpAddress *out, int max) override {
    CoreLock lock;
    int n = 0;
    auto add = [&](const ip_addr_t *a) {
      core::IpAddress c;
      if (n < max && a != nullptr && to_core(a, &c) && c.valid() && !c.is_loopback())
        out[n++] = c;
    };
    for (netif *nif = netif_list; nif != nullptr; nif = nif->next) {
#if NTP_HAS_IPV4
      add(netif_ip_addr4(nif));
#endif
#if NTP_HAS_IPV6
      for (int i = 0; i < LWIP_IPV6_NUM_ADDRESSES; i++) {
        if (ip6_addr_isvalid(netif_ip6_addr_state(nif, i)))
          add(netif_ip_addr6(nif, i));
      }
#endif
    }
    return n;
  }
#endif

 private:
  static constexpr uint8_t RING = 8;
  using RxRing = SpscRing<RxPacket, RING>;
  static constexpr int PORT_TRIES = 8;

  // A pcb's callback argument: what its receive callback in the tcpip thread may touch, the ring's producer end.
  struct Slot {
    SpscProducer<RxPacket, RING> *rx{nullptr};
    int8_t slot{0};
    udp_pcb *pcb NTP_GUARDED_BY(lwip_core){nullptr};
  };

  // What send_locked_() did, for send() to log once the core lock is released.
  struct SendOutcome {
    const char *fail{nullptr};  // why the request didn't go out; nullptr: it did
    err_t err{ERR_OK};          // lwIP's error, where it gave one
    uint16_t new_port{0};       // a pcb made for this send: its port
    bool lwip_port{false};      // ... lwIP's pick: no random port could be bound
  };

  void send_locked_(int slot, const Endpoint &to, const uint8_t *buf, size_t len, int64_t *raw_t1, SendOutcome *o) {
    CoreLock lock;
    udp_pcb *pcb = this->pcb_for_(slot, o);
    if (pcb == nullptr)
      return;
    pbuf *p = pbuf_alloc(PBUF_TRANSPORT, uint16_t(len), PBUF_RAM);
    if (p == nullptr) {
      o->fail = "no packet buffer (pbuf_alloc)";
      return;
    }
    std::memcpy(p->payload, buf, len);
    ip_addr_t dst{};
    if (!to_lwip(to.addr, &dst)) {
      pbuf_free(p);
      o->fail = "the address family is off";
      return;
    }
    *raw_t1 = esp_timer_get_time();
    o->err = udp_sendto(pcb, p, &dst, to.port);
    pbuf_free(p);
    if (o->err != ERR_OK)
      o->fail = "udp_sendto";
  }

  // A failed send: at most one line a minute (the rest counted into the next), as ESPHome logs a recurring failure.
  void log_send_failure_(int slot, const SendOutcome &o) {
    this->send_failures_++;
    const int64_t now = esp_timer_get_time();
    if (now - this->send_failure_logged_us_ < SEND_FAILURE_LOG_INTERVAL_US)
      return;
    char err[24] = "";
    if (o.err != ERR_OK)
      snprintf(err, sizeof(err), " (lwIP error %d)", int(o.err));
    if (this->send_failures_ == 1) {
      ESP_LOGW(TAG, "Server slot %d: request not sent: %s%s", slot, o.fail, err);
    } else {
      ESP_LOGW(TAG, "Server slot %d: request not sent: %s%s; %" PRIu32 " sends failed since the last such line", slot,
               o.fail, err, this->send_failures_);
    }
    this->send_failures_ = 0;
    this->send_failure_logged_us_ = now;
  }

  // Under the core lock: the slot's pcb, created and bound to a random ephemeral port (RFC 9109) if need be; then
  // its port in o->new_port, or why there is none in o->fail (logged by send(), after the lock).
  udp_pcb *pcb_for_(int slot, SendOutcome *o) NTP_REQUIRES(lwip_core) {
    Slot &s = this->slots_[slot];
    if (s.pcb != nullptr)
      return s.pcb;
#if NTP_HAS_IPV4 && NTP_HAS_IPV6
    udp_pcb *pcb = udp_new_ip_type(IPADDR_TYPE_ANY);  // dual stack
    const ip_addr_t *any = IP_ANY_TYPE;
#elif NTP_HAS_IPV6
    udp_pcb *pcb = udp_new_ip_type(IPADDR_TYPE_V6);
    const ip_addr_t *any = IP6_ADDR_ANY;
#else
    udp_pcb *pcb = udp_new_ip_type(IPADDR_TYPE_V4);
    const ip_addr_t *any = IP4_ADDR_ANY;
#endif
    if (pcb == nullptr) {
      o->fail = "no free udp_pcb (lwIP's MAX_UDP_PCBS)";
      return nullptr;
    }
    // Our pick, not lwIP's allocator (which counts up from its starting point). A port in use: try another.
    bool bound = false;
    for (int i = 0; i < PORT_TRIES && !bound && this->rng_ != nullptr; i++)
      bound = udp_bind(pcb, any, core::pick_ephemeral_port(*this->rng_)) == ERR_OK;
    if (!bound) {
      o->err = udp_bind(pcb, any, 0);
      if (o->err != ERR_OK) {
        udp_remove(pcb);
        o->fail = "no source port could be bound";
        return nullptr;
      }
      o->lwip_port = true;
    }
    udp_recv(pcb, &LwipTransport::recv_cb_, &s);
    s.pcb = pcb;
    o->new_port = pcb->local_port;
    return pcb;
  }

  struct DnsSlot {
    const char *name{nullptr};  // the configured name (outlives the lookup)
    FamilyOrder order{};
    core::IpAddress addr{};
    std::atomic<ResolveState> state{ResolveState::RESOLVE_STATE_IDLE};
    void finish(const ip_addr_t *a) {
      core::IpAddress c;
      if (a != nullptr && to_core(a, &c) && c.valid()) {
        this->addr = c;
        this->state.store(ResolveState::RESOLVE_STATE_DONE, std::memory_order_release);
      } else {
        this->state.store(ResolveState::RESOLVE_STATE_FAILED, std::memory_order_release);
      }
    }
  };

  // tcpip thread
  static void recv_cb_(void *arg, udp_pcb * /*pcb*/, pbuf *p, const ip_addr_t *addr, u16_t port) {
    const int64_t raw = esp_timer_get_time();
    auto *sl = static_cast<Slot *>(arg);
    core::IpAddress from;
    if (addr == nullptr || !to_core(addr, &from)) {
      pbuf_free(p);
      return;
    }
    // A full ring drops the packet and counts it (logged by receive()).
    sl->rx->push([&](RxPacket &slot) {
      slot.raw_rx = raw;
      slot.slot = sl->slot;
      slot.from.addr = from;
      slot.from.port = port;
      uint16_t n = p->tot_len < RxPacket::MAX ? p->tot_len : uint16_t(RxPacket::MAX);
      slot.len = uint8_t(pbuf_copy_partial(p, slot.data, n, 0));
    });
    pbuf_free(p);
  }

  // In the main loop, under the core lock: asks for the next family's address of d.name, on to the one after
  // while lwIP refuses at once. A cached answer finishes here; otherwise dns_cb_ does.
  static void ask_(DnsSlot &d) NTP_REQUIRES(lwip_core) {
    for (uint8_t fam = d.order.next(); fam != 0; fam = d.order.next()) {
      ip_addr_t addr{};
      const u8_t type = fam == 6 ? LWIP_DNS_ADDRTYPE_IPV6 : LWIP_DNS_ADDRTYPE_IPV4;
      err_t err = dns_gethostbyname_addrtype(d.name, &addr, &LwipTransport::dns_cb_, &d, type);
      if (err == ERR_OK) {
        d.finish(&addr);
        return;
      }
      if (err == ERR_INPROGRESS)
        return;
    }
    d.state.store(ResolveState::RESOLVE_STATE_FAILED, std::memory_order_release);
  }

  // In the tcpip thread.
  static void dns_cb_(const char * /*name*/, const ip_addr_t *addr, void *arg) {
    assert_lwip_core();
    static_cast<DnsSlot *>(arg)->finish(addr);
  }

  core::RandomSource *rng_{nullptr};
  Slot slots_[SLOTS]{};
  RxRing rx_{};                    // tcpip thread (producer) -> main loop (consumer)
  uint32_t rx_dropped_logged_{0};  // how many of the ring's dropped packets the main loop has logged
  static constexpr int64_t SEND_FAILURE_LOG_INTERVAL_US = 60 * 1000000LL;
  uint32_t send_failures_{0};                                      // failed sends not logged yet
  int64_t send_failure_logged_us_{-SEND_FAILURE_LOG_INTERVAL_US};  // when the last was logged
  DnsSlot dns_{};
};

}  // namespace

Transport *make_transport() {
  return new LwipTransport();  // NOLINT(cppcoreguidelines-owning-memory)
}

}  // namespace esphome::ntp

#endif  // USE_ESP32

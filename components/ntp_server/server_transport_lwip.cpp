// ESP-IDF transport of ntp_server: a raw lwIP udp_pcb that answers in the tcpip thread's receive callback.
#ifdef USE_ESP32

#include <cstring>

#include "esp_timer.h"
#include "esphome/components/ntp/flash_ops.h"
#include "esphome/components/ntp/thread_safety.h"
#include "esphome/core/helpers.h"
#include "lwip/ip_addr.h"
#include "lwip/pbuf.h"
#include "lwip/udp.h"
#include "server_transport.h"

#if NTP_HAS_IPV4 && !LWIP_IPV4
#error "ntp_server: ipv4 is on, but lwIP has no IPv4 (network: enable_ipv4: false)"
#endif
#if NTP_HAS_IPV6 && !LWIP_IPV6
#error "ntp_server: ipv6 is on, but lwIP has no IPv6 (network: enable_ipv6: true is needed)"
#endif

namespace esphome::ntp_server {

namespace {

// The sender as the core's Address; family 0: not one of the families this build has.
core::Address to_address(const ip_addr_t *addr, u16_t port) {
  core::Address from;
  from.port = port;
#if NTP_HAS_IPV4
  if (IP_IS_V4(addr)) {
    uint32_t v4 = ip4_addr_get_u32(ip_2_ip4(addr));
    std::memcpy(from.bytes, &v4, 4);
    from.family = 4;
  }
#endif
#if NTP_HAS_IPV6
  if (IP_IS_V6(addr)) {
    std::memcpy(from.bytes, ip_2_ip6(addr)->addr, 16);
    from.family = 6;
  }
#endif
  return from;
}

class LwipServerTransport final : public ServerTransport {
 public:
  bool open(uint16_t port, core::Responder *responder) override {
    LwIPLock lock;
    if (this->pcb_ != nullptr)
      return true;
    this->responder_ = responder;
#ifdef NTP_WATCH_FLASH_OPS
    ntp::watch_flash_ops();  // before the first request: recv_cb_ asks when the flash was last written
#endif
#if NTP_HAS_IPV4 && NTP_HAS_IPV6
    this->pcb_ = udp_new_ip_type(IPADDR_TYPE_ANY);  // dual stack
    const ip_addr_t *any = IP_ANY_TYPE;
#elif NTP_HAS_IPV6
    this->pcb_ = udp_new_ip_type(IPADDR_TYPE_V6);
    const ip_addr_t *any = IP6_ADDR_ANY;
#else
    this->pcb_ = udp_new_ip_type(IPADDR_TYPE_V4);
    const ip_addr_t *any = IP4_ADDR_ANY;
#endif
    if (this->pcb_ == nullptr)
      return false;
    if (udp_bind(this->pcb_, any, port) != ERR_OK) {
      udp_remove(this->pcb_);
      this->pcb_ = nullptr;
      return false;
    }
    udp_recv(this->pcb_, &LwipServerTransport::recv_cb_, this);
    return true;
  }

  void close() override {
    LwIPLock lock;
    if (this->pcb_ != nullptr) {
      udp_remove(this->pcb_);
      this->pcb_ = nullptr;
    }
  }

 private:
  // tcpip thread (with the core lock held: sending from here is the usual lwIP echo pattern).
  static void recv_cb_(void *arg, udp_pcb *pcb, pbuf *p, const ip_addr_t *addr, u16_t port) {
    const int64_t raw_rx = esp_timer_get_time();
    ntp::assert_lwip_core();
    auto *self = static_cast<LwipServerTransport *>(arg);
    uint8_t req[96];
    const uint16_t len = p->tot_len;
    const uint16_t n = pbuf_copy_partial(p, req, len < sizeof(req) ? len : uint16_t(sizeof(req)), 0);
    pbuf_free(p);
#ifdef USE_OTA_STATE_LISTENER
    if (self->paused())
      return;  // an OTA runs: no reply (NTPServer::on_ota_global_state)
#endif
    if (addr == nullptr)
      return;
    const core::Address from = to_address(addr, port);
    if (from.family == 0)
      return;
    uint8_t out[ntp::core::NTP_PACKET_SIZE];
    // A real length above our buffer is still a bad length: pass the real one.
#ifdef NTP_WATCH_FLASH_OPS
    const int64_t flash_end = ntp::last_flash_op_end_us();
#else
    const int64_t flash_end = core::NO_FLASH_OP;
#endif
    core::Action a = self->responder_->handle(req, n == len ? n : len, raw_rx, from, out, nullptr, flash_end);
    if (a == core::Action::ACTION_DROP)
      return;
    pbuf *q = pbuf_alloc(PBUF_TRANSPORT, sizeof(out), PBUF_RAM);
    if (q == nullptr) {
      self->responder_->reply_not_sent();
      return;
    }
    if (!self->responder_->stamp_transmit(out, esp_timer_get_time())) {
      pbuf_free(q);
      return;
    }
    std::memcpy(q->payload, out, sizeof(out));
    // From the address the request was sent to, on its interface (the pcb is bound to the wildcard, and clients
    // drop a reply from another address); multicast and broadcast destinations get the stack's pick.
    const ip_addr_t *dst = ip_current_dest_addr();
    netif *nif = ip_current_input_netif();
    bool unicast = dst != nullptr && nif != nullptr && !ip_addr_ismulticast(dst);
#if NTP_HAS_IPV4
    if (unicast && IP_IS_V4(dst))
      unicast = !ip4_addr_isbroadcast(ip_2_ip4(dst), nif);
#endif
    err_t err;
    if (unicast) {
      ip_addr_t src;
      ip_addr_copy(src, *dst);
      err = udp_sendto_if_src(pcb, q, addr, port, nif, &src);
    } else {
      err = udp_sendto(pcb, q, addr, port);
    }
    pbuf_free(q);
    if (err != ERR_OK)
      self->responder_->reply_not_sent();
  }

  udp_pcb *pcb_{nullptr};
  core::Responder *responder_{nullptr};
};

}  // namespace

ServerTransport *make_server_transport() {
  return new LwipServerTransport();  // NOLINT(cppcoreguidelines-owning-memory)
}

}  // namespace esphome::ntp_server

#endif  // USE_ESP32

// Host transport of ntp_server: one non-blocking UDP socket polled from the main loop, with kernel receive stamps.
#ifdef USE_HOST

#ifdef __APPLE__
#define __APPLE_USE_RFC_3542  // NOLINT: macOS hides IPV6_RECVPKTINFO / IPV6_PKTINFO without it
#endif

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstring>

#include "esphome/components/ntp/rx_stamp.h"
#include "esphome/components/ntp/system_clock.h"
#include "esphome/components/ntp/transport.h"
#include "esphome/core/log.h"
#include "server_transport.h"

namespace esphome::ntp_server {

ESPHOME_LOG_TAG(TAG, "ntp_server.bsd");

namespace {

// The sender as the core's Address; family 0: not one of the families this build has.
core::Address to_address(const sockaddr_storage &from) {
  core::Address addr;
#if NTP_HAS_IPV6
  if (from.ss_family == AF_INET6) {
    const auto *s = reinterpret_cast<const sockaddr_in6 *>(&from);
#if NTP_HAS_IPV4
    if (IN6_IS_ADDR_V4MAPPED(&s->sin6_addr)) {
      uint32_t v4;
      std::memcpy(&v4, s->sin6_addr.s6_addr + 12, 4);
      addr = core::Address::v4(v4, ntohs(s->sin6_port));
    } else
#endif
    {
      addr.family = 6;
      std::memcpy(addr.bytes, s->sin6_addr.s6_addr, 16);
      addr.port = ntohs(s->sin6_port);
    }
  }
#else
  if (from.ss_family == AF_INET) {
    const auto *s = reinterpret_cast<const sockaddr_in *>(&from);
    addr = core::Address::v4(s->sin_addr.s_addr, ntohs(s->sin_port));
  }
#endif
  return addr;
}

class BsdServerTransport final : public ServerTransport {
 public:
  bool open(uint16_t port, core::Responder *responder) override {
    if (this->fd_ >= 0)
      return true;
    this->responder_ = responder;
    this->fd_ = ntp::open_udp_socket(NTP_HAS_IPV6 ? AF_INET6 : AF_INET);
    if (this->fd_ < 0)
      return false;
    int on = 1;
    ::setsockopt(this->fd_, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
#ifdef SO_TIMESTAMPNS
    ::setsockopt(this->fd_, SOL_SOCKET, SO_TIMESTAMPNS, &on, sizeof(on));
#endif
#if NTP_HAS_IPV6
    ::setsockopt(this->fd_, IPPROTO_IPV6, IPV6_RECVPKTINFO, &on, sizeof(on));  // (IPv4 too, as v4-mapped, on Linux)
#elif defined(IP_PKTINFO)
    ::setsockopt(this->fd_, IPPROTO_IP, IP_PKTINFO, &on, sizeof(on));
#endif
#if NTP_HAS_IPV6
    int v6only = NTP_HAS_IPV4 ? 0 : 1;  // dual stack, or IPv6 only
    ::setsockopt(this->fd_, IPPROTO_IPV6, IPV6_V6ONLY, &v6only, sizeof(v6only));
    sockaddr_in6 a{};
    a.sin6_family = AF_INET6;
    a.sin6_addr = in6addr_any;
    a.sin6_port = htons(port);
#else
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    a.sin_port = htons(port);
#endif
    const int rc = ::bind(this->fd_, reinterpret_cast<sockaddr *>(&a), sizeof(a));
    if (rc != 0) {
      ::close(this->fd_);
      this->fd_ = -1;
      return false;
    }
    return true;
  }

  void close() override {
    if (this->fd_ >= 0)
      ::close(this->fd_);
    this->fd_ = -1;
  }

  void poll() override {
    for (int i = 0; i < 32 && this->fd_ >= 0; i++) {
      sockaddr_storage from{};
      uint8_t req[96];
      iovec iov{req, sizeof(req)};
      alignas(cmsghdr) char ctrl[128];
      msghdr msg{};
      msg.msg_name = &from;
      msg.msg_namelen = sizeof(from);
      msg.msg_iov = &iov;
      msg.msg_iovlen = 1;
      msg.msg_control = ctrl;
      msg.msg_controllen = sizeof(ctrl);
      this->stamps_.before_read(ntp::realtime_us(), ntp::raw_now_us(), ntp::system_step_count());
      ssize_t n = ::recvmsg(this->fd_, &msg, 0);
      if (n < 0) {
        this->stamps_.drained();
        return;
      }
      // A datagram longer than req is cut; its length is still a bad one (MSG_TRUNC as a recvmsg flag, which
      // returns the real length, is Linux-only).
      if (msg.msg_flags & MSG_TRUNC)
        n = ssize_t(sizeof(req)) + 1;
      const int64_t realtime = ntp::realtime_us();
      const int64_t mono = ntp::raw_now_us();
      int64_t kernel = 0;
      const bool has_stamp = ntp::kernel_rx_stamp_us(msg, &kernel);
      Dest dest;
      for (cmsghdr *c = CMSG_FIRSTHDR(&msg); c != nullptr; c = CMSG_NXTHDR(&msg, c))
        dest.take(c);
      const int64_t raw_rx = this->stamps_.stamp(has_stamp, kernel, realtime, mono, ntp::system_step_count());
      const core::Address addr = to_address(from);
      if (addr.family == 0)
        continue;
#ifdef USE_OTA_STATE_LISTENER
      if (this->paused())
        continue;  // an OTA runs: no reply (NTPServer::on_ota_global_state)
#endif
      uint8_t out[ntp::core::NTP_PACKET_SIZE];
      ntp::CoreLock lock;  // the main loop stands for the tcpip thread here (a no-op)
      if (this->responder_->handle(req, size_t(n), raw_rx, addr, out) == core::Action::ACTION_DROP)
        continue;
      if (!this->responder_->stamp_transmit(out, ntp::raw_now_us()))
        continue;
      if (!reply(out, sizeof(out), from, msg.msg_namelen, dest))
        this->responder_->reply_not_sent();
    }
  }

 private:
  struct Dest {
#if NTP_HAS_IPV6
    bool have{false};
    in6_pktinfo pi{};
    void take(const cmsghdr *c) {
      if (c->cmsg_level == IPPROTO_IPV6 && c->cmsg_type == IPV6_PKTINFO) {
        std::memcpy(&this->pi, CMSG_DATA(c), sizeof(this->pi));
        this->have = true;
      }
    }
    // Not a multicast or (v4-mapped) broadcast destination: those replies get the kernel's pick of a source.
    bool unicast() const {
      const in6_addr &a = this->pi.ipi6_addr;
      if (IN6_IS_ADDR_MULTICAST(&a))
        return false;
      if (IN6_IS_ADDR_V4MAPPED(&a))
        return a.s6_addr[12] < 224 && !(a.s6_addr[12] == 255 && a.s6_addr[13] == 255 && a.s6_addr[14] == 255);
      return true;
    }
#elif defined(IP_PKTINFO)
    bool have{false};
    in_pktinfo pi{};
    void take(const cmsghdr *c) {
      if (c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_PKTINFO) {
        std::memcpy(&this->pi, CMSG_DATA(c), sizeof(this->pi));
        this->have = true;
      }
    }
    bool unicast() const {
      const uint32_t a = ntohl(this->pi.ipi_addr.s_addr);
      return a < 0xE0000000u;  // below 224.0.0.0: not multicast, not 255.255.255.255
    }
#else
    bool have{false};
    void take(const cmsghdr * /*c*/) {}
    bool unicast() const { return false; }
#endif
  };

  // From the address the request was sent to, on its interface: clients drop a reply from another address. A
  // broadcast destination, or a host that refuses the source, falls back to a plain sendto. False when nothing was
  // sent.
  bool reply(const uint8_t *out, size_t n, sockaddr_storage &to, socklen_t to_len, const Dest &dest) {
#if NTP_HAS_IPV6 || defined(IP_PKTINFO)
    if (dest.have && dest.unicast()) {
      iovec iov{const_cast<uint8_t *>(out), n};
#if NTP_HAS_IPV6
      alignas(cmsghdr) char ctrl[CMSG_SPACE(sizeof(in6_pktinfo))]{};
#else
      alignas(cmsghdr) char ctrl[CMSG_SPACE(sizeof(in_pktinfo))]{};
#endif
      msghdr msg{};
      msg.msg_name = &to;
      msg.msg_namelen = to_len;
      msg.msg_iov = &iov;
      msg.msg_iovlen = 1;
      msg.msg_control = ctrl;
      msg.msg_controllen = sizeof(ctrl);
      cmsghdr *c = CMSG_FIRSTHDR(&msg);
#if NTP_HAS_IPV6
      c->cmsg_level = IPPROTO_IPV6;
      c->cmsg_type = IPV6_PKTINFO;
      c->cmsg_len = CMSG_LEN(sizeof(in6_pktinfo));
      std::memcpy(CMSG_DATA(c), &dest.pi, sizeof(dest.pi));
#else
      in_pktinfo pi{};
      pi.ipi_ifindex = dest.pi.ipi_ifindex;
      pi.ipi_spec_dst = dest.pi.ipi_addr;
      c->cmsg_level = IPPROTO_IP;
      c->cmsg_type = IP_PKTINFO;
      c->cmsg_len = CMSG_LEN(sizeof(in_pktinfo));
      std::memcpy(CMSG_DATA(c), &pi, sizeof(pi));
#endif
      if (::sendmsg(this->fd_, &msg, 0) == ssize_t(n))
        return true;
    }
#else
    (void) dest;
#endif
    return ::sendto(this->fd_, out, n, 0, reinterpret_cast<sockaddr *>(&to), to_len) == ssize_t(n);
  }

  int fd_{-1};
  core::Responder *responder_{nullptr};
  ntp::RxStampMapper stamps_{};
};

}  // namespace

ServerTransport *make_server_transport() {
  return new BsdServerTransport();  // NOLINT(cppcoreguidelines-owning-memory)
}

}  // namespace esphome::ntp_server

#endif  // USE_HOST

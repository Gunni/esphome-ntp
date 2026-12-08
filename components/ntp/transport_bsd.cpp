// Host transport: non-blocking BSD UDP sockets, one per server, each on a random source port (RFC 9109), polled from
// the main loop, with kernel receive stamps moved onto the raw clock (rx_stamp.h). With both families, one AF_INET6
// socket with IPV6_V6ONLY off. POSIX; Linux-only extras behind #ifdef. NTP_TEST_TRANSPORT (the glue tests) brings
// a test transport and raw clock.
#if defined(USE_HOST) && !defined(NTP_TEST_TRANSPORT)

#include <arpa/inet.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <ctime>

#include "esphome/core/log.h"
#include "rx_stamp.h"
#include "system_clock.h"
#include "transport.h"

namespace esphome::ntp {

ESPHOME_LOG_TAG(TAG, "ntp.bsd");

namespace {
int64_t ts_us(const timespec &ts) { return int64_t(ts.tv_sec) * 1000000 + ts.tv_nsec / 1000; }
int64_t clock_us(clockid_t id) {
  timespec ts{};
  clock_gettime(id, &ts);
  return ts_us(ts);
}
}  // namespace

// Not CLOCK_MONOTONIC: on Linux adjtime() slews it, so the client would measure its corrections as an oscillator
// change and chase them (seen under clknetsim). CLOCK_MONOTONIC_RAW is the oscillator itself.
#ifdef CLOCK_MONOTONIC_RAW
int64_t raw_now_us() { return clock_us(CLOCK_MONOTONIC_RAW); }
#else
int64_t raw_now_us() { return clock_us(CLOCK_MONOTONIC); }
#endif

int64_t realtime_us() { return clock_us(CLOCK_REALTIME); }

bool kernel_rx_stamp_us(const msghdr &msg, int64_t *us) {
  bool found = false;
#ifdef SO_TIMESTAMPNS
  msghdr *m = const_cast<msghdr *>(&msg);  // CMSG_NXTHDR takes it non-const; nothing is written
  for (cmsghdr *c = CMSG_FIRSTHDR(m); c != nullptr; c = CMSG_NXTHDR(m, c)) {
    if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_TIMESTAMPNS) {
      timespec ts{};
      std::memcpy(&ts, CMSG_DATA(c), sizeof(ts));
      *us = ts_us(ts);  // when the kernel had it, on CLOCK_REALTIME
      found = true;
    }
  }
#endif
  return found;
}

int open_udp_socket(int family) {
  int fd = ::socket(family, SOCK_DGRAM, 0);
  if (fd < 0)
    return -1;
  // fcntl rather than SOCK_NONBLOCK | SOCK_CLOEXEC in socket(): macOS has neither.
  const int fl = ::fcntl(fd, F_GETFL);
  if (fl < 0 || ::fcntl(fd, F_SETFL, fl | O_NONBLOCK) != 0 || ::fcntl(fd, F_SETFD, FD_CLOEXEC) != 0) {
    ::close(fd);
    return -1;
  }
  return fd;
}

namespace {

core::IpAddress from_sockaddr(const sockaddr_storage &ss) {
#if NTP_HAS_IPV4
  if (ss.ss_family == AF_INET)
    return core::IpAddress::v4(reinterpret_cast<const sockaddr_in &>(ss).sin_addr.s_addr);
#endif
#if NTP_HAS_IPV6
  if (ss.ss_family == AF_INET6)  // v4-mapped comes back as IPv4 (with IPv4 built in)
    return core::IpAddress::v6(reinterpret_cast<const sockaddr_in6 &>(ss).sin6_addr.s6_addr);
#endif
  return {};
}

uint16_t port_of(const sockaddr_storage &ss) {
#if NTP_HAS_IPV6
  if (ss.ss_family == AF_INET6)
    return ntohs(reinterpret_cast<const sockaddr_in6 &>(ss).sin6_port);
#endif
#if NTP_HAS_IPV4
  if (ss.ss_family == AF_INET)
    return ntohs(reinterpret_cast<const sockaddr_in &>(ss).sin_port);
#endif
  return 0;
}

#if NTP_HAS_IPV4 && NTP_HAS_IPV6
bool has_routable_ipv6() {
  int fd = ::socket(AF_INET6, SOCK_DGRAM, 0);
  if (fd < 0)
    return false;
  // connect() on UDP sends nothing; it only asks the kernel for a route (to 2001:db8::1, documentation space,
  // which follows the default route).
  sockaddr_in6 a{};
  a.sin6_family = AF_INET6;
  a.sin6_port = htons(123);
  ::inet_pton(AF_INET6, "2001:db8::1", &a.sin6_addr);
  bool ok = ::connect(fd, reinterpret_cast<sockaddr *>(&a), sizeof(a)) == 0;
  ::close(fd);
  return ok;
}
#endif

constexpr int LOOKUP_FAMILY = NTP_HAS_IPV4 && NTP_HAS_IPV6 ? AF_UNSPEC : NTP_HAS_IPV6 ? AF_INET6 : AF_INET;

// IPv6 first when it is preferred and routable here, or the only family built.
bool ipv6_first(bool prefer_ipv6) {
#if NTP_HAS_IPV4 && NTP_HAS_IPV6
  return prefer_ipv6 && has_routable_ipv6();
#else
  (void) prefer_ipv6;
  return NTP_HAS_IPV6;
#endif
}

void first_of_each_family(const addrinfo *res, core::IpAddress *first4, core::IpAddress *first6) {
  for (const addrinfo *r = res; r != nullptr; r = r->ai_next) {
    sockaddr_storage ss{};
    std::memcpy(&ss, r->ai_addr, r->ai_addrlen < sizeof(ss) ? r->ai_addrlen : sizeof(ss));
    core::IpAddress a = from_sockaddr(ss);
    if (a.is_v4() && !first4->valid())
      *first4 = a;
    else if (a.is_v6() && !first6->valid())
      *first6 = a;
  }
}

class BsdTransport final : public Transport {
 public:
  BsdTransport() {
    for (int &fd : this->fds_)
      fd = -1;
  }

  void set_random(core::RandomSource *rng) override { this->rng_ = rng; }

  // Finds out which socket family this host gives us; the sockets themselves are per server, opened at their
  // first send.
  bool open() override {
    if (this->opened_)
      return true;
    int fd = this->make_socket_(0);
    if (fd < 0)
      return false;
    ::close(fd);
    this->opened_ = true;
    ESP_LOGD(
        TAG, "UDP sockets (%s), kernel receive timestamps: %s",
        this->v6_ ? (NTP_HAS_IPV4 ? LOG_STR_LITERAL("IPv4 + IPv6") : LOG_STR_LITERAL("IPv6")) : LOG_STR_LITERAL("IPv4"),
        YESNO(this->kernel_stamps_));
    return true;
  }

  void close() override {
    for (int i = 0; i < SLOTS; i++)
      this->release(i);
    this->opened_ = false;
  }

  void release(int slot) override {
    if (slot < 0 || slot >= SLOTS)
      return;
    if (this->fds_[slot] >= 0)
      ::close(this->fds_[slot]);
    this->fds_[slot] = -1;
    this->ports_[slot] = 0;
  }

  uint16_t local_port(int slot) const override { return slot >= 0 && slot < SLOTS ? this->ports_[slot] : 0; }

  bool send(int slot, const Endpoint &to, const uint8_t *buf, size_t len, int64_t *raw_t1) override {
    if (slot < 0 || slot >= SLOTS || !this->opened_)
      return false;
    const int fd = this->fd_for_(slot);
    if (fd < 0)
      return false;
    sockaddr_storage ss{};
    socklen_t sl = 0;
#if NTP_HAS_IPV6
    if (this->v6_) {
      auto &a = reinterpret_cast<sockaddr_in6 &>(ss);
      a.sin6_family = AF_INET6;
      a.sin6_port = htons(to.port);
      if (to.addr.is_v6()) {
        std::memcpy(a.sin6_addr.s6_addr, to.addr.bytes, 16);
#if NTP_HAS_IPV4
      } else if (to.addr.is_v4()) {  // v4-mapped on the dual-stack socket
        a.sin6_addr.s6_addr[10] = 0xff;
        a.sin6_addr.s6_addr[11] = 0xff;
        std::memcpy(a.sin6_addr.s6_addr + 12, to.addr.bytes, 4);
#endif
      } else {
        return false;
      }
      sl = sizeof(a);
    }
#endif
#if NTP_HAS_IPV4
    if (!this->v6_) {
      if (!to.addr.is_v4())
        return false;
      auto &a = reinterpret_cast<sockaddr_in &>(ss);
      a.sin_family = AF_INET;
      a.sin_addr.s_addr = to.addr.ipv4();
      a.sin_port = htons(to.port);
      sl = sizeof(a);
    }
#endif
    *raw_t1 = raw_now_us();
    return ::sendto(fd, buf, len, 0, reinterpret_cast<sockaddr *>(&ss), sl) == ssize_t(len);
  }

  bool receive(RxPacket *out) override {
    this->stamps_.before_read(realtime_us(), raw_now_us(), system_step_count());
    // One packet from the next slot that has one (round robin, so no server starves another).
    for (int k = 0; k < SLOTS; k++) {
      const int slot = (this->next_rx_ + k) % SLOTS;
      if (this->fds_[slot] >= 0 && this->receive_from_(slot, out)) {
        this->next_rx_ = (slot + 1) % SLOTS;
        return true;
      }
    }
    this->stamps_.drained();
    return false;
  }

  // Blocking getaddrinfo is fine on a host.
  void resolve(const char *name, bool prefer_ipv6) override { this->resolve_(name, prefer_ipv6); }

  ResolveState resolve_result(ResolvedAddresses *out) override {
    ResolveState s = this->state_;
    if (s == ResolveState::RESOLVE_STATE_DONE) {
      out->count = 0;
      out->add(this->result_);
    }
    if (s == ResolveState::RESOLVE_STATE_DONE || s == ResolveState::RESOLVE_STATE_FAILED)
      this->state_ = ResolveState::RESOLVE_STATE_IDLE;
    return s;
  }

#if NTP_HAS_SERVED
  int local_addresses(core::IpAddress *out, int max) override {
    ifaddrs *list = nullptr;
    if (::getifaddrs(&list) != 0)
      return 0;
    int n = 0;
    for (const ifaddrs *i = list; i != nullptr && n < max; i = i->ifa_next) {
      if (i->ifa_addr == nullptr || (i->ifa_addr->sa_family != AF_INET && i->ifa_addr->sa_family != AF_INET6))
        continue;
      sockaddr_storage ss{};
      std::memcpy(&ss, i->ifa_addr, i->ifa_addr->sa_family == AF_INET ? sizeof(sockaddr_in) : sizeof(sockaddr_in6));
      core::IpAddress a = from_sockaddr(ss);
      if (a.valid() && !a.is_loopback())
        out[n++] = a;
    }
    ::freeifaddrs(list);
    return n;
  }
#endif

 private:
  static constexpr int PORT_TRIES = 8;

  // A non-blocking UDP socket of this host's family, bound to port (0: the kernel picks), or -1.
  int make_socket_(uint16_t port) {
    int fd = -1;
#if NTP_HAS_IPV6
    if (!this->family_known_ || this->v6_) {
      fd = open_udp_socket(AF_INET6);
      if (fd >= 0) {
        int v6only = NTP_HAS_IPV4 ? 0 : 1;  // dual stack, or IPv6 only
        if (::setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &v6only, sizeof(v6only)) != 0) {
          ::close(fd);
          fd = -1;
        }
      }
      if (!this->family_known_)
        this->v6_ = fd >= 0;
    }
#endif
#if NTP_HAS_IPV4
    if (fd < 0 && !this->v6_)
      fd = open_udp_socket(AF_INET);
#endif
    if (fd < 0)
      return -1;
    this->family_known_ = true;
    int on = 1;
#ifdef SO_TIMESTAMPNS
    if (::setsockopt(fd, SOL_SOCKET, SO_TIMESTAMPNS, &on, sizeof(on)) == 0)
      this->kernel_stamps_ = true;
#endif
    (void) on;
    if (!this->bind_any_(fd, port)) {
      ::close(fd);
      return -1;
    }
    return fd;
  }

  bool bind_any_(int fd, uint16_t port) const {
    sockaddr_storage ss{};
    socklen_t sl = 0;
#if NTP_HAS_IPV6
    if (this->v6_) {
      auto &a = reinterpret_cast<sockaddr_in6 &>(ss);
      a.sin6_family = AF_INET6;
      a.sin6_addr = in6addr_any;
      a.sin6_port = htons(port);
      sl = sizeof(a);
    }
#endif
#if NTP_HAS_IPV4
    if (!this->v6_) {
      auto &a = reinterpret_cast<sockaddr_in &>(ss);
      a.sin_family = AF_INET;
      a.sin_addr.s_addr = htonl(INADDR_ANY);
      a.sin_port = htons(port);
      sl = sizeof(a);
    }
#endif
    return ::bind(fd, reinterpret_cast<sockaddr *>(&ss), sl) == 0;
  }

  int fd_for_(int slot) {
    if (this->fds_[slot] >= 0)
      return this->fds_[slot];
    int fd = -1;
    for (int i = 0; i < PORT_TRIES && fd < 0 && this->rng_ != nullptr; i++)
      fd = this->make_socket_(core::pick_ephemeral_port(*this->rng_));
    if (fd < 0)
      fd = this->make_socket_(0);
    if (fd < 0)
      return -1;
    sockaddr_storage ss{};
    socklen_t sl = sizeof(ss);
    if (::getsockname(fd, reinterpret_cast<sockaddr *>(&ss), &sl) == 0)
      this->ports_[slot] = port_of(ss);
    this->fds_[slot] = fd;
    ESP_LOGD(TAG, "Server slot %d: source port %u", slot, this->ports_[slot]);
    return fd;
  }

  bool receive_from_(int slot, RxPacket *out) {
    sockaddr_storage from{};
    iovec iov{out->data, RxPacket::MAX};
    alignas(cmsghdr) char ctrl[128];
    msghdr msg{};
    msg.msg_name = &from;
    msg.msg_namelen = sizeof(from);
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = ctrl;
    msg.msg_controllen = sizeof(ctrl);
    const int fd = this->fds_[slot];
    ssize_t n = ::recvmsg(fd, &msg, 0);
    if (n < 0)
      return false;
    const int64_t realtime = realtime_us();
    const int64_t mono = raw_now_us();
    int64_t kernel = 0;
    const bool has_stamp = kernel_rx_stamp_us(msg, &kernel);
    out->raw_rx = this->stamps_.stamp(has_stamp, kernel, realtime, mono, system_step_count());
    out->slot = int8_t(slot);
    out->len = uint8_t(n);
    out->from.addr = from_sockaddr(from);
    out->from.port = port_of(from);
    return true;
  }

  void resolve_(const char *name, bool prefer_ipv6) {
    core::IpAddress lit;
    if (core::IpAddress::parse(name, &lit)) {
      this->result_ = lit;
      this->state_ = lit.is_v4() || this->v6_ || !this->opened_ ? ResolveState::RESOLVE_STATE_DONE
                                                                : ResolveState::RESOLVE_STATE_FAILED;
      return;
    }
    addrinfo hints{};
    hints.ai_family = LOOKUP_FAMILY;
    hints.ai_socktype = SOCK_DGRAM;
    addrinfo *res = nullptr;
    const bool v6_first = ipv6_first(prefer_ipv6);
    core::IpAddress first4, first6;
    if (::getaddrinfo(name, nullptr, &hints, &res) == 0)
      first_of_each_family(res, &first4, &first6);
    // An IPv6 answer is no use on an IPv4-only socket.
    if (this->opened_ && !this->v6_)
      first6 = core::IpAddress{};
    const core::IpAddress &pick = v6_first ? (first6.valid() ? first6 : first4) : (first4.valid() ? first4 : first6);
    if (pick.valid()) {
      this->result_ = pick;
      this->state_ = ResolveState::RESOLVE_STATE_DONE;
    } else {
      this->state_ = ResolveState::RESOLVE_STATE_FAILED;
    }
    if (res != nullptr)
      ::freeaddrinfo(res);
  }

  core::RandomSource *rng_{nullptr};
  int fds_[SLOTS]{};  // one socket per server (-1: none)
  uint16_t ports_[SLOTS]{};
  int next_rx_{0};
  bool opened_{false};
  bool family_known_{false};
  bool kernel_stamps_{false};
  bool v6_{false};  // the sockets are AF_INET6 (dual stack)
  ResolveState state_{ResolveState::RESOLVE_STATE_IDLE};
  core::IpAddress result_{};
  RxStampMapper stamps_{};
};

}  // namespace

Transport *make_transport() {
  return new BsdTransport();  // NOLINT(cppcoreguidelines-owning-memory)
}

}  // namespace esphome::ntp

#endif  // USE_HOST && !NTP_TEST_TRANSPORT

// The BSD transport (components/ntp/transport_bsd.cpp) run for real over loopback sockets: a request leaves from a
// slot on a random source port, a reply comes back with the slot, the sender and a receive stamp on the raw clock.
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <memory>
#include <random>
#include <vector>

#ifdef __linux__
#include <sys/syscall.h>
#endif

#include "../core/mini_test.h"
#include "transport.h"

using namespace esphome::ntp;

#ifdef __linux__
// The raw clock at the moment the transport calls sendto: the transport must have read the clock before that. It stays
// zero when the sendto below is not the one the program calls, which fails the check on it.
static int64_t g_sendto_entry_us = 0;

// Replaces sendto for this program (the transport and the peers call it). It sits at global scope so that it has C
// linkage on every compiler. The system call goes out directly.
extern "C" ssize_t sendto(int fd, const void *buf, size_t len, int flags, const sockaddr *to, socklen_t to_len) {
  g_sendto_entry_us = esphome::ntp::raw_now_us();
  return ::syscall(SYS_sendto, fd, buf, len, flags, to, to_len);
}
#endif

namespace {

// Hands out the given values; the port is 49152 + (value >> 18).
class ListRng final : public core::RandomSource {
 public:
  explicit ListRng(std::vector<uint16_t> ports) {
    for (uint16_t p : ports)
      this->values_.push_back(uint32_t(p - 49152) << 18);
  }
  uint32_t next_u32() override { return this->values_[this->i_++ % this->values_.size()]; }

 private:
  std::vector<uint32_t> values_;
  size_t i_{0};
};

// A UDP socket bound to the wildcard address of the given port the way the transport binds: dual stack, or IPv4 when
// the host has no IPv6. -1 when the port is taken.
int bind_probe(uint16_t port) {
  const int fd6 = ::socket(AF_INET6, SOCK_DGRAM, 0);
  if (fd6 >= 0) {
    const int off = 0;
    sockaddr_in6 a{};
    a.sin6_family = AF_INET6;
    a.sin6_addr = in6addr_any;
    a.sin6_port = htons(port);
    if (::setsockopt(fd6, IPPROTO_IPV6, IPV6_V6ONLY, &off, sizeof(off)) == 0 &&
        ::bind(fd6, reinterpret_cast<sockaddr *>(&a), sizeof(a)) == 0)
      return fd6;
    ::close(fd6);
    return -1;
  }
  const int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_addr.s_addr = htonl(INADDR_ANY);
  a.sin_port = htons(port);
  if (fd >= 0 && ::bind(fd, reinterpret_cast<sockaddr *>(&a), sizeof(a)) == 0)
    return fd;
  if (fd >= 0)
    ::close(fd);
  return -1;
}

// Ports of the range the transport picks from that no socket uses now, found by binding them all at once. The start is
// random, so two runs on one machine (plain and sanitized, or from several worktrees) do not take the same ports.
// Empty when not enough are free.
std::vector<uint16_t> free_ports(size_t count) {
  std::random_device dev;
  std::mt19937 gen(dev());
  std::uniform_int_distribution<int> pick(49152, 65535);
  std::vector<int> fds;
  std::vector<uint16_t> ports;
  for (int tries = 0; tries < 1000 && ports.size() < count; tries++) {
    const auto port = uint16_t(pick(gen));
    if (std::find(ports.begin(), ports.end(), port) != ports.end())
      continue;
    const int fd = bind_probe(port);
    if (fd >= 0) {
      fds.push_back(fd);
      ports.push_back(port);
    }
  }
  for (int fd : fds)
    ::close(fd);
  if (ports.size() < count)
    ports.clear();
  return ports;
}

// Runs the body with free ports. Another process can take a port between the probe and the bind of the transport:
// the body returns false when the transport did not get the port it was given, and then runs again with new ports.
constexpr int PORT_ATTEMPTS = 4;
template<typename Body> void with_free_ports(size_t count, Body body) {
  for (int attempt = 0; attempt < PORT_ATTEMPTS; attempt++) {
    const auto ports = free_ports(count);
    REQUIRE(ports.size() == count);
    if (body(ports))
      return;
  }
  const bool ports_stayed_free = false;
  CHECK(ports_stayed_free);
}

// A UDP socket on 127.0.0.1 that stands in for a server.
struct Peer {
  int fd{-1};
  uint16_t port{0};
  Peer() {
    this->fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t sl = sizeof(a);
    if (::bind(this->fd, reinterpret_cast<sockaddr *>(&a), sizeof(a)) == 0 &&
        ::getsockname(this->fd, reinterpret_cast<sockaddr *>(&a), &sl) == 0)
      this->port = ntohs(a.sin_port);
  }
  ~Peer() { ::close(this->fd); }
  Peer(const Peer &) = delete;
  Peer &operator=(const Peer &) = delete;
  Endpoint endpoint() const { return Endpoint{core::IpAddress::v4(htonl(INADDR_LOOPBACK)), this->port}; }
  // Waits for a datagram; its length, and the port of the sender.
  int receive(uint8_t *buf, size_t len, uint16_t *from_port) const {
    timeval tv{2, 0};
    ::setsockopt(this->fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    sockaddr_in from{};
    socklen_t sl = sizeof(from);
    const ssize_t n = ::recvfrom(this->fd, buf, len, 0, reinterpret_cast<sockaddr *>(&from), &sl);
    *from_port = ntohs(from.sin_port);
    return int(n);
  }
  void reply(uint16_t to_port, const uint8_t *buf, size_t len) const {
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons(to_port);
    ::sendto(this->fd, buf, len, 0, reinterpret_cast<sockaddr *>(&a), sizeof(a));
  }
};

// Polls the transport until a packet is there (the kernel has it a moment after the send), or gives up.
bool wait_receive(Transport &t, RxPacket *out) {
  const int64_t until = raw_now_us() + 2000000;
  while (raw_now_us() < until) {
    if (t.receive(out))
      return true;
  }
  return false;
}

std::unique_ptr<Transport> make(core::RandomSource *rng) {
  std::unique_ptr<Transport> t(make_transport());
  t->set_random(rng);
  return t;
}

}  // namespace

TEST_CASE(
    "bsd: a request leaves from the random source port of the slot, and the clock is read right before the send") {
  Peer server;
  REQUIRE(server.port != 0);
  with_free_ports(1, [&](const std::vector<uint16_t> &ports) {
    ListRng rng({ports[0]});
    auto t = make(&rng);
    REQUIRE(t->open());
    CHECK(t->local_port(0) == 0);  // no socket before the first send
    const uint8_t req[48] = {0x23, 1, 2, 3};
    int64_t t1 = 0;
    const int64_t before = raw_now_us();
    const bool sent = t->send(0, server.endpoint(), req, sizeof(req), &t1);
    const int64_t after = raw_now_us();
    if (!sent || t->local_port(0) != ports[0])
      return false;
    CHECK(t1 >= before && t1 <= after);
#ifdef __linux__
    CHECK(t1 <= g_sendto_entry_us);  // read before sendto was called, not after it returned
#endif
    uint8_t got[96] = {};
    uint16_t from_port = 0;
    CHECK(server.receive(got, sizeof(got), &from_port) == 48);
    CHECK(std::memcmp(got, req, 48) == 0);
    CHECK(from_port == ports[0]);
    return true;
  });
}

TEST_CASE("bsd: a reply comes back with its slot, the sender and a stamp between the send and the read") {
  Peer a, b;
  with_free_ports(2, [&](const std::vector<uint16_t> &ports) {
    ListRng rng({ports[0], ports[1]});
    auto t = make(&rng);
    REQUIRE(t->open());
    const uint8_t req[48] = {0x23};
    int64_t t1 = 0;
    const bool sent_a = t->send(0, a.endpoint(), req, sizeof(req), &t1);
    const bool sent_b = t->send(3, b.endpoint(), req, sizeof(req), &t1);
    if (!sent_a || !sent_b || t->local_port(0) != ports[0] || t->local_port(3) != ports[1])
      return false;
    uint8_t got[96];
    uint16_t from_a = 0, from_b = 0;
    REQUIRE(a.receive(got, sizeof(got), &from_a) == 48);
    REQUIRE(b.receive(got, sizeof(got), &from_b) == 48);
    CHECK(from_a == ports[0]);
    CHECK(from_b == ports[1]);
    uint8_t rep[48] = {0x24, 9, 8, 7};
    const int64_t sent = raw_now_us();
    b.reply(from_b, rep, sizeof(rep));  // only the second server answers
    RxPacket p;
    REQUIRE(wait_receive(*t, &p));
    const int64_t after = raw_now_us();
    CHECK(p.slot == 3);
    CHECK(p.len == 48);
    CHECK(std::memcmp(p.data, rep, 48) == 0);
    CHECK(p.from == b.endpoint());
    CHECK(p.raw_rx >= sent && p.raw_rx <= after);
    RxPacket none;
    CHECK(!t->receive(&none));
    // Then the first.
    a.reply(from_a, rep, sizeof(rep));
    REQUIRE(wait_receive(*t, &p));
    CHECK(p.slot == 0);
    CHECK(p.from == a.endpoint());
    return true;
  });
}

#ifdef __linux__
TEST_CASE("bsd: the stamp of a reply is the time of its arrival, not that of the read") {
  Peer server;
  with_free_ports(1, [&](const std::vector<uint16_t> &ports) {
    ListRng rng({ports[0]});
    auto t = make(&rng);
    REQUIRE(t->open());
    const uint8_t req[48] = {};
    int64_t t1 = 0;
    if (!t->send(0, server.endpoint(), req, sizeof(req), &t1) || t->local_port(0) != ports[0])
      return false;
    uint8_t got[96];
    uint16_t from = 0;
    REQUIRE(server.receive(got, sizeof(got), &from) == 48);
    // The kernel turns its receive stamps on up to about 1 ms after the first socket asks for them. A packet that comes
    // before that gets the time of the read, so the server answers until a reply has the time of its arrival.
    bool stamped = false;
    for (int i = 0; i < 1000 && !stamped; i++) {
      server.reply(from, req, sizeof(req));
      const int64_t replied = raw_now_us();
      while (raw_now_us() < replied + 1000) {  // the reply waits in the socket for this long
      }
      const int64_t read_from = raw_now_us();
      RxPacket p;
      REQUIRE(wait_receive(*t, &p));
      stamped = p.raw_rx < read_from;
    }
    CHECK(stamped);
    return true;
  });
}
#endif

TEST_CASE("bsd: a reply longer than the receive buffer is cut to the size of the buffer") {
  Peer server;
  with_free_ports(1, [&](const std::vector<uint16_t> &ports) {
    ListRng rng({ports[0]});
    auto t = make(&rng);
    REQUIRE(t->open());
    const uint8_t req[48] = {};
    int64_t t1 = 0;
    if (!t->send(0, server.endpoint(), req, sizeof(req), &t1) || t->local_port(0) != ports[0])
      return false;
    uint8_t got[96];
    uint16_t from = 0;
    REQUIRE(server.receive(got, sizeof(got), &from) == 48);
    uint8_t big[120] = {};
    server.reply(from, big, sizeof(big));
    RxPacket p;
    REQUIRE(wait_receive(*t, &p));
    CHECK(p.len == RxPacket::MAX);
    return true;
  });
}

TEST_CASE("bsd: a source port in use is skipped, then the next random pick is bound") {
  Peer squatter;
  REQUIRE(squatter.port != 0);
  with_free_ports(2, [&](const std::vector<uint16_t> &ports) {
    // The port the first pick would take is taken by a socket bound to all addresses.
    const int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    sockaddr_in any{};
    any.sin_family = AF_INET;
    any.sin_addr.s_addr = htonl(INADDR_ANY);
    any.sin_port = htons(ports[0]);
    if (::bind(fd, reinterpret_cast<sockaddr *>(&any), sizeof(any)) != 0) {
      ::close(fd);
      return false;
    }
    ListRng rng({ports[0], ports[1]});
    auto t = make(&rng);
    REQUIRE(t->open());
    const uint8_t req[48] = {};
    int64_t t1 = 0;
    const bool sent = t->send(1, squatter.endpoint(), req, sizeof(req), &t1);
    ::close(fd);
    return sent && t->local_port(1) == ports[1];
  });
}

TEST_CASE("bsd: release closes the socket; the next send takes a new port") {
  Peer server;
  with_free_ports(2, [&](const std::vector<uint16_t> &ports) {
    ListRng rng({ports[0], ports[1]});
    auto t = make(&rng);
    REQUIRE(t->open());
    const uint8_t req[48] = {};
    int64_t t1 = 0;
    if (!t->send(2, server.endpoint(), req, sizeof(req), &t1) || t->local_port(2) != ports[0])
      return false;
    t->release(2);
    CHECK(t->local_port(2) == 0);
    const int fd = bind_probe(ports[0]);  // only a closed socket gives the port back
    if (fd < 0)
      return false;
    ::close(fd);
    return t->send(2, server.endpoint(), req, sizeof(req), &t1) && t->local_port(2) == ports[1];
  });
}

TEST_CASE("bsd: a slot out of range, or a send before open, fails") {
  ListRng rng({54000});
  auto t = make(&rng);
  Peer server;
  const uint8_t req[48] = {};
  int64_t t1 = 0;
  CHECK(!t->send(0, server.endpoint(), req, sizeof(req), &t1));  // not open
  REQUIRE(t->open());
  CHECK(!t->send(-1, server.endpoint(), req, sizeof(req), &t1));
  CHECK(!t->send(Transport::SLOTS, server.endpoint(), req, sizeof(req), &t1));
  CHECK(t->local_port(-1) == 0);
  CHECK(t->local_port(Transport::SLOTS) == 0);
  t->release(-1);  // nothing happens
  t->release(Transport::SLOTS);
}

TEST_CASE("bsd: an address literal resolves at once and is reported once") {
  ListRng rng({55000});
  auto t = make(&rng);
  ResolvedAddresses out;
  CHECK(t->resolve_result(&out) == ResolveState::RESOLVE_STATE_IDLE);
  t->resolve("192.0.2.7", false);
  REQUIRE(t->resolve_result(&out) == ResolveState::RESOLVE_STATE_DONE);
  CHECK(out.count == 1);
  CHECK(out.addr[0] == core::IpAddress::v4(htonl(0xC0000207)));
  CHECK(t->resolve_result(&out) == ResolveState::RESOLVE_STATE_IDLE);  // reported once
}

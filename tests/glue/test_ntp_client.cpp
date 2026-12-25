// Tests of the ESPHome glue (NTPClient) with its real ESPHome surroundings, on a fake transport and raw clock:
// the build defines NTP_TEST_TRANSPORT, so the host transport is left out and this file brings make_transport()
// and raw_now_us(). The fake resolves names as each test says, and its servers answer with the true time
// (TRUE0_US + raw), 1 ms each way.

#include <cinttypes>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <initializer_list>
#include <map>
#include <string>
#include <unistd.h>
#include <vector>

#include "esphome/components/host/preferences.h"
#include "esphome/components/logger/logger.h"
#include "esphome/components/ntp/build_time.h"
#include "esphome/components/ntp/ntp_client.h"
#include "esphome/components/ntp/ntp_packet.h"
#include "esphome/components/ntp/transport.h"
#include "esphome/components/ntp_server/ntp_server.h"
#include "esphome/core/application.h"
#include "mini_test.h"

#ifndef USE_OTA_STATE_LISTENER
#error "the glue tests are built with ota: (ntp-glue-test.yaml)"
#endif

namespace esphome::ntp {

namespace {

int64_t g_raw = 1000000;  // the fake raw clock, µs
// When the flash was last written (flash_ops.h): on a device ESP-IDF's flash driver says, here each test does.
int64_t g_flash_end = INT64_MIN;

class FakeTransport;
FakeTransport *g_transport = nullptr;  // the one the client under test made

struct Sent {
  int slot;
  Endpoint to;
  uint8_t reach;  // the source's reach register as this request left (shifted for it already)
  uint8_t req[core::NTP_PACKET_SIZE];
};

class FakeTransport final : public Transport {
 public:
  // The servers that answer (address, port 123) and their offset from the true time.
  struct Server {
    core::IpAddress addr;
    bool answers{true};
    int64_t ahead_us{0};
    double root_dispersion_s{0.001};
    uint8_t leap{0};  // the leap indicator of its replies, until the leap second (LEAP_AT_RAW)
  };
  std::vector<Server> servers;
  // What a name resolves to next: unset (PENDING) until a test says; then each resolve() gets this answer.
  // A name in `names` resolves to the test's addresses instead, and an IP literal at once to itself, as the real
  // transports do. One name at a time, as the client asks.
  enum class Answer { PENDING, ADDRESS, FAIL } answer{Answer::PENDING};
  core::IpAddress answer_addr{};
  std::map<std::string, std::vector<core::IpAddress>> names;
  int resolves{0};
  std::map<std::string, std::vector<int64_t>> resolved_at;  // when each name was asked for (raw µs)
  int resolves_of(const char *name) const {
    auto it = this->resolved_at.find(name);
    return it == this->resolved_at.end() ? 0 : int(it->second.size());
  }
  int releases[SLOTS]{};
  std::vector<Sent> sent;
  std::deque<RxPacket> queue;
  const NTPClient *client{nullptr};

  void set_random(core::RandomSource * /*rng*/) override {}
  bool open() override { return true; }
  void close() override {}
  bool send(int slot, const Endpoint &to, const uint8_t *buf, size_t len, int64_t *raw_t1) override {
    if (!to.valid())
      return false;
    *raw_t1 = g_raw;
    const int src = this->client != nullptr ? this->client->server_source(slot) : -1;
    const uint8_t reach =
        src >= 0 && this->client->client_core() != nullptr ? this->client->client_core()->source(src).reach() : 0;
    Sent s{slot, to, reach, {}};
    std::memcpy(s.req, buf, len < sizeof(s.req) ? len : sizeof(s.req));
    this->sent.push_back(s);
    for (const Server &s : this->servers) {
      if (s.addr == to.addr && s.answers && to.port == core::NTP_PORT)
        this->queue.push_back(this->reply_(slot, to, buf, len, s.ahead_us, s.root_dispersion_s, s.leap));
    }
    return true;
  }
  void release(int slot) override { this->releases[slot]++; }
  uint16_t local_port(int slot) const override { return uint16_t(50000 + slot); }
  bool receive(RxPacket *out) override {
    if (this->queue.empty() || this->queue.front().raw_rx > g_raw)
      return false;
    *out = this->queue.front();
    this->queue.pop_front();
    return true;
  }
  void resolve(const char *name, bool /*prefer_ipv6*/) override {
    this->resolves++;
    this->resolved_at[name].push_back(g_raw);
    this->pending_ = true;
    this->name_ = name;
  }
  ResolveState resolve_result(ResolvedAddresses *out) override {
    if (!this->pending_)
      return ResolveState::RESOLVE_STATE_IDLE;
    core::IpAddress own;
    const bool literal = core::IpAddress::parse(this->name_, &own);
    auto named = this->names.find(this->name_);
    if (literal || named != this->names.end()) {
      this->pending_ = false;
      out->count = 0;
      if (literal) {
        out->add(own);
      } else {
        for (const core::IpAddress &a : named->second)
          out->add(a);
      }
      return out->count > 0 ? ResolveState::RESOLVE_STATE_DONE : ResolveState::RESOLVE_STATE_FAILED;
    }
    if (this->answer == Answer::PENDING)
      return ResolveState::RESOLVE_STATE_PENDING;
    this->pending_ = false;
    if (this->answer == Answer::FAIL)
      return ResolveState::RESOLVE_STATE_FAILED;
    out->count = 0;
    out->add(this->answer_addr);
    return ResolveState::RESOLVE_STATE_DONE;
  }
#if NTP_HAS_SERVED
  int local_addresses(core::IpAddress * /*out*/, int /*max*/) override { return 0; }
#endif

  // A reply as the server at `from` would send it now (the true time + ahead_us), arriving 2.05 ms later.
  RxPacket reply_(int slot, const Endpoint &from, const uint8_t *req, size_t len, int64_t ahead_us,
                  double root_dispersion_s = 0.001, uint8_t leap = 0) const {
    core::Packet q{};
    core::decode(req, len, q);
    const int64_t true_us = true_utc_us(g_raw) + ahead_us;
    core::Packet p{};
    p.leap = g_raw >= LEAP_AT_RAW ? 0 : leap;
    p.version = 4;
    p.mode = core::Mode::MODE_SERVER;
    p.stratum = 2;
    p.poll = q.poll;
    p.precision = -20;
    p.root_delay = core::s_to_ntp_short(0.001);
    p.root_dispersion = core::s_to_ntp_short(root_dispersion_s);
    p.reference_id = core::make_refid('T', 'E', 'S', 'T');
    p.reference_ts = core::unix_ns_to_ntp(core::to_unix_ns(core::UtcUs{true_us - 1000000}));
    p.origin_ts = q.transmit_ts;
    p.receive_ts = core::unix_ns_to_ntp(core::to_unix_ns(core::UtcUs{true_us + 1000}));
    p.transmit_ts = core::unix_ns_to_ntp(core::to_unix_ns(core::UtcUs{true_us + 1050}));
    RxPacket r{};
    r.from = from;
    r.slot = int8_t(slot);
    r.raw_rx = g_raw + 2050;
    r.len = uint8_t(core::NTP_PACKET_SIZE);
    core::encode(p, r.data);
    return r;
  }
  static int64_t true_utc_us(int64_t raw) { return TRUE0_US + raw + (raw >= LEAP_AT_RAW ? LEAP_STEP_US : 0); }
  // The UTC of the servers steps by LEAP_STEP_US at this raw time: a leap second (-1 s inserted, +1 s deleted).
  static inline int64_t LEAP_AT_RAW = INT64_MAX;
  static inline int64_t LEAP_STEP_US = 0;
  // A day after the build. The first guess of the client is the pinned build time, so its first sync is a step.
  static inline int64_t TRUE0_US = 0;

 private:
  bool pending_{false};
  const char *name_{nullptr};
};

// An address as the client parses it from its text (an IP literal in `servers:`).
core::IpAddress ip(const char *text) {
  core::IpAddress a;
  core::IpAddress::parse(text, &a);
  return a;
}

core::IpAddress v4(uint8_t a, uint8_t b, uint8_t c, uint8_t d) {
  char text[16];
  snprintf(text, sizeof text, "%u.%u.%u.%u", a, b, c, d);
  return ip(text);
}

// A reference clock `ahead_us` off the true time, with a sample every second while `on` (a GPS's PPS).
struct FakeRefclock final : core::Refclock {
  int64_t ahead_us{0};
  bool on{true};
  int asked{0};  // how often the client asked for samples
  int take_samples(int64_t raw_now, core::RefclockSample *out, int max) override {
    this->asked++;
    const int64_t second = raw_now / 1000000;
    if (!this->on || max < 1 || second == this->second_)
      return 0;
    this->second_ = second;
    const int64_t raw = second * 1000000;
    out[0] = core::RefclockSample{raw, core::UtcUs{FakeTransport::true_utc_us(raw) + this->ahead_us}, 2.0, 0};
    return 1;
  }
  void stop() { this->on = false; }

 private:
  int64_t second_{-1};
};

constexpr uint32_t PPS_REFID = 0x50505300;  // "PPS"

// The client under test: one server by name (and a reference clock, if given), the system clock left alone,
// nothing saved. `configure`, if given, sets more options before setup().
struct Bench {
  NTPClient client;
  explicit Bench(const char *name = "ntp.test", core::Refclock *refclock = nullptr, bool trust = false,
                 void (*configure)(NTPClient &) = nullptr)
      : Bench(std::initializer_list<const char *>{name}, refclock, trust, configure) {}
  // One server per name, in this order.
  Bench(std::initializer_list<const char *> names, core::Refclock *refclock = nullptr, bool trust = false,
        void (*configure)(NTPClient &) = nullptr) {
    FakeTransport::TRUE0_US = (int64_t(App.get_build_time()) + 86400) * 1000000;
    FakeTransport::LEAP_AT_RAW = INT64_MAX;
    FakeTransport::LEAP_STEP_US = 0;
    this->client.set_set_system_time(false);
    this->client.set_save_frequency(false);
    if (configure != nullptr)
      configure(this->client);
    for (const char *name : names)
      this->client.add_server(name, core::NTP_PORT, false, 4, 6, true);
    if (refclock != nullptr)
      this->client.add_refclock(refclock, false, trust, false, false, PPS_REFID);
    this->client.setup();
    g_transport->client = &this->client;
  }
  ~Bench() { g_transport = nullptr; }
  FakeTransport &t() { return *g_transport; }
  // The requests sent to `addr`, and from which server slots.
  size_t sent_to(const core::IpAddress &addr, uint32_t *slots = nullptr) {
    size_t n = 0;
    for (const Sent &s : this->t().sent) {
      if (s.to.addr == addr) {
        n++;
        if (slots != nullptr)
          *slots |= 1u << s.slot;
      }
    }
    return n;
  }
  const core::Source &source() const { return this->client.client_core()->source(this->client.server_source(0)); }
  // The main loop for `seconds` of raw time, every 10 ms.
  void run(double seconds) {
    const int64_t until = g_raw + int64_t(seconds * 1e6);
    while (g_raw < until) {
      g_raw += 10000;
      this->client.loop();
    }
  }
  // Runs until cond() holds, at most `seconds`; whether it did.
  template<typename F> bool run_until(double seconds, F cond) {
    const int64_t until = g_raw + int64_t(seconds * 1e6);
    while (g_raw < until) {
      if (cond())
        return true;
      g_raw += 10000;
      this->client.loop();
    }
    return cond();
  }
  // The model against the true time, µs.
  double error_us() const { return double(this->client.now_utc_us() - FakeTransport::true_utc_us(g_raw)); }
};

// What is logged while fn runs, as text. The tests' logger is silent (main.cpp: no console); meanwhile it writes
// to stdout as ESPHome's host logger does, and stdout is a file.
template<typename F> std::string logged(F fn) {
  std::fflush(stdout);
  std::FILE *file = std::tmpfile();
  const int out = dup(STDOUT_FILENO);
  if (file == nullptr || out < 0 || dup2(fileno(file), STDOUT_FILENO) < 0)
    std::abort();
  logger::global_logger->set_baud_rate(115200);
  fn();
  logger::global_logger->set_baud_rate(0);
  std::fflush(stdout);
  dup2(out, STDOUT_FILENO);
  close(out);
  std::string text;
  char buf[4096];
  std::rewind(file);
  for (size_t n; (n = std::fread(buf, 1, sizeof(buf), file)) > 0;)
    text.append(buf, n);
  std::fclose(file);
  return text;
}

// How often `what` stands in `text`.
int count(const std::string &text, const char *what) {
  int n = 0;
  for (size_t at = text.find(what); at != std::string::npos; at = text.find(what, at + 1))
    n++;
  return n;
}

}  // namespace

// The NTP servers of a DHCP lease, as the client reads them from lwIP's table on a device.
struct DhcpLease {
  static void set(NTPClient &client, const core::IpAddress *servers, int n) {
    client.update_dhcp_servers_(servers, n, g_raw);
  }
  // What the client logged of the source with core index i: its bad-selection count and reported flags.
  static int bad(const NTPClient &client, int i) { return client.bad_[i]; }
  static int reported(const NTPClient &client, int i) { return client.reported_[i]; }
};

Transport *make_transport() {
  g_transport = new FakeTransport();
  return g_transport;
}

int64_t raw_now_us() { return g_raw; }

int64_t last_flash_op_end_us() { return g_flash_end; }

// ntp_server's host transport opens its socket with this (transport_bsd.cpp, left out here): no socket, so the
// server's tests call its responder themselves.
int open_udp_socket(int /*family*/) { return -1; }
// ... and reads its stamps with these, which without a socket are never called.
int64_t realtime_us() { return 0; }
bool kernel_rx_stamp_us(const msghdr & /*msg*/, int64_t * /*us*/) { return false; }

}  // namespace esphome::ntp

using esphome::ntp::Bench;
using esphome::ntp::count;
using esphome::ntp::FakeTransport;
using esphome::ntp::g_flash_end;
using esphome::ntp::g_raw;
using esphome::ntp::ip;
using esphome::ntp::logged;
using esphome::ntp::v4;
namespace core = esphome::ntp::core;

TEST_CASE("glue: v4 builds the address of its four bytes in order") {
  CHECK(v4(192, 0, 2, 1) == ip("192.0.2.1"));
  CHECK(esphome::ntp::address_refid(v4(192, 0, 2, 1)) == 0xC0000201u);
}

TEST_CASE("glue: the reference ID of an address is the IPv4 address, or MD5(IPv6 address)[0:4] (RFC 5905 7.3)") {
  CHECK(esphome::ntp::address_refid(ip("192.0.2.1")) == 0xC0000201u);
  CHECK(esphome::ntp::address_refid(core::IpAddress{}) == 0);
#if NTP_HAS_IPV6
  // Expected values: hashlib.md5(ipaddress.IPv6Address(x).packed).hexdigest()[:8] (RFC 5905 7.3).
  CHECK(esphome::ntp::address_refid(ip("2001:db8::1")) == 0x39ab9b37u);
  CHECK(esphome::ntp::address_refid(ip("::1")) == 0xcf404dc8u);
  CHECK(esphome::ntp::address_refid(ip("2a01:6f0:ffff::7")) == 0xc7cfed53u);
#else
#error "the glue tests are built with IPv6 (ntp-glue-test.yaml)"
#endif
}

TEST_CASE("glue: a name without an address is not polled; its iburst runs once it resolves") {
  Bench b;
  b.t().servers.push_back({v4(192, 0, 2, 1)});
  // The name doesn't resolve for 30 s (no DNS yet), then fails for a while: no poll is made or counted.
  b.run(30);
  CHECK(b.t().resolves == 1);
  b.t().answer = FakeTransport::Answer::FAIL;
  b.run(30);
  CHECK(b.t().resolves >= 2);  // asked again (28 s after the failed round)
  CHECK(b.t().sent.empty());
  CHECK(b.source().sent() == 0);
  CHECK(b.source().reach() == 0);
  CHECK(!b.client.is_synchronized());
  // It resolves (at the next round): the iburst goes out at once, and the client syncs within seconds, not at
  // the normal interval.
  b.t().answer = FakeTransport::Answer::ADDRESS;
  b.t().answer_addr = v4(192, 0, 2, 1);
  CHECK(b.run_until(300, [&] { return b.client.server_address(0).valid(); }));
  const int64_t resolved_at = g_raw;
  CHECK(b.run_until(15, [&] { return b.client.is_synchronized(); }));
  CHECK(g_raw - resolved_at <= 10000000);
  CHECK(b.t().sent.size() >= 3);
  CHECK(b.source().sent() == uint32_t(b.t().sent.size()));  // every poll counted left
  CHECK(std::fabs(b.error_us()) < 100.0);
}

TEST_CASE("glue: the options of a server and of a reference clock reach their sources") {
  static esphome::ntp::FakeRefclock pps[2];
  for (auto &p : pps)
    p.stop();
  // Every argument has a value that differs from those of its neighbours, so one passed on in the place of another
  // shows. Over the two clocks, prefer, trust and require each get a distinct pair of values.
  Bench b(std::initializer_list<const char *>{}, nullptr, false, [](esphome::ntp::NTPClient &c) {
    c.add_server("192.0.2.1", 1123, true, 5, 7, false, 6, 3, 4, 9);
    c.add_refclock(&pps[0], true, true, false, false, 0x50505330, 5, 20);
    c.add_refclock(&pps[1], true, false, true, false, 0x50505331, 6, 21);
  });
  const core::Source &s = b.client.client_core()->source(b.client.server_source(0));
  const core::SourceConfig &sc = s.config();
  CHECK(sc.prefer && !sc.iburst);
  CHECK(sc.min_poll == 5 && sc.max_poll == 7 && sc.poll_target == 6);
  CHECK(sc.filter == 3 && sc.min_samples == 4 && sc.max_samples == 9);
  const core::RefclockConfig &first = b.client.client_core()->refclock(0).config();
  CHECK(first.prefer && first.trust && !first.require && !first.noselect);
  CHECK(first.reference_id == 0x50505330 && first.poll == 5 && first.filter == 20);
  const core::RefclockConfig &second = b.client.client_core()->refclock(1).config();
  CHECK(second.prefer && !second.trust && second.require && !second.noselect);
  CHECK(second.reference_id == 0x50505331 && second.poll == 6 && second.filter == 21);
  // Without iburst the first request is alone: the next one comes after the poll interval, 2^5 s. It goes to the port
  // of the server.
  b.run(20);
  REQUIRE(b.t().sent.size() == 1);
  CHECK(b.t().sent[0].to.port == 1123);
}

TEST_CASE("glue: noselect of a reference clock reaches its source") {
  static esphome::ntp::FakeRefclock pps;
  pps.stop();
  Bench b(std::initializer_list<const char *>{}, nullptr, false,
          [](esphome::ntp::NTPClient &c) { c.add_refclock(&pps, false, false, false, true, 0x50505330, 4, 64); });
  const core::RefclockConfig &rc = b.client.client_core()->refclock(0).config();
  CHECK(rc.noselect && !rc.prefer && !rc.trust && !rc.require);
}

TEST_CASE("glue: a name is not resolved again while its server answers; another server after it is a new source") {
  Bench b("pool.test");  // a name with several addresses: each resolve may give another one
  const core::IpAddress a = v4(192, 0, 2, 1), other = v4(192, 0, 2, 2);
  b.t().servers.push_back({a});
  b.t().servers.push_back({other, true, 20000});  // another server, 20 ms off the first
  b.t().answer = FakeTransport::Answer::ADDRESS;
  b.t().answer_addr = a;
  b.run(1800);  // 30 min, far beyond 8 << max_poll s (512 s): a server that answers has its name looked up once
  b.t().answer_addr = other;
  CHECK(b.t().resolves == 1);
  CHECK(b.client.is_synchronized());
  CHECK(b.client.server_address(0) == a);
  CHECK(b.t().releases[0] == 1);  // the first address: a fresh socket (nothing was sent before)
  const uint32_t received = b.source().received();
  CHECK(received >= 20);
  // The first server stops answering: once its reach register is all zeros (8 polls) the name is resolved again,
  // to the other server.
  b.t().servers[0].answers = false;
  const size_t before = b.t().sent.size();
  CHECK(b.run_until(1800, [&] { return b.t().sent.size() > before && b.t().sent.back().to.addr == other; }));
  CHECK(b.t().sent.size() - before >= 8);
  CHECK(b.t().resolves == 2);
  CHECK(b.client.server_address(0) == other);
  CHECK(b.t().releases[0] == 2);  // another server: another source port (RFC 9109)
  // A new source: nothing of the first server is left (its reach register, samples, counters).
  CHECK(b.t().sent.back().reach == 0);
  CHECK(b.source().received() == 0);
  // A late reply of the first server (to its last request) is not the new source's.
  const esphome::ntp::Sent *to_a = nullptr;
  for (const esphome::ntp::Sent &s : b.t().sent)
    to_a = s.to.addr == a ? &s : to_a;
  REQUIRE(to_a != nullptr);
  b.run(0.1);  // the other server's answer to its first request
  const uint32_t from_other = b.source().received();
  CHECK(from_other == 1);
  b.t().servers[1].answers = false;
  b.t().queue.push_back(b.t().reply_(0, {a, core::NTP_PORT}, to_a->req, sizeof(to_a->req), 0));
  b.run(0.1);
  CHECK(b.t().queue.empty());
  CHECK(b.source().received() == from_other);
  b.t().servers[1].answers = true;
  // The other server is followed: its time, 20 ms ahead, slewed to over the next minutes.
  b.run(1200);
  CHECK(b.source().received() >= 4);
  CHECK(b.client.is_synchronized());
  CHECK(std::fabs(b.error_us() - 20000.0) < 1000.0);
}

TEST_CASE("glue: a reply counts only from its server's address and port, on its server's socket") {
  Bench b;
  const core::IpAddress a = v4(192, 0, 2, 1);
  b.t().servers.push_back({a});
  b.t().answer = FakeTransport::Answer::ADDRESS;
  b.t().answer_addr = a;
  CHECK(b.run_until(15, [&] { return b.client.is_synchronized(); }));
  // The server falls silent; its next request goes unanswered.
  b.t().servers[0].answers = false;
  const size_t before = b.t().sent.size();
  REQUIRE(b.run_until(120, [&] { return b.t().sent.size() > before; }));
  const esphome::ntp::Sent last = b.t().sent.back();
  const uint32_t received = b.source().received();
  // The right reply to it, as if from elsewhere: none of these is taken.
  auto inject = [&](int slot, core::IpAddress from, uint16_t port) {
    b.t().queue.push_back(b.t().reply_(slot, {from, port}, last.req, sizeof(last.req), 0));
  };
  inject(last.slot, v4(192, 0, 2, 99), core::NTP_PORT);  // another address
  inject(last.slot, a, 124);                             // another port
  inject(1, a, core::NTP_PORT);                          // another socket (a slot with no server)
  b.run(0.1);
  CHECK(b.t().queue.empty());
  CHECK(b.source().received() == received);
  // The same from the server's address and port, on its socket, is.
  inject(last.slot, a, core::NTP_PORT);
  b.run(0.1);
  CHECK(b.source().received() == received + 1);
}

TEST_CASE("glue: the precise API's maps take any time, also before the first sync") {
  // Before setup there is no model: the maps go by the system clock, and must not overflow at the extremes.
  esphome::ntp::NTPClient idle;
  const int64_t now_raw = esphome::ntp::raw_now_us();
  const int64_t limit = core::ModelSnapshot::LIMIT_US;
  for (int64_t v : {INT64_MAX, INT64_MIN, int64_t(0), now_raw}) {
    const int64_t r = idle.utc_to_raw_us(v), u = idle.raw_to_utc_us(v);
    CHECK(r >= -limit && r <= limit);
    CHECK(u >= -limit && u <= limit);
  }
  CHECK(idle.utc_to_raw_us(INT64_MAX) > idle.utc_to_raw_us(INT64_MIN));
  CHECK(idle.raw_to_utc_us(INT64_MAX) > idle.raw_to_utc_us(INT64_MIN));
  // After the first sync: the model's maps.
  Bench b;
  const core::IpAddress a = v4(192, 0, 2, 1);
  b.t().servers.push_back({a});
  b.t().answer = FakeTransport::Answer::ADDRESS;
  b.t().answer_addr = a;
  CHECK(b.run_until(15, [&] { return b.client.is_synchronized(); }));
  for (int64_t v : {INT64_MAX, INT64_MIN}) {
    CHECK(b.client.utc_to_raw_us(v) >= -limit && b.client.utc_to_raw_us(v) <= limit);
    CHECK(b.client.raw_to_utc_us(v) >= -limit && b.client.raw_to_utc_us(v) <= limit);
  }
  const int64_t t = FakeTransport::true_utc_us(g_raw) + 3600LL * 1000000;
  CHECK(std::llabs(b.client.raw_to_utc_us(b.client.utc_to_raw_us(t)) - t) <= 1);
}

TEST_CASE("glue: a reference clock is followed alone at stratum 1, and is what a server of this clock shows") {
  esphome::ntp::FakeRefclock pps;
  Bench b("ntp.test", &pps);  // the server's name never resolves: no server is reachable
  // Three polls of the clock (the reference clock's `poll` default: 16 s), the first at once.
  CHECK(b.run_until(60, [&] { return b.client.is_synchronized(); }));
  core::ClientStatus st = b.client.status();
  CHECK(st.selected_refclock == 0 && st.selected == -1);
  CHECK(st.stratum == 1);
  CHECK(b.client.reference_id() == esphome::ntp::PPS_REFID);
  CHECK(!b.client.selected_address().valid());
  CHECK(std::strcmp(b.client.refclock_state_str(0), "selected") == 0);
  CHECK(std::fabs(b.error_us()) < 10.0);
  // The server appears and agrees: the clock is still the one followed, the server a candidate beside it.
  const core::IpAddress a = v4(192, 0, 2, 1);
  b.t().servers.push_back({a});
  b.t().answer = FakeTransport::Answer::ADDRESS;
  b.t().answer_addr = a;
  CHECK(b.run_until(120, [&] { return b.source().truechimer; }));
  CHECK(b.client.status().selected_refclock == 0 && b.client.status().truechimers == 2);
  // The clock stops: the server is followed, at its stratum, with its address as the reference ID.
  pps.stop();
  CHECK(b.run_until(300, [&] { return b.client.status().selected == b.client.server_source(0); }));
  CHECK(b.client.is_synchronized());
  CHECK(b.client.status().stratum == 3);
  CHECK(b.client.reference_id() == esphome::ntp::address_refid(a));
  CHECK(std::strcmp(b.client.refclock_state_str(0), "unusable") == 0);
}

TEST_CASE("glue: a reference clock one server disagrees with is not followed: no majority") {
  esphome::ntp::FakeRefclock pps;
  pps.ahead_us = 1000000;  // its seconds are named wrong
  Bench b("ntp.test", &pps);
  const core::IpAddress a = v4(192, 0, 2, 1);
  b.t().servers.push_back({a});
  b.t().answer = FakeTransport::Answer::ADDRESS;
  b.t().answer_addr = a;
  CHECK(b.run_until(60, [&] { return b.source().received() >= 6; }));
  b.run(60);
  CHECK(b.client.sync_state() != core::SyncState::SYNC_STATE_SYNCED);
  CHECK(b.client.status().truechimers == 0);
  CHECK(std::strcmp(b.client.refclock_state_str(0), "falseticker") == 0);
}

TEST_CASE("glue: two reference clocks fill the build's two slots and are both in the selection; a third is not "
          "added") {
  // The slots are counted at build time (NTP_MAX_REFCLOCKS: gps_pps's codegen on a device, the build flag of
  // ntp-glue-test.yaml here), as a node with two GPS modules has them.
  static_assert(core::MAX_REFCLOCKS == 2, "ntp-glue-test.yaml builds two reference clock slots");
  static_assert(core::MAX_SELECTION == core::MAX_SOURCES + 2, "the selection has a place for each");
  static esphome::ntp::FakeRefclock clocks[3];
  for (esphome::ntp::FakeRefclock &c : clocks)
    c = esphome::ntp::FakeRefclock();
  Bench b("ntp.test", nullptr, false, [](esphome::ntp::NTPClient &c) {
    for (uint32_t i = 0; i < 3; i++)
      c.add_refclock(&clocks[i], false, false, false, false, 0x50505330 + i);  // PPS0, PPS1, PPS2
  });  // the server's name never resolves: only the clocks are sources
  CHECK(b.client.client_core()->refclock_count() == 2);
  CHECK(b.client.refclock_state_str(2) == nullptr);
  const std::string log = logged([&] { b.run_until(60, [&] { return b.client.is_synchronized(); }); });
  REQUIRE(b.client.is_synchronized());
  // Both are used: one is followed, the other agrees with it.
  const int followed = b.client.status().selected_refclock;
  REQUIRE((followed == 0 || followed == 1));
  CHECK(b.run_until(60, [&] { return b.client.status().truechimers == 2; }));
  CHECK(std::strcmp(b.client.refclock_state_str(followed), "selected") == 0);
  CHECK(std::strcmp(b.client.refclock_state_str(1 - followed), "candidate") == 0);
  CHECK(b.client.status().stratum == 1);
  CHECK(b.client.reference_id() == 0x50505330u + uint32_t(followed));
  CHECK(count(log, followed == 0 ? "Selected source PPS0" : "Selected source PPS1") == 1);
  CHECK(std::fabs(b.error_us()) < 10.0);
  CHECK(clocks[0].asked > 0);
  CHECK(clocks[1].asked > 0);
  CHECK(clocks[2].asked == 0);  // the third has no slot: never a source
  // The followed one stops: the other takes over, by its reference ID.
  clocks[followed].stop();
  CHECK(b.run_until(300, [&] { return b.client.status().selected_refclock == 1 - followed; }));
  CHECK(b.client.is_synchronized());
  CHECK(b.run_until(600, [&] { return std::strcmp(b.client.refclock_state_str(followed), "unusable") == 0; }));
  CHECK(std::strcmp(b.client.refclock_state_str(1 - followed), "selected") == 0);
  CHECK(b.client.reference_id() == 0x50505331u - uint32_t(followed));
  CHECK(b.client.refclock_state_str(2) == nullptr);
}

TEST_CASE("glue: two names that resolve to the same address are not two sources: the second waits for another "
          "address, resolved again at growing intervals") {
  // 0.is.pool and 2.is.pool both gave 93.95.229.195: an address another source has is skipped; the name stays
  // unresolved and is resolved again, 32 s after its lookup, then 64 s, 128 s, ... (doubling each time).
  Bench b({"0.pool.test", "2.pool.test"});
  const core::IpAddress a = v4(192, 0, 2, 1), other = v4(192, 0, 2, 2);
  b.t().servers.push_back({a});
  b.t().servers.push_back({other});
  b.t().names["0.pool.test"] = {a};
  b.t().names["2.pool.test"] = {a};
  CHECK(b.run_until(60, [&] { return b.client.is_synchronized(); }));
  CHECK(b.run_until(400, [&] { return b.t().resolves_of("2.pool.test") >= 4; }));
  uint32_t slots = 0;
  CHECK(b.sent_to(a, &slots) >= 3);
  CHECK(slots == 1u);  // polled by the first name's source only
  CHECK(b.client.server_address(0) == a);
  CHECK(!b.client.server_address(1).valid());
  CHECK(b.t().resolves_of("0.pool.test") == 1);  // resolved, not asked again
  const std::vector<int64_t> &at = b.t().resolved_at["2.pool.test"];
  // A back-off per name from each lookup's start: 32 s, doubling (SPEC 7.1, 11.12).
  CHECK(std::llabs(at[1] - at[0] - 32000000) <= 20000);
  CHECK(std::llabs(at[2] - at[1] - 64000000) <= 20000);
  CHECK(std::llabs(at[3] - at[2] - 128000000) <= 20000);
  // Its next answer is another address: taken, and polled; no more rounds.
  b.t().names["2.pool.test"] = {other};
  CHECK(b.run_until(300, [&] { return b.sent_to(other) > 0; }));
  CHECK(b.client.server_address(1) == other);
  const int asked = b.t().resolves_of("2.pool.test");
  b.run(4000);
  CHECK(b.t().resolves_of("2.pool.test") == asked);
}

TEST_CASE("glue: a name takes the first address of its answer that no other source has") {
  // Every address of the answer in turn, until one is free; not resolved again.
  Bench b({"0.pool.test", "2.pool.test"});
  const core::IpAddress a = v4(192, 0, 2, 1), other = v4(192, 0, 2, 2);
  b.t().servers.push_back({a});
  b.t().servers.push_back({other});
  b.t().names["0.pool.test"] = {a, other};
  b.t().names["2.pool.test"] = {a, other};
  CHECK(b.run_until(60, [&] { return b.sent_to(a) > 0 && b.sent_to(other) > 0; }));
  CHECK(b.client.server_address(0) == a);
  CHECK(b.client.server_address(1) == other);
  CHECK(b.t().resolves_of("0.pool.test") == 1);
  CHECK(b.t().resolves_of("2.pool.test") == 1);
}

TEST_CASE("glue: an IP literal keeps its address; a name that resolves to it does not get it") {
  // An IP literal is added at once, before any name resolves: the name,
  // listed first and resolved in the same round here, still doesn't take its address.
  Bench b({"ntp.test", "192.0.2.1"});
  const core::IpAddress a = ip("192.0.2.1"), other = ip("192.0.2.2");
  b.t().servers.push_back({a});
  b.t().servers.push_back({other});
  b.t().names["ntp.test"] = {a};
  b.run(60);
  uint32_t slots = 0;
  CHECK(b.sent_to(a, &slots) >= 3);
  CHECK(slots == 2u);  // the literal's source only
  CHECK(b.client.server_address(1) == a);
  CHECK(!b.client.server_address(0).valid());
  // A source with an address keeps it when its name, resolved again, gives only one in use (SPEC 7.1).
  b.t().names["ntp.test"] = {other};
  CHECK(b.run_until(300, [&] { return b.client.server_address(0) == other; }));
  b.t().names["ntp.test"] = {a};
  b.t().servers[1].answers = false;  // its reach register runs empty: the name is resolved again
  const int before = b.t().resolves_of("ntp.test");
  CHECK(b.run_until(1800, [&] { return b.t().resolves_of("ntp.test") > before; }));
  b.run(1);
  CHECK(b.client.server_address(0) == other);
}

TEST_CASE("glue: an IP literal configured twice is one source; the second is not added") {
  // An address already in use is refused, logged as "Could not add source".
  Bench b({"192.0.2.1", "192.0.2.1"});
  b.t().servers.push_back({ip("192.0.2.1")});
  CHECK(b.client.server_source(0) >= 0);
  CHECK(b.client.server_source(1) < 0);
  CHECK(b.run_until(60, [&] { return b.client.is_synchronized(); }));
  uint32_t slots = 0;
  CHECK(b.sent_to(ip("192.0.2.1"), &slots) >= 3);
  CHECK(slots == 1u);
  CHECK(b.t().resolves_of("192.0.2.1") == 1);  // the first one's only
}

TEST_CASE("glue: a DHCP server another source has is not added; a name doesn't take a DHCP server's address") {
  // An address already in use is refused, for DHCP servers too.
  Bench b({"192.0.2.1", "ntp.test"});
  const core::IpAddress lit = ip("192.0.2.1"), dhcp = v4(192, 0, 2, 3), next = v4(192, 0, 2, 4);
  b.t().servers.push_back({lit});
  b.t().servers.push_back({dhcp});
  b.t().servers.push_back({next});
  // The lease names the literal's address and another one: only the other one becomes a source.
  const core::IpAddress lease[2] = {lit, dhcp};
  esphome::ntp::DhcpLease::set(b.client, lease, 2);
  int dhcp_slot = -1;
  for (int i = 0; i < esphome::ntp::NTPClient::SERVER_SLOTS; i++) {
    if (b.client.server_source(i) >= 0 && b.client.server_name(i) == nullptr) {
      CHECK(dhcp_slot < 0);
      dhcp_slot = i;
    }
  }
  REQUIRE(dhcp_slot >= 0);
  CHECK(b.client.server_address(dhcp_slot) == dhcp);
  // The name's answer starts with the DHCP server's address: it takes the next one.
  b.t().names["ntp.test"] = {dhcp, next};
  CHECK(b.run_until(60, [&] { return b.sent_to(next) > 0; }));
  CHECK(b.client.server_address(1) == next);
  uint32_t slots = 0;
  CHECK(b.sent_to(dhcp, &slots) > 0);
  CHECK(slots == 1u << dhcp_slot);
  // The lease drops it: the source goes.
  esphome::ntp::DhcpLease::set(b.client, lease, 1);
  CHECK(b.client.server_source(dhcp_slot) < 0);
}

TEST_CASE("glue: a name whose source is a falseticker in 4 selections in a row it started gets another address") {
  // After 4 bad selections in a row started by that source, its name is given another address.
  Bench b({"192.0.2.1", "192.0.2.2", "pool.test"});
  const core::IpAddress t1 = ip("192.0.2.1"), t2 = ip("192.0.2.2"), bad = v4(192, 0, 2, 9), good = v4(192, 0, 2, 10);
  b.t().servers.push_back({t1});
  b.t().servers.push_back({t2});
  b.t().servers.push_back({bad, true, 2000000});  // 2 s ahead
  b.t().servers.push_back({good});
  b.t().names["pool.test"] = {bad, good};
  CHECK(b.run_until(1800, [&] { return b.client.server_address(2) == good; }));
  CHECK(b.t().resolves_of("pool.test") == 2);
  CHECK(b.run_until(600, [&] { return b.sent_to(good) >= 3; }));
}

TEST_CASE("glue: a DHCP server that takes the place of one that left starts with nothing logged of it") {
  // A new source's bad count and reported messages start from zero.
  Bench b({"192.0.2.1", "192.0.2.2"});
  const core::IpAddress t1 = ip("192.0.2.1"), t2 = ip("192.0.2.2"), bad = v4(192, 0, 2, 9), next = v4(192, 0, 2, 10);
  b.t().servers.push_back({t1});
  b.t().servers.push_back({t2});
  b.t().servers.push_back({bad, true, 2000000});  // 2 s ahead: a falseticker
  b.t().servers.push_back({next});
  esphome::ntp::DhcpLease::set(b.client, &bad, 1);
  const int index = b.client.server_source(2);
  REQUIRE(index >= 0);
  CHECK(b.run_until(1800, [&] {
    return esphome::ntp::DhcpLease::bad(b.client, index) > 0 && esphome::ntp::DhcpLease::reported(b.client, index) != 0;
  }));
  // The lease names another server instead: it gets the same source, and none of the old one's log state.
  esphome::ntp::DhcpLease::set(b.client, &next, 1);
  REQUIRE(b.client.server_source(2) == index);
  CHECK(b.client.server_address(2) == next);
  CHECK(esphome::ntp::DhcpLease::bad(b.client, index) == 0);
  CHECK(esphome::ntp::DhcpLease::reported(b.client, index) == 0);
}

// The selection messages (NTPClient::log_selection_messages_): each one's text, and that it comes once. A new
// selection lets every source be reported again, so what counts is the log after the "Selected source" line.

#define EOL "\033[0m\n"  // the logger ends a line with the colour reset

namespace {
std::string after_selection(const std::string &log) {
  const size_t at = log.find("Selected source");
  return at == std::string::npos ? std::string() : log.substr(at);
}
}  // namespace

TEST_CASE("glue: the log names the selected source once and a falseticker once") {
  Bench b({"192.0.2.1", "192.0.2.2", "192.0.2.9"});
  b.t().servers.push_back({ip("192.0.2.1")});
  b.t().servers.push_back({ip("192.0.2.2")});
  b.t().servers.push_back({ip("192.0.2.9"), true, 2000000});  // 2 s ahead
  const std::string log = logged([&] { b.run(1800); });
  CHECK(b.client.is_synchronized());
  CHECK(count(log, "Selected source 192.0.2.1" EOL) + count(log, "Selected source 192.0.2.2" EOL) == 1);
  CHECK(count(log, "Selected source") == 1);
  CHECK(count(after_selection(log), "Detected falseticker 192.0.2.9" EOL) == 1);
  CHECK(count(after_selection(log), "Detected falseticker") == 1);
  CHECK(count(log, "Can't synchronise") == 0);
}

TEST_CASE("glue: the log says once that a source's root distance or jitter is over the limit") {
  Bench b({"192.0.2.1", "192.0.2.2", "192.0.2.3"});
  b.t().servers.push_back({ip("192.0.2.1")});
  b.t().servers.push_back({ip("192.0.2.2"), true, 0, 5.0});  // root dispersion 5 s: over max_distance (3 s)
  b.t().servers.push_back({ip("192.0.2.3")});
  FakeTransport::Server &wild = b.t().servers[2];
  std::string log;
  for (int i = 0; i < 1800; i++) {  // its time jumps by seconds from one second to the next: over max_jitter (1 s)
    wild.ahead_us = i % 3 == 0 ? 3000000 : i % 3 == 1 ? -3000000 : 0;
    log += logged([&] { b.run(1); });
  }
  CHECK(b.client.is_synchronized());
  CHECK(count(log, "Selected source 192.0.2.1" EOL) == 1);
  CHECK(count(log, "Selected source") == 1);
  log = after_selection(log);
  CHECK(count(log, "Root distance of 192.0.2.2 exceeds the limit of 3.000 seconds" EOL) == 1);
  CHECK(count(log, "Jitter of 192.0.2.3 exceeds the limit of 1.000 seconds" EOL) == 1);
  CHECK(count(log, "Jitter of") == 1);
  CHECK(count(log, "Detected falseticker") == 0);
}

TEST_CASE("glue: without a majority the log says so once, with how many sources agree") {
  {
    esphome::ntp::FakeRefclock pps;
    pps.ahead_us = 1000000;
    Bench b("192.0.2.1", &pps);
    b.t().servers.push_back({ip("192.0.2.1")});
    const std::string log = logged([&] { b.run(600); });
    CHECK(count(log, "Can't synchronise: no majority (no agreement among 2 sources)" EOL) == 1);
    CHECK(count(log, "Can't synchronise") == 1);
    CHECK(count(log, "Detected falseticker") == 0);  // every candidate is marked one, none is logged
    CHECK(count(log, "Selected source") == 0);
  }
  {
    esphome::ntp::FakeRefclock pps;
    pps.ahead_us = -2000000;
    Bench b({"192.0.2.1", "192.0.2.2", "192.0.2.9"}, &pps);
    b.t().servers.push_back({ip("192.0.2.1")});
    b.t().servers.push_back({ip("192.0.2.2")});
    b.t().servers.push_back({ip("192.0.2.9"), true, 2000000});
    const std::string log = logged([&] { b.run(600); });
    CHECK(count(log, "Can't synchronise: no majority (only 2 of 4 sources agree)" EOL) == 1);
    CHECK(count(log, "Can't synchronise") == 1);
    CHECK(count(log, "Detected falseticker") == 0);
    CHECK(count(log, "Selected source") == 0);
  }
}

TEST_CASE("glue: a client that never selects a source says why once, when a source's reach register is full") {
  {
    Bench b("192.0.2.1", nullptr, false, [](esphome::ntp::NTPClient &c) { c.set_min_sources(2); });
    b.t().servers.push_back({ip("192.0.2.1")});
    const std::string log = logged([&] { b.run(3600); });
    CHECK(count(log, "Can't synchronise: not enough selectable sources" EOL) == 1);
    CHECK(count(log, "Can't synchronise") == 1);
    CHECK(count(log, "Selected source") == 0);
  }
  {
    static esphome::ntp::FakeRefclock required;  // never has a sample
    required.stop();
    Bench b("192.0.2.1", nullptr, false, [](esphome::ntp::NTPClient &c) {
      c.add_refclock(&required, false, false, true, false, esphome::ntp::PPS_REFID);
    });
    b.t().servers.push_back({ip("192.0.2.1")});
    const std::string log = logged([&] { b.run(3600); });
    CHECK(count(log, "Can't synchronise: no required source in selectable sources" EOL) == 1);
    CHECK(count(log, "Can't synchronise") == 1);
    CHECK(count(log, "Selected source") == 0);
  }
}

TEST_CASE("glue: a lost selection is logged once, and the source again when it is selected again") {
  Bench b("192.0.2.1");
  b.t().servers.push_back({ip("192.0.2.1")});
  std::string log = logged([&] { b.run(600); });
  CHECK(count(log, "Selected source 192.0.2.1" EOL) == 1);
  CHECK(count(log, "Selected source") == 1);
  CHECK(count(log, "Can't synchronise") == 0);
  b.t().servers[0].answers = false;
  log = logged([&] { b.run(7200); });
  CHECK(count(log, "Can't synchronise: no selectable sources (1 unreachable sources)" EOL) == 1);
  CHECK(count(log, "Can't synchronise") == 1);
  b.t().servers[0].answers = true;
  log = logged([&] { b.run(1800); });
  CHECK(count(log, "Selected source 192.0.2.1" EOL) == 1);
  CHECK(count(log, "Selected source") == 1);
  CHECK(count(log, "Can't synchronise") == 0);
}

TEST_CASE("glue: a server by name is logged with its address, a reference clock by its reference ID") {
  esphome::ntp::FakeRefclock pps;
  Bench b("ntp.test", &pps);
  std::string log = logged([&] { b.run(60); });
  CHECK(count(log, "Selected source PPS" EOL) == 1);
  b.t().servers.push_back({ip("192.0.2.1")});
  b.t().answer = FakeTransport::Answer::ADDRESS;
  b.t().answer_addr = ip("192.0.2.1");
  pps.stop();
  log = logged([&] { b.run(600); });
  CHECK(count(log, "Selected source 192.0.2.1 (ntp.test)" EOL) == 1);
  CHECK(count(log, "Selected source") == 1);
}

#undef EOL

TEST_CASE("glue: on_step and the state callback fire after the update, with the state it ended in") {
  // The first sync steps the clock (a day after the build): the core runs on_step before it is SYNCED.
  Bench b("192.0.2.1");
  b.t().servers.push_back({ip("192.0.2.1")});
  int steps = 0;
  bool synced_at_step = false;
  b.client.add_on_step_callback([&](int64_t step_us) {
    steps++;
    synced_at_step = b.client.is_synchronized() && step_us != 0;
    b.client.pause();  // back into the client: not in the middle of the core's update
  });
  std::vector<core::SyncState> seen;
  b.client.add_on_state_callback([&] { seen.push_back(b.client.sync_state()); });
  CHECK(b.run_until(60, [&] { return steps > 0; }));
  CHECK(steps == 1);
  CHECK(synced_at_step);
  CHECK(b.client.is_paused());
  REQUIRE(!seen.empty());
  CHECK(seen.back() == core::SyncState::SYNC_STATE_SYNCED);
  b.client.resume();
  b.run(5);
  CHECK(steps == 1);
  CHECK(b.client.is_synchronized());
}

TEST_CASE("glue: with the build time pinned, a time before the day of the build is accepted") {
  // The build defines NTP_SIM_BUILD_TIME_UNIX_S (ntp-glue-test.yaml), as the simulator builds do.
  constexpr int64_t pinned = NTP_SIM_BUILD_TIME_UNIX_S;
  CHECK(esphome::ntp::firmware_build_time_unix_s() == pinned);
  CHECK(int64_t(esphome::App.get_build_time()) > pinned + 86400);
  Bench b;
  FakeTransport::TRUE0_US = (pinned + 86400) * 1000000;
  b.t().servers.push_back({v4(192, 0, 2, 1)});
  b.t().answer = FakeTransport::Answer::ADDRESS;
  b.t().answer_addr = v4(192, 0, 2, 1);
  CHECK(b.run_until(60, [&] { return b.client.is_synchronized(); }));
  CHECK(std::fabs(b.error_us()) < 5000.0);
}

TEST_CASE("glue: on_time_sync fires once when the client becomes synchronised and once per step, never on a slew") {
  // Steps at any update (make_step 1 s, -1), and a short holdover, so that the test can step and lose sync.
  Bench b("192.0.2.1", nullptr, false, [](esphome::ntp::NTPClient &c) {
    c.set_make_step(1e6f, -1);
    c.set_holdover(600000);  // 10 min
  });
  b.t().servers.push_back({ip("192.0.2.1")});
  FakeTransport::Server &srv = b.t().servers.back();
  int syncs = 0, steps = 0;
  bool synced_at_sync = true;
  b.client.add_on_time_sync_callback([&] {
    syncs++;
    synced_at_sync &= b.client.is_synchronized();
  });
  b.client.add_on_step_callback([&](int64_t /*step_us*/) { steps++; });
  // The first sync: a step (a day after the build) and the state change, one on_time_sync for both.
  CHECK(b.run_until(60, [&] { return b.client.is_synchronized(); }));
  b.run(1);
  CHECK(syncs == 1);
  CHECK(steps == 1);
  // Slews only: the server moves 50 ms (below the step threshold), the clock follows without a step.
  srv.ahead_us = 50000;
  b.run(1800);
  CHECK(std::fabs(b.error_us() - 50000.0) < 5000.0);
  CHECK(steps == 1);
  CHECK(syncs == 1);
  // A step: the server moves 5 s.
  srv.ahead_us = 5000000;
  CHECK(b.run_until(600, [&] { return steps == 2; }));
  b.run(1);
  CHECK(syncs == 2);
  CHECK(std::fabs(b.error_us() - 5000000.0) < 5000.0);
  b.run(600);
  CHECK(steps == 2);
  CHECK(syncs == 2);
  // Holdover and back: still synchronised throughout, so no new on_time_sync.
  srv.answers = false;
  CHECK(b.run_until(1200, [&] { return b.client.sync_state() == core::SyncState::SYNC_STATE_HOLDOVER; }));
  srv.answers = true;
  CHECK(b.run_until(600, [&] { return b.client.sync_state() == core::SyncState::SYNC_STATE_SYNCED; }));
  b.run(1);
  CHECK(syncs == 2);
  // Unsynchronised (the holdover ran out), then synchronised again: one more.
  srv.answers = false;
  CHECK(b.run_until(3600, [&] { return b.client.sync_state() == core::SyncState::SYNC_STATE_UNSYNCED; }));
  srv.answers = true;
  CHECK(b.run_until(600, [&] { return b.client.is_synchronized(); }));
  b.run(1);
  CHECK(steps == 2);
  CHECK(syncs == 3);
  CHECK(synced_at_sync);
}

TEST_CASE("glue: a reply's sample is dropped when the flash was written while its request was out; the reply still "
          "counts for reach; one written before the request is used") {
  Bench b;
  const core::IpAddress a = v4(192, 0, 2, 1);
  b.t().servers.push_back({a});
  b.t().answer = FakeTransport::Answer::ADDRESS;
  b.t().answer_addr = a;
  CHECK(b.run_until(15, [&] { return b.client.is_synchronized(); }));
  b.run(120);  // past the burst, at the normal interval
  // Runs until the next request has just left (its T1 is g_raw); its reply is 2 ms away.
  auto next_request = [&] {
    const size_t before = b.t().sent.size();
    REQUIRE(b.run_until(120, [&] { return b.t().sent.size() > before; }));
  };
  // A write that ended right before the request left: its reply is taken.
  next_request();
  uint32_t received = b.source().received();
  int samples = b.source().samples();
  g_flash_end = g_raw - 1;
  b.run(0.1);
  CHECK(b.source().received() == received + 1);
  CHECK(b.source().samples() >= samples);
  CHECK((b.source().reach() & 1) == 1);
  // A sector erase that ends 1 ms after the request left, so before the reply is stamped: the reply is received
  // and sets the reach bit (as chrony counts a valid reply whose sample a later test rejects), but its sample is
  // not used.
  next_request();
  received = b.source().received();
  samples = b.source().samples();
  const double offset = b.client.status().offset_us;
  const int64_t last = b.source().last_sample().raw;
  g_flash_end = g_raw + 1000;
  b.run(0.1);
  CHECK(b.t().queue.empty());  // read from the transport
  CHECK(b.source().received() == received + 1);
  CHECK((b.source().reach() & 1) == 1);
  CHECK(b.source().samples() == samples);
  CHECK(b.client.status().offset_us == offset);
  CHECK(b.client.is_synchronized());
  CHECK(b.source().last_sample().raw == last);
  // So is one whose request left at the very moment a write ended (the stamp and the end are the same µs).
  next_request();
  g_flash_end = g_raw;
  b.run(0.1);
  CHECK(b.source().received() == received + 2);
  CHECK(b.source().samples() == samples);
  // And one while a write is ending right now (flash_ops.h: INT64_MAX).
  next_request();
  g_flash_end = INT64_MAX;
  b.run(0.1);
  CHECK(b.source().received() == received + 3);
  CHECK((b.source().reach() & 1) == 1);
  CHECK(b.source().samples() == samples);
  CHECK(b.source().last_sample().raw == last);
  CHECK(b.client.status().offset_us == offset);
  // Nothing written since: the next reply's sample is used again.
  g_flash_end = INT64_MIN;
  next_request();
  b.run(0.1);
  CHECK(b.source().received() == received + 4);
  CHECK(b.source().last_sample().raw > last);
}

namespace ota = esphome::ota;

namespace {
// What an OTA tells its listeners, as ESPHome's OTA components do (in the main loop).
void ota_state(esphome::ntp::NTPClient &client, ota::OTAState state) {
  client.on_ota_global_state(state, 0.0f, 0, nullptr);
}
}  // namespace

TEST_CASE("glue: no request while an OTA runs; after an error the overdue one goes out at once, the wait not "
          "counted") {
  Bench b;
  const core::IpAddress a = v4(192, 0, 2, 1);
  b.t().servers.push_back({a});
  b.t().answer = FakeTransport::Answer::ADDRESS;
  b.t().answer_addr = a;
  CHECK(b.run_until(15, [&] { return b.client.is_synchronized(); }));
  b.run(120);  // past the burst, at the normal interval
  const size_t sent = b.t().sent.size();
  const uint32_t src_sent = b.source().sent(), received = b.source().received();
  const uint8_t reach = b.source().reach();
  const int samples = b.source().samples(), resolves = b.t().resolves;
  const int8_t poll = b.source().poll();
  const int64_t next = b.source().next_poll();
  REQUIRE(reach != 0 && samples > 0);
  ota_state(b.client, ota::OTA_STARTED);
  ota_state(b.client, ota::OTA_IN_PROGRESS);
  b.run(600);  // several intervals: every request that came due waits
  CHECK(b.t().sent.size() == sent);
  CHECK(b.t().resolves == resolves);
  // The poll state, the reach register and the samples are as they were.
  CHECK(b.source().sent() == src_sent && b.source().received() == received);
  CHECK(b.source().reach() == reach);
  CHECK(b.source().samples() == samples);
  CHECK(b.source().poll() == poll && b.source().next_poll() == next);
  CHECK(b.client.is_synchronized());
  // The OTA fails: the request that is due goes out at the next loop, as one poll (one shift of the register).
  ota_state(b.client, ota::OTA_ERROR);
  b.run(0.01);
  REQUIRE(b.t().sent.size() == sent + 1);
  CHECK(b.source().sent() == src_sent + 1);
  CHECK(b.t().sent.back().reach == uint8_t(reach << 1));
  b.run(0.1);
  CHECK(b.source().received() == received + 1);
  CHECK(b.source().reach() == uint8_t((reach << 1) | 1));
}

TEST_CASE("glue: an aborted OTA resumes the requests; a completed one does not (a reboot follows)") {
  Bench b("192.0.2.1");
  b.t().servers.push_back({ip("192.0.2.1")});
  CHECK(b.run_until(15, [&] { return b.client.is_synchronized(); }));
  ota_state(b.client, ota::OTA_STARTED);
  size_t sent = b.t().sent.size();
  b.run(300);
  CHECK(b.t().sent.size() == sent);
  ota_state(b.client, ota::OTA_ABORT);
  b.run(0.01);
  CHECK(b.t().sent.size() == sent + 1);
  ota_state(b.client, ota::OTA_STARTED);
  ota_state(b.client, ota::OTA_COMPLETED);
  sent = b.t().sent.size();
  b.run(600);
  CHECK(b.t().sent.size() == sent);
}

namespace {
// The test runs as both contexts: the main loop (the OTA listener) and the server's receive callback.
class NTP_SCOPED_CAPABILITY BothContexts {
 public:
  BothContexts() NTP_ACQUIRE(esphome::ntp::main_loop, esphome::ntp::lwip_core) {}
  ~BothContexts() NTP_RELEASE() {}
};
}  // namespace

TEST_CASE("glue: ntp_server sends no reply while an OTA runs; after an error it answers again, after the end not") {
  const BothContexts both;
  namespace srv = esphome::ntp_server;
  srv::NTPServer server;
  server.set_local_stratum(10);
  server.setup();  // no socket (open_udp_socket above): the transport is there, and its flag is what drops
  CHECK(!server.paused());
  server.on_ota_global_state(ota::OTA_STARTED, 0.0f, 0, nullptr);
  CHECK(server.paused());
  server.on_ota_global_state(ota::OTA_IN_PROGRESS, 50.0f, 0, nullptr);
  CHECK(server.paused());
  server.on_ota_global_state(ota::OTA_ERROR, 0.0f, 0, nullptr);
  CHECK(!server.paused());
  server.on_ota_global_state(ota::OTA_STARTED, 0.0f, 0, nullptr);
  server.on_ota_global_state(ota::OTA_ABORT, 0.0f, 0, nullptr);
  CHECK(!server.paused());
  server.on_ota_global_state(ota::OTA_STARTED, 0.0f, 0, nullptr);
  server.on_ota_global_state(ota::OTA_COMPLETED, 100.0f, 0, nullptr);
  CHECK(server.paused());
  // The core answers as ever: the transport drops a request before it reaches the responder.
  uint8_t req[core::NTP_PACKET_SIZE], out[core::NTP_PACKET_SIZE];
  core::Packet q{};
  q.version = 4;
  q.mode = core::Mode::MODE_CLIENT;
  q.transmit_ts = core::NtpTimestamp{0x1122334455667788ULL};
  core::encode(q, req);
  const srv::core::Address from = srv::core::Address::v4(0x0100000A, 40000);  // 10.0.0.1
  CHECK(const_cast<srv::core::Responder &>(server.responder()).handle(req, sizeof(req), g_raw, from, out) ==
        srv::core::Action::ACTION_REPLY);
}

namespace {
// The first last day of June or December, at least two days after the build, as a Unix day number.
int64_t first_leap_day() {
  int64_t day = int64_t(esphome::App.get_build_time()) / 86400 + 2;
  while (!core::is_leap_second_day(day))
    day++;
  return day;
}

// The leap indicator in the reply that the server sends now.
uint8_t served_leap(esphome::ntp_server::NTPServer &server) {
  const BothContexts both;
  namespace srv = esphome::ntp_server;
  server.setup();
  uint8_t req[core::NTP_PACKET_SIZE], out[core::NTP_PACKET_SIZE];
  core::Packet q{};
  q.version = 4;
  q.mode = core::Mode::MODE_CLIENT;
  q.transmit_ts = core::NtpTimestamp{0x1122334455667788ULL};
  core::encode(q, req);
  const srv::core::Address from = srv::core::Address::v4(0x0200000A, 40000);  // 10.0.0.2
  REQUIRE(const_cast<srv::core::Responder &>(server.responder()).handle(req, sizeof(req), g_raw, from, out) ==
          srv::core::Action::ACTION_REPLY);
  core::Packet p{};
  REQUIRE(core::decode(out, sizeof(out), p));
  return p.leap;
}

// The same for an ntp_server on top of the client.
uint8_t served_leap(esphome::ntp::NTPClient &client) {
  esphome::ntp_server::NTPServer server(&client);
  return served_leap(server);
}

// A leap second on a bench: the one server announces `li` and steps its time by `step_us` at `lead_us` after the
// start, which is 300.5 s before the end of the last day of June or December. A lead of 300.5 s puts the step at
// midnight (an insertion), 299.5 s at one second before it (a deletion).
void leap_second(uint8_t li, int64_t lead_us, int64_t step_us, const char *set_log) {
  Bench b("192.0.2.1");
  b.t().servers.push_back({ip("192.0.2.1")});
  b.t().servers.back().leap = li;
  FakeTransport::TRUE0_US = (first_leap_day() + 1) * 86400LL * 1000000 - 300500000 - g_raw;
  FakeTransport::LEAP_AT_RAW = g_raw + lead_us;
  FakeTransport::LEAP_STEP_US = step_us;
  const int64_t leap_raw = FakeTransport::LEAP_AT_RAW;
  std::vector<int64_t> steps, step_raw;
  int syncs = 0;
  b.client.add_on_step_callback([&](int64_t us) {
    steps.push_back(us);
    step_raw.push_back(g_raw);
  });
  b.client.add_on_time_sync_callback([&] { syncs++; });
  const std::string before = logged([&] { b.run(leap_raw / 1000000.0 - g_raw / 1000000.0 - 10); });
  CHECK(b.client.is_synchronized());
  CHECK(steps.size() == 1);  // the first sync
  CHECK(syncs == 1);
  CHECK(count(before, set_log) == 1);
  CHECK(count(before, "was stepped for leap second") == 0);
  CHECK(served_leap(b.client) == li);  // sent on as armed
  const std::string across = logged([&] { b.run(20); });
  // The step lands on the second of the leap, calls the on_step and on_time_sync callbacks, and is not a correction.
  REQUIRE(steps.size() == 2);
  CHECK(steps.back() == step_us);
  CHECK(step_raw.back() >= leap_raw && step_raw.back() - leap_raw <= 20000);
  CHECK(syncs == 2);
  CHECK(count(across, "System clock was stepped for leap second") == 1);
  CHECK(count(across, "System clock status reset after leap second") == 1);
  CHECK(std::fabs(b.error_us()) < 5000.0);
  CHECK(b.client.status().leap == core::LEAP_NONE && !b.client.status().leap_armed);
  CHECK(served_leap(b.client) == core::LEAP_NONE);  // dropped once applied
}
}  // namespace

TEST_CASE("glue: an inserted second is logged, calls on_step, and ntp_server sends the warning") {
  leap_second(core::LEAP_INSERT, 300500000, -1000000, "System clock status set to insert leap second");
}

TEST_CASE("glue: a deleted second is logged, calls on_step, and ntp_server sends the warning") {
  leap_second(core::LEAP_DELETE, 299500000, 1000000, "System clock status set to delete leap second");
}

TEST_CASE("glue: a leap warning on a day that is not the last of June or December is not set, logged or sent on") {
  Bench b("192.0.2.1");
  b.t().servers.push_back({ip("192.0.2.1")});
  b.t().servers.back().leap = core::LEAP_INSERT;
  FakeTransport::TRUE0_US = (first_leap_day() - 1) * 86400LL * 1000000 + 43200 * 1000000LL - g_raw;
  const std::string log = logged([&] { b.run(120); });
  REQUIRE(b.client.is_synchronized());
  CHECK(b.client.status().leap == core::LEAP_INSERT && !b.client.status().leap_armed);
  CHECK(count(log, "leap second") == 0);
  CHECK(served_leap(b.client) == core::LEAP_NONE);
}

TEST_CASE("glue: a warning that the servers take back is logged as not set") {
  Bench b("192.0.2.1");
  b.t().servers.push_back({ip("192.0.2.1")});
  b.t().servers.back().leap = core::LEAP_INSERT;
  FakeTransport::TRUE0_US = (first_leap_day() + 1) * 86400LL * 1000000 - 3000 * 1000000LL - g_raw;
  int steps = 0;
  b.client.add_on_step_callback([&](int64_t) { steps++; });
  const std::string set = logged([&] { b.run(300); });
  REQUIRE(b.client.is_synchronized() && b.client.status().leap_armed);
  CHECK(count(set, "System clock status set to insert leap second") == 1);
  b.t().servers.back().leap = 0;
  const std::string withdrawn = logged([&] { b.run(300); });
  CHECK(count(withdrawn, "System clock status set to not insert/delete leap second") == 1);
  CHECK(!b.client.status().leap_armed && steps == 1);
}

TEST_CASE("glue: ntp_server with only its local clock sends no leap warning, and is not marked unsynchronised") {
  esphome::ntp_server::NTPServer server;
  server.set_local_stratum(10);
  CHECK(served_leap(server) == core::LEAP_NONE);
}

namespace {

// The saved frequency as ntp_client.cpp stores it: the preference "ntp_driftfile", 12 bytes. The frequency is the
// model (UTC per raw, so positive when the oscillator is slow), in ppm.
struct DriftRecord {
  float freq_ppm;
  float skew_ppm;
  uint32_t magic;
};
constexpr uint32_t DRIFT_MAGIC = 0x4E545031;  // "NTP1"

esphome::ESPPreferenceObject drift_pref() {
  return esphome::global_preferences->make_preference<DriftRecord>(esphome::fnv1_hash("ntp_driftfile"));
}

// Nothing stored. The host preferences read a file on first use and keep their data in memory afterwards. The
// directory named here does not exist, so no file of an earlier run is read; reset() then empties the data kept in
// memory.
void clear_drift() {
  static const bool dir = setenv("ESPHOME_PREFDIR", "/nonexistent-ntp-glue-prefs", 1) == 0;
  CHECK(dir);
  esphome::host::host_preferences->reset();
}
void put_drift(float freq_ppm, float skew_ppm, uint32_t magic = DRIFT_MAGIC) {
  DriftRecord d{freq_ppm, skew_ppm, magic};
  CHECK(drift_pref().save(&d));
}
bool get_drift(DriftRecord *d) { return drift_pref().load(d); }

void save_on(esphome::ntp::NTPClient &client) { client.set_save_frequency(true); }

// A client that reads and saves the frequency, started on what is stored.
struct SavingBench : Bench {
  SavingBench() : Bench("ntp.test", nullptr, false, save_on) {
    this->t().servers.push_back({v4(192, 0, 2, 1)});
    this->t().answer = FakeTransport::Answer::ADDRESS;
    this->t().answer_addr = v4(192, 0, 2, 1);
  }
  double freq_ppm() const { return this->client.client_core()->model().freq * 1e6; }
  double skew_ppm() const { return this->client.client_core()->discipline().freq_skew_ppm(); }
  // Runs until `until_s` seconds after `start`, the time of the server running `ppm` fast against the raw clock from
  // the moment `start` (the oscillator is slow by that much).
  void run_drifting(int64_t start, double until_s, double ppm) {
    const int64_t until = start + int64_t(until_s * 1e6);
    while (g_raw < until) {
      g_raw += 10000;
      this->t().servers[0].ahead_us = int64_t(double(g_raw - start) * ppm * 1e-6);
      this->client.loop();
    }
  }
};

}  // namespace

// Where each rule of the saved frequency is written: the start frequency and its bound, 0 and an unknown bound when
// nothing is stored, and the hold to max_frequency are in SPEC 6.1. The saving rules (1 h synchronised, 6 h apart,
// 0.5 ppm) are in docs/dev/design.md ("The frequency and its skew are saved") and in the save_frequency option of
// components/ntp/README.md. The rest pins the record as ntp_client.cpp reads it and is written in design.md next to
// those rules.
TEST_CASE("glue: a saved frequency is the starting frequency, with its skew, and is logged with the sign of the "
          "oscillator") {
  clear_drift();
  put_drift(12.5f, 0.8f);
  const std::string log = logged([&] {
    SavingBench b;
    CHECK(std::fabs(b.freq_ppm() - 12.5) < 1e-3);
    CHECK(std::fabs(b.skew_ppm() - 0.8) < 1e-3);
  });
  CHECK(count(log, "Saved frequency -12.500 +/- 0.800 ppm read") == 1);
  put_drift(-3.0f, 0.1f);
  SavingBench b2;
  CHECK(std::fabs(b2.freq_ppm() + 3.0) < 1e-3);
  // A skew that is not positive or not finite is replaced by 2 ppm (implementation choice, written in design.md).
  for (float skew : {0.0f, -1.0f, NAN, INFINITY}) {
    put_drift(4.0f, skew);
    SavingBench b3;
    CHECK(std::fabs(b3.freq_ppm() - 4.0) < 1e-3);
    CHECK(std::fabs(b3.skew_ppm() - 2.0) < 1e-3);
  }
}

TEST_CASE("glue: a saved frequency is not used with save_frequency off, or when nothing is stored") {
  clear_drift();
  {
    SavingBench none;
    CHECK(none.freq_ppm() == 0.0);
    CHECK(none.skew_ppm() > 1000.0);  // unknown
  }
  put_drift(12.5f, 0.8f);
  Bench off;  // the bench turns saving off
  CHECK(off.client.client_core()->model().freq == 0.0);
  CHECK(off.client.client_core()->discipline().freq_skew_ppm() > 1000.0);
}

// A stored record with another size is not tested here: the host preferences return false from load() for it, so no
// client code is involved.
TEST_CASE("glue: a stored record with a wrong magic number or a bad frequency is ignored") {
  clear_drift();
  const struct {
    float freq;
    uint32_t magic;
  } bad[] = {
      {5.0f, 0},
      {5.0f, DRIFT_MAGIC + 1},
      {5.0f, 0x31505441},  // a wrong magic number
      {NAN, DRIFT_MAGIC},
      {INFINITY, DRIFT_MAGIC},
      {-INFINITY, DRIFT_MAGIC},
      {2000.0f, DRIFT_MAGIC},
      {-2000.0f, DRIFT_MAGIC},
      {1e30f, DRIFT_MAGIC},
  };
  for (const auto &r : bad) {
    put_drift(r.freq, 1.0f, r.magic);
    const std::string log = logged([&] {
      SavingBench b;
      CHECK(b.freq_ppm() == 0.0);
      CHECK(b.skew_ppm() > 1000.0);
    });
    CHECK(count(log, "Saved frequency") == 0);
  }
}

TEST_CASE("glue: a saved frequency just inside the 2000 ppm limit is read; beyond max_frequency it is held there, "
          "with a warning (SPEC 6.1)") {
  clear_drift();
  for (float f : {1999.0f, -1999.0f}) {
    put_drift(f, 1.0f);
    const std::string log = logged([&] {
      SavingBench b;
      const double want = f > 0 ? 500.0 : -500.0;  // max_frequency is 500 ppm
      CHECK(std::fabs(b.freq_ppm() - want) < 1e-3);
    });
    // The warning names the starting frequency as the oscillator sign: the opposite of the model.
    const char *warn = f > 0 ? "beyond max_frequency (500 ppm): starting at -500 ppm"
                             : "beyond max_frequency (500 ppm): starting at 500 ppm";
    CHECK(count(log, warn) == 1);
  }
  put_drift(499.0f, 1.0f);
  const std::string log = logged([&] {
    SavingBench b;
    CHECK(std::fabs(b.freq_ppm() - 499.0) < 1e-3);
  });
  CHECK(count(log, "beyond max_frequency") == 0);
}

TEST_CASE("glue: the frequency is saved after 1 h synchronised, with the sign of the model, and a restart starts "
          "from it") {
  clear_drift();
  float saved = 0;
  {
    SavingBench b;
    const int64_t start = g_raw;
    b.run_drifting(start, 3500, 5.0);  // 58 min: synchronised for under an hour
    CHECK(b.client.is_synchronized());
    DriftRecord d{};
    CHECK(!get_drift(&d));
    b.run_drifting(start, 3700, 5.0);
    REQUIRE(get_drift(&d));
    CHECK(d.magic == DRIFT_MAGIC);
    // The time of the server runs 5 ppm fast against the raw clock: UTC per raw is above 1.
    CHECK(std::fabs(d.freq_ppm - 5.0) < 0.5);
    CHECK(std::isfinite(d.skew_ppm));
    CHECK(d.skew_ppm > 0);
    CHECK(d.skew_ppm < 5.0);
    saved = d.freq_ppm;
  }
  SavingBench again;
  CHECK(std::fabs(again.freq_ppm() - double(saved)) < 1e-3);
  CHECK(again.skew_ppm() < 5.0);
}

TEST_CASE("glue: a frequency read at boot is written again only when it has moved by 0.5 ppm") {
  auto record_after = [](float stored) {
    clear_drift();
    put_drift(stored, 0.5f);
    SavingBench b;
    b.run_drifting(g_raw, 4000, 5.0);  // synchronised for over an hour, at 5 ppm
    DriftRecord d{};
    REQUIRE(get_drift(&d));
    return d.freq_ppm;
  };
  CHECK(record_after(5.2f) == 5.2f);
  CHECK(std::fabs(record_after(7.0f) - 5.0f) < 0.5f);
}

TEST_CASE("glue: nothing is saved with save_frequency off") {
  clear_drift();
  Bench b;
  b.t().servers.push_back({v4(192, 0, 2, 1)});
  b.t().answer = FakeTransport::Answer::ADDRESS;
  b.t().answer_addr = v4(192, 0, 2, 1);
  b.run(4000);
  CHECK(b.client.is_synchronized());
  DriftRecord d{};
  CHECK(!get_drift(&d));
}

namespace {

// Saves at 1 h, overwrites the stored record with a marker, then changes the rate of the server from 5 ppm to `to_ppm`
// and runs until `until_s` seconds after the start. The result is whether the marker was replaced.
bool saved_again_after_step(double to_ppm, double until_s) {
  clear_drift();
  SavingBench b;
  const int64_t start = g_raw;
  DriftRecord d{};
  b.run_drifting(start, 3700, 5.0);
  REQUIRE(get_drift(&d));
  put_drift(-77.0f, 99.0f);
  const int64_t change = g_raw;
  const double offset_us = double(g_raw - start) * 5e-6;
  const int64_t until = start + int64_t(until_s * 1e6);
  while (g_raw < until) {
    g_raw += 10000;
    b.t().servers[0].ahead_us = int64_t(offset_us + double(g_raw - change) * to_ppm * 1e-6);
    b.client.loop();
  }
  REQUIRE(get_drift(&d));
  return d.skew_ppm != 99.0f;
}

}  // namespace

TEST_CASE("glue: a changed frequency is not saved until 6 h after the last save") {
  // 5.9 h after the write, and 6.4 h after it
  CHECK(!saved_again_after_step(8.0, 6.9 * 3600));
  CHECK(saved_again_after_step(8.0, 7.4 * 3600));
}

TEST_CASE("glue: the frequency is saved again only when it has moved by 0.5 ppm") {
  const double until = 8.5 * 3600;  // 7.5 h after the write
  CHECK(!saved_again_after_step(5.0, until));
  CHECK(!saved_again_after_step(5.4, until));
  CHECK(saved_again_after_step(5.6, until));
  CHECK(saved_again_after_step(4.4, until));
  CHECK(!saved_again_after_step(4.6, until));
}

TEST_CASE("glue: the hour before the first save counts synchronised time only, and a loss of the sources starts it "
          "over") {
  clear_drift();
  SavingBench b;
  b.run(1800);
  CHECK(b.client.sync_state() == core::SyncState::SYNC_STATE_SYNCED);
  // No server for 2.5 h: holdover (1 h by default), then unsynchronised.
  b.t().servers[0].answers = false;
  b.run(2.5 * 3600);
  CHECK(b.client.sync_state() == core::SyncState::SYNC_STATE_UNSYNCED);
  DriftRecord d{};
  CHECK(!get_drift(&d));
  b.t().servers[0].answers = true;
  CHECK(b.run_until(1800, [&] { return b.client.sync_state() == core::SyncState::SYNC_STATE_SYNCED; }));
  b.run(50 * 60);         // 50 min after it is synchronised again
  CHECK(!get_drift(&d));  // 30 min + 50 min in all, but not in one stretch
  b.run(15 * 60);
  CHECK(get_drift(&d));
}

TEST_CASE("glue: the hour before the first save starts over after holdover too") {
  clear_drift();
  SavingBench b;
  b.run(1800);
  CHECK(b.client.sync_state() == core::SyncState::SYNC_STATE_SYNCED);
  b.t().servers[0].answers = false;
  CHECK(b.run_until(2.5 * 3600, [&] { return b.client.sync_state() == core::SyncState::SYNC_STATE_HOLDOVER; }));
  b.t().servers[0].answers = true;
  CHECK(b.run_until(1800, [&] { return b.client.sync_state() == core::SyncState::SYNC_STATE_SYNCED; }));
  b.run(50 * 60);
  DriftRecord d{};
  CHECK(!get_drift(&d));
  b.run(15 * 60);
  CHECK(get_drift(&d));
}

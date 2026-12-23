// ntp_server core: request validation, the reply, KoD RATE, the client table, and a round trip through the
// ntp client's source code (its validation must accept our replies and compute the right offset).
#include <atomic>
#include <cmath>
#include <cstring>
#include <thread>

#include "../core/mini_test.h"
#include "../core/test_util.h"
#include "../../components/ntp/client_core.h"
#include "../../components/ntp/source.h"
#include "../../components/ntp/system_clock.h"
#include "server_core.h"

using namespace esphome::ntp_server::core;
namespace ntpc = esphome::ntp::core;

namespace {

// UTC(raw) = base + raw + offset; a fixed error bound.
class FakeClock final : public ntpc::PreciseClock {
 public:
  int64_t base{1795780800LL * 1000000};
  int64_t offset{0};
  int64_t now{0};
  uint32_t err{3};
  uint32_t gen{1};
  int64_t raw_now_us() const override { return this->now; }
  int64_t raw_to_utc_us(int64_t raw) const override { return this->base + raw + this->offset; }
  int64_t utc_to_raw_us(int64_t utc) const override { return utc - this->base - this->offset; }
  uint32_t error_us(int64_t) const override { return this->err; }
  uint32_t generation() const override { return this->gen; }
  bool valid() const override { return true; }
};

void make_request(uint8_t *out, uint8_t version = 4, ntpc::Mode mode = ntpc::Mode::MODE_CLIENT,
                  uint64_t xmt = 0x1122334455667788ULL) {
  ntpc::Packet p;
  p.version = version;
  p.mode = mode;
  p.poll = 6;
  p.transmit_ts = ntpc::NtpTimestamp{xmt};
  ntpc::encode(p, out);
}

SourceInfo gps_info() {
  SourceInfo i;
  i.clock = 1;
  i.stratum = 1;
  i.leap = 0;
  i.precision = -19;
  i.reference_id = ntpc::make_refid('P', 'P', 'S', 0);
  i.reference_raw = 999000000;
  return i;
}

// A random source that never picks a request over the limit to be answered.
class NeverLeak final : public ntpc::RandomSource {
 public:
  uint32_t next_u32() override { return 1; }
} NEVER_LEAK;

const Address CLIENT = Address::v4(0x0101A8C0, 40000);  // 192.168.1.1

// The tests are every context at once, on one thread: the main loop (publish) and the receive callback, which
// holds the core lock (handle, stamp_transmit, a counted system clock step).
class NTP_SCOPED_CAPABILITY OneThread {
 public:
  OneThread() NTP_ACQUIRE(esphome::ntp::main_loop, esphome::ntp::lwip_core) {}
  ~OneThread() NTP_RELEASE() {}
};

}  // namespace

TEST_CASE("ntp_server: a synced reply (stratum 1, PPS, stamps, dispersion from the error bound)") {
  const OneThread one;
  FakeClock gps;
  Responder r;
  r.init(ServerConfig{}, &NEVER_LEAK, &gps, nullptr);
  r.publish(gps_info());
  uint8_t req[48], out[48];
  make_request(req, 3);
  REQUIRE(r.handle(req, 48, 1000000000, CLIENT, out) == Action::ACTION_REPLY);
  r.stamp_transmit(out, 1000000050);
  ntpc::Packet p;
  REQUIRE(ntpc::decode(out, 48, p));
  CHECK(p.mode == ntpc::Mode::MODE_SERVER && p.version == 3 && p.leap == 0 && p.stratum == 1 && p.poll == 6);
  CHECK(p.reference_id == ntpc::make_refid('P', 'P', 'S', 0) && p.precision == -19);
  CHECK(p.origin_ts.bits == 0x1122334455667788ULL);
  const int64_t pivot = 1795780800;
  CHECK_NEAR(double(ntpc::ntp_to_unix_ns(p.receive_ts, pivot).ns / 1000 - gps.base), 1000000000.0, 1.0);
  CHECK_NEAR(double(ntpc::ntp_to_unix_ns(p.transmit_ts, pivot).ns / 1000 - gps.base), 1000000050.0, 1.0);
  CHECK_NEAR(double(ntpc::ntp_to_unix_ns(p.reference_ts, pivot).ns / 1000 - gps.base), 999000000.0, 1.0);
  CHECK_NEAR(ntpc::ntp_short_to_s(p.root_dispersion) * 1e6, 3.0, 16.0);  // 16.16 format: ~15 µs steps
  CHECK(p.root_delay == 0);
}

TEST_CASE("ntp_server: a request stamped right after a flash write or erase is not answered: its receive stamp may "
          "be late") {
  const OneThread one;
  FakeClock gps;
  Responder r;
  r.init(ServerConfig{}, &NEVER_LEAK, &gps, nullptr);
  r.publish(gps_info());
  uint8_t req[48], out[48];
  make_request(req);
  DropReason why = DropReason::DROP_REASON_NONE;
  const int64_t rx = 1000000000;
  // The flash never written, or written a second ago: answered.
  CHECK(r.handle(req, 48, rx, CLIENT, out, &why, NO_FLASH_OP) == Action::ACTION_REPLY);
  CHECK(r.handle(req, 48, rx, CLIENT, out, &why, rx - 1000000) == Action::ACTION_REPLY);
  // A sector erase ended 300 µs before the stamp: the request may have waited out the erase. No reply.
  CHECK(r.handle(req, 48, rx, CLIENT, out, &why, rx - 300) == Action::ACTION_DROP &&
        why == DropReason::DROP_REASON_FLASH_OP);
  // The limit: FLASH_OP_SETTLE_US after the end, the stamp counts again.
  CHECK(r.handle(req, 48, rx, CLIENT, out, &why, rx - FLASH_OP_SETTLE_US + 1) == Action::ACTION_DROP);
  CHECK(why == DropReason::DROP_REASON_FLASH_OP);
  CHECK(r.handle(req, 48, rx, CLIENT, out, &why, rx - FLASH_OP_SETTLE_US) == Action::ACTION_REPLY &&
        why == DropReason::DROP_REASON_NONE);
  // One that ended after the stamp was taken (while the request was handled), or is ending right now.
  CHECK(r.handle(req, 48, rx, CLIENT, out, &why, rx + 40) == Action::ACTION_DROP &&
        why == DropReason::DROP_REASON_FLASH_OP);
  CHECK(r.handle(req, 48, rx, CLIENT, out, &why, INT64_MAX) == Action::ACTION_DROP &&
        why == DropReason::DROP_REASON_FLASH_OP);
  CHECK(r.stats().requests.load() == 7 && r.stats().replies.load() == 3 && r.stats().dropped.load() == 4);
  // A dropped request costs its client no rate-limit token: after twenty of them the whole burst is still there.
  Responder fresh;
  ServerConfig cfg;
  fresh.init(cfg, &NEVER_LEAK, &gps, nullptr);
  fresh.publish(gps_info());
  for (int i = 0; i < 20; i++)
    CHECK(fresh.handle(req, 48, rx + i, CLIENT, out, &why, rx) == Action::ACTION_DROP);
  for (int i = 0; i < cfg.rate_burst; i++)
    CHECK(fresh.handle(req, 48, rx + 20 + i, CLIENT, out) == Action::ACTION_REPLY);
  CHECK(fresh.handle(req, 48, rx + 30, CLIENT, out) == Action::ACTION_KOD);
  // A malformed request is still counted as that.
  CHECK(fresh.handle(req, 47, rx, CLIENT, out, &why, rx) == Action::ACTION_DROP &&
        why == DropReason::DROP_REASON_BAD_LENGTH);
}

TEST_CASE("ntp_server: a reply that the transport could not send is taken back from the counts") {
  const OneThread one;
  FakeClock gps;
  Responder r;
  r.init(ServerConfig{}, &NEVER_LEAK, &gps, nullptr);
  r.publish(gps_info());
  uint8_t req[48], out[48];
  make_request(req);
  CHECK(r.handle(req, 48, 1000000, CLIENT, out) == Action::ACTION_REPLY);
  CHECK(r.stamp_transmit(out, 1000010));
  CHECK(r.stats().replies.load() == 1 && r.stats().dropped.load() == 0);
  // The next reply finds no buffer, or the send fails.
  CHECK(r.handle(req, 48, 2000000, CLIENT, out) == Action::ACTION_REPLY);
  r.reply_not_sent();
  CHECK(r.stats().requests.load() == 2 && r.stats().replies.load() == 1 && r.stats().dropped.load() == 1);
  // A KoD is taken back from the KoD count.
  ServerConfig cfg;
  cfg.rate_burst = 1;
  Responder k;
  k.init(cfg, &NEVER_LEAK, &gps, nullptr);
  k.publish(gps_info());
  CHECK(k.handle(req, 48, 1000000, CLIENT, out) == Action::ACTION_REPLY);
  CHECK(k.handle(req, 48, 1000010, CLIENT, out) == Action::ACTION_KOD);
  k.reply_not_sent();
  CHECK(k.stats().kods.load() == 0 && k.stats().replies.load() == 1 && k.stats().dropped.load() == 1);
}

TEST_CASE("ntp_server: the request rate is the count over the time that passed") {
  RatePerSecond rate;
  double r = -1;
  // The first call has no previous one to measure from.
  CHECK(!rate.update(500, 1000000, &r));
  CHECK(r == -1);
  CHECK(rate.update(600, 11000000, &r));
  CHECK(r == 10.0);
  // The time between two calls is whatever passed, not a fixed 10 s.
  CHECK(rate.update(650, 36000000, &r));
  CHECK(r == 2.0);
  // No time passed, or raw went backwards: no rate, and the next one measures from the last call.
  CHECK(!rate.update(650, 36000000, &r));
  CHECK(!rate.update(700, 30000000, &r));
  CHECK(r == 2.0);
  CHECK(rate.update(760, 32000000, &r));
  CHECK(r == 30.0);
  // The count wraps around.
  CHECK(rate.update(10, 33000000, &r));
  CHECK(r == double(uint32_t(10 - 760)));
}

TEST_CASE("ntp_server: a step between the receive and the transmit stamp drops the reply") {
  const OneThread one;
  FakeClock gps;
  Responder r;
  r.init(ServerConfig{}, &NEVER_LEAK, &gps, nullptr);
  r.publish(gps_info());
  uint8_t req[48], out[48];
  make_request(req);
  // A step before the request: both stamps on the new timeline, the reply goes out.
  gps.offset = 500000;
  gps.gen++;
  REQUIRE(r.handle(req, 48, 1000000000, CLIENT, out) == Action::ACTION_REPLY);
  CHECK(r.stamp_transmit(out, 1000000050));
  // A step after the receive stamp: T3 - T2 would be off by the step, so nothing goes out.
  REQUIRE(r.handle(req, 48, 1000100000, CLIENT, out) == Action::ACTION_REPLY);
  gps.offset = -1000000;
  gps.gen++;
  CHECK(!r.stamp_transmit(out, 1000100050));
  CHECK(r.stats().replies.load() == 1 && r.stats().dropped.load() == 1 && r.stats().requests.load() == 2);
}

namespace {
// The system clock's generation as ntp_server's SystemClock reads it: the step counter.
class SteppedClock final : public ntpc::PreciseClock {
 public:
  int64_t raw_now_us() const override { return 0; }
  int64_t raw_to_utc_us(int64_t raw) const override { return 1795780800LL * 1000000 + raw; }
  int64_t utc_to_raw_us(int64_t utc) const override { return utc - 1795780800LL * 1000000; }
  uint32_t error_us(int64_t) const override { return 0; }
  uint32_t generation() const override { return esphome::ntp::system_step_count(); }
  bool valid() const override { return true; }
};
}  // namespace

TEST_CASE("ntp_server: a step of the system clock between the two stamps drops the reply") {
  const OneThread one;
  SteppedClock sys;
  Responder r;
  r.init(ServerConfig{}, &NEVER_LEAK, &sys, nullptr);
  r.publish(gps_info());
  uint8_t req[48], out[48];
  make_request(req);
  const uint32_t before = esphome::ntp::system_step_count();
  REQUIRE(r.handle(req, 48, 1000000000, CLIENT, out) == Action::ACTION_REPLY);
  CHECK(r.stamp_transmit(out, 1000000050));  // no step: the reply goes out
  REQUIRE(r.handle(req, 48, 1000100000, CLIENT, out) == Action::ACTION_REPLY);
  esphome::ntp::system_note_step();
  CHECK(esphome::ntp::system_step_count() == before + 1);
  CHECK(!r.stamp_transmit(out, 1000100050));
  CHECK(r.stats().replies.load() == 1 && r.stats().dropped.load() == 1);
}

TEST_CASE("ntp_server: unsynchronized answers LI 3 / stratum 16, or stays silent") {
  const OneThread one;
  FakeClock gps;
  Responder r;
  r.init(ServerConfig{}, &NEVER_LEAK, &gps, nullptr);
  r.publish(SourceInfo{});  // nothing synced
  uint8_t req[48], out[48];
  make_request(req);
  REQUIRE(r.handle(req, 48, 1000, CLIENT, out) == Action::ACTION_REPLY);
  ntpc::Packet p;
  ntpc::decode(out, 48, p);
  CHECK(p.leap == ntpc::LEAP_UNSYNCHRONIZED && p.stratum == ntpc::STRATUM_UNSYNCHRONIZED && p.reference_id == 0);
  ServerConfig quiet;
  quiet.answer_when_unsynchronized = false;
  Responder q;
  q.init(quiet, &NEVER_LEAK, &gps, nullptr);
  DropReason why;
  CHECK(q.handle(req, 48, 1000, CLIENT, out, &why) == Action::ACTION_DROP && why == DropReason::DROP_REASON_UNSYNCED);
}

TEST_CASE("ntp_server: the fallback clock (an ntp client) with its stratum and upstream refid") {
  const OneThread one;
  FakeClock gps, client;
  client.offset = 1234;
  Responder r;
  r.init(ServerConfig{}, &NEVER_LEAK, &gps, &client);
  SourceInfo i;
  i.clock = 2;
  i.stratum = 3;
  i.leap = 0;
  i.reference_id = 0xC0A80101;  // upstream 192.168.1.1
  i.root_delay_us = 2000;
  i.root_dispersion_us = 500;
  r.publish(i);
  uint8_t req[48], out[48];
  make_request(req);
  REQUIRE(r.handle(req, 48, 5000000, CLIENT, out) == Action::ACTION_REPLY);
  ntpc::Packet p;
  ntpc::decode(out, 48, p);
  CHECK(p.stratum == 3 && p.reference_id == 0xC0A80101);
  CHECK_NEAR(ntpc::ntp_short_to_s(p.root_delay) * 1e6, 2000.0, 16.0);
  // A clock source: the published dispersion plus the clock's error bound (3 µs here).
  CHECK_NEAR(ntpc::ntp_short_to_s(p.root_dispersion) * 1e6, 503.0, 16.0);
  // An ntp source publishes RFC 5905's totals: sent as they are. The model's error bound (a root distance,
  // which holds the delays already) stays out of it.
  client.err = 40000;
  i.root_delay_us = 2600;
  i.root_dispersion_us = 5700;
  i.clock_error_in_dispersion = false;
  r.publish(i);
  REQUIRE(r.handle(req, 48, 5000001, CLIENT, out) == Action::ACTION_REPLY);
  ntpc::decode(out, 48, p);
  CHECK_NEAR(ntpc::ntp_short_to_s(p.root_delay) * 1e6, 2600.0, 16.0);
  CHECK_NEAR(ntpc::ntp_short_to_s(p.root_dispersion) * 1e6, 5700.0, 16.0);
  CHECK_NEAR(double(ntpc::ntp_to_unix_ns(p.receive_ts, 1795780800).ns / 1000 - client.base), 5001234.0, 1.0);
}

TEST_CASE("ntp_server: only well-formed client-mode requests are answered") {
  const OneThread one;
  FakeClock gps;
  Responder r;
  r.init(ServerConfig{}, &NEVER_LEAK, &gps, nullptr);
  r.publish(gps_info());
  uint8_t req[96] = {}, out[48];
  DropReason why;
  make_request(req);
  CHECK(r.handle(req, 47, 1, CLIENT, out, &why) == Action::ACTION_DROP && why == DropReason::DROP_REASON_BAD_LENGTH);
  CHECK(r.handle(req, 68, 1, CLIENT, out, &why) == Action::ACTION_DROP && why == DropReason::DROP_REASON_BAD_LENGTH);
  make_request(req, 5);
  CHECK(r.handle(req, 48, 1, CLIENT, out, &why) == Action::ACTION_DROP && why == DropReason::DROP_REASON_BAD_VERSION);
  make_request(req, 0);
  CHECK(r.handle(req, 48, 1, CLIENT, out, &why) == Action::ACTION_DROP && why == DropReason::DROP_REASON_BAD_VERSION);
  for (ntpc::Mode m : {ntpc::Mode::MODE_SYMMETRIC_ACTIVE, ntpc::Mode::MODE_SYMMETRIC_PASSIVE, ntpc::Mode::MODE_SERVER,
                       ntpc::Mode::MODE_BROADCAST, ntpc::Mode::MODE_CONTROL, ntpc::Mode::MODE_PRIVATE}) {
    make_request(req, 4, m);
    CHECK(r.handle(req, 48, 1, CLIENT, out, &why) == Action::ACTION_DROP && why == DropReason::DROP_REASON_NOT_CLIENT);
  }
  CHECK(r.stats().dropped.load() == 10 && r.stats().replies.load() == 0);
  CHECK(r.active_clients(1) == 0);  // malformed packets cost no slot
}

TEST_CASE("ntp_server: rate limit: burst, then one KoD RATE per interval, then drops; tokens come back") {
  const OneThread one;
  FakeClock gps;
  ServerConfig cfg;
  cfg.rate_interval_us = 2000000;
  cfg.rate_burst = 8;
  Responder r;
  r.init(cfg, &NEVER_LEAK, &gps, nullptr);
  r.publish(gps_info());
  uint8_t req[48], out[48];
  make_request(req);
  int replies = 0, kods = 0, drops = 0;
  int64_t raw = 1000000;
  for (int i = 0; i < 20; i++, raw += 10000) {  // 20 requests in 0.2 s
    Action a = r.handle(req, 48, raw, CLIENT, out);
    replies += a == Action::ACTION_REPLY;
    kods += a == Action::ACTION_KOD;
    drops += a == Action::ACTION_DROP;
    if (a == Action::ACTION_KOD) {
      ntpc::Packet p;
      ntpc::decode(out, 48, p);
      CHECK(p.stratum == 0 && p.reference_id == ntpc::KISS_RATE && p.leap == 3);
      CHECK(p.origin_ts.bits == 0x1122334455667788ULL);
    }
  }
  CHECK(replies == 8 && kods == 1 && drops == 11);
  // Another client is not affected.
  CHECK(r.handle(req, 48, raw, Address::v4(0x0201A8C0, 123), out) == Action::ACTION_REPLY);
  // 4 s later: 2 tokens.
  raw += 4000000;
  CHECK(r.handle(req, 48, raw, CLIENT, out) == Action::ACTION_REPLY);
  CHECK(r.handle(req, 48, raw, CLIENT, out) == Action::ACTION_REPLY);
  CHECK(r.handle(req, 48, raw, CLIENT, out) == Action::ACTION_KOD);
  // A well-behaved client (one request per 16 s, iburst at the start) never sees a KoD.
  Responder w;
  w.init(cfg, &NEVER_LEAK, &gps, nullptr);
  w.publish(gps_info());
  raw = 0;
  bool all = true;
  for (int i = 0; i < 4; i++, raw += 2000000)
    all = all && w.handle(req, 48, raw, CLIENT, out) == Action::ACTION_REPLY;
  for (int i = 0; i < 50; i++, raw += 16000000)
    all = all && w.handle(req, 48, raw, CLIENT, out) == Action::ACTION_REPLY;
  CHECK(all);
}

TEST_CASE("ntp_server: a client over the limit still gets the time for a part of its requests") {
  const OneThread one;
  FakeClock gps;
  ServerConfig cfg;
  test_util::TestRng rng;
  Responder r;
  r.init(cfg, &rng, &gps, nullptr);
  r.publish(gps_info());
  uint8_t req[48], out[48];
  make_request(req);
  // A host sends one packet a second with the address of CLIENT, which polls every 16 s. The spoofed packets keep
  // the bucket empty. Some of the requests over the limit must still be answered.
  int64_t raw = 1000000;
  int polls = 0, with_time = 0;
  for (int s = 0; s < 24 * 3600; s++, raw += 1000000) {
    r.handle(req, 48, raw, CLIENT, out);
    if (s % 16 == 0) {
      polls++;
      with_time += r.handle(req, 48, raw + 500000, CLIENT, out) == Action::ACTION_REPLY;
    }
  }
  CHECK(polls == 5400);
  // One request in four on average: 1350 of 5400, well inside these bounds.
  CHECK(with_time > polls / 5 && with_time < polls * 3 / 10);
}

TEST_CASE("ntp_server: a full table evicts the client seen longest ago; nobody is locked out; IPv6 by /64") {
  const OneThread one;
  FakeClock gps;
  ServerConfig cfg;
  cfg.max_clients = 4;
  cfg.client_idle_us = 64000000;
  cfg.rate_interval_us = 2000000;
  cfg.rate_burst = 2;
  Responder r;
  r.init(cfg, &NEVER_LEAK, &gps, nullptr);
  r.publish(gps_info());
  uint8_t req[48], out[48];
  make_request(req);
  auto addr = [](uint32_t i) { return Address::v4(i << 24 | 0xA8C0, 1); };
  for (uint32_t i = 1; i <= 4; i++)
    CHECK(r.handle(req, 48, 1000000 + i, addr(i), out) == Action::ACTION_REPLY);
  CHECK(r.active_clients(2000000) == 4);
  // Client 1 uses up its burst and is over the limit.
  CHECK(r.handle(req, 48, 1000010, addr(1), out) == Action::ACTION_REPLY);
  CHECK(r.handle(req, 48, 1000020, addr(1), out) == Action::ACTION_KOD);
  // A fifth client is answered, not dropped for a full table: client 2, seen longest ago, gives way.
  CHECK(r.handle(req, 48, 2000000, addr(5), out) == Action::ACTION_REPLY);
  CHECK(r.stats().evicted.load() == 1 && r.stats().dropped.load() == 0);
  CHECK(r.active_clients(2000000) == 4);
  // Client 1 kept its slot and its rate-limit state.
  DropReason why;
  CHECK(r.handle(req, 48, 2000010, addr(1), out, &why) == Action::ACTION_DROP && why == DropReason::DROP_REASON_RATE);
  // Client 2 comes back as a new client (full burst), pushing out client 3.
  CHECK(r.handle(req, 48, 2000020, addr(2), out) == Action::ACTION_REPLY);
  CHECK(r.stats().evicted.load() == 2);
  // 32 spoofed sources, one packet each, lock nobody out: the last real client is still answered.
  for (uint32_t i = 100; i < 132; i++)
    CHECK(r.handle(req, 48, 3000000 + i, addr(i), out) == Action::ACTION_REPLY);
  CHECK(r.handle(req, 48, 3000200, addr(4), out) == Action::ACTION_REPLY);
  // A slot idle for longer than client_idle is reused without counting as an eviction, and idle clients
  // don't count as active.
  CHECK(r.active_clients(3000200 + 64000000) == 4);
  CHECK(r.active_clients(3000200 + 66000000) == 0);
  const uint32_t ev = r.stats().evicted.load();
  CHECK(r.handle(req, 48, 3000200 + 66000000, addr(7), out) == Action::ACTION_REPLY);
  CHECK(r.stats().evicted.load() == ev);
  CHECK(r.active_clients(3000200 + 66000000) == 1);

  // IPv6: two addresses in one /64 share a bucket.
  Address a6, b6;
  a6.family = b6.family = 6;
  const uint8_t prefix[8] = {0x20, 0x01, 0x0d, 0xb8, 0, 1, 0, 2};
  std::memcpy(a6.bytes, prefix, 8);
  std::memcpy(b6.bytes, prefix, 8);
  a6.bytes[15] = 1;
  b6.bytes[15] = 2;
  CHECK(a6.same_client(b6));
  CHECK(!a6.same_client(CLIENT));
  char buf[48];
  a6.format(buf, sizeof(buf));  // the core's IpAddress::format (RFC 5952)
  CHECK(std::strcmp(buf, "2001:db8:1:2::1") == 0);
  CLIENT.format(buf, sizeof(buf));
  CHECK(std::strcmp(buf, "192.168.1.1") == 0);
}

TEST_CASE("ntp_server: the ntp client's source code accepts our reply and finds the offset") {
  const OneThread one;
  // Server clock 2.5 ms ahead of the client's model; 300 µs each way.
  FakeClock server;
  server.offset = 2500;
  Responder r;
  r.init(ServerConfig{}, &NEVER_LEAK, &server, nullptr);
  r.publish(gps_info());

  ntpc::SourceContext ctx;
  ntpc::Source src;
  ntpc::SourceConfig scfg;
  src.start(scfg, 0, &ctx);
  ntpc::ClockModel model;
  model.init(0, ntpc::UtcUs{server.base}, 0.0);
  model.step(0, 0.0);
  test_util::TestRng rng;
  int64_t epoch = 0;
  bool epoch_set = false;
  int64_t raw = 1000000;
  ntpc::RxStatus st = ntpc::RxStatus::RX_STATUS_BAD_LENGTH;
  for (int k = 0; k < 4; k++, raw += 2000000) {
    uint8_t req[48], out[48];
    src.make_request(raw, req, rng);
    REQUIRE(r.handle(req, 48, raw + 300, CLIENT, out) == Action::ACTION_REPLY);
    r.stamp_transmit(out, raw + 320);
    st = src.on_response(out, 48, raw + 620, model.snapshot(), epoch, epoch_set, 1795780800, rng);
    CHECK(st == ntpc::RxStatus::RX_STATUS_SAMPLE_NEW || st == ntpc::RxStatus::RX_STATUS_SAMPLE_STORED);
  }
  ntpc::SourceEstimate e = src.estimate(raw, model.snapshot(), epoch);
  CHECK(e.usable && e.stratum == 1);
  CHECK_NEAR(e.offset_us, 2500.0, 2.0);
  CHECK_NEAR(e.delay_us, 600.0, 2.0);
}

TEST_CASE("ntp_server: precision field from a capture precision") {
  const OneThread one;
  CHECK(precision_from_us(1.0) == -19);  // 2^-20 s = 0.95 µs < 1 µs, so 2^-19
  CHECK(precision_from_us(0.9) == -20);
  CHECK(precision_from_us(2.0) == -18);
  CHECK(precision_from_us(0.0) == -20);
}

TEST_CASE("ntp_server: the µs clock's precision is 1 µs rounded up, -19, also when unsynchronized") {
  const OneThread one;
  CHECK(RAW_CLOCK_PRECISION == precision_from_us(1.0));
  FakeClock clock;
  Responder r;
  ServerConfig cfg;
  cfg.answer_when_unsynchronized = true;
  r.init(cfg, &NEVER_LEAK, &clock, nullptr);
  r.publish(SourceInfo{});  // unsynchronized: the defaults
  uint8_t req[48], out[48];
  make_request(req);
  REQUIRE(r.handle(req, 48, 1000000000, CLIENT, out) == Action::ACTION_REPLY);
  ntpc::Packet p;
  REQUIRE(ntpc::decode(out, 48, p));
  CHECK(p.stratum == ntpc::STRATUM_UNSYNCHRONIZED && p.precision == -19);
}

TEST_CASE("ntp_server: the source's leap warning goes out in LI (and a client's Source reads it); KoD stays LI 3") {
  const OneThread one;
  FakeClock clock;
  ServerConfig cfg;
  cfg.rate_interval_us = 2000000;
  cfg.rate_burst = 2;
  Responder r;
  r.init(cfg, &NEVER_LEAK, &clock, nullptr);
  ntpc::SourceContext ctx;
  ntpc::Source src;
  src.start(ntpc::SourceConfig{}, 0, &ctx);
  ntpc::ClockModel model;
  model.init(0, ntpc::UtcUs{clock.base}, 0.0);
  model.step(0, 0.0);
  test_util::TestRng rng;
  int64_t epoch = 0;
  bool epoch_set = false;
  int64_t raw = 1000000;
  for (uint8_t li : {ntpc::LEAP_INSERT, ntpc::LEAP_DELETE, ntpc::LEAP_NONE}) {
    SourceInfo i = gps_info();
    i.leap = li;
    r.publish(i);
    uint8_t req[48], out[48];
    src.make_request(raw, req, rng);
    REQUIRE(r.handle(req, 48, raw + 300, CLIENT, out) == Action::ACTION_REPLY);
    r.stamp_transmit(out, raw + 320);
    ntpc::Packet p;
    ntpc::decode(out, 48, p);
    CHECK(p.leap == li && p.stratum == 1);
    ntpc::RxStatus st = src.on_response(out, 48, raw + 620, model.snapshot(), epoch, epoch_set, 1795780800, rng);
    CHECK(st == ntpc::RxStatus::RX_STATUS_SAMPLE_NEW || st == ntpc::RxStatus::RX_STATUS_SAMPLE_STORED);
    CHECK(src.leap() == li);
    raw += 4000000;
  }
  // Over the rate limit: the KoD says LI 3 whatever the source's warning is.
  SourceInfo i = gps_info();
  i.leap = ntpc::LEAP_INSERT;
  r.publish(i);
  uint8_t req[48], out[48];
  make_request(req);
  Action a = Action::ACTION_REPLY;
  for (int k = 0; k < 4 && a == Action::ACTION_REPLY; k++)
    a = r.handle(req, 48, raw + k, CLIENT, out);
  REQUIRE(a == Action::ACTION_KOD);
  ntpc::Packet p;
  ntpc::decode(out, 48, p);
  CHECK(p.leap == ntpc::LEAP_UNSYNCHRONIZED && p.stratum == 0);
}

TEST_CASE("ntp_server: the reference timestamp is never later than the reply's stamps") {
  const OneThread one;
  FakeClock gps;
  Responder r;
  r.init(ServerConfig{}, &NEVER_LEAK, &gps, nullptr);
  SourceInfo i = gps_info();
  i.reference_raw = 5000000;  // published just after this request arrived
  r.publish(i);
  uint8_t req[48], out[48];
  make_request(req);
  REQUIRE(r.handle(req, 48, 4999990, CLIENT, out) == Action::ACTION_REPLY);
  r.stamp_transmit(out, 5000040);
  ntpc::Packet p;
  ntpc::decode(out, 48, p);
  CHECK(p.reference_ts.bits != 0 && p.reference_ts.bits <= p.receive_ts.bits &&
        p.receive_ts.bits <= p.transmit_ts.bits);
}

namespace {
// NTPServer::pick_source_ for an ntp source: what the server says about itself while it serves the client's clock.
SourceInfo ntp_source_info(const ntpc::ClientCore &core, int64_t raw, uint32_t upstream, uint32_t other) {
  SourceInfo i;
  const ntpc::ClientStatus st = core.status(raw);
  const bool synced =
      core.state() == ntpc::SyncState::SYNC_STATE_SYNCED || core.state() == ntpc::SyncState::SYNC_STATE_HOLDOVER;
  if (synced && st.stratum < ntpc::STRATUM_UNSYNCHRONIZED) {
    i.clock = 2;
    i.stratum = st.stratum;
    i.leap = ntpc::LEAP_NONE;
    i.reference_id = st.selected == 0 ? upstream : other;
    i.root_delay_us = uint32_t(st.root_delay_us);
    i.root_dispersion_us = uint32_t(st.root_dispersion_us);
    i.clock_error_in_dispersion = false;
    i.reference_raw = core.model().raw0;
  }
  return i;
}

// The reference time a reply carries for info, read from the clock now (Responder::fill_reply_).
ntpc::NtpTimestamp clock_reference(const ntpc::PreciseClock &clock, const SourceInfo &info) {
  return info.reference_raw != 0 ? ntpc::unix_ns_to_ntp(ntpc::UnixNs{clock.raw_to_utc_us(info.reference_raw) * 1000})
                                 : ntpc::NtpTimestamp{};
}

// NTPServer::loop's publish, once a second: to the Responder, and to the client it serves.
void serve(Responder &r, ntpc::ClientCore &core, const SourceInfo &i, int64_t raw)
    NTP_REQUIRES(esphome::ntp::main_loop) {
  r.publish(i);
  ntpc::ServedInfo s;
  s.valid = i.clock == 2;
  s.stratum = i.stratum;
  s.reference_id = i.reference_id;
  s.reference_raw = i.reference_raw;
  s.root_delay_us = i.root_delay_us;
  core.note_served(s, raw);
}
}  // namespace

TEST_CASE("ntp_server: an ntp client that polls the server serving its clock sees itself and doesn't use it") {
  const OneThread one;
  // Source 0 is a real upstream (192.168.1.1), source 1 is our ntp_server (the device's address in its
  // server list). The Responder is fed as the component feeds it, once a second, from the client's status.
  struct Raw final : ntpc::RawClock {
    int64_t now{0};
    int64_t raw_us() const override { return this->now; }
  } rawclock;
  test_util::TestRng rng{11};
  ntpc::ClientConfig cfg;
  const int64_t utc0 = 1795780800LL * 1000000;
  cfg.build_time_unix_s = utc0 / 1000000;
  ntpc::ClientCore core(cfg, rng, 0);
  core.add_source(ntpc::SourceConfig{}, 0);
  core.add_source(ntpc::SourceConfig{}, 0);
  const uint32_t upstream = 0xC0A80101;
  core.set_source_refid(0, upstream);
  core.set_source_refid(1, 0xC0A80132);
  core.set_serving(true);
  ntpc::ModelClock clock(core.published(), rawclock);
  Responder r;
  r.init(ServerConfig{}, &NEVER_LEAK, nullptr, &clock);
  const Address self = Address::v4(0x3201A8C0, 40001);  // 192.168.1.50

  int used = 0, seen_self = 0, replies = 0;
  for (int64_t raw = 0; raw < 900LL * 1000000; raw += 1000000) {
    rawclock.now = raw;
    core.tick(raw);
    serve(r, core, ntp_source_info(core, raw, upstream, 0xC0A80132), raw);
    int d;
    uint8_t up[48];
    bool up_pending = false;
    while ((d = core.next_due(raw)) >= 0) {
      uint8_t req[48], out[ntpc::NTP_PACKET_SIZE];
      core.make_request(d, raw, req);
      if (d == 0) {  // the upstream's reply is 1 ms further away than our server's
        test_util::make_reply(req, (utc0 + 7000000 + raw + 1000) * 1000, (utc0 + 7000000 + raw + 1050) * 1000, up);
        up_pending = true;
        continue;
      }
      if (r.handle(req, 48, raw + 1000, self, out) != Action::ACTION_REPLY)
        continue;
      r.stamp_transmit(out, raw + 1050);
      const ntpc::RxStatus rx = core.on_response(1, out, sizeof(out), raw + 2050);
      // Seen as ours (a timing loop): a valid reply, but no sample.
      if (rx == ntpc::RxStatus::RX_STATUS_SAMPLE_NEW || rx == ntpc::RxStatus::RX_STATUS_SAMPLE_STORED ||
          rx == ntpc::RxStatus::RX_STATUS_SYNC_LOOP) {
        replies++;
        seen_self += rx == ntpc::RxStatus::RX_STATUS_SYNC_LOOP && core.source(1).sync_loop() ? 1 : 0;
      }
    }
    if (up_pending)
      core.on_response(0, up, 48, raw + 3050);
    used += core.status(raw).selected == 1 || core.source(1).truechimer ? 1 : 0;
  }
  CHECK(core.state() == ntpc::SyncState::SYNC_STATE_SYNCED);
  // Every reply of ours that carried the time was recognized (the first ones come before we are synced and
  // say "unsynchronized"), and our server was never a truechimer or the selected source.
  CHECK(replies >= 10 && seen_self == replies);
  CHECK(core.source(1).sync_loop());
  CHECK(used == 0 && core.status(900LL * 1000000).selected == 0);
}

TEST_CASE("ntp_server: an ntp client knows the local server's replies while the server still sends what it published "
          "before a clock update") {
  const OneThread one;
  // As above, but timed as the components run: the client ticks every 100 ms and the server publishes once a
  // second, half a second out of step with the polls. The upstream's reply is handled first, so our server's
  // reply right after it is built from what was published before that update (an older reference time and root
  // delay), and the client must still know it as the local server's.
  struct Raw final : ntpc::RawClock {
    int64_t now{0};
    int64_t raw_us() const override { return this->now; }
  } rawclock;
  test_util::TestRng rng{11};
  ntpc::ClientConfig cfg;
  const int64_t utc0 = 1795780800LL * 1000000;
  cfg.build_time_unix_s = utc0 / 1000000;
  ntpc::ClientCore core(cfg, rng, 0);
  core.add_source(ntpc::SourceConfig{}, 0);
  core.add_source(ntpc::SourceConfig{}, 0);
  const uint32_t upstream = 0xC0A80101;
  core.set_source_refid(0, upstream);
  core.set_source_refid(1, 0xC0A80132);
  core.set_serving(true);
  ntpc::ModelClock clock(core.published(), rawclock);
  Responder r;
  r.init(ServerConfig{}, &NEVER_LEAK, nullptr, &clock);
  const Address self = Address::v4(0x3201A8C0, 40001);  // 192.168.1.50

  int used = 0, seen_self = 0, replies = 0, lagged = 0;
  // Our server: 1 ms away. stale: its reply comes from what was published before the client's last update.
  const auto ask_self = [&](int64_t t1) NTP_REQUIRES(esphome::ntp::lwip_core) {
    uint8_t req[48], out[ntpc::NTP_PACKET_SIZE];
    core.make_request(1, t1, req);
    if (r.handle(req, 48, t1 + 500, self, out) != Action::ACTION_REPLY)
      return;
    r.stamp_transmit(out, t1 + 550);
    const bool stale = r.info().clock != 0 && r.info().reference_raw != core.model().raw0;
    const ntpc::RxStatus rx = core.on_response(1, out, sizeof(out), t1 + 1050);
    if (rx == ntpc::RxStatus::RX_STATUS_SAMPLE_NEW || rx == ntpc::RxStatus::RX_STATUS_SAMPLE_STORED ||
        rx == ntpc::RxStatus::RX_STATUS_SYNC_LOOP) {
      replies++;
      lagged += stale ? 1 : 0;
      seen_self += rx == ntpc::RxStatus::RX_STATUS_SYNC_LOOP && core.source(1).sync_loop() ? 1 : 0;
    }
  };
  int64_t next_info = 500000;
  for (int64_t raw = 0; raw < 900LL * 1000000; raw += 100000) {
    rawclock.now = raw;
    core.tick(raw);
    if (raw >= next_info) {  // NTPServer::loop
      next_info = raw + 1000000;
      serve(r, core, ntp_source_info(core, raw, upstream, 0xC0A80132), raw);
    }
    int d;
    while ((d = core.next_due(raw)) >= 0) {
      if (d == 1) {
        ask_self(raw);
        continue;
      }
      // The upstream: 2 ms away, its reply handled at once (the clock is updated). Our server is asked right
      // after it too, out of turn: its poll falls into the second before the next publish only now and then.
      uint8_t req[48], up[48];
      core.make_request(0, raw, req);
      test_util::make_reply(req, (utc0 + 7000000 + raw + 1000) * 1000, (utc0 + 7000000 + raw + 1050) * 1000, up);
      core.on_response(0, up, 48, raw + 2050);
      ask_self(raw + 2100);
    }
    used += core.status(raw).selected == 1 || core.source(1).truechimer ? 1 : 0;
  }
  CHECK(core.state() == ntpc::SyncState::SYNC_STATE_SYNCED);
  CHECK(lagged >= 3);  // the case this is about came up
  CHECK(replies >= 10 && seen_self == replies);
  CHECK(used == 0 && core.status(900LL * 1000000).selected == 0);
}

TEST_CASE("ntp_server: an ntp client knows the local server's reply built before a clock update it checks after") {
  const OneThread one;
  // The client sends its request to our server, which answers at once (the tcpip thread) from the clock as it
  // is; then, before that reply is handled, the upstream's reply updates the clock. The reference time in our
  // reply was read from the clock before the update, and the client must still know the reply as the local server's.
  struct Raw final : ntpc::RawClock {
    int64_t now{0};
    int64_t raw_us() const override { return this->now; }
  } rawclock;
  test_util::TestRng rng{12};
  ntpc::ClientConfig cfg;
  const int64_t utc0 = 1795780800LL * 1000000;
  cfg.build_time_unix_s = utc0 / 1000000;
  ntpc::ClientCore core(cfg, rng, 0);
  core.add_source(ntpc::SourceConfig{}, 0);
  core.add_source(ntpc::SourceConfig{}, 0);
  const uint32_t upstream = 0xC0A80101;
  core.set_source_refid(0, upstream);
  core.set_source_refid(1, 0xC0A80132);
  core.set_serving(true);
  ntpc::ModelClock clock(core.published(), rawclock);
  Responder r;
  r.init(ServerConfig{}, &NEVER_LEAK, nullptr, &clock);
  const Address self = Address::v4(0x3201A8C0, 40001);  // 192.168.1.50

  int raced = 0, seen_self = 0, replies = 0;
  int64_t next_info = 500000;
  for (int64_t raw = 0; raw < 900LL * 1000000; raw += 100000) {
    rawclock.now = raw;
    core.tick(raw);
    if (raw >= next_info) {  // NTPServer::loop
      next_info = raw + 1000000;
      serve(r, core, ntp_source_info(core, raw, upstream, 0xC0A80132), raw);
    }
    int d;
    while ((d = core.next_due(raw)) >= 0) {
      uint8_t req[48], up[48];
      core.make_request(d, raw, req);
      if (d == 1) {  // in turn: answered and handled with no update between
        uint8_t out[ntpc::NTP_PACKET_SIZE];
        if (r.handle(req, 48, raw + 500, self, out) == Action::ACTION_REPLY) {
          r.stamp_transmit(out, raw + 550);
          core.on_response(1, out, sizeof(out), raw + 1050);
        }
        continue;
      }
      // The upstream's request, then ours to our server, answered from the clock before the update. The
      // upstream's time scatters by +-100 µs, so that every update corrects the clock a little.
      const int64_t noise = int64_t(rng.next_u64() % 201) - 100;
      test_util::make_reply(req, (utc0 + 7000000 + raw + 1000 + noise) * 1000,
                            (utc0 + 7000000 + raw + 1050 + noise) * 1000, up);
      uint8_t sreq[48], sout[ntpc::NTP_PACKET_SIZE];
      core.make_request(1, raw + 100, sreq);
      const bool answered = r.handle(sreq, 48, raw + 600, self, sout) == Action::ACTION_REPLY;
      if (answered)
        r.stamp_transmit(sout, raw + 650);
      const ntpc::NtpTimestamp before = clock_reference(clock, r.info());
      const uint32_t seq = core.published().sequence();
      core.on_response(0, up, 48, raw + 2050);
      if (!answered || r.info().clock == 0)
        continue;
      // The update moved the reference time our reply carries (its reference raw time, read on the new clock).
      const bool moved = core.published().sequence() != seq && !(clock_reference(clock, r.info()) == before);
      const ntpc::RxStatus rx = core.on_response(1, sout, sizeof(sout), raw + 2100);
      if (rx == ntpc::RxStatus::RX_STATUS_SAMPLE_NEW || rx == ntpc::RxStatus::RX_STATUS_SAMPLE_STORED ||
          rx == ntpc::RxStatus::RX_STATUS_SYNC_LOOP) {
        replies++;
        raced += moved ? 1 : 0;
        seen_self += rx == ntpc::RxStatus::RX_STATUS_SYNC_LOOP && core.source(1).sync_loop() ? 1 : 0;
      }
    }
  }
  CHECK(core.state() == ntpc::SyncState::SYNC_STATE_SYNCED);
  CHECK(raced >= 3);  // the case this is about came up
  CHECK(replies >= 10 && seen_self == replies);
  CHECK(core.source(1).samples() == 0);
}

TEST_CASE("ntp_server: a reply like our server's but for its reference time is no timing loop") {
  const OneThread one;
  // Another server synchronised to the same upstream at the same stratum, with the same root delay: only its
  // reference time tells it apart from ours. One µs off is enough.
  struct Raw final : ntpc::RawClock {
    int64_t now{0};
    int64_t raw_us() const override { return this->now; }
  } rawclock;
  test_util::TestRng rng{13};
  ntpc::ClientConfig cfg;
  const int64_t utc0 = 1795780800LL * 1000000;
  cfg.build_time_unix_s = utc0 / 1000000;
  ntpc::ClientCore core(cfg, rng, 0);
  core.add_source(ntpc::SourceConfig{}, 0);
  core.add_source(ntpc::SourceConfig{}, 0);
  const uint32_t upstream = 0xC0A80101;
  core.set_source_refid(0, upstream);
  core.set_serving(true);
  ntpc::ModelClock clock(core.published(), rawclock);
  Responder r;
  r.init(ServerConfig{}, &NEVER_LEAK, nullptr, &clock);
  const Address self = Address::v4(0x3201A8C0, 40001);
  int64_t raw = 0;
  for (; raw < 300LL * 1000000 && core.state() != ntpc::SyncState::SYNC_STATE_SYNCED; raw += 1000000) {
    rawclock.now = raw;
    core.tick(raw);
    if (core.next_due(raw) == 0) {
      uint8_t req[48], up[48];
      core.make_request(0, raw, req);
      test_util::make_reply(req, (utc0 + 7000000 + raw + 1000) * 1000, (utc0 + 7000000 + raw + 1050) * 1000, up);
      core.on_response(0, up, 48, raw + 2050);
    }
  }
  REQUIRE(core.state() == ntpc::SyncState::SYNC_STATE_SYNCED);
  rawclock.now = raw;
  serve(r, core, ntp_source_info(core, raw, upstream, 0xC0A80132), raw);
  int loops = 0;
  for (const int64_t off_us : {0, 1, -1, 1000}) {
    uint8_t req[48], out[ntpc::NTP_PACKET_SIZE];
    core.make_request(1, raw, req);
    REQUIRE(r.handle(req, 48, raw + 500, self, out) == Action::ACTION_REPLY);
    r.stamp_transmit(out, raw + 550);
    ntpc::Packet p;
    REQUIRE(ntpc::decode(out, sizeof(out), p));
    p.reference_ts = ntpc::unix_ns_to_ntp(ntpc::UnixNs{(clock.raw_to_utc_us(r.info().reference_raw) + off_us) * 1000});
    ntpc::encode(p, out);
    const ntpc::RxStatus rx = core.on_response(1, out, sizeof(out), raw + 1050);
    CHECK((rx == ntpc::RxStatus::RX_STATUS_SYNC_LOOP) == (off_us == 0));
    loops += rx == ntpc::RxStatus::RX_STATUS_SYNC_LOOP ? 1 : 0;
    raw += 1000;
  }
  CHECK(loops == 1);
}

TEST_CASE("ntp_server: the main loop's client count runs beside handle() (TSan: no data race)") {
  esphome::ntp::assert_main_loop();
  FakeClock gps;
  ServerConfig cfg;
  cfg.max_clients = 8;
  Responder r;
  r.init(cfg, &NEVER_LEAK, &gps, nullptr);
  r.publish(gps_info());
  std::atomic<bool> done{false};
  std::thread rx([&] {
    esphome::ntp::assert_lwip_core();  // the receive callback's thread
    uint8_t req[48], out[48];
    make_request(req);
    for (uint32_t i = 0; i < 20000; i++)
      r.handle(req, 48, int64_t(i) * 1000, Address::v4((i % 16) << 24 | 0xA8C0, 1), out);
    done.store(true);
  });
  int max_seen = 0;
  while (!done.load()) {
    const int n = r.active_clients(10000000);
    max_seen = n > max_seen ? n : max_seen;
  }
  rx.join();
  CHECK(max_seen <= 8);
  CHECK(r.active_clients(20000000) == 8);
}

TEST_CASE("ntp_server: the system clock counts as set once it reads the build time or later, and stays set") {
  const int64_t build_us = 1795780800LL * 1000000;  // 2026-11-27
  ClockSetLatch latch(build_us);
  CHECK(!latch.is_set());
  // After a boot without an RTC: 1970, then a few seconds of it.
  CHECK(!latch.update(0));
  CHECK(!latch.update(5000000));
  CHECK(!latch.update(build_us - 1));
  CHECK(!latch.is_set());
  // A time source steps the clock to now.
  CHECK(latch.update(build_us + 3600LL * 1000000));
  CHECK(latch.is_set());
  // Set once is enough: a later read before the floor (a bad step) doesn't take it back.
  CHECK(latch.update(0));
  // The floor itself counts.
  ClockSetLatch exact(build_us);
  CHECK(exact.update(build_us));
  // With no floor (0), any time after 1970 counts.
  ClockSetLatch none;
  CHECK(none.update(1));
}

// Reply validation and sample intake (SPEC 2): the tests in order, the on-wire computation, timing loops, the request,
// and the median filter's use.
#include <cmath>
#include <cstring>

#include "../../components/ntp/source.h"
#include "mini_test.h"
#include "test_util.h"

using namespace esphome::ntp::core;
using test_util::make_reply;
using test_util::ReplyOptions;

namespace {
constexpr int64_t S = 1000000;
constexpr int64_t UTC0 = 1795780800LL * S;  // the servers' time at raw 0

struct Bench {
  SourceContext ctx;
  Source src;
  ClockModel model;
  test_util::TestRng rng{11};
  int64_t epoch{0};
  bool epoch_set{false};
  uint8_t req[NTP_PACKET_SIZE]{};
  int64_t sent_at{0};

  explicit Bench(const SourceConfig &cfg = SourceConfig{}) {
    this->src.start(cfg, 0, &this->ctx);
    this->model.init(0, UtcUs{UTC0}, 0.0);
    this->model.step(0, 0.0);
  }
  void request(int64_t raw) {
    this->src.make_request(raw, this->req, this->rng);
    this->sent_at = raw;
  }
  // The reply to the last request, the server `ahead_us` ahead, 1 ms each way, 50 µs in the server.
  RxStatus reply(int64_t ahead_us = 0, const ReplyOptions &o = {}, int64_t rx_after = 2050) {
    uint8_t rep[NTP_PACKET_SIZE];
    const int64_t t = UTC0 + this->sent_at + ahead_us;
    make_reply(this->req, (t + 1000) * 1000, (t + 1050) * 1000, rep, o);
    return this->respond(rep, sizeof(rep), this->sent_at + rx_after);
  }
  RxStatus respond(const uint8_t *buf, size_t len, int64_t rx) {
    return this->src.on_response(buf, len, rx, this->model.snapshot(), this->epoch, this->epoch_set, UTC0 / S - 86400,
                                 this->rng, false);
  }
  RxStatus exchange(int64_t raw, int64_t ahead_us = 0, const ReplyOptions &o = {}) {
    this->request(raw);
    return this->reply(ahead_us, o);
  }
};
}  // namespace

TEST_CASE("reply: the request is a v4 client packet with a random odd transmit timestamp (SPEC 2.6)") {
  Bench b;
  b.request(0);
  Packet p;
  REQUIRE(decode(b.req, NTP_PACKET_SIZE, p));
  CHECK(p.version == 4 && p.mode == Mode::MODE_CLIENT && p.leap == LEAP_NONE && p.poll == 4);
  CHECK((p.transmit_ts.bits & 1u) == 1u);
  CHECK(p.origin_ts.bits == 0 && p.receive_ts.bits == 0 && p.reference_ts.bits == 0 && p.stratum == 0);
  const NtpTimestamp first = p.transmit_ts;
  b.request(16 * S);
  decode(b.req, NTP_PACKET_SIZE, p);
  CHECK(p.transmit_ts != first);
}

TEST_CASE("reply: the tests before the request is consumed (SPEC 2.1, 1-6)") {
  Bench b;
  b.request(0);
  uint8_t rep[NTP_PACKET_SIZE];
  const int64_t t = UTC0;
  make_reply(b.req, (t + 1000) * 1000, (t + 1050) * 1000, rep);
  CHECK(b.respond(rep, 47, 2050) == RxStatus::RX_STATUS_BAD_LENGTH);
  uint8_t longer[NTP_PACKET_SIZE + 4]{};
  std::memcpy(longer, rep, NTP_PACKET_SIZE);
  CHECK(b.respond(longer, sizeof(longer), 2050) == RxStatus::RX_STATUS_BAD_LENGTH);  // no extension fields (RFC 7822)
  ReplyOptions o;
  o.mode = Mode::MODE_SYMMETRIC_PASSIVE;
  uint8_t bad[NTP_PACKET_SIZE];
  make_reply(b.req, (t + 1000) * 1000, (t + 1050) * 1000, bad, o);
  CHECK(b.respond(bad, NTP_PACKET_SIZE, 2050) == RxStatus::RX_STATUS_BAD_MODE);
  o = ReplyOptions{};
  o.version = 2;
  make_reply(b.req, (t + 1000) * 1000, (t + 1050) * 1000, bad, o);
  CHECK(b.respond(bad, NTP_PACKET_SIZE, 2050) == RxStatus::RX_STATUS_BAD_VERSION);
  // A zero receive timestamp: no reply; the real one still matches.
  Packet p;
  decode(rep, NTP_PACKET_SIZE, p);
  p.receive_ts = NtpTimestamp{};
  encode(p, bad);
  CHECK(b.respond(bad, NTP_PACKET_SIZE, 2050) == RxStatus::RX_STATUS_BAD_TIMESTAMPS);
  // Another origin: someone else's (or a replayed) reply.
  decode(rep, NTP_PACKET_SIZE, p);
  p.origin_ts.bits ^= 2;
  encode(p, bad);
  CHECK(b.respond(bad, NTP_PACKET_SIZE, 2050) == RxStatus::RX_STATUS_BAD_ORIGIN);
  CHECK(b.src.received() == 0);
  // Version 3 is fine (RFC 1305).
  o = ReplyOptions{};
  o.version = 3;
  make_reply(b.req, (t + 1000) * 1000, (t + 1050) * 1000, bad, o);
  CHECK(b.respond(bad, NTP_PACKET_SIZE, 2050) == RxStatus::RX_STATUS_SAMPLE_NEW);
  // One reply per request: the duplicate is refused.
  CHECK(b.respond(bad, NTP_PACKET_SIZE, 2060) == RxStatus::RX_STATUS_BAD_ORIGIN);
  CHECK(b.src.received() == 1 && (b.src.reach() & 1) == 1);
}

TEST_CASE("reply: KoD, unsynchronised and far servers: valid, but no sample and no reach bit (SPEC 2.1, 7-10)") {
  Bench b;
  ReplyOptions kod;
  kod.stratum = 0;
  kod.reference_id = KISS_RATE;
  CHECK(b.exchange(0, 0, kod) == RxStatus::RX_STATUS_KOD_RATE);
  kod.reference_id = KISS_DENY;
  CHECK(b.exchange(2 * S, 0, kod) == RxStatus::RX_STATUS_KOD_DENY);
  kod.reference_id = KISS_RSTR;
  CHECK(b.exchange(4 * S, 0, kod) == RxStatus::RX_STATUS_KOD_DENY);
  kod.reference_id = make_refid('S', 'O', 'M', 'E');
  CHECK(b.exchange(6 * S, 0, kod) == RxStatus::RX_STATUS_KOD_OTHER);
  ReplyOptions unsync;
  unsync.leap = LEAP_UNSYNCHRONIZED;
  CHECK(b.exchange(8 * S, 0, unsync) == RxStatus::RX_STATUS_NOT_SYNCHRONIZED);
  unsync = ReplyOptions{};
  unsync.stratum = 16;
  CHECK(b.exchange(10 * S, 0, unsync) == RxStatus::RX_STATUS_NOT_SYNCHRONIZED);
  ReplyOptions far;
  far.root_delay_s = 20.0;
  far.root_dispersion_s = 6.0;  // 10 + 6 = 16 s: the limit
  CHECK(b.exchange(12 * S, 0, far) == RxStatus::RX_STATUS_BAD_DISTANCE);
  CHECK(b.src.reach() == 0 && !b.src.has_sample());
  CHECK(b.src.received() == 7);
  // Each no-sample reply raised the level by 1/8 (and the source is polled on after a DENY).
  CHECK_NEAR(b.src.poll_level(), 4.0 + 7.0 / 8.0, 1e-12);
  CHECK(b.exchange(14 * S) == RxStatus::RX_STATUS_SAMPLE_NEW);
  CHECK((b.src.reach() & 1) == 1);
}

TEST_CASE("reply: the on-wire computation (SPEC 2.2, RFC 5905 8)") {
  Bench b;
  ReplyOptions o;
  o.precision = -10;  // 976.5625 µs
  o.root_delay_s = 0.002;
  o.root_dispersion_s = 0.0005;
  o.stratum = 3;
  // The server 2.5 ms ahead; 1 ms each way and 50 µs inside: delay 2000 µs.
  REQUIRE(b.exchange(5 * S, 2500, o) == RxStatus::RX_STATUS_SAMPLE_NEW);
  const Sample &s = b.src.last_sample();
  CHECK(s.raw == 5 * S + 1025);
  CHECK_NEAR(s.delay_us, 2000.0, 0.01);
  CHECK_NEAR(s.dispersion_us, 1.0 + 976.5625 + 15e-6 * 2050.0, 1e-6);
  CHECK_NEAR(s.root_delay_us, 2000.0, 16.0);  // NTP short format: 15.3 µs units
  CHECK_NEAR(s.root_dispersion_us, 500.0, 16.0);
  CHECK(s.stratum == 3);
  // The epoch was set from this sample; the offset against the model is what the server is ahead.
  CHECK(b.epoch_set);
  CHECK_NEAR(b.src.last_measured_offset_us(), 2500.0, 0.01);
  CHECK_NEAR(sample_offset_us(s, b.model.snapshot(), b.epoch), 2500.0, 0.01);
  // Its y doesn't depend on the model: a later step of the model leaves it as it is.
  const double y = s.y_us;
  b.model.step(6 * S, 1000.0);
  CHECK_NEAR(b.src.last_sample().y_us, y, 0.0);
  CHECK_NEAR(sample_offset_us(s, b.model.snapshot(), b.epoch), 1500.0, 0.01);
  // A reply stamped before its request left (impossible on the raw clock): bad timestamps, request consumed.
  b.request(10 * S);
  CHECK(b.reply(0, ReplyOptions{}, -5) == RxStatus::RX_STATUS_BAD_TIMESTAMPS);
  CHECK(b.reply() == RxStatus::RX_STATUS_BAD_ORIGIN);
}

TEST_CASE("reply: t3 before t2 is accepted (a server within its precision)") {
  Bench b;
  b.request(0);
  uint8_t rep[NTP_PACKET_SIZE];
  make_reply(b.req, (UTC0 + 1050) * 1000, (UTC0 + 1000) * 1000, rep);
  CHECK(b.respond(rep, NTP_PACKET_SIZE, 2050) == RxStatus::RX_STATUS_SAMPLE_NEW);
}

#if NTP_HAS_SERVED
TEST_CASE("reply: timing loops only while serving: our refid upstream, or our server's reply (SPEC 2.3)") {
  Bench b;
  const uint32_t ours = 0x0A000005;
  b.ctx.local_refids[0] = ours;
  b.ctx.local_refid_count = 1;
  ReplyOptions o;
  o.stratum = 3;
  o.reference_id = ours;
  CHECK(b.exchange(0, 0, o) == RxStatus::RX_STATUS_SAMPLE_NEW);  // not serving: nobody can follow us
  b.ctx.serving = true;
  CHECK(b.exchange(2 * S, 0, o) == RxStatus::RX_STATUS_SYNC_LOOP);
  CHECK(b.src.sync_loop() && (b.src.reach() & 1) == 1);
  // Stratum 1 shows a reference clock's name, not an address.
  o.stratum = 1;
  CHECK(b.exchange(4 * S, 0, o) == RxStatus::RX_STATUS_SAMPLE_NEW);
  CHECK(!b.src.sync_loop());
  // Our server: stratum, refid, reference time and root delay (within one unit) as it sends them now.
  ReplyOptions own;
  own.stratum = 4;
  own.reference_id = 0xC0A80101;
  own.root_delay_s = 0.003;
  own.reference_zero = true;
  b.ctx.own[0].valid = true;
  b.ctx.own[0].stratum = 4;
  b.ctx.own[0].reference_id = 0xC0A80101;
  b.ctx.own[0].reference_ts = NtpTimestamp{};
  b.ctx.own[0].root_delay = s_to_ntp_short(0.003) + 1;
  CHECK(b.exchange(6 * S, 0, own) == RxStatus::RX_STATUS_SYNC_LOOP);
  b.ctx.own[0].root_delay = s_to_ntp_short(0.003) + 2;
  CHECK(b.exchange(8 * S, 0, own) == RxStatus::RX_STATUS_SAMPLE_NEW);
  // Or as it built them from what it published before (a reply on its way while the server published again).
  b.ctx.own[1] = b.ctx.own[0];
  b.ctx.own[1].root_delay = s_to_ntp_short(0.003);
  CHECK(b.exchange(10 * S, 0, own) == RxStatus::RX_STATUS_SYNC_LOOP);
}
#endif

TEST_CASE("reply: the median filter holds F polls; misses and non-samples count (SPEC 2.5)") {
  SourceConfig cfg;
  cfg.filter = 3;
  Bench b(cfg);
  CHECK(b.exchange(0, 10) == RxStatus::RX_STATUS_SAMPLE_STORED);
  CHECK(b.exchange(2 * S, 30) == RxStatus::RX_STATUS_SAMPLE_STORED);
  CHECK(b.src.samples() == 0);
  CHECK(b.exchange(4 * S, 20) == RxStatus::RX_STATUS_SAMPLE_NEW);
  CHECK(b.src.take_new_sample());
  REQUIRE(b.src.samples() == 1);
  CHECK_NEAR(b.src.regression().newest_y() - b.src.last_sample().y_us, 0.0, 1e-6);  // the median (20) is the last one
  // A missed reply and a KoD count too: one sample, then two polls without one, complete the next output.
  CHECK(b.exchange(6 * S, 40) == RxStatus::RX_STATUS_SAMPLE_STORED);
  b.request(8 * S);  // never answered
  ReplyOptions kod;
  kod.stratum = 0;
  kod.reference_id = KISS_RATE;
  b.request(10 * S);                                                // the miss is counted as this one goes out
  CHECK(b.src.flush_filter(b.model.snapshot(), b.epoch) == false);  // 2 of 3 counted
  CHECK(b.reply(0, kod) == RxStatus::RX_STATUS_KOD_RATE);
  CHECK(b.src.take_new_sample());  // the third: the filter made its sample from the one it held
  CHECK(b.src.samples() == 2);
}

TEST_CASE("reply: a reply stamped before its request left is a valid reply without a sample: it sets the reach "
          "bit (SPEC 2.1 test 11b, 1.1, 1.4, 2.5)") {
  SourceConfig cfg;
  cfg.filter = 3;
  Bench b(cfg);
  CHECK(b.exchange(0, 10) == RxStatus::RX_STATUS_SAMPLE_STORED);
  // The glue's transmit stamp is later than the reply's receive stamp: t4 < t1.
  b.request(2 * S);
  b.src.set_transmit_raw(2 * S + 5000);
  const double level = b.src.poll_level();
  CHECK(b.reply(20) == RxStatus::RX_STATUS_BAD_TIMESTAMPS);
  // It used the request up (a second reply is refused) and, being a valid synchronised reply, set the reach bit:
  // the server did answer ...
  CHECK(b.reply(20) == RxStatus::RX_STATUS_BAD_ORIGIN);
  CHECK(b.src.received() == 2 && (b.src.reach() & 1) == 1);
  // ... but it is a poll that ended without a sample: the level rises by 1/8 and the filter counts it. The next
  // good sample is the third poll and completes the filter's output.
  CHECK_NEAR(b.src.poll_level(), level + 1.0 / 8.0, 1e-12);
  CHECK(b.exchange(4 * S, 30) == RxStatus::RX_STATUS_SAMPLE_NEW);
  CHECK(b.src.take_new_sample());
  CHECK(b.src.samples() == 1);
}

TEST_CASE("reply: a burst ends after 4 good samples and the poll level follows the fit (SPEC 1.1, 1.3)") {
  Bench b;
  int64_t t = 0;
  for (int k = 0; k < 4; k++) {
    REQUIRE(b.src.due(t));
    CHECK(b.exchange(t) == RxStatus::RX_STATUS_SAMPLE_NEW);
    t = b.src.next_poll();
  }
  CHECK(!b.src.in_burst());
  CHECK(t >= 6 * S + 16 * S);
  // Four samples: fewer than N_t = 8 in the fit, so predicted ones don't raise the level yet.
  CHECK_NEAR(b.src.poll_level(), 4.0, 0.0);
  // The step grows with P: up to P_hi + 1 (7) in a few dozen samples.
  for (int k = 0; k < 40; k++) {
    t = b.src.next_poll();
    b.exchange(t);
  }
  CHECK(b.src.poll() == 6 && b.src.poll_level() == 7.0);
  // A sample far off the prediction: down by twice the step (2 * 6 / 32).
  t = b.src.next_poll();
  b.exchange(t, 50000);
  CHECK_NEAR(b.src.poll_level(), 7.0 - 2.0 * 6.0 / 32.0, 1e-12);
}

TEST_CASE("reply: a predicted sample is one within 4 times the fit's jitter; N_t sets the pace (SPEC 1.1)") {
  // The server's replies scatter by about 300 µs (sd) with 2 ms of delay: d ~ 1 ms is not the yardstick.
  Bench b;
  test_util::TestRng noise(21);
  int64_t t = 0;
  for (int k = 0; k < 12; k++, t += 16 * S)
    b.exchange(t, int64_t(300.0 * noise.normal()));
  const double jitter = b.src.regression().sd_us();
  REQUIRE(jitter > 100.0 && jitter < 600.0);
  const double level = b.src.poll_level();
  // Within 4 jitters of the line: up by P / (4 N_t), unless the runs test trims.
  const uint32_t drops = b.src.regression().runs_drops();
  b.exchange(t, int64_t(2.0 * jitter));
  if (b.src.regression().runs_drops() == drops)
    CHECK_NEAR(b.src.poll_level(), level + double(b.src.poll()) / 32.0, 0.05);
  // 5 jitters off: a miss, though well within 4 * d: down by twice the step.
  const double before = b.src.poll_level();
  t += 16 * S;
  b.exchange(t, int64_t(5.0 * jitter + 2500.0));
  CHECK(b.src.poll_level() < before);
  // A smaller N_t: the window is full sooner (and the steps are larger): a clean server climbs within 6 samples.
  SourceConfig slow;
  slow.poll_target = 4;
  Bench s(slow);
  for (int k = 0; k < 6; k++)
    s.exchange(int64_t(k) * 16 * S);
  CHECK(s.src.poll_level() > 4.0);
}
TEST_CASE("reply: the median filter's outputs are provisional while there is no frequency estimate (2.5 step 6)") {
  SourceConfig cfg;
  cfg.filter = 1;  // every good sample is a filtered one
  Bench b(cfg);
  b.ctx.frequency_known = false;
  int64_t t = 0;
  for (int k = 0; k < 3; k++, t += 16 * S)
    CHECK(b.exchange(t, 100) == RxStatus::RX_STATUS_SAMPLE_NEW);
  CHECK(b.src.regression().provisional_count() == 3);
  b.ctx.frequency_known = true;
  for (int k = 0; k < 2; k++, t += 16 * S)
    b.exchange(t, 0);
  CHECK(b.src.samples() == 5);
  b.exchange(t, 0);
  CHECK(b.src.samples() == 3 && b.src.regression().provisional_count() == 0);
  // Without a filter nothing is detrended, so nothing is provisional.
  Bench plain;
  plain.ctx.frequency_known = false;
  plain.exchange(0);
  CHECK(plain.src.regression().provisional_count() == 0);
}
TEST_CASE("reply: a fit the runs test cuts below N_t lowers the level, even when the sample was predicted (SPEC 1.1)") {
  Bench b;
  int64_t t = 0;
  for (int k = 0; k < 20; k++, t += 16 * S)
    b.exchange(t);
  REQUIRE(b.src.samples() >= 8);
  // The oscillator wanders: the offsets start drifting at 20 ppm (320 µs per poll, within 4 * d of 1 ms).
  int64_t drift = 0;
  bool lowered = false;
  for (int k = 0; k < 12 && !lowered; k++, t += 16 * S) {
    drift += 320;
    const double before = b.src.poll_level();
    const uint32_t drops = b.src.regression().runs_drops();
    b.exchange(t, drift);
    if (b.src.regression().runs_drops() != drops && b.src.samples() < 8)
      lowered = b.src.poll_level() < before;
  }
  CHECK(lowered);
}
TEST_CASE("reply: predictions that keep missing one way hold the level, though each is within 4 jitters (SPEC 1.1)") {
  // A source with 300 µs of scatter, tracked at its level; then the offsets start to curve away (wander): every new
  // sample lands about 2 jitters above the line, never beyond the gate.
  Bench b;
  test_util::TestRng noise(5);
  int64_t t = 0;
  for (int k = 0; k < 16; k++, t += 16 * S)
    b.exchange(t, int64_t(300.0 * noise.normal()));
  const double jitter = b.src.regression().sd_us();
  const double start = b.src.poll_level();
  double offset = 0.0;
  int raises = 0;
  for (int k = 0; k < 10; k++, t += 16 * S) {
    const double line = b.src.regression().predict(t + 1025) - b.src.regression().predict(t - 16 * S + 1025);
    offset += line + 2.0 * jitter;  // the line's step plus 2 jitters: biased, never a miss
    const double before = b.src.poll_level();
    b.exchange(t, int64_t(offset));
    raises += b.src.poll_level() > before ? 1 : 0;
  }
  // The first misses may still raise it; once the running mean is past 1.5 jitters, none do.
  CHECK(raises <= 3);
  CHECK(b.src.poll_level() <= start + 3.0 * 4.0 / 32.0 + 1e-9);
}
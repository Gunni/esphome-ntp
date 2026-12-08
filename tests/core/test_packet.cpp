#include <cstring>

#include "../../components/ntp/ntp_packet.h"
#include "../../components/ntp/random_source.h"
#include "mini_test.h"
#include "test_util.h"

using namespace esphome::ntp::core;

TEST_CASE("packet: encode/decode round trip") {
  Packet p;
  p.leap = 2;
  p.version = 4;
  p.mode = Mode::MODE_SERVER;
  p.stratum = 3;
  p.poll = 6;
  p.precision = -23;
  p.root_delay = 0x00012345;
  p.root_dispersion = 0x00006789;
  p.reference_id = make_refid('G', 'P', 'S', 0);
  p.reference_ts = NtpTimestamp{0x0102030405060708ULL};
  p.origin_ts = NtpTimestamp{0x1112131415161718ULL};
  p.receive_ts = NtpTimestamp{0x2122232425262728ULL};
  p.transmit_ts = NtpTimestamp{0xF1F2F3F4F5F6F7F8ULL};
  uint8_t buf[NTP_PACKET_SIZE];
  encode(p, buf);
  CHECK(buf[0] == ((2 << 6) | (4 << 3) | 4));
  CHECK(buf[3] == uint8_t(-23));
  CHECK(buf[40] == 0xF1 && buf[47] == 0xF8);  // big-endian on the wire
  Packet q;
  REQUIRE(decode(buf, sizeof(buf), q));
  CHECK(q.leap == 2 && q.version == 4 && q.mode == Mode::MODE_SERVER && q.stratum == 3);
  CHECK(q.poll == 6 && q.precision == -23);
  CHECK(q.root_delay == p.root_delay && q.root_dispersion == p.root_dispersion);
  CHECK(q.reference_id == p.reference_id);
  CHECK(q.reference_ts == p.reference_ts && q.origin_ts == p.origin_ts);
  CHECK(q.receive_ts == p.receive_ts && q.transmit_ts == p.transmit_ts);
  CHECK(!decode(buf, 47, q));
}

namespace {
// The conversions on plain numbers, as these tests write them.
uint64_t to_ntp(int64_t unix_ns) { return unix_ns_to_ntp(UnixNs{unix_ns}).bits; }
int64_t from_ntp(uint64_t ntp, int64_t pivot_unix_s) { return ntp_to_unix_ns(NtpTimestamp{ntp}, pivot_unix_s).ns; }
}  // namespace

TEST_CASE("packet: unix <-> ntp timestamps, era 0") {
  // 2026-11-27 12:00:00.123456789 UTC
  int64_t unix_s = 1795780800;
  int64_t ns = unix_s * 1000000000LL + 123456789;
  uint64_t ntp = to_ntp(ns);
  CHECK((ntp >> 32) == uint64_t(unix_s + NTP_UNIX_OFFSET_S));
  int64_t back = from_ntp(ntp, unix_s - 86400 * 365);
  CHECK(back - ns <= 1 && ns - back <= 1);
  // The Unix epoch is NTP 2208988800.
  CHECK(to_ntp(0) == (uint64_t(2208988800ULL) << 32));
}

TEST_CASE("packet: era 1 (after 2036-02-07) picks the era nearest the pivot") {
  // Era 0 ends at NTP 2^32 s = Unix 2085978496 (2036-02-07 06:28:16).
  const int64_t era_end = (int64_t(1) << 32) - NTP_UNIX_OFFSET_S;
  CHECK(era_end == 2085978496LL);
  int64_t after = era_end + 1000;  // in era 1
  uint64_t ntp = to_ntp(after * 1000000000LL + 500000000);
  CHECK((ntp >> 32) == 1000);  // wrapped on the wire
  // Pivot before the wrap (e.g. firmware built in 2035), still lands in era 1.
  int64_t back = from_ntp(ntp, era_end - 86400 * 200);
  CHECK(back == after * 1000000000LL + 500000000);
  // Pivot after the wrap.
  CHECK(from_ntp(ntp, after + 5) == back);
  // A timestamp just before the wrap with a pivot just after it stays in era 0.
  uint64_t before = to_ntp((era_end - 10) * 1000000000LL);
  CHECK(from_ntp(before, era_end + 10) == (era_end - 10) * 1000000000LL);
}

TEST_CASE("packet: the era is the one within +-68 years of the pivot, up to the edge") {
  // 2^31 s is 68 years and ~18 days: a timestamp up to 2^31 - 1 s after the pivot is the future, one 2^31 s or
  // more after it wraps to the past (the int32 distance), and down to 2^31 s before the pivot is the past.
  const int64_t half = int64_t(1) << 31;
  const int64_t era_end = (int64_t(1) << 32) - NTP_UNIX_OFFSET_S;  // 2036-02-07 06:28:16
  for (int64_t pivot : {int64_t(0), int64_t(1795780800), era_end - 1, era_end, era_end + 1, era_end + half,
                        int64_t(3) * era_end}) {  // 2168 (era 1; +68 y is in era 2; ns in int64 end in 2262)
    const auto at = [&](int64_t unix_s) { return from_ntp(to_ntp(unix_s * 1000000000LL), pivot); };
    CHECK(at(pivot) == pivot * 1000000000LL);
    CHECK(at(pivot + half - 1) == (pivot + half - 1) * 1000000000LL);
    CHECK(at(pivot - half) == (pivot - half) * 1000000000LL);
    CHECK(at(pivot + half) == (pivot - half) * 1000000000LL);          // the same on the wire: taken as the past
    CHECK(at(pivot - half - 1) == (pivot + half - 1) * 1000000000LL);  // ... and as the future
  }
  // A firmware built in 2026 (the pivot before the first sync) reads the far end of era 1, 2094, right, and a
  // server whose clock says 1958 as 2094 too: as close to the pivot as anything on the wire can say.
  const int64_t built = 1795780800;  // 2026-11-27
  const int64_t y2094 = built + half - 86400;
  CHECK(from_ntp(to_ntp(y2094 * 1000000000LL), built) == y2094 * 1000000000LL);
  CHECK((to_ntp(y2094 * 1000000000LL) >> 32) < (uint64_t(1) << 32));
  CHECK(from_ntp(to_ntp((y2094 - (int64_t(1) << 32)) * 1000000000LL), built) == y2094 * 1000000000LL);
}

TEST_CASE("packet: fractions round trip within 1 ns over a range") {
  for (int64_t ns = 0; ns < 1000000000LL; ns += 9999991) {
    int64_t t = 1795780800LL * 1000000000LL + ns;
    int64_t back = from_ntp(to_ntp(t), 1795780800LL);
    CHECK(back - t <= 1 && t - back <= 1);
  }
  // Negative Unix time (before 1970) still converts (pre-sync clocks may read 1970).
  int64_t t = -1500000000;  // -1.5 s
  CHECK(from_ntp(to_ntp(t), 0) == t);
}

TEST_CASE("packet: short format and precision") {
  CHECK(s_to_ntp_short(1.5) == 0x00018000u);
  CHECK_NEAR(ntp_short_to_s(0x00018000u), 1.5, 1e-12);
  CHECK(s_to_ntp_short(-1.0) == 0);
  CHECK(s_to_ntp_short(1e9) == 0xFFFFFFFFu);
  CHECK_NEAR(precision_to_s(-20), 1.0 / 1048576.0, 1e-15);
}

TEST_CASE("packet: a reference id as text ends at its first NUL; other bytes that aren't printable show as ?") {
  char text[5];
  refid_text(make_refid('G', 'P', 'S', '\0'), text);
  CHECK(std::strcmp(text, "GPS") == 0);
  refid_text(make_refid('P', 'P', 'S', '1'), text);
  CHECK(std::strcmp(text, "PPS1") == 0);
  refid_text(0, text);
  CHECK(std::strcmp(text, "") == 0);
  refid_text(make_refid('A', '\0', 'B', 'C'), text);  // nothing after the NUL
  CHECK(std::strcmp(text, "A") == 0);
  refid_text(0xC0000201u, text);  // an IPv4 address: 192.0.2.1
  CHECK(std::strcmp(text, "?") == 0);
  refid_text(make_refid('a', '\x7f', ' ', '~'), text);
  CHECK(std::strcmp(text, "a? ~") == 0);
}

TEST_CASE("ports: ephemeral source ports cover 49152-65535 and nothing else (RFC 9109, RFC 6056)") {
  test_util::TestRng rng(99);
  uint16_t lo = 65535, hi = 0;
  int distinct_of_first_8 = 0;
  uint16_t first[8]{};
  for (int i = 0; i < 200000; i++) {
    uint16_t p = pick_ephemeral_port(rng);
    lo = p < lo ? p : lo;
    hi = p > hi ? p : hi;
    if (i < 8) {
      bool seen = false;
      for (int k = 0; k < i; k++)
        seen |= first[k] == p;
      first[i] = p;
      distinct_of_first_8 += seen ? 0 : 1;
    }
  }
  CHECK(lo == 49152 && hi == 65535);  // the whole dynamic range gets used, never a port under it (so never 123)
  CHECK(distinct_of_first_8 == 8);
  // The extremes of the generator map to the ends of the range.
  struct Fixed final : RandomSource {
    uint32_t v;
    explicit Fixed(uint32_t x) : v(x) {}
    uint32_t next_u32() override { return this->v; }
  };
  Fixed zero(0), max(0xFFFFFFFFu);
  CHECK(pick_ephemeral_port(zero) == 49152 && pick_ephemeral_port(max) == 65535);
}

#include <cstdio>
#include <cstring>
#include <string>

#include "../../components/ntp/ip_address.h"
#include "../../components/ntp/ntp_packet.h"
#include "mini_test.h"

using namespace esphome::ntp::core;

namespace {

// Parses, formats, and returns the text (or "!" when it doesn't parse).
std::string round_trip(const char *text) {
  IpAddress a;
  if (!IpAddress::parse(text, &a))
    return "!";
  char buf[IpAddress::TEXT_MAX];
  a.format(buf, sizeof(buf));
  return buf;
}

}  // namespace

#if NTP_HAS_IPV4
TEST_CASE("ip: IPv4 literals") {
  IpAddress a;
  REQUIRE(IpAddress::parse("192.0.2.17", &a));
  CHECK(a.is_v4() && a.valid());
  CHECK(a.bytes[0] == 192 && a.bytes[1] == 0 && a.bytes[2] == 2 && a.bytes[3] == 17);
  CHECK(round_trip("10.1.2.3") == "10.1.2.3");
  CHECK(round_trip("0.0.0.0") == "0.0.0.0");
  IpAddress z;
  IpAddress::parse("0.0.0.0", &z);
  CHECK(!z.valid());
  for (const char *bad : {"256.1.1.1", "1.2.3", "1.2.3.4.5", "01.2.3.4", "1.2.3.4 ", "", "a.b.c.d", "1..2.3"})
    CHECK(round_trip(bad) == "!");
}
#endif

#if NTP_HAS_IPV6
TEST_CASE("ip: IPv6 literals, RFC 5952 text form") {
  CHECK(round_trip("::1") == "::1");
  CHECK(round_trip("::") == "::");
  CHECK(round_trip("2001:DB8:0:0:0:0:0:1") == "2001:db8::1");
  CHECK(round_trip("2001:db8:0000:0001:0:0:0:1") == "2001:db8:0:1::1");  // the longest zero run
  CHECK(round_trip("2001:db8:0:0:1:0:0:1") == "2001:db8::1:0:0:1");      // the first on a tie
  CHECK(round_trip("2001:db8:0:1:1:1:1:1") == "2001:db8:0:1:1:1:1:1");   // one zero group stays
  CHECK(round_trip("fe80::") == "fe80::");
  CHECK(round_trip("1:2:3:4:5:6:7:8") == "1:2:3:4:5:6:7:8");
  CHECK(round_trip("1::8") == "1::8");
  CHECK(round_trip("::2:3:4:5:6:7:8") == "0:2:3:4:5:6:7:8");        // one zero group: no "::"
  CHECK(round_trip("64:ff9b::192.0.2.33") == "64:ff9b::c000:221");  // embedded IPv4 tail
  CHECK(round_trip("2001:0db8:85a3:0000:0000:8a2e:0370:7334") == "2001:db8:85a3::8a2e:370:7334");
  CHECK(round_trip("ffff:ffff:ffff:ffff:ffff:ffff:ffff:ffff") == "ffff:ffff:ffff:ffff:ffff:ffff:ffff:ffff");
  for (const char *bad : {":1", "1:", "1:::2", "1::2::3", "1:2:3:4:5:6:7", "1:2:3:4:5:6:7:8:9", "12345::", "g::1",
                          "::1%eth0", "[::1]", "1::2:3:4:5:6:7:8", "::1.2.3", "1.2.3.4::"})
    CHECK(round_trip(bad) == "!");
}

TEST_CASE("ip: IPv6 literals, every way a group, a \"::\" and an IPv4 tail can stand") {
  struct Case {
    const char *text;
    const char *expect;  // "!": refused
  };
  const Case cases[] = {
      // Colons.
      {":", "!"},
      {":::", "!"},
      {"::", "::"},
      {"1::", "1::"},
      {"1::2:", "!"},             // a trailing single colon after a "::"
      {"1:2:3:4:5:6:7:8:", "!"},  // ... and after eight groups
      {":1:2:3:4:5:6:7:8", "!"},  // a leading single colon
      {"1::2::3", "!"},           // two "::"
      {"1:2:3::4:5::", "!"},      // ... the second at the end
      // Groups: their number with and without "::", their digits.
      {"1:2:3:4:5:6:7:8:9", "!"},
      {"1:2:3:4:5:6:7::", "1:2:3:4:5:6:7:0"},  // "::" for one group
      {"::2:3:4:5:6:7:8", "0:2:3:4:5:6:7:8"},
      {"1:2:3:4:5:6:7::8", "!"},  // "::" for no group
      {"1:2:3:4::5:6:7:8", "!"},
      {"ABCD:Ef01::", "abcd:ef01::"},
      {"1:23456::", "!"},  // five digits
      {"00001::", "!"},
      {"1:g::", "!"},
      {"1: 2::", "!"},
      // An IPv4 tail: the last 32 bits only.
      {"1:2:3:4:5:6:1.2.3.4", "1:2:3:4:5:6:102:304"},
      {"1:2:3:4:5:6:7:1.2.3.4", "!"},  // after seven groups: 144 bits
      {"1:2:3:4:5:6::1.2.3.4", "!"},   // six groups, "::" and the tail: no room for the "::"
      {"1:2:3:4:5::1.2.3.4", "1:2:3:4:5:0:102:304"},
      {"::1.2.3.4", "::102:304"},
      {"::1.2.3.4:5", "!"},  // not at the end
      {"1.2.3.4:5::", "!"},
      {"::1.2.3.256", "!"},
      {"::1.2.3.", "!"},
      // RFC 5952 4.2: which zero groups become "::".
      {"0:0:1:0:0:0:1:0", "0:0:1::1:0"},  // the longer run, though it comes second
      {"1:0:0:2:0:0:0:3", "1:0:0:2::3"},
      {"1:0:0:0:0:0:0:0", "1::"},
      {"0:0:0:0:0:0:0:1", "::1"},
      {"0:1:0:1:0:1:0:1", "0:1:0:1:0:1:0:1"},  // no run of two
  };
  for (const Case &c : cases) {
    if (round_trip(c.text) != c.expect)
      std::printf("  literal \"%s\": got \"%s\", expected \"%s\"\n", c.text, round_trip(c.text).c_str(), c.expect);
    CHECK(round_trip(c.text) == c.expect);
  }
}
#endif

#if NTP_HAS_IPV4 && NTP_HAS_IPV6
TEST_CASE("ip: IPv4-mapped IPv6 is IPv4 and compares equal to it") {
  IpAddress m, v;
  REQUIRE(IpAddress::parse("::ffff:192.0.2.1", &m));
  REQUIRE(IpAddress::parse("192.0.2.1", &v));
  CHECK(m.is_v4());
  CHECK(m == v);
  IpAddress six;
  REQUIRE(IpAddress::parse("::c000:201", &six));  // not mapped: a real IPv6 address
  CHECK(six.is_v6() && six != v);
}
#endif

#if NTP_HAS_IPV6
TEST_CASE("ip: equality covers the family and all 16 bytes") {
  IpAddress a, b;
  REQUIRE(IpAddress::parse("2001:db8::1", &a));
  REQUIRE(IpAddress::parse("2001:db8::2", &b));
  CHECK(a != b);
  REQUIRE(IpAddress::parse("2001:db8:0:0:0:0:0:1", &b));
  CHECK(a == b);
  CHECK(IpAddress{} == IpAddress{});
  CHECK(!IpAddress{}.valid());
}
#endif

#if NTP_HAS_IPV4 && NTP_HAS_IPV6
TEST_CASE("ip: v4() keeps network order; ipv4() gives it back") {
  const uint8_t b[4] = {198, 51, 100, 7};
  uint32_t n;
  std::memcpy(&n, b, 4);
  IpAddress a = IpAddress::v4(n);
  CHECK(a.ipv4() == n);
  char buf[IpAddress::TEXT_MAX];
  a.format(buf, sizeof(buf));
  CHECK(std::string(buf) == "198.51.100.7");
  IpAddress six;
  REQUIRE(IpAddress::parse("::2", &six));
  CHECK(six.ipv4() == 0);
}
#endif

#if NTP_HAS_IPV4 && !NTP_HAS_IPV6
TEST_CASE("ip: IPv4-only build: IPv6 literals don't parse") {
  for (const char *v6 : {"::1", "2001:db8::1", "::ffff:192.0.2.1"})
    CHECK(round_trip(v6) == "!");
  CHECK(round_trip("192.0.2.1") == "192.0.2.1");
}
#endif

#if NTP_HAS_IPV6 && !NTP_HAS_IPV4
TEST_CASE("ip: IPv6-only build: IPv4 literals don't parse, a mapped address stays IPv6") {
  for (const char *v4 : {"192.0.2.1", "127.0.0.1"})
    CHECK(round_trip(v4) == "!");
  IpAddress m;
  REQUIRE(IpAddress::parse("::ffff:192.0.2.1", &m));
  CHECK(m.is_v6() && !m.is_v4());
  CHECK(round_trip("::ffff:192.0.2.1") == "::ffff:c000:201");
}
#endif

TEST_CASE("ip: loopback addresses (left out of loop detection: every host has them)") {
  IpAddress a;
#if NTP_HAS_IPV4
  REQUIRE(IpAddress::parse("127.0.0.1", &a));
  CHECK(a.is_loopback());
  REQUIRE(IpAddress::parse("127.8.9.10", &a));
  CHECK(a.is_loopback());
  REQUIRE(IpAddress::parse("128.0.0.1", &a));
  CHECK(!a.is_loopback());
#endif
#if NTP_HAS_IPV6
  REQUIRE(IpAddress::parse("::1", &a));
  CHECK(a.is_loopback());
  REQUIRE(IpAddress::parse("fe80::1", &a));
  CHECK(!a.is_loopback());
#endif
  CHECK(!IpAddress{}.is_loopback());
}

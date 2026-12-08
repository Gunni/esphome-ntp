// FamilyOrder (transport.h): the lwIP transport asks for one address family at a time, so a cached answer of
// the other family never stands in for the preferred one's.
#include "../../components/ntp/transport.h"
#include "mini_test.h"

#include <cstdio>

using esphome::ntp::FamilyOrder;
using esphome::ntp::core::IpAddress;

#if NTP_HAS_IPV4 && NTP_HAS_IPV6
namespace {

// What lwIP's dns_gethostbyname_addrtype (IDF 5.5's lwIP, core/dns.c) answers for one name, as far as the
// family goes: its cache, then a query. The address types are lwIP's LWIP_DNS_ADDRTYPE_* values.
struct LwipDnsModel {
  enum Type { IPV4 = 0, IPV6 = 1, IPV4_IPV6 = 2, IPV6_IPV4 = 3 };
  IpAddress record4, record6;  // what the DNS server has (unset: no such record)
  IpAddress cached4, cached6;  // lwIP's cache (unset: nothing cached, or its TTL ran out)
  int queries{0};

  static bool is_v6(int t) { return t == IPV6 || t == IPV6_IPV4; }
  // The answer, or an unset address when there is none.
  IpAddress lookup(int type) {
    // "already have this address cached?": the requested family first...
    const IpAddress &c = is_v6(type) ? this->cached6 : this->cached4;
    if (c.valid())
      return c;
    // ... then, for the two-family types only, "fallback to 2nd IP type and try again to lookup" in the cache.
    if (type == IPV4_IPV6 && this->cached6.valid())
      return this->cached6;
    if (type == IPV6_IPV4 && this->cached4.valid())
      return this->cached4;
    // A query for the first family; a two-family type asks for the other one when that has no record.
    this->queries++;
    IpAddress a = is_v6(type) ? this->record6 : this->record4;
    if (!a.valid() && (type == IPV4_IPV6 || type == IPV6_IPV4)) {
      this->queries++;
      a = type == IPV6_IPV4 ? this->record4 : this->record6;
    }
    (a.is_v6() ? this->cached6 : this->cached4) = a;
    return a;
  }
};

// The lwIP transport's resolve: FamilyOrder's families one at a time, until one answers.
IpAddress resolve(LwipDnsModel &dns, bool v6_first) {
  FamilyOrder order;
  order.start(v6_first);
  for (uint8_t fam = order.next(); fam != 0; fam = order.next()) {
    IpAddress a = dns.lookup(fam == 6 ? LwipDnsModel::IPV6 : LwipDnsModel::IPV4);
    if (a.valid())
      return a;
  }
  return IpAddress{};
}

IpAddress addr(const char *text) {
  IpAddress a;
  IpAddress::parse(text, &a);
  return a;
}

}  // namespace
#endif

TEST_CASE("FamilyOrder: the preferred family, then the other, each once; families not built in are skipped") {
  FamilyOrder o;
  o.start(true);
#if NTP_HAS_IPV4 && NTP_HAS_IPV6
  CHECK(o.next() == 6);
  CHECK(o.more());
  CHECK(o.next() == 4);
#elif NTP_HAS_IPV6
  CHECK(o.next() == 6);
#else
  CHECK(o.next() == 4);
#endif
  CHECK(!o.more());
  CHECK(o.next() == 0);
  o.start(false);
#if NTP_HAS_IPV4
  CHECK(o.next() == 4);
#endif
#if NTP_HAS_IPV6
  CHECK(o.next() == 6);
#endif
  CHECK(o.next() == 0);
}

#if NTP_HAS_IPV4 && NTP_HAS_IPV6
TEST_CASE("resolve: prefer IPv6 gets the AAAA answer though the name's A answer is cached") {
  // 2.is.pool.ntp.org on a device: unanswered, so the last resolve asked A first, and lwIP cached that answer.
  LwipDnsModel dns;
  dns.record4 = addr("93.95.229.195");
  dns.record6 = addr("2001:67c:6c:58::77");
  CHECK(resolve(dns, false) == dns.record4);
  // Back to IPv6 first within the A answer's TTL: lwIP's two-family lookup answers with the cached IPv4
  // address without asking for AAAA (what the transport called before)...
  {
    LwipDnsModel two = dns;
    CHECK(two.lookup(LwipDnsModel::IPV6_IPV4) == dns.record4);
    CHECK(two.queries == dns.queries);
  }
  // ... one family at a time asks for AAAA, and gets it.
  CHECK(resolve(dns, true) == dns.record6);
  // And A first again gets A from the cache, not the cached AAAA.
  CHECK(resolve(dns, false) == dns.record4);
}

TEST_CASE("resolve: a name with only A records resolves to IPv4 with prefer IPv6, AAAA asked first") {
  // 0.is / 1.is.pool.ntp.org: the pool has AAAA records for its 2.* names only.
  LwipDnsModel dns;
  dns.record4 = addr("194.247.183.189");
  CHECK(resolve(dns, true) == dns.record4);
  CHECK(dns.queries == 2);
  // Nothing at all: no address.
  LwipDnsModel none;
  CHECK(!resolve(none, true).valid());
}
#endif

TEST_CASE("ResolvedAddresses: in order, no duplicates or unset addresses, at most MAX") {
  // An address of the family the build has: 192.0.2.n or 2001:db8::n.
  auto nth = [](unsigned n) {
    char text[40];
    std::snprintf(text, sizeof(text), NTP_HAS_IPV4 ? "192.0.2.%u" : "2001:db8::%x", n);
    IpAddress a;
    IpAddress::parse(text, &a);
    return a;
  };
  esphome::ntp::ResolvedAddresses r;
  const IpAddress a = nth(1), b = nth(2);
  r.add(a);
  r.add(IpAddress{});
  r.add(b);
  r.add(a);
  CHECK(r.count == 2);
  CHECK(r.addr[0] == a && r.addr[1] == b);
  CHECK(r.contains(b));
  for (unsigned i = 10; i < 50; i++)
    r.add(nth(i));
  CHECK(r.count == esphome::ntp::ResolvedAddresses::MAX);
}

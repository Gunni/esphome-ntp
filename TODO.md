# esphome-ntp TODO

## Decisions

- [x] Licence: the same split as ESPHome (see LICENSE). The C++ runtime is under GPLv3, and the Python code and
      the rest under MIT.
- [x] Name and home: a separate repo, `Gunni/esphome-ntp`, public from its first release.
- [x] Code owner: `@Gunni`, in CODEOWNERS and in each `__init__.py`.

## On devices

See [docs/status.md](docs/status.md). So far the client and ntp_info have run on two ESP32-P4 boards, one on
Ethernet and one on Wi-Fi through an ESP32-C6. In the accuracy run (2026-12-05 to 12-07, see
[docs/accuracy.md](docs/accuracy.md)) the client ran on an ESP32-P4 on Ethernet and on two ESP32-C6 boards on
Wi-Fi, and ntp_server and gps_pps ran on an ESP32-P4 node.

- [ ] Log a day of offset and error against an independent reference, on a Wi-Fi ESP32, a single-core ESP32-C3
      or C6, and an Ethernet board. This was done once on two ESP32-C6 boards (Wi-Fi) and an ESP32-P4
      (Ethernet), in four 6 h blocks with each source on one board per block. Still to do: a repeat with every
      source on every board, and a Wi-Fi ESP32 (Xtensa).
- [ ] Run the seqlock and the receive ring on a single-core chip. The C3 build is compile-tested only.

## ntp client: left for later

- [ ] The host transports are POSIX, and are built and tested on Linux only. Add a macOS host build.

- [x] DHCP option 42 on a real network: it ran with a real router. The two servers from DHCP became sources, and
      one answered.
- [ ] Find out whether `esp_sntp_servermode_dhcp`, set at AFTER_WIFI, catches the first lease or only the
      renewal.
- [ ] `dhcp: true` with `wifi:` stays a config error until ESPHome's wifi stops turning option 42 off on every
      connect (`disable_dhcp_sntp()`, its guard for esphome/issues#2299). Allow `wifi:` again once that is
      fixed in ESPHome.
- [ ] On ESP-IDF, transmit stamps are taken right before `udp_sendto` under the core lock. Measure the remaining
      asymmetry on Ethernet on a device.
- [x] IPv6 servers: literals, AAAA and dual stack. See "IPv6" in components/ntp/README.md.
- [ ] IPv6 on a device: SLAAC, a name with an AAAA record first, and the fallback to IPv4. The per-family
      lookups are compile-tested only. On a device, check 2.is.pool.ntp.org on an AAAA address after its
      source goes unanswered and comes back.
- [ ] lwIP's resolver gives one address per lookup and caches no negative answers. That is for lwIP to fix,
      not this library. The client takes every address it gets once lwIP gives more.
- [ ] A name that doesn't exist is retried like one that didn't answer. lwIP's DNS callback doesn't say why a
      lookup failed, so such a name can't be dropped.
- [ ] DHCPv6 NTP servers (RFC 5908). This needs lwIP to parse option 56, and IDF to expose
      `LWIP_DHCP6_GET_NTP_SRV` and start the stateless DHCPv6 client. It is not possible on IDF 5.5.6 without
      patching lwIP.
- [ ] Run chrony_test.py over IPv6 (`server ::1`).
- [ ] `ntp.add_server` and `ntp.remove_server` at runtime, for example from a companion app.
- [x] IPv6-only builds without ESPHome's help: the `NTP_DISABLE_IPV4` build flag (`NTP_HAS_IPV4`), unit tests,
      the IPv6 case of the host families_test, and a P4 compile (`test-ipv6-only`).
- [ ] A real IPv6-only device, with no IPv4 address at all. ESPHome's ethernet and wifi require `enable_ipv4`
      (esphome/issues#6535). Our code follows `network:` too, so it will work as soon as ESPHome allows it.

## gps_pps: left for later

- [ ] On the GPS node with `ntp_id`, check three things. The GPS is followed with the servers as candidates. An
      NMEA time forced a second off makes it a falseticker against two servers. The server's replies are at
      stratum 1, and go back to the servers' stratum + 1.
- [ ] With several gps_pps, the component's log lines ("State: ...") don't say which one they are about. The
      ntp client's lines do, by reference ID.
- [ ] Add the missing reference-clock options: a constant offset correction (for example the ISR's latency, see
      `capture_offset` below), a limit on a filtered sample's dispersion, and a pulse-width check. See the
      table of chrony's refclock options in components/gps_pps/README.md.
- [ ] Make the wander allowance (1 ppm) an option.
- [ ] After a leap second, the GPS is out of the selection until NMEA has renamed its seconds. With a leap
      source on the module (UBX-NAV-TIMELS) it could vote for the leap and move with it.

- [ ] Measure how big the ISR spikes are while the flash cache is off.
- [ ] Measure the ISR's constant latency (from the edge to `esp_timer_get_time()`, about 1-2 µs), and add a
      `capture_offset` to remove it.
- [ ] ESPHome's `gps` component doesn't parse ZDA / GNZDA.
      Modules that send ZDA without RMC need a separate sentence parser on the UART. The core takes any `NmeaTime`.
- [ ] Leap seconds: the current code relabels after 3 s and steps once. UBX-NAV-TIMEUTC could announce them,
      but only on u-blox modules.
- [ ] A regression window of 16 pulses (`PpsClock`'s `ntp::core::BasicRegression<16>`) gives about 0.1 ppm. A
      window of 64 would roughly halve the frequency noise. The size is a template parameter now.
- [ ] MCPWM/ETM capture behind a `capture:` option. It would also protect the PPS edge from flash writes. The
      GPIO interrupt can't be registered as IRAM-safe, because ESPHome installs the shared ISR service without
      the flag. So an edge during a flash write is stamped late. Then only the glitch test and gps_pps's outlier
      test keep it out. As the client's reference clock (`ntp_id`), only the client's trimmed mean does, and
      that trims nothing from a poll of fewer than 5 edges. See "Capture" in components/gps_pps/README.md and
      finding 3 in docs/dev/CONCURRENCY.md.
- [ ] Save the GPS node's frequency like ntp does, so that holdover after a reboot starts closer.

## ntp_server: left for later

It is host-tested and compile-tested, and it served the accuracy run's clients from an ESP32-P4 node.

- [ ] On the GPS node, use a chronyd as a client (`server <node> iburst minpoll 4 maxpoll 4 prefer`).
      `chronyc sources -v` should show the node as `^*`, stratum 1, with a jitter under 100 µs.
- [x] chronyd against the host server: `server_test.py` runs `chronyd -Q`, in CI and locally when chronyd is
      installed.
- [x] IPv6: `network: enable_ipv6`, a v6 transport in the ntp client, the MD5 refid for a v6 upstream, and v6
      tests (a host relay over ::1).
- [x] Leap warning from the ntp client: its servers' LI is passed on, on the last day of June or December only,
      and the client applies the leap itself.
- [ ] Leap warning from gps_pps: it is still 0. It needs a module that announces leap seconds
      (UBX-NAV-TIMELS).

## Upstream prep

- [x] Licence for ESPHome: the same split as ESPHome's (C++ GPLv3, Python MIT), so nothing needs relicensing.
- [x] `take_over_sntp` is removed. ntp is a time platform beside sntp like any other.
- [x] The address families follow `network:`. For testing, the `NTP_DISABLE_IPV4` / `NTP_DISABLE_IPV6` build
      flags leave one out.
- [x] clknetsim tests: `tests/clknetsim/run.py` runs chrony's simulation scenarios (see docs/dev/testing.md).
      The `clknetsim` job in tests.yml is filled in and part of `all`.
- [x] CI runs on every push to main and every pull request (tests.yml). It is green on the v0.1.0 release
      candidate.
- [x] CI has a lint job (tests/lint.py: ESPHome's clang-format, ruff, pylint and ci-custom), every compile test,
      the unit tests under ASan and TSan, and chronyd 4.8 built from a pinned tarball.
- [x] Lint clean: `tests/lint.py` passes every check.
- [ ] Publish the library on its own, then open the pull requests to ESPHome: ntp, ntp_server, gps_pps.

## Core follow-ups seen in the simulator

- [ ] Wi-Fi sources settle at max_poll in the simulator, because |offset| stays under 4x their large jitter.
      The design expected them near min_poll. Accuracy there is fine (p95 about 0.5-0.75 ms). Look at it again
      with real data from a device.
- [ ] The regression's skew is optimistic while the crystal's temperature swings. It reports about 0.02 ppm,
      while the actual error is up to about 0.1 ppm. The error bound is still safe thanks to the 1 ppm wander
      allowance.

## Seen on devices

- [ ] At VERBOSE, an update() full of publishes can block on the UART log. See the comment in
      GpsPpsTime::update().
- [ ] `max_distance` and `max_jitter` (3 s and 1 s) are not options yet.

## Seen under clknetsim

- [ ] The system clock follows the model with adjtime() once a second, so it lags by one second of the
      crystal's error (100 us at 100 ppm in every scenario). On Linux hosts adjtimex() could set the
      frequency, but a device has no such call.

## RFC follow-ups

None of these blocks the wording in docs/standards.md.

- [ ] Unsynchronized replies: send stratum 0 on the wire instead of 16, as is customary, and keep the refid at
      0.
- [x] Reply from the address the request was sent to (`udp_sendto_if_src` / `IP_PKTINFO`). This matters on a
      node with several interfaces and with IPv6 privacy addresses. The lwIP side has run on a device for IPv4
      unicast, in the accuracy run. Several interfaces and IPv6 are compile-tested only.
- [ ] KoD RATE from ntp_server: put the interval that the limiter wants in the poll field. Clients clamp it.
- [ ] KoD RATE against a real chronyd (`ratelimit ... kod`). Its limiter is random, so the host test needs a
      loop until one arrives. DENY/RSTR and leap warnings can't be had from `chronyd -x` at all, so they are
      unit-tested.
- [ ] A leap second in the simulator: a scenario whose servers leap, next to the unit tests.
- [x] KoD RATE and DENY/RSTR. RATE delays the next poll by 4 intervals, once, with no rate floor. DENY/RSTR is
      never a sample, and polling goes on. Both deliberately differ from RFC 5905 7.4's MUSTs (see
      docs/standards.md).
- [x] MINDISP: none.
- [ ] The lwIP side of the per-server sockets and `local_addresses`: two devices (ESP32-P4, lwIP) run with 3
      servers. Still to do: a run with the maximum of 8 servers beside ntp_server, against
      `CONFIG_LWIP_MAX_UDP_PCBS` (16 by default), and a check that each server gets a different source port.

## ntp_info: left for later

ntp_info is done: it shows the client's statistics as entities.

- [x] `platform: ntp_info` for sensor, text_sensor and binary_sensor, with the clock's tracking fields and
      per-server fields (see components/ntp_info/README.md).
- [x] On a device, the entities report on both ESP32-P4 boards. Still to do: compare them line by line with
      `chronyc tracking` on the server's chrony.
- [x] Sub-devices: each entity takes ESPHome's `device_id`, and there is no block-level one (see "Sub-devices"
      in components/ntp_info/README.md). ESPHome 2026.11's devices can't nest, because they have no parent, so
      each server's device hangs off the node.
- [ ] Per server: whether it was combined, and a "too variable" state. The core doesn't keep or test for
      them.
- [ ] The same for gps_pps as the client's reference clock, which is a source like a server: its state
      (selected / candidate / falseticker / unusable), offset and error as entities. Today only the `source`
      and `reference_id` texts and the client's log show it. `NTPClient::refclock_state_str()` has the state.

## v0.1.1+

These are known, and none is wrong enough to hold v0.1.0.

- [ ] Size memory by the config. Each source slot holds 64 samples, about 6.7 KB of heap, whatever its
      `max_samples` says. ntp_server's rate-limit table always has 64 entries, whatever `max_clients` says.
      Both need arrays sized by the code generator.
- [ ] Student's t table: it has 126 entries, where SPEC 8.2 needs ν ≤ 62. It is built in the main loop at the
      first fit, with 126 bisections using soft-float trig. That stalls the loop for an estimated 100 ms, once;
      this has not been measured. It is deferred for three reasons. A table built at compile time needs
      constexpr trig, which C++17 lacks. SPEC 8 forbids a table typed in by hand. And cutting it to 62 entries
      halves the stall but changes the asymptote that a unit test checks. Options: a constexpr trig
      implementation, or Hill's approximation of the quantile.
- [ ] ntp_server's rate limit: a newcomer evicts the client seen longest ago and gets a full burst. So a flood
      of spoofed addresses weakens the limit, though never the service (see "Max clients" in
      components/ntp_server/README.md). Hashed buckets with decay would hold the limit.
- [ ] ntp_server's IPv6 rate key: clients are keyed by their /64. On a SLAAC LAN every host then shares one
      bucket (0.5 requests/s, burst 8), which is a real cost for a LAN stratum-1 node. Use a /128 key or a
      configurable prefix, and add an option to turn the limiter off.
- [ ] Names on a LAN with only ULAs. A ULA counts as routable for `prefer_ipv6`, on purpose (see "Names" in
      components/ntp/README.md). A LAN with only ULAs (Thread border routers advertise fd00::/8) asks for
      AAAA first even with no IPv6 route out. It recovers only after 8 unanswered polls, and one replacement
      per random 0-3600 s. Count only 2000::/3 as routable, or resolve both families and order them by RFC
      6724.
- [ ] `Transport::local_port()` is never called, and the lwIP version takes the core lock. Remove it.
- [ ] Stamp NMEA when its bytes arrive at the UART, and pair it with the edge its time expects. That is the
      real fix. Today a time that is parsed late is LATE and names nothing.
- [ ] `local_stratum` before the clock is set: it is served at once with LI 0, even when the system clock is
      still at 1970 after a boot without an RTC (see components/ntp_server/README.md). Serve it only once the
      clock is past the build time or has been set by the client, gps_pps or an RTC. Or send LI 3 until then.
- [ ] Warn when another time platform also writes the system clock, such as `sntp` or `homeassistant` beside
      ntp without `set_system_time: false`. See "The system clock and other time platforms" in
      components/ntp/README.md.
- [ ] A sample age limit per source. Today the window keeps its oldest sample until it is full or trimmed.
- [ ] Hardware receive stamps. The P4's EMAC has PTP timestamping.
- [ ] NTS (RFC 8915).

# Standards

Part of the [esphome-ntp README](../README.md) documentation.

## Standards: what is met, and what isn't

### RFC 5905 (NTPv4)

Only client and server modes (3 and 4) are implemented. Within that scope, the on-wire protocol follows the RFC:

- header and timestamp formats, with eras;
- the origin timestamp as a nonce, the duplicate and sanity checks (packet tests 1-7);
- Kiss-o'-Death, handled as chrony handles it (see below);
- the reach register;
- poll intervals never under MINPOLL (16 s), except for iburst and a (re)start (see below);
- back-off from an unreachable server;
- leap seconds: the leap indicator is honoured and passed on;
- loop detection by reference ID;
- a server whose stratum, reference ID, reference time, root delay and root dispersion are the RFC's
  quantities.

Every MUST in that scope is met except two, on purpose: Kiss-o'-Death DENY/RSTR and RATE (see below).

It is not a complete RFC 5905 implementation, and calling it "RFC 5905 compliant" without stating the scope
would be wrong:

- There are no symmetric modes (1, 2), no broadcast mode (5), no manycast and no control messages (6, 7).
  Such packets are dropped.
- A packet with anything after the 48-byte header is dropped.
- Filtering, selection, combining and the clock discipline were designed for this library. They are not the
  RFC's reference algorithms. There is no clock filter, only a delay spike test and an optional median
  filter. Each source gets a weighted regression, the selection is an interval intersection that needs a
  majority, there is no cluster algorithm, and the clock is a model that is slewed. See `docs/dev/cleanroom/SPEC.md`.
- `ntp_server` is a stateless SNTP-style server (RFC 5905 section 14).

### Known deviations from RFC 5905

- **KoD DENY/RSTR (7.4) works as in chrony, not as the RFC's MUST.** The RFC says to demobilize the
  association and stop sending to the server. chrony 4.8 has no special handling for DENY/RSTR. It treats
  such a reply like one from an unsynchronised server: it is never a sample, it sets no reach bit, and polling
  goes on. So the server is used again as soon as it answers with the time. This library does the same: no
  sample, no reach bit, and the next poll as scheduled.
- **KoD RATE (7.4) works as in chrony, not as the RFC's MUST.** The RFC says to reduce the polling rate at
  once, and further on every RATE. chrony 4.8 only pushes the next poll back by 4 poll intervals, once. It
  ends a burst in progress without waiting for more good samples, and keeps no rate floor. Its minpoll and
  poll stay as they were, apart from the small step that any reply which is not a sample gives. This library
  does the same. The poll after a RATE comes 4 intervals later than usual. In a burst it comes 4 intervals after
  the burst's 2 s. A burst ends with its next good sample,
  and nothing persists.
- An unsynchronized reply says stratum 16 with LI 3. Stratum 0 is customary on the wire.
- Packet test 7 only checks the root distance (under 16 s, MAXDISP). The RFC's second half of the test, a
  reference timestamp later than the transmit timestamp, is not checked. chrony doesn't check it either.
- The loop test is not `fit()`'s (SPEC 2.3). A server gives no samples if its reference ID is one of our
  addresses, or if it is this device itself (our stratum, reference ID, root delay and reference timestamp). A
  server that only follows the same upstream as we do is used. That is `fit()`'s second condition: its
  reference ID equals ours. The test only runs while an `ntp_server` serves the client's clock.
- A leap warning needs a majority of the agreeing servers, and is only acted on during the last day of June
  or December, as in chrony. `ntp_server` serving gps_pps always sends LI 0, because NMEA has no leap warning.
  At the leap itself, gps_pps is unsynced for about 4 s. See "States" in
  [gps_pps](../components/gps_pps/README.md#how-it-works).

### Other RFCs

- **RFC 9109 (port randomization) is met** for the client. Each server gets a separate random source port,
  which is never shared. The server stays on port 123. This is tested on the host. On ESP-IDF (lwIP) it runs
  with 3 servers, but nobody has yet checked on a device that the ports differ per server.
- **RFC 8633 (best current practice): the implementer's points are met.** KoD is respected, no time before the
  build date is accepted, no offset is taken blindly after start-up, modes 6 and 7 are not answered, and there
  is no amplification. The operator's points are up to you: use four or more servers, use servers you are
  allowed to use, and don't mix servers that smear leap seconds with ones that don't.
- **IPv6 reference IDs** follow RFC 5905 7.3: the first four octets of the MD5 of the address.

It is tested against chrony 4.8, both as a server and as a client of `ntp_server`.

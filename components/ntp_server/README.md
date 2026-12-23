# ntp_server: an NTP server

Part of the [esphome-ntp README](../../README.md) documentation.

The `ntp_server` component answers NTP requests on UDP port 123 (RFC 5905 server mode). It serves the time of
a [gps_pps](../gps_pps/README.md) clock, of the [ntp](../ntp/README.md) client, or of the local system clock.
It keeps no state per client apart from a rate limit. On ESP32 it answers from lwIP's thread with time stamps
taken there, so a busy main loop doesn't affect the time it serves.

It needs the [network](https://esphome.io/components/network/) component and at least one source. It loads
`ntp` for the core by itself. It runs on ESP32 (ESP-IDF) and on the host.

```yaml
# Example configuration entry
external_components:
  - source: github://Gunni/esphome-ntp@v0.1.0
    components: [ntp, ntp_server]

time:
  - platform: ntp
    id: ntp_time
    servers:
      - ntp.example.com

ntp_server:
  ntp_id: ntp_time
```

## Configuration variables

Give at least one of `gps_pps_id`, `ntp_id` and `local_stratum`. With more than one, the server serves the
first one that is synchronized, in that order. See [Sources](#sources).

- **gps_pps_id** (*Optional*, [ID](https://esphome.io/guides/configuration-types/#id)): A
  [gps_pps](../gps_pps/README.md) clock. It is the first choice while it is synced, and is served at stratum 1
  with its `refid`, and its `capture_precision` as the precision. It can't be a gps_pps that is a reference
  clock of the ntp client (one with `ntp_id`). In that case serve the client instead, or the config is
  rejected.
- **ntp_id** (*Optional*, [ID](https://esphome.io/guides/configuration-types/#id)): The
  [ntp](../ntp/README.md) client. It is the next choice while it is synchronized, and is served at its stratum
  + 1 with the reference ID of its server. While the client follows a reference clock, that is stratum 1 and
  the clock's `refid`.
- **local_stratum** (*Optional*, int): Serve the system clock at this stratum, from 1 to 15, with the reference
  ID `LOCL`, when nothing above is synchronized. It is served only once something has set the clock.
  See [The local clock](#the-local-clock).
- **port** (*Optional*, int): The UDP port. Defaults to `123`.
- **answer_when_unsynchronized** (*Optional*, boolean): While no source is synchronized, answer anyway, with
  leap indicator 3 and stratum 16, so the time is only a hint. With `false` the server doesn't answer until a
  source is synchronized. Defaults to `true`.
- **rate_limit** (*Optional*): A token bucket per client. See [Rate limit](#how-it-works).
  - **interval** (*Optional*, [Time](https://esphome.io/guides/configuration-types/#time)): One token per this
    interval. Defaults to `2s`.
  - **burst** (*Optional*, int): The most tokens a client can save up, from 1 to 64. Defaults to `8`.
- **max_clients** (*Optional*, int): How many clients the rate limit tracks at once, from 1 to 64. Defaults to
  `32`.
- **id** (*Optional*, [ID](https://esphome.io/guides/configuration-types/#id)): The ID of the server.

If both the ntp client and a gps_pps that is not its reference clock are sources, set
`set_system_time: false` on one of them, so that only one of them steers the system clock. Leaving it on for
both is a config error.

## Sensor

```yaml
sensor:
  - platform: ntp_server
    requests:
      name: NTP requests
    clients:
      name: NTP clients
    stratum:
      name: NTP stratum served
```

The sensors are published every 10 s.

- **ntp_server_id** (*Optional*, [ID](https://esphome.io/guides/configuration-types/#id)): The server.
- **requests** (*Optional*): Requests per second, averaged over the time since the previous publish (about 10 s).
  It has no value until the second publish. All options from [Sensor](https://esphome.io/components/sensor/).
- **clients** (*Optional*): Clients seen in the last 64 s. All options from
  [Sensor](https://esphome.io/components/sensor/).
- **stratum** (*Optional*): The stratum it serves. 16 means unsynchronized. All options from
  [Sensor](https://esphome.io/components/sensor/).

## Sources

ntp_server serves the first of its sources that is synchronized, in this order:

1. the gps_pps clock, while it is synced;
2. the ntp client, while it is synchronized or in holdover;
3. the local clock.

When none of them is available, it answers with LI 3 and stratum 16, or not at all with
`answer_when_unsynchronized: false`.

```yaml
ntp_server:
  gps_pps_id: gps_clock      # 1st: stratum 1, the gps_pps's refid and capture_precision
  ntp_id: ntp_time           # 2nd: the client's stratum + 1, the refid of its server
  local_stratum: 10          # 3rd: the system clock at stratum 10, refid LOCL, once the clock is set (see below)
```

With both `gps_pps_id` and `ntp_id`, the order is fixed. The GPS is served whenever it is synced, whatever the
client's servers say about it. If you want the servers to check the GPS, as chrony does, make the gps_pps a
reference clock of the client and give ntp_server only `ntp_id`. See
[gps_pps](../gps_pps/README.md#as-a-reference-clock-of-the-ntp-client-ntp_id). ntp_server then serves whatever
the client's selection follows. While that is the GPS, it serves stratum 1 with the clock's `refid`. While the
GPS is unusable or a falseticker, it serves the servers' stratum + 1.

### The local clock

`local_stratum` serves the system clock as it runs, with nothing behind it. Root delay and root dispersion
are both 0, because nothing here measures how far a free-running clock is from UTC. The 0 is not a claim of
accuracy. Give it a high stratum, such as 10 in the example. Clients should treat such a server as a last
resort: something to follow when nothing better answers, not something to weigh against real servers.

The local clock is served only once something has set the system clock, which here means it reads at or after the
firmware's build time, the same floor the ntp client and gps_pps use. After a boot without an RTC the clock says
1970 until the ntp client syncs, gps_pps locks or something else sets it. Until then the server answers as
unsynchronized (LI 3, stratum 16), or stays silent, as `answer_when_unsynchronized` says. Clients never get a
1970 clock as a synchronized one.

## How it works

- **Time stamps.** On ESP-IDF, the lwIP receive callback runs in the tcpip thread and does all of the work
  there. It stamps t2 (`esp_timer`) first, builds the reply, allocates the pbuf, stamps t3, and sends. t3 - t2
  is a few µs, and the main loop is never involved. On the host, the main loop polls the socket. t2 is the
  kernel's receive stamp, so loop latency only makes t3 - t2 longer (about 10 ms in the host test), and clients
  subtract that.
- **The reply.** Only client mode (3), version 1 to 4 and exactly 48 bytes get an answer. Symmetric, control
  (ntpq/ntpdc) and private modes are dropped, so the server keeps no state and can't be used to amplify
  traffic. The reply has:
  - mode 4 and the request's version and poll, with origin set to the request's transmit time;
  - receive and transmit times from the chosen `PreciseClock`, with the reference time set to its last update
    (for GPS, the last PPS edge);
  - the leap indicator. It is 0 for GPS, because NMEA carries no warning. For an ntp source it is its servers'
    warning, sent on the last day of June or December only and dropped once the leap has been applied;
  - root delay and root dispersion as RFC 5905 defines them: the totals to the primary source.
    - GPS: root delay 0, and root dispersion is the clock's error bound. The bound grows in holdover, so
      clients weigh the server less.
    - The local clock: both are 0, because it has no error bound (see `local_stratum` above).
    - An ntp source (RFC 5905 11.2.3, `clock_update`), from the best sample of its statistics. Root delay is
      its server's root delay plus the delay to that server. Root dispersion is its server's root dispersion +
      the sample's dispersion + skew × its age at the newest sample + the offset's standard error, then
      + (the clock's skew + residual frequency + 1 ppm) × the newest sample's age. There is no fixed 15 ppm.
      Unlike the RFC's `clock_update`, there is no |last offset| term, which after a step would advertise the
      whole step until the next update. There is also no minimum per relay hop (the RFC's MINDISP, 5 ms).

  The main loop publishes the choice of clock and the header values once a second through a seqlock. The
  receive context reads them without a lock.
- **Source address.** A reply goes out from the address the request was sent to, as chrony's replies do. On
  lwIP that uses `udp_sendto_if_src` from the request's destination on its interface. On the host it uses
  `IP_PKTINFO` / `IPV6_RECVPKTINFO`. So on a node with several addresses (IPv6, or several interfaces) a client
  gets its answer from the address it asked. A request to a multicast or broadcast address is answered from
  the address the stack chooses. The lwIP side has run on a device for IPv4 unicast, in the
  [accuracy run](../../docs/accuracy.md#on-hardware-2026-12-05-to-12-07). Nodes with several interfaces and
  IPv6 are compile-tested only.
- **Rate limit.** Each client has a token bucket that gets one token per `interval` and saves up to `burst`
  tokens. A request over the limit is answered normally with probability 1/4. Without that, a host that sends
  requests with the address of a client would keep its bucket empty, and the client would never get the time. Of
  the other requests over the limit, one per interval gets a KoD RATE (stratum 0, LI 3) and the rest are dropped. An iburst plus one poll every 16 s never hits the limit.
- **Max clients.** The rate-limit table has `max_clients` slots. When it is full, a new client takes the slot
  of the client seen longest ago, as chrony's client log does, so no client is ever locked out. The evicted
  client only loses its rate-limit state. With more active clients than slots, or a flood of spoofed
  addresses, rate limiting gets weaker, but service never does. The `clients` entity counts the clients seen
  in the last 64 s. IPv6 clients are keyed by their /64. The table is always built for 64 clients, about
  3.8 KB of RAM. `max_clients` limits how many of its slots are used, not its size.
- **OTA.** With `ota:`, the server stops replying when an OTA starts. It uses ESPHome's OTA state listener, so
  there is nothing to configure. The transport drops requests before the responder sees them, so they are not
  counted. Clients see an unreachable server rather than replies stamped while the flash is being written.
  After an error or an abort the server answers again. After a completed OTA it stays silent until the reboot.
  Without `ota:` none of this is built.
- **Flash writes (ESP32).** A request stamped within 5 ms after a flash write or erase ended is not answered,
  because it may have waited for the flash and its receive stamp may be late. It is counted as dropped, and it
  costs its client no rate-limit token. See "Flash writes" in
  [Design in brief](../../docs/dev/design.md#design-in-brief). It also covers `CONFIG_SPI_FLASH_AUTO_SUSPEND`,
  with which this check isn't built.

For IPv6, see [IPv6](../ntp/README.md#ipv6). Clients over IPv6 are rate-limited by their /64.

## What the log says

The tag is `ntp_server`. At INFO it logs `Serving gps_pps (stratum 1)`, `Serving ntp (stratum N)`,
`Serving local (stratum N)` or `Serving unsynchronized (stratum 16)` whenever the source it serves changes. It
logs the error `Could not bind UDP port N` when the port is taken. Every 10 s it logs the counters at DEBUG:

    [D][ntp_server]: NTP packets received 120, NTP packets dropped 0, Client log records dropped 0, NTP replies 118, KoD replies 2, Active clients 3, Stratum 2

## See Also

- [ntp](../ntp/README.md): the client it serves
- [gps_pps](../gps_pps/README.md): a GPS + PPS clock to serve at stratum 1
- [RFC 5905](https://www.rfc-editor.org/rfc/rfc5905) and [Standards](../../docs/standards.md)
- How it is tested on the host: [Testing](../../docs/dev/testing.md#ntp_server-host-tests)

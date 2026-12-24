# ntp: the NTP time platform

Part of the [esphome-ntp README](../../README.md) documentation.

The `ntp` [time platform](https://esphome.io/components/time/) gets the time from one or more NTP servers and
works the way chrony does. It filters each server's samples, selects the servers that agree and throws out the
one that is wrong. It steers its clock smoothly in both time and frequency, and keeps the system clock
(`time()`, `gettimeofday()`) in step with it. It can also follow a GPS + PPS module as a reference clock
([gps_pps](../gps_pps/README.md)). [ntp_info](../ntp_info/README.md) shows its state and statistics as
entities, and [ntp_server](../ntp_server/README.md) serves its time to the network.

It needs:

- the [network](https://esphome.io/components/network/) component, on Wi-Fi or Ethernet. It loads ESPHome's
  `md5` component by itself, for the reference ID of an IPv6 server.
- ESPHome 2026.12 or later. Everything here is built and tested with 2026.12.1, which `tests/requirements.txt`
  pins. The check runs when the schema is validated: an older release stops with the ESPHome message `This component
  requires at least ESPHome version 2026.12.0`, after the `INFO ESPHome <version>` line that names the installed one.
  A release too old to import a component may fail earlier with a different error. Newer ones usually work.
- an ESP32 with the ESP-IDF framework (ESP-IDF 6.1, ESPHome 2026.12's default, is tested), or the host platform. The host platform uses
  POSIX sockets and is built and tested on Linux only. Arduino and other platforms are not supported.
- `CONFIG_LWIP_TCPIP_CORE_LOCKING`, which ESPHome turns on by default.

```yaml
# Example configuration entry
external_components:
  - source: github://Gunni/esphome-ntp@v0.1.0
    components: [ntp]

time:
  - platform: ntp
    servers:
      - 0.pool.ntp.org
      - 1.pool.ntp.org
      - 2.pool.ntp.org
```

## Configuration variables

- **servers** (*Optional*, list): The NTP servers, up to 8. With `dhcp_max_servers` the total is also at most
  8. Each entry is a hostname, an IPv4 or IPv6 address, or a mapping with the options below. mDNS `.local`
  names work through lwIP.
  - **address** (**Required**, string): The hostname or IP address. An IPv6 address needs
    `enable_ipv6: true` in the [network](https://esphome.io/components/network/) component. Zones such as
    `%eth0` are not supported. See [IPv6](#ipv6).
  - **port** (*Optional*, int): The server's UDP port. Defaults to `123`.
  - **prefer** (*Optional*, boolean): Follow this server rather than one without `prefer`, as long as it
    agrees with the others. This is chrony's `prefer`. Defaults to `false`.
  - **min_poll** (*Optional*, int): The shortest time between requests to this server, as a power of 2 in
    seconds, from 4 (16 s, the protocol's minimum) to 10. Defaults to the platform's `min_poll`. Names under
    `pool.ntp.org` need at least `6` (64 s), or the config is rejected.
  - **max_poll** (*Optional*, int): The longest time between requests to this server, from 4 to 12. It must
    be at least the server's `min_poll`. Defaults to the platform's `max_poll`.
  - **iburst** (*Optional*, boolean): Send a quick burst of requests at the start, so the server is usable
    within seconds. This is chrony's `iburst`. Defaults to `true`.
  - **poll_target** (*Optional*, int): How many samples the server's statistics should hold before its poll
    interval may grow. This is chrony's `polltarget`. 1 or more. Defaults to `8`.
  - **filter** (*Optional*, int): Reduce the samples of this many polls to one sample, their median, before
    they are used. This is chrony's `filter`. 0 to 16. Defaults to `0` (off).
  - **min_samples** (*Optional*, int): The fewest samples the statistics keep when they drop old samples that
    no longer fit. This is chrony's `minsamples`. A value from 1 to the statistics' size is used. Defaults to
    `6`.
  - **max_samples** (*Optional*, int): The most samples the statistics keep, up to 64. This is chrony's
    `maxsamples`. `0` means 64. Defaults to `0`.
- **dhcp** (*Optional*, boolean): Also use the NTP servers that the DHCP server offers (option 42). This works
  on ESP32 on Ethernet with IPv4 only. With `wifi:` it is a config error (see
  [`dhcp: true` is Ethernet only](#dhcp-true-is-ethernet-only)). Defaults to `false`. Give at least one
  server, set this to `true`, or give the client a [gps_pps](../gps_pps/README.md) reference clock.
- **dhcp_max_servers** (*Optional*, int): How many of the servers that DHCP offers to use, 1 to 4. Defaults to
  `2`.
- **min_poll** (*Optional*, int): The shortest time between requests, as a power of 2 in seconds, from 4
  (16 s) to 10. Defaults to `6` (64 s), as in chrony.
- **max_poll** (*Optional*, int): The longest time between requests, from 4 to 12. It must be at least
  `min_poll`. Defaults to `10` (1024 s), as in chrony.
- **min_sources** (*Optional*, int): How many sources must agree before the time is used. This is chrony's
  `minsources`. 1 to 8, and no more than the client can have: its servers, `dhcp_max_servers`, and the
  reference clocks that are not `noselect`. Defaults to `1`.
- **make_step** (*Optional*): When the clock may jump instead of being slowed down or sped up. This is chrony's
  `makestep`.
  - **threshold** (*Optional*, [Time](https://esphome.io/guides/configuration-types/#time)): Jump when the
    error is larger than this. Defaults to `1s`.
  - **limit** (*Optional*, int): Only jump in the first this many updates. `-1` means always. Defaults to
    `3`.
- **max_step** (*Optional*, [Time](https://esphome.io/guides/configuration-types/#time)): From the second
  update on, ignore a correction larger than this. The clock runs on and the log says so. The third such
  correction starts the discipline over as after a restart, and the update after it is taken. This is
  chrony's `maxchange`. Defaults to `0s` (off).
- **max_slew_rate** (*Optional*, float): The fastest the clock may be sped up or slowed down, in ppm, from 1 to
  100000. Defaults to `83333.333ppm` (1/12, chrony's `maxslewrate`).
- **max_frequency** (*Optional*, float): The largest crystal error that is corrected, in ppm, from 1 to 2000.
  Defaults to `500ppm`.
- **holdover** (*Optional*, [Time](https://esphome.io/guides/configuration-types/#time)): How long the time
  stays valid after all sources are gone. More than 0 and at most 49 days. Defaults to `1h`.
- **max_error** (*Optional*, [Time](https://esphome.io/guides/configuration-types/#time)): In holdover, the
  time stops being valid when its estimated error grows past this, even before `holdover` runs out. It does
  not apply while the clock is synchronized. More than 0. Defaults to `100ms`.
- **save_frequency** (*Optional*, boolean): Remember the crystal's error across reboots. It is saved in
  preferences after 1 h synchronized, at most every 6 hours, and only when it changed by 0.5 ppm or more.
  Defaults to `true`.
- **set_system_time** (*Optional*, boolean): Keep the system clock (`time()`, `gettimeofday()`) in step with
  this clock. Defaults to `true`, and to `false` on the host platform.
- **prefer_ipv6** (*Optional*, boolean): Look names up as IPv6 first while the device has an IPv6 address
  that is not link-local. See [IPv6](#ipv6). Defaults to `true`.
- **enabled** (*Optional*, boolean, [templatable](https://esphome.io/automations/templates/)): Read once at
  boot. When it is false, the platform does nothing: it sends no requests and leaves the system clock alone.
  Defaults to `true`. For example `!lambda return !id(safe_mode_switch).state;`.
- **update_interval** (*Optional*, [Time](https://esphome.io/guides/configuration-types/#time)): How often the
  status line (`chronyc tracking`) is logged at DEBUG. Defaults to `15min`. It does not change how often the
  servers are polled.
- **on_sync_lost** (*Optional*, [Automation](https://esphome.io/automations/)): See
  [`on_sync_lost`](#on_sync_lost-trigger).
- **on_step** (*Optional*, [Automation](https://esphome.io/automations/)): See [`on_step`](#on_step-trigger).
- **id** (*Optional*, [ID](https://esphome.io/guides/configuration-types/#id)): The ID of this platform. The
  actions, ntp_info, ntp_server, gps_pps and lambdas use it.
- All other options of the base [time component](https://esphome.io/components/time/), such as `timezone`,
  `on_time` and `on_time_sync`.

## Sensors

The client itself has no entities. [ntp_info](../ntp_info/README.md) provides its state, source and
statistics as `sensor:`, `text_sensor:` and `binary_sensor:` platforms, the same way `wifi_info` does:

```yaml
external_components:
  - source: github://Gunni/esphome-ntp@v0.1.0
    components: [ntp, ntp_info]

sensor:
  - platform: ntp_info
    last_offset:
      name: NTP offset
    estimated_error:
      name: NTP estimated error
text_sensor:
  - platform: ntp_info
    state:
      name: NTP state
binary_sensor:
  - platform: ntp_info
    synchronized:
      name: NTP synchronized
```

## `ntp.pause` / `ntp.resume` Action

`ntp.pause` stops all requests. The client's clock runs on at the frequency it has learned, and the system
clock is left alone while it is paused. `ntp.resume` starts the requests again. ntp_info's `paused` binary
sensor shows the current mode. Both actions take the client's ID, or nothing when there is only one client.

```yaml
button:
  - platform: template
    name: Pause NTP
    on_press:
      - ntp.pause: ntp_time
  - platform: template
    name: Resume NTP
    on_press:
      - ntp.resume:
          id: ntp_time
```

## `on_sync_lost` Trigger

Runs when the time stops being valid. That happens when `holdover` or `max_error` runs out and no source is
left.

## `on_step` Trigger

Runs when the clock jumps. That is a correction above `make_step`'s threshold, or a leap second. The size of
the jump in microseconds is available as `step_us` (`int64_t`).

```yaml
time:
  - platform: ntp
    servers: [ntp.example.com]
    on_step:
      - logger.log:
          format: "Clock stepped by %lld us"
          args: [step_us]
```

## `on_time_sync` Trigger

This is the base time platform's trigger. Here it fires when the client becomes synchronized and after every
step, but never on a slew. It fires after the system clock has been set, so an automation that reads `time()`
sees the new time.

The client becomes synchronized at the first update after boot, and at the first update after it was
unsynced because `holdover` or `max_error` ran out. Coming back from holdover is not a new sync, because the
client was synchronized all along. A step at the first sync fires the trigger once.

ESPHome's `sntp` fires this trigger after every SNTP reply it applies, and `homeassistant` fires it after every
time Home Assistant sends. Both do so every `update_interval`, whether the time changed or not. If you want an
automation to run periodically with ntp, use an `interval:` instead, as `examples/rtc-pcf8563.yaml` does.

All three triggers run from the component's `loop()`, after the update that caused them is done and the system
clock follows it. Their actions see the new state and may call the actions above.

## Examples

[examples/](../../examples/) has four configs. Each is a complete device that passes `esphome config`. The
Wi-Fi ones need a `secrets.yaml` next to them with `wifi_ssid` and `wifi_password`. They take the components
from this checkout with `path: ../components`. To use GitHub instead, write
`source: github://Gunni/esphome-ntp@v0.1.0`.

| file | what |
| --- | --- |
| [ntp-client.yaml](../../examples/ntp-client.yaml) | an ESP32 on Wi-Fi with the `ntp` time platform and a few status entities |
| [ntp-server.yaml](../../examples/ntp-server.yaml) | an Ethernet ESP32 that serves the time of its ntp client with `ntp_server` |
| [gps-pps.yaml](../../examples/gps-pps.yaml) | a GPS + PPS stratum-1 node: `gps_pps` and `ntp_server` on Ethernet |
| [rtc-pcf8563.yaml](../../examples/rtc-pcf8563.yaml) | a PCF8563 RTC beside `ntp`: the RTC sets the clock at boot, and ntp writes the time back every 11 min while it is synced |

A fuller client, with the options that people often change:

```yaml
network:
  enable_ipv6: true             # for the IPv6 server below

time:
  - platform: ntp
    id: ntp_time
    timezone: UTC
    servers:
      - address: ntp.local      # hostname (mDNS .local works through lwIP), IPv4 or IPv6 literal
        prefer: true
      - address: 2.pool.ntp.org
        min_poll: 6             # names under pool.ntp.org need min_poll >= 6 (64 s)
      - 192.0.2.1
      - 2001:db8::123           # IPv6 needs `network: enable_ipv6: true`
    min_sources: 2
    make_step:
      threshold: 1s
      limit: 3
    holdover: 1h
```

## How it works

### The system clock and other time platforms

- ntp sets the system clock once a second from its first sync on, unless it is paused. It slews errors up to
  128 ms with `adjtime` (at a rate of 1/64) and steps bigger ones with `settimeofday`. Before the first sync it
  leaves the system clock alone.
- ESP-IDF can't set the system clock's frequency. Between two corrections the system clock runs at the
  crystal's own rate, so it drifts by up to one second of the crystal's error, for example 27 µs at 27 ppm.
  `gettimeofday()` shows this as a sawtooth. The precise API below and `ntp_server` with `ntp_id` read the clock
  model, which doesn't have it. See [Accuracy](../../docs/accuracy.md).
- Without servers, ntp keeps the clock running at the last frequency it learned. It does this even after
  `holdover` has run out and the state is unsynced, as chronyd does.
- ntp behaves like any other ESPHome time platform. It does not stop, start or watch the others. If `sntp`,
  `homeassistant` or `gps` is in the same config, each of them sets the system clock too, so they cover for
  each other until ntp syncs. Once ntp is synced, its next second undoes whatever another platform set: a slew
  below 128 ms, a step above. That also happens when ntp has lost its servers and is unsynced, because it keeps
  steering the clock at its last frequency. So another platform can't take the clock over. Don't combine ntp
  with `sntp` or `homeassistant` time, or set `set_system_time: false` here.
- `time()`, `now()` and this platform's `timestamp_now()` read the client's clock model.
- Other components can use the precise API on `id(ntp_time)`: `now_utc_us()`, `raw_to_utc_us()`,
  `utc_to_raw_us()`, `estimated_error_us()` and `step_generation()`. Raw time is `esp_timer_get_time()`. For
  lock-free use from other tasks there is `precise_clock()`.

### DHCP servers

`dhcp: true` changes lwIP's DHCP and SNTP state. Nothing else in this library does that.

- It asks lwIP to keep the NTP servers that DHCP offers (option 42) in lwIP's SNTP server table. lwIP has only
  one such table. If `sntp` is also configured, the DHCP servers replace sntp's servers there, and a config
  warning says so.
- At boot it renews every DHCP lease that is already bound, once. lwIP drops option 42 from a lease taken before
  the request, and the renewal brings the servers.

With `dhcp` off, neither happens. The DHCP servers are added and removed as sources when the table changes.
Configured servers are never removed.

#### `dhcp: true` is Ethernet only

With `wifi:` in the config, `dhcp: true` is a config error. ESPHome's wifi calls `sntp_servermode_dhcp(false)`
every time the station connects. This is `disable_dhcp_sntp()`, its guard against lwIP starting an SNTP
client ([esphome/issues#2299](https://github.com/esphome/issues/issues/2299)). After the first reconnect, lwIP
ignores option 42, so the servers that DHCP offers are frozen or lost. Turning it back on from here would race
wifi and fight its guard, so we don't. The fix belongs in ESPHome: the guard should keep lwIP's SNTP client from
starting instead of turning option 42 off for every component.

## What the log says

The client logs to ESPHome's logger with the tag `ntp`. It logs what it does at INFO and what is wrong at
WARNING, once each time something changes:

    [I][ntp]: Saved frequency -12.345 +/- 0.123 ppm read
    [I][ntp]: Selected source 192.0.2.1 (ha.local)
    [W][ntp]: System clock wrong by 415.123456 seconds
    [W][ntp]: System clock was stepped by 415.123456 seconds
    [W][ntp]: Detected falseticker 10.0.0.2
    [W][ntp]: Can't synchronise: no majority (only 1 of 2 sources agree)

- A source is named by its address, followed by its configured name if it has one: `192.0.2.1 (ha.local)`. A
  reference clock is named by its reference ID, such as `PPS0`.
- `Selected source` means the client now follows another source.
- `Detected falseticker` is logged once until another source is selected. So are
  `Root distance of ... exceeds the limit of 3.000 seconds` and `Jitter of ... exceeds the limit of 1.000
  seconds`, which appear after that source started 4 bad selections in a row.
- `Can't synchronise: ...` means the source being followed was lost. The reason is one of `no majority (...)`,
  `no selectable sources (N unreachable sources)`, `not enough selectable sources` (see `min_sources`) and
  `no required source in selectable sources`. The message also appears once before the first selection, when
  a source's reach register is full and nothing could be selected. Waiting for samples logs nothing.
- `System clock wrong by` is logged for an update over 1 s, and `System clock was stepped by` for a step. The
  value is positive when the clock was behind and moved forward.
- `Adjustment of ... exceeds the allowed maximum of ... seconds (ignored)` comes from `max_step`. On the third
  one the log says `Too many corrections over max_step: starting over as after a restart; the next update is
  taken`.
- State changes are logged as `unsynced -> syncing`, `syncing -> synced`, `synced -> holdover` and so on. The
  actions log `Paused` and `Resumed`.
- Other messages: `Received KoD RATE from ...`, `Received KoD DENY/RSTR from ...: not used until it answers
  with the time`, `Can't resolve ...; trying again later`, `Source A (name) replaced with B` (a name now
  resolves to another address), `DHCP server ... added` / `gone`, `System clock status set to insert leap
  second`, `System clock was stepped for leap second`, and `Refusing the servers' time: ... s before this
  firmware's build date (RFC 8633)`.
- On ESP32, `Server slot N: request not sent: ...` is a warning that a request couldn't go out. The cause is
  no free `udp_pcb` (raise `CONFIG_LWIP_MAX_UDP_PCBS`), no source port that could be bound, no packet buffer,
  or an error from lwIP's send. The poll still counts, so the source's reach register shows the loss. The
  warning is logged at most once a minute. The first one is logged at once, and later ones are counted into
  the next line (`N sends failed since the last such line`).
- `Server slot N: no random source port could be bound in 8 tries; using lwIP's port P (not random, RFC 9109)`
  is a warning that the socket got a port that lwIP picked, which is not random.

At DEBUG, the client logs `chronyc sources` and `chronyc selectdata` as tables whenever a source's state
changes or it follows another source. They show why each source is or isn't followed:

    [D][ntp]: MS Name/IP address         Stratum Poll Reach LastRx Last sample
    [D][ntp]: ^* 192.0.2.1 (ha.local)          2   6   377    23    +12us[  +15us] +/- 1234us
    [D][ntp]: ^+ 10.0.0.2                      2   6   377    41   -310us[ -305us] +/- 2410us
    [D][ntp]: ^? 10.0.0.9                      0   6     0     -     +0ns[   +0ns] +/-    0ns
    [D][ntp]: S Name/IP Address        Auth COpts EOpts Last Score     Interval  Leap
    [D][ntp]: * 192.0.2.1 (ha.local)      N ----- -----   23   1.0 -1222us +1246us  N
    [D][ntp]: + 10.0.0.2                  N ----- -----   41   0.6 -2715us +2105us  N
    [D][ntp]: M 10.0.0.9                  N ----- -----    -   1.0    +0ns    +0ns  ?

The `chronyc sources` table has these columns:

- The state: `*` followed, `+` combined, `-` not combined, `x` falseticker, `~` too variable, `?` unusable.
  A reference clock's line starts with `#`.
- The stratum and the poll.
- The reach register in octal. `0` means it never answered, and `1`, `3` or `7` mean only a few polls so far.
- The seconds since the last sample.
- The sample's offset now, its offset as measured in brackets, and its error after `+/-`.

The `chronyc selectdata` table shows why. Its columns are:

- The state letter: `*` selected, `+` combined, `D` not combined (distant), `x` falseticker, `M` fewer than 3
  samples, `d` root distance over the 3 s limit, `~` jitter over the 1 s limit, `S` unreachable (none of its
  last 8 polls answered), `w` waits for the other servers' samples, `W` not enough sources, `U` waits for the
  source's next sample, `P` not preferred, `T` not trusted, `N` not selectable (`noselect`).
- chronyc's Auth column, which is always `N`.
- The configured and the effective options: `P`refer, `T`rust, `R`equire, `N`oselect.
- The switch score against the source being followed. It is the exp of the score, which is based on root
  distance and stratum.
- The source's interval in the selection: its offset +/- its root distance.

Offsets have chronyc's sign: this clock minus the source. A positive value means this clock is ahead. A value
that rounds to zero is shown as `+0`, never `-0`.

`update()` runs every `update_interval` and logs `chronyc tracking` on one line at DEBUG:

    [D][ntp]: Reference ID C0000201 (ha.local), Stratum 3, System time 0.000001234 seconds fast of NTP time, Last offset +0.000012345 seconds, RMS offset 0.000010000 seconds, Frequency 12.345 ppm slow, Residual freq +0.001 ppm, Skew 0.050 ppm, Root delay 0.001234567 seconds, Root dispersion 0.000123456 seconds, Update interval 64.2 seconds, Leap status Normal

At VERBOSE, both tables and the tracking line are logged after every selection, which is once per sample.
A table is logged one line per main-loop pass, because a long table at once would block on the logger's UART.
So its rows are a few milliseconds apart. A new selection starts the table over.

## IPv6

- **You turn IPv6 on yourself.** Set `network: enable_ipv6: true`. On ESP-IDF that turns on `CONFIG_LWIP_IPV6`
  and SLAAC. Neither ntp nor ntp_server changes `network:` by itself. An IPv6 literal in `servers:` without
  `enable_ipv6: true` is a config error that says so. Without it the build is IPv4 only.
- **Address families.** There are no `ipv4:` or `ipv6:` options. The `network:` component's `enable_ipv4` and
  `enable_ipv6` decide which families are built, through its defines `USE_NETWORK_IPV4` and
  `USE_NETWORK_IPV6`. A family that is off is not built at all: there is no socket and no reference ID for it,
  and its literals don't parse. Without IPv4 there is also no DHCP option 42. ntp, ntp_server and gps_pps share
  the core, so they always agree. A server literal of a family that is off is a config error, and so is
  `dhcp: true` without IPv4.
  - **For testing only**, the build flags `NTP_DISABLE_IPV4` and `NTP_DISABLE_IPV6` leave a family out of this
    library's code, for example `esphome: build_flags: [-DNTP_DISABLE_IPV4]`. They apply to the whole firmware.
    The code builds a family when `NTP_HAS_IPV4 = USE_NETWORK_IPV4 && !NTP_DISABLE_IPV4` is true, and the same
    for IPv6 (see `ntp/ip_address.h`). Leaving no family at all is a config error. The host unit build sets the
    same defines (`NTP_FAMILIES` in `tests/CMakeLists.txt`).
  - The flags exist because ESPHome's host platform, ethernet and wifi still require `enable_ipv4`. So
    `enable_ipv4: false` can't be configured, and an IPv6-only build couldn't be built or tested. With
    `-DNTP_DISABLE_IPV4` this library uses IPv6 sockets only and refuses IPv4 literals, but lwIP or the host
    stack still has IPv4. Real IPv6-only devices, with no IPv4 address at all, wait on
    [esphome/issues#6535](https://github.com/esphome/issues/issues/6535). Once that is fixed,
    `enable_ipv4: false` will work with no change here, and the flag stays a test aid.
- **Sockets.** With both families, the client's pcb and ntp_server's pcb are `IPADDR_TYPE_ANY`. With one
  family they are `IPADDR_TYPE_V4` or `_V6`. On the host, dual stack is an `AF_INET6` socket with
  `IPV6_V6ONLY` off. IPv4 packets arrive v4-mapped and are unmapped, and the socket falls back to `AF_INET` if
  needed. IPv6 only uses `IPV6_V6ONLY` on, and IPv4 only uses `AF_INET`. Receive stamps work the same way for
  both families.
- **Names.** With `prefer_ipv6: true`, the default, the client asks for AAAA first and then A, but only while
  the device has a valid IPv6 address that is not link-local (a global address or a ULA). Otherwise it asks
  for A first, then AAAA. With `prefer_ipv6: false` it asks for A first. Each family is looked up separately.
  lwIP's two-family lookups can answer from the cache with the other family's address when only that one is
  cached, so the client doesn't use them. lwIP gives one address per lookup. The client takes what the
  platform's resolver returns and adds no DNS logic. lwIP's limits, one address per answer and no
  negative caching, are for lwIP to fix. On top of that:
  - Names are resolved one at a time, in the order of the servers. A name without an address is tried again
    after 32 s, then 64 s, and so on up to 3600 s. Each name backs off separately. When the device goes online,
    the waiting lookups start at once. A name takes the first address in the answer that no other source has.
  - A source with a name is resolved again when its last 8 polls all went unanswered. The same happens when it
    started 4 selections in a row as a falseticker, over the root distance limit (3 s) or over the jitter
    limit (1 s). It then takes another address if the answer has one. It never takes the address it already
    has, and the search starts at a random place in the answer. The log says
    `Source A (name) replaced with B`. There is at most one such replacement per random 0 to 3600 s, across
    all servers, and one that comes too soon is dropped. For an unreachable source, the lookup asks for the
    other family first, and alternates until one answers, because lwIP gives one family per lookup. A name is
    not resolved again while its source is fine.
  - Every 2 weeks, the name that was resolved longest ago is resolved again. Its source keeps its address if
    the answer still has it.
  - lwIP doesn't tell a name that doesn't exist apart from one that didn't answer, so the client tries the name
    again either way. chronyd drops a source whose name doesn't exist.
  - The first lookup after boot can come before the device has its IPv6 address, because the network counts
    as up with IPv4 alone. A name with both families may then stay on IPv4 until it is replaced.
- **Literals.** IPv4 and IPv6 are both accepted, in any RFC 4291 form, including an embedded IPv4 tail. Zones
  such as `%eth0` are not supported, so a link-local server (`fe80::/10`) is reached through the default
  interface.
- **Reference ID.** A server that relays an IPv6 upstream sends the first 4 bytes of the MD5 of the upstream's
  address as its reference ID, as RFC 5905 7.3 says and as chrony and ntpd do. The MD5 comes from ESPHome's
  `md5` component, which uses ESP-IDF's ROM or OpenSSL on the host. An IPv4 upstream's reference ID is its
  address.
- **DHCPv6 (RFC 5908) is not supported**, because lwIP doesn't support it. IDF 5.5.6's lwIP parses only the
  older RFC 4075 SNTP option (31), never RFC 5908's option 56, which has sub-options. Its
  `LWIP_DHCP6_GET_NTP_SRV` is not a Kconfig option (lwipopts.h leaves it at 0), and the stateless DHCPv6
  client is off (`CONFIG_LWIP_IPV6_DHCP6`, which esp_netif doesn't start). `dhcp: true` reads lwIP's SNTP
  table and would take IPv6 entries if any appeared there. Today they all come from DHCPv4 option 42. Give
  IPv6 servers by name or as literals.

## See Also

- [ntp_info](../ntp_info/README.md): the client's state and statistics as entities
- [gps_pps](../gps_pps/README.md): a GPS + PPS reference clock
- [ntp_server](../ntp_server/README.md): serving the time
- [Accuracy](../../docs/accuracy.md) and [Standards](../../docs/standards.md)
- ESPHome's [time component](https://esphome.io/components/time/) and [SNTP time source](https://esphome.io/components/time/sntp/)
- [chrony.conf](https://chrony-project.org/doc/4.6/chrony.conf.html), whose options these follow
- [RFC 5905](https://www.rfc-editor.org/rfc/rfc5905)

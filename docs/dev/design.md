# Design

Part of the [esphome-ntp README](../../README.md) documentation.

## What it is

esphome-ntp is an external component library for ESPHome. It has an NTP client in the style of chrony, used as
`time: - platform: ntp`. It also has the parts of a GPS/PPS stratum-1 node: `time: - platform: gps_pps` and the
`ntp_server:` component.

There are four components:

- **`ntp`** is the time platform. Its core is plain C++17 that does not depend on the platform. It includes no
  ESPHome or ESP-IDF headers and does not allocate after setup. The glue around it provides:
  - an lwIP UDP transport that takes receive stamps in the tcpip thread (ESP-IDF);
  - a BSD-socket transport with kernel timestamps (host);
  - `gettimeofday` following the model;
  - the saved frequency;
  - servers from DHCP option 42;
  - IPv6: dual-stack sockets, IPv6 literals, and names looked up as AAAA first (see
    [IPv6](../../components/ntp/README.md#ipv6));
  - a status log line and the actions.
- **`ntp_info`** provides the client's entities: its state, and the fields of `chronyc tracking` and
  `chronyc sources`. See [ntp_info](../../components/ntp_info/README.md). ntp itself has no entities.
- **`gps_pps`** takes a GPS module's PPS edge on a GPIO, names it by its NMEA time, and uses it to discipline
  the same clock model. See [gps_pps](../../components/gps_pps/README.md#gps_pps-gps--pps-reference-clock). It
  works on its own, or with `ntp_id` as a reference clock in the ntp client's selection. There the servers
  check it, as chrony's servers check a refclock.
- **`ntp_server`** answers on UDP 123. It serves gps_pps at stratum 1, or else an ntp client at its stratum, or
  else a local clock. See [ntp_server](../../components/ntp_server/README.md).

## Design in brief

### Raw clock and model

Everything is measured against a monotonic raw clock that is never adjusted. On the device that is
`esp_timer`. A model maps the raw clock to UTC: `UTC(R) = U0 + (R - R0)(1 + freq)`, plus a temporary slew that
spreads out each phase correction. The model only steps on purpose: after boot, and within `make_step`'s limit.
Each step increments a `generation` counter.

Other code reads the model without a lock, through a seqlock. The interface is `PreciseClock`: raw to UTC and
back, an error bound, and the generation. Other components, such as synced audio, can use it. `gettimeofday`
follows the model. See [the system clock](../../components/ntp/README.md#the-system-clock-and-other-time-platforms).

### On the wire

The client implements RFC 5905 client mode (sections 7 and 8) and its packet tests, in the order SPEC 2.1 gives.
It goes beyond the RFC in three ways:

- The transmit timestamp is a random 64-bit nonce, so the origin test also catches duplicates and replays.
- A reply with a zero receive or transmit timestamp is not taken as the answer, so the request keeps waiting
  for the real one.
- A transmit timestamp before the receive timestamp is accepted. A server that answers within its precision
  may stamp them in either order.

NTP eras (RFC 5905 6) are resolved against the model, or against the build time before the first sync. For
Kiss-o'-Death and the reference timestamp test, see [RFC parts not implemented](#rfc-parts-not-implemented).

### Flash writes (ESP32)

While the flash is written or erased, ESP-IDF turns the flash cache off. That happens for ESPHome's
preferences, the saved frequency and an OTA. Code that runs from flash then stalls on both cores, including
lwIP's thread and its receive stamps. On a test device a 4 KB sector erase took 17.6 ms, and the samples it
touched were 8 to 11 ms off.

So the client takes no sample from a reply whose request was out when a write or erase ended. The reply still
sets the reach bit. `ntp_server` drops a request stamped within 5 ms after such an operation. That costs a
sample or a reply per flash write, but no accuracy. This needs ESP-IDF 5.5.6 or later, which ESPHome
2026.12's default (6.1.1) is. Finding 3 in [CONCURRENCY.md](CONCURRENCY.md) describes how it hooks the flash driver.

The PPS interrupt of `gps_pps` is held up in the same way, and it is not dropped. See
[gps_pps](../../components/gps_pps/README.md#how-it-works).

Two settings remove the stall. This library sets neither of them.

- `CONFIG_SPI_FLASH_AUTO_SUSPEND` makes the flash chip suspend the operation when the cache needs the flash. The
  cache stays on, nothing stalls, and the drops are not built. It is for boards whose code runs from flash. It
  needs a chip that ESP-IDF supports it on: the ESP32-C2, -C3, -C5, -C6, -H2, -S3, -P4 and their relatives, but
  not the original ESP32 or the -S2. It also needs a flash chip that supports suspend. Check ESP-IDF's "Auto
  Suspend & Resume" notes before you turn it on.

  ```yaml
  esp32:
    framework:
      type: esp-idf
      sdkconfig_options:
        CONFIG_SPI_FLASH_AUTO_SUSPEND: y
  ```

- Code in PSRAM: `esp32: framework: advanced: execute_from_psram: true`, which makes ESPHome set
  `CONFIG_SPIRAM_XIP_FROM_PSRAM`. This works on an ESP32-S3 or -P4 with `psram:` configured. Code and read-only
  data then run from PSRAM and keep running during a flash operation. The drops are still built, and still cost
  a sample or a reply per flash write.

### Source ports

The client follows RFC 9109. Each server gets a random port from 49152-65535, bound at its first request. It is
never 123, never shared, and kept for the life of the association. The port is per association, not per
request, because the random nonce already makes every request unguessable. A reply only counts on its server's
socket, from that server's address and port.

The port comes from ESPHome's `random_uint32()`, which is ESP-IDF's `esp_random()` on ESP32. ESP-IDF documents
that as truly random only while Wi-Fi or Bluetooth runs, or while another entropy source is on. So on an
Ethernet-only board, the P4 among them, it may only be pseudo-random. The transmit nonces come from the same
place. When 8 drawn ports can't be bound, lwIP picks one, and the log warns about it.

A server that changes address, through DNS or DHCP, gets a new socket and port, and starts over as a new
source. Samples of two servers never end up in one regression. Two servers never share an address, as in
chronyd. A name takes the first address in its answer that no other source has, whether that source is another
pool name, an IP literal in `servers:` or a DHCP server. If no address is left, the name stays unresolved or
keeps the address it has. IP literals are taken before any name. A literal listed twice is added once, and the
log says `Could not add source ...` at error level. "Names" under
[IPv6](../../components/ntp/README.md#ipv6) describes how names are resolved and replaced.

On ESP-IDF each server's socket is an lwIP UDP pcb. Up to 8 servers take up to 8 of the
`CONFIG_LWIP_MAX_UDP_PCBS` (16 by default). ntp_server and the rest of the firmware (DNS, DHCP, mDNS) need some
too. With many servers and other UDP users, raise it with `sdkconfig_options`. So far devices have run with 3
servers, not yet with 8.

### Per source

This follows SPEC 1-3.

- There is no clock filter in front of the statistics. Every good sample goes into the source's regression.
  A reply is not a sample if it is a delay spike (SPEC 2.4). That test starts once the regression holds 6
  samples. A sample is a spike when half its extra delay over the smallest delay kept is more than 10 x the
  regression's standard deviation + the time since its newest sample x (skew + 1 ppm). The exception is a
  sample whose offset is off the regression's line by more than that again. Then the path or the server has
  changed, and that must show.
- The regression estimates the asymmetry of the delay jitter from the residuals of its line against the sample
  delays and takes it out of the offsets (SPEC 3.3a). A path that waits longer one way, such as a Wi-Fi link that
  stalls its queue, leans every offset by that share of the extra delay.
  The limit of -0.5 .. +0.5 is the documented range of the `asymmetry` option of chrony. The test uses the 99.95 %
  quantile of Student's t, a two-sided 99.9 % test, as the frequency bound does (SPEC 3.5): noise then adds a lean to
  the offsets in about 1 of 1000 fits.
- `filter: N` on a server (0 means off, up to 16) collects the samples of N polls, counting missed polls, and
  makes one sample from them for the regression (SPEC 2.5). It takes their median offset, detrended at the
  model's frequency, with a standard error from the median absolute deviation. Filtered samples made before the
  client knows its frequency are provisional. They leave the regression once 3 later ones are in.
- A weighted least-squares line through the samples gives the offset, frequency and skew (SPEC 3.2-3.5). A
  sample's weight falls with the square of its distance above the best sample's distance. The floor for that
  is set by the window's median excess. So replies that waited on a congested link count for little.
- A runs test on the signs of the residuals trims the window from the oldest end when the crystal wanders. It
  uses the exact Wald-Wolfowitz distribution at 5 %. It also looks at as many samples just older than the
  window, which are kept for that purpose. There is no age limit. The oldest sample leaves when the window is
  full (64 samples, or a server's `max_samples`) or when the runs test trims it. The runs test never cuts the
  window below a server's `min_samples`.
- `min_samples` and `max_samples` work like chrony's `minsamples` and `maxsamples`. They are the fewest samples
  that trimming may leave and the most the window holds. They are set per server, with defaults 6 and 0. A
  reference clock always uses 6. `max_samples` 0 means 64, and any other value is held to 1..64. `min_samples`
  is held to 1..`max_samples`. With a `max_samples` of 1 or 2, a server can be selected with that many samples
  but gives no frequency, and its jitter counts as `max_jitter` (1 s).
- The reach register follows RFC 5905 13. iburst and the poll adaptation between min_poll and max_poll follow
  SPEC 1.
- No interval is shorter than RFC 5905's MINPOLL (2^4 = 16 s), so a `min_poll` under 4 is a config error.
  Every interval is made up to 2 % longer at random, so that devices don't poll in lock-step. It is never made
  shorter. There are two exceptions. The iburst sends requests 2 s apart until there are 4 good samples, at
  most 8 requests. And the client polls at once when polling starts or restarts: for a new source (at setup, or
  a DHCP server that appears), and on `ntp.resume`.

### Poll adaptation

This follows SPEC 1.1. Each server has a poll level, which is a real number. The poll is its whole part, up to
max_poll. The level may go one higher than max_poll, so that one small step down there doesn't lower the poll
at once.

Each new sample is compared with what the regression predicted for it, in units of the source's jitter. The
jitter is the regression's residual standard deviation, or the sample's distance while there are fewer than 3
samples. A step is the poll exponent / (4 x `poll_target`), which is 6/32 at poll 6 with the default target.

- A miss of more than 4 jitters lowers the level by 2 steps, but never by more than 1.
- A window that the runs test trimmed below `poll_target` samples also lowers it by 2 steps. That means the
  crystal wandered faster than the poll follows. A window that was trimmed but still holds `poll_target`
  samples keeps the level where it is.
- Otherwise the level rises by one step. It only rises once the regression holds `poll_target` samples and the
  misses don't lean one way. A running mean of the signed misses, each clipped to 4 jitters, must stay within
  1.5. So a wandering crystal holds the poll where noise alone would not.

So the poll rises at a steady pace while the source stays predictable, and comes down twice as fast.
`poll_target` defaults to 8, and can be 1 or more. The window holds 64 samples, so a target over 64 keeps the
poll at min_poll.

A request whose previous request got no reply adds 1/4 to the level, for every source. So a server that stops
answering is polled less often, up to max_poll, and gets no iburst when its reach register empties. A reply
that is not a sample adds 1/8. That covers a KoD, an unsynchronized server, a root distance of 16 s or more, and
a timing loop. A delay spike adds 1/32. When the poll changes, the next request goes out 2^poll s after the
last one.

The defaults are `min_poll: 6` (64 s) and `max_poll: 10` (1024 s), as in chrony. A server's `max_poll` under its
`min_poll` is a config error, whether these come from the server or from the platform. That way a value given
elsewhere never changes silently.

### Online and offline

A source is only polled while its request can leave: the network is up and its name has an address. Until then
no poll is due. So the iburst isn't spent before Wi-Fi is there, an outage doesn't back the interval off to
max_poll, and the counters only count what was sent. When the network comes up, the client polls at once, with
iburst. When it goes down, the reach registers are emptied. The sources are then no longer selectable, and the
clock goes into holdover if it followed one of them.

### Loop detection

This is not RFC 5905's `fit()` test (11.2, see below). A server of stratum 2 or more whose reference ID is one
of this device's addresses is synchronized to us. The address is the IPv4 address, or the first four bytes of
the MD5 of an IPv6 address. That happens when a device runs `ntp_server` beside the client, and two such
devices list each other.

Such a server is still polled, but its reply is not a sample. It only sets the reach bit and adds 1/8 to the
poll level, and a warning says so. The server's earlier samples stay, and the selection judges it by them. So
the two devices don't feed each other new time. Once the server no longer follows us, its next reply is a
sample again. The client reads its addresses from the interfaces every 10 s, and leaves out loopback.

The same goes for a server that turns out to be this device itself, because its address is in the server list
directly, by a name, or through DHCP. Its replies carry our stratum, reference ID, root delay and reference
timestamp, as our `ntp_server` last published them. ntp_server publishes once a second. For one second after a
new publication, the previous one still counts, because a reply may have been built from it.

Both tests only run while the clock is served (SPEC 2.3). Without an `ntp_server` on this client nobody can
follow it, so nothing is a loop.

### Selection and combination

This follows SPEC 5.

Each source has an interval. It is centred on its best sample, which is the one with the smallest root
distance once that distance has grown at the skew up to the newest sample. That sample is carried forward to
now with the regression's frequency. The interval is ± that root distance, grown at the skew up to now. A
source that has gone longer without a sample than its window spans grows by a further 1 ppm of that excess
time. The jitter is not part of the interval, and not part of the distance used for the choice and the
combination.

A source is not a candidate while:

- it has fewer than 3 samples;
- its root distance is over 3 s (`max_distance`);
- its jitter, the regression's standard deviation, is over 1 s (`max_jitter`);
- none of its last 8 polls was answered.

The regression's weights keep replies that waited seconds on a bad Wi-Fi link from showing up as seconds of
jitter. Without them, a device on a bad link stayed unsynced for 25 minutes with three servers answering.

The point that most intervals share is searched for among their lower ends, and it needs a strict majority. Two
sources that disagree are not a majority, and the client stays in holdover until they agree. `prefer` picks
among the sources that agree. It doesn't break a tie between sources that disagree. When a `trust` source is
among them, the majority is counted among the trusted sources, and an untrusted survivor must lie inside what
the trusted ones agree on.

A reference clock is one more source in the same selection. That is a gps_pps with `ntp_id`, see
[gps_pps](../../components/gps_pps/README.md#gps_pps-gps--pps-reference-clock). On its own it is followed at
stratum 1. A majority of servers that disagree with it makes it a falseticker. Against one server that
disagrees there is no majority. It has `prefer`, `trust`, `require` and `noselect`, with chrony's meanings.

Among the survivors, or only the `prefer` survivors when there are any, the closest one is chosen. Its distance
counts 1 ms more per stratum above the lowest one, and 0.1 ms more for an NTP source, so a reference clock wins
a tie. The chosen source is kept until another one has been closer several times. Each sample of either source
adds the log of the distance ratio to the other's switch score, which never goes below 0. The other source
takes over when its score passes ln 10. So one lucky sample doesn't move the clock from a stratum-1 server to a
stratum-2 one and back, but a much closer source still takes over quickly.

The chosen source is then combined with the other survivors. The offsets are weighted by 1/distance, and the
frequencies by 1/(their standard error squared). The offset's standard deviation is the spread of that weighted
mixture. A survivor is left out when its distance is over 3x the chosen source's distance, or when its
frequency is more than 3x (both skews + 1 ppm) away from the chosen one's. A source that is left out is
"distant", the `D` in the selection table. It stays out until it has passed in 32 combinations in a row, or in
one while its reach register is still filling. Following a different source starts that count over.

The clock is only updated when the source it follows has a new sample. Another source is only taken up once it
has a new sample (SPEC 5.6). The other servers' samples alone never move the clock. So the reference ID,
stratum and reference time always come from the server they name.

- A source that stops answering leaves the selection once its reach register is empty, after 8 unanswered
  polls. The others take over from their next sample. With no others, the clock runs on in holdover. Until
  then its distance grows as described above.
- A server is a candidate from its third sample on, which is 4 s after the first request with iburst. While
  nothing is followed yet, a selection waits for any other source that answered one of its last two polls but
  has too few samples. It stops waiting once some candidate has 8 polls of history (SPEC 5.2). So the servers
  in a list are judged together the first time, and one wrong server that answers first can't set the clock. A
  server that doesn't answer holds nothing back for more than two polls.

### Discipline

This follows SPEC 6.

- `make_step` has a threshold and a limit. After the limit, every offset is slewed, however big it is.
- `max_step` is off by default (`0s`). It has the same three parts as chrony's `maxchange`. From the second
  update on, an offset above it is ignored, with a warning each time, and the model keeps running at its
  frequency. A third such update is not taken either. It starts the discipline over, as after a restart:
  `make_step`'s limit counts from zero again, and the update after it is taken. That update is stepped if
  `make_step` allows it, and a warning says so.
- A time before the firmware's build date is never accepted (RFC 8633 5.2), not even as the first update. The
  update is dropped with a warning, and the clock stays unset.
- The frequency is a scalar Kalman update (SPEC 6.3). It combines the frequency in use and its bound with the
  combined sources' frequency and skew, with the gain taken from the two variances. The bound is the skew,
  grown by 1 ppm per 1000 s since the last update. A measurement that disagrees with the old value widens the
  new bound, so the next measurement counts more. A measurement whose skew is over 1000 ppm changes nothing. The
  skew starts at the saved one, or at 1e6 ppm without one.
- A frequency beyond max_frequency is not applied, but the phase is still corrected. A saved frequency beyond
  max_frequency, saved before the limit was lowered, starts at max_frequency with the warning
  `Saved frequency is beyond max_frequency`. Starting from beyond it, no later update could be taken and the
  frequency would never come back.
- The phase is slewed on the model (SPEC 6.4). The slew takes 3 x (the combined offset's sd / 2) x the interval
  since the last update / the offset. So an offset within its uncertainty is averaged out over several updates,
  and a large, certain one is corrected quickly. The slew never takes less than 1 s, and is never faster than
  `max_slew_rate`.
- The error bound starts at the combined distance and grows with skew + the residual frequency + 1 ppm. The
  skew is not capped here, so the bound grows fast while the frequency is still unknown. The skew of a
  regression is the frequency's standard error times Student's t at 99.95 % for its degrees of freedom. The t
  value is computed (SPEC 8.2). The standard error alone is only used to weight the frequencies that are
  combined.
- The states are unsynced, syncing, synced and holdover. Holdover ends in unsynced after `holdover`, or when the
  error bound passes `max_error`. `max_error` only bounds holdover. While synced, the client reports its error
  bound whatever it is, just as chronyd reports synchronised once it follows a source. So if the bound is
  already past `max_error` when the sources go, the client goes straight to unsynced. Unsynced after a sync
  only changes what is reported, and ntp_server stops serving. The model and the system clock run on at the
  last frequency, as chronyd's clock does.

### Leap seconds

The client takes leap seconds from the servers' leap indicator (RFC 5905 7.3). The warning is what more than
half of the agreeing servers say (`ClientStatus::leap`), and it is logged when it appears. As in chrony, it is
only armed on the last day of June or December. A warning on another day is noted and waits.

The leap is applied at the end of that UTC day, within the loop period of about 16 ms. An inserted second steps
the model back 1 s at 24:00:00, so 23:59:59 runs twice. That is the POSIX way, and there is no 23:59:60. A
deleted second steps forward 1 s when 23:59:58 ends. The step happens in the loop. So for up to one loop period
after 24:00:00, a reader sees 00:00:00 before the second 23:59:59 of an inserted second. For a deleted second, a
reader sees up to a loop period of 23:59:59. chronyd's `leapsecmode step` behaves the same way, with its step
coming from a timer at the leap.

The stored samples move with the time scale, so the leap is never seen as a 1 s offset. It doesn't count
against `make_step`'s limit, `max_step` doesn't ignore it, and nothing is slewed. For other code it is a step:
`generation` changes, `on_step` fires with ∓1 000 000 µs, and the system clock follows at once. No server is
polled from 5 s before the leap to 5 s after it, and a reply in flight across the leap is dropped. In holdover an
armed leap is still applied. Once the client is unsynced, the leap is forgotten.

A server that smears the leap instead sends no warning, and is followed like any slow drift. Don't mix servers
that smear with servers that leap (RFC 8633 3.7.1).

## Design choices: the glue

- **The core lives in `components/ntp/`, not in `core/`.** ESPHome only compiles an external component's top
  folder. `loader.py` collects subfolders for ESPHome's core components only. `tests/CMakeLists.txt` lists
  the core files by name.
- **No sntp take-over.** ntp is a time platform like the others, and never stops or restarts lwIP's SNTP.
- **The system-clock follower only runs while ntp owns the clock.** It steps above 128 ms and slews below.
  `adjtime` and `settimeofday` come from newlib's generic implementation in IDF 5.5, so they work on the P4. On
  the host, `set_system_time` defaults to false.
- **`update_interval` only paces the status log line.** It comes from the stock time schema and defaults to
  15 min. The entities belong to ntp_info, and polling has a separate schedule.
- **Names are resolved through lwIP's DNS**, for IPv4 and IPv6, and only while the network is up. See
  [IPv6](../../components/ntp/README.md#ipv6). A name is resolved while it has no address, with a back-off from
  32 s up to 3600 s. It is resolved again when its source has gone bad, after 8 unanswered polls or 4 bad
  selections in a row that it started. There is at most one such replacement per random 0 to 3600 s across
  all servers. Every 2 weeks the name resolved longest ago is resolved again (SPEC 7). "Names" under
  [IPv6](../../components/ntp/README.md#ipv6) has the details. A source that is fine never has its name
  resolved again, because a pool name must not turn into another server under a running source. When a source
  does take another address, it starts over. "Can't resolve" is logged once per outage.
- **DHCP servers are read from lwIP's SNTP table.** They are the slots without a name, and the table is read
  every 10 s. DHCP servers are added and removed as sources, but configured servers are never removed. `dhcp`
  works on ESP32 on Ethernet only, not with `wifi:`. See
  [the client's page](../../components/ntp/README.md#dhcp-true-is-ethernet-only).
- **The frequency and its skew are saved** in preferences after 1 h synced, at most every 6 h, and only after a
  change of at least 0.5 ppm.
  The record ends in a magic number. A record with another magic number, or with a frequency that is not
  finite or has a magnitude of 2000 ppm or more, is ignored. A saved skew that is not finite or not above 0 is replaced
  by 2 ppm. The hour counts from when the client became synced and starts over whenever it is in another state,
  holdover included.
- **The core's sizes are defines.** `NTP_MAX_SOURCES` comes from the ntp platform's code generator, and
  `NTP_MAX_REFCLOCKS` from gps_pps's. Both are set with `cg.add_define` and end up in ESPHome's generated
  `defines.h`. `core_config.h` reads that file when there is one, as it does for `USE_NTP_SERVER_NTP`. The
  defines then replace its built-in defaults, which the unit tests and the simulator use.
- **What a config doesn't use is not built.** Three parts of the client are left out of a firmware that has no
  use for them. Each has one guard that the code generator or ESPHome sets, so there is nothing to configure.

  | part | built when | the guard | without it (ESP32) |
  | --- | --- | --- | --- |
  | reference clock slots and their code | a `gps_pps` has this client as its `ntp_id` | define `NTP_MAX_REFCLOCKS` = the number of such `gps_pps` (gps_pps's codegen; 0 without one, 4 for the core alone), `core_config.h` | 10 KB of heap less per slot not needed (40 KB with none), 88 B of static RAM, 4.3 to 4.7 KB of flash |
  | loop detection (this device's reference IDs, its reply, `Transport::local_addresses()`) | an `ntp_server` has this client as its `ntp_id` | `USE_NTP_SERVER_NTP` (ntp_server's codegen), mapped to `NTP_HAS_SERVED` in `core_config.h` as `ip_address.h` maps the address families | 472 B of RAM (328 B static, 144 B heap), 1.5 KB of flash |
  | the sources and selection tables and the tracking line | `logger:` at DEBUG or above | `ESPHOME_LOG_LEVEL`, as `NTP_LOG_TABLES` in `ntp_client.h`; the glue only | 4.3 KB of flash |

  These were measured on a minimal Wi-Fi client (ESP32, two servers), with each guard added after the one above
  it. A client alone at INFO is 10.2 KB of flash and 41 KB of RAM smaller than without the guards. What is
  logged at DEBUG and above is unchanged. Three things are not guarded, because there is next to nothing left
  to save: the DHCP servers outside `USE_NTP_DHCP` (124 B of flash), ntp_info's callback in the client (44 B),
  and the messages at WARNING and INFO when the logger is set below them.
- **Each NTP source slot takes about 6.7 KB of heap.** Nearly all of it is the regression, which has room for
  64 samples with their weights, and as many older ones for the runs test to look back at. The client has one
  slot per entry in `servers:`, plus `dhcp_max_servers` with `dhcp: true`. That is `NTP_MAX_SOURCES`, at most 8,
  so up to about 54 KB. A slot is sized for 64 samples whatever its server's `max_samples` is. A smaller
  `max_samples` shortens the window but not the memory it takes. TODO.md has the plan to size the slots by it.
- **`ntp.pause` and `ntp.resume`** stop and restart polling. Resume polls every server at once, with iburst.
- **No lookups or requests while an OTA runs.** This needs `ota:` and uses ESPHome's OTA state listener, so
  there is nothing to configure. An OTA ends in a reboot, so the radio and the CPU are left to the upload, and
  no reply stamped while the flash is written reaches the filter. Only sending pauses. No poll is counted for
  the requests that wait, and the reach registers, samples and poll intervals stay as they are. After an error
  or an abort, the requests that came due go out at the next loop. After a completed OTA nothing more goes out
  before the reboot.

  The esphome and http_request OTAs block the main loop while they run, so this gate only matters for the
  web_server OTA, whose upload runs in the HTTP server's task. ntp_server's flag matters for all of them,
  because ntp_server reads it in the tcpip thread. A second (esphome) OTA attempt that is rejected during a
  web_server upload sends STARTED and then ERROR, so both components resume before the upload ends.

  Without `ota:` none of this is built. The code generator only asks for ESPHome's OTA state listeners when the
  config has `ota:`, and it adds no component. The code is under ESPHome's `USE_OTA_STATE_LISTENER`, in the
  glue only. The core has no OTA code.

## Design choices: the core

The client core was written from `docs/dev/cleanroom/SPEC.md`, which describes its behaviour, and from
`INTERFACE.md`, which describes its boundary.

- **There is no clock filter.** Every sample that passes the delay spike test goes into the regression, and
  the weights keep the slow samples from counting much. A median filter is available as the `filter` option.
- **The regression uses at most 64 samples, with no age limit.** The runs test drops the oldest samples until
  the signs of the residuals look random, and always keeps at least `min_samples`. With fewer than 3 samples, or
  less than about a second of spread, the model's frequency is used. The gps_pps clock (16 pulses, one a
  second) has no runs test.
- **Statistical functions are computed**, never typed in as tables. That covers the runs test's exact
  distribution and Student's t quantile (SPEC 8).
- **The frequency update is a scalar Kalman update** (SPEC 6.3). It runs at every update, not only against a
  saved value. A frequency beyond `max_frequency` is not applied, but the phase correction still is. A saved
  frequency beyond it starts at `max_frequency` (SPEC 6.1).
- **The jitter is the regression's weighted residual standard deviation.**
- **A source that stops answering leaves the selection** once none of its last 8 polls was answered, however
  new its samples are (SPEC 11.13). That is the RFC's reach register. A dead server alone puts the client into
  holdover after 8 polls. Holdover also starts at once when a selection fails, because there is no majority or
  there are too few sources. It also starts when an update is not taken, because of `max_step` or the build
  date. Between samples, nothing else ends a sync while a source is reachable. The time since the last update
  doesn't, because under heavy jitter the spike test or a `filter` can hold samples back for a while. A
  source's distance, grown since its last sample, doesn't either. The selection that its next sample starts
  tests it, as chronyd does. A few samples in, their skew carried forward would pass `max_distance` within
  seconds.
- **The test harness is built in** (`tests/core/mini_test.h`), so there is no gtest or doctest download.
  ESPHome runs gtest (`script/cpp_unit_test.py`). The harness's `CHECK` and `TEST_CASE` map onto `EXPECT_*` and `TEST`.

## RFC parts not implemented

Where the client or the server follows an RFC, the RFC is the description. This section lists the parts that
are left out, and why. [Standards](../standards.md#standards-what-is-met-and-what-isnt) lists what is met.

- **RFC 5905 symmetric (1, 2), broadcast (5) and manycast modes, and control and private messages (6, 7).** A
  device here is a client or a server, never a peer. RFC 8633 asks that modes 6 and 7 not be answered. Such
  packets are dropped.
- **RFC 5905's clock filter (10), selection, cluster and combine (11.2) and clock discipline (11.3, 12).** These
  are replaced by chrony's behaviour: a weighted regression per source, an interval intersection that needs a
  majority, no cluster step, and a slewed model. See SPEC 3-6 and the sections above.
- **RFC 5905 7.4: KoD DENY/RSTR demobilizing the association, and RATE lowering the poll rate for good.** These
  work as in chrony 4.8. DENY/RSTR is not a sample, and polling goes on. RATE pushes the next poll back by 4
  intervals, once.
- **The second half of RFC 5905's packet test 7**, a reference timestamp later than the transmit timestamp. It
  is not checked, and chrony doesn't check it either. Only the root distance (under 16 s, MAXDISP) is checked.
- **The second loop condition of `fit()`**: the server's reference ID equals ours, which means it follows the
  same upstream. Such a server is used. The loop test only runs while an `ntp_server` serves the client's clock.
- **Extension fields (RFC 5905 7.5, RFC 7822) and authentication (symmetric keys, NTS).** These are not written
  yet. NTS (RFC 8915) is in TODO.md. The client sends no extension fields, so a reply with anything after the
  48-byte header is dropped. `ntp_server` drops such a request too.
- **A stateful server.** `ntp_server` is the stateless server of RFC 5905 14 (SNTP). The rate limit is the only
  state it keeps per client.

## Layout

```
components/ntp/          one folder: ESPHome compiles only an external component's top folder
  __init__.py time.py    namespace, actions; the `time` platform schema and codegen (entities: ntp_info)
  ntp_client.*           the component (glue): drives the core, DNS, DHCP servers, system clock, saved frequency,
                         the reference IDs of addresses (MD5 for IPv6)
  ntp_client_log.cpp     the same class: what it writes to the log about the selection
  transport.h            UDP send/receive with raw-clock stamps, name resolution (Endpoint: address + port)
  transport_lwip.cpp     ESP-IDF: lwIP raw udp_pcb, stamps in the tcpip thread
  spsc_ring.h            the receive ring (tcpip thread -> main loop), as a producer and a consumer end
  flash_ops.*            ESP32: when the flash was last written or erased (ESP-IDF's flash driver hook), for the
                         stamps such an operation makes late
  thread_safety.h        the contexts as clang thread-safety capabilities (main loop, lwIP core lock, IRQ mask)
  units.h                UtcUs, UnixNs, NtpTimestamp, Ppm: time bases and units that mustn't be mixed
  transport_bsd.cpp      host: BSD socket + SO_TIMESTAMPNS
  rx_stamp.h             host: moves a kernel receive stamp onto the raw clock, safe across clock steps
  system_clock.*         gettimeofday / settimeofday / adjtime, and the follower ntp and gps_pps share
  -- the core (no ESPHome includes; built by tests/CMakeLists.txt) --
  ntp_packet.*           48-byte header, timestamps, eras, KoD codes
  clock_model.h          the model (snapshot + writer), error bound, inverse map
  seqlock.h clock.h      lock-free publication; RawClock / PreciseClock / ModelClock
  random_source.h        injected RNG (esp_random on the device)
  sample.h               one sample (model-independent)
  source.*               per-source polling, validation, regression
  refclock.*             a reference clock as a source: the driver interface, its poll and statistics
  sample_filter.*        the two sample filters: a server's `filter` (median), a reference clock's (trimmed mean)
  selection.*            intersection and combination
  table_format.*         the log's tables (the sources, why each is or isn't selected) and the tracking line
  discipline.*           model updates (make_step, max_step, slew, frequency, error)
  client_core.*          the engine the glue drives: tick / next_due / make_request / on_response
  poller.*               when a server is polled: poll level, schedule, start-up burst, reach register
  estimator.*            one source's statistics: its samples' fit and what it says about the source
  regression.*           the estimator's weighted line fit, trimmed by a runs test (gps_pps's pulse fit too)
  statistics.*           the statistical functions the estimator uses, computed from their formulas
  server_names.*         which name to resolve when, which address a server takes, when it is replaced
  reset.h                puts an object back to its default state in place (no stack temporary)
  ip_address.*           IPv4/IPv6 address: literal parsing, RFC 5952 text
  core_config.h          the build configuration: sizes and parts left out (ESPHome's defines.h, or defaults)
tests/core/              unit tests (tiny built-in harness, no dependencies)
tests/transport/         unit tests of rx_stamp.h (the host transports' receive stamps)
tests/thread_safety/     must_fail.cpp: code that must not compile (wrong context, ring end, unit); tests/lint.py
tests/sim/               the simulator (ntp_sim)
tests/host/              ntp-host.yaml + chrony_test.py: the real component against a local chrony;
                         hostlib.py: what the host tests share (programs, logs, waiting on events)
                         model-system.yaml: the status line with the model against the PC's clock,
                         which the tests read (the client builds include it)
tests/glue/              run.py + test_ntp_client.cpp: NTPClient (the glue) as an ESPHome host build on a fake
                         transport and raw clock (resolving, polling, reply matching), ASan + UBSan
tests/clknetsim/         run.py + shim.c: the host builds under clknetsim, chrony's simulation scenarios
                         baseline.py: chronyd 4.8 as the client in the same networks (the yardstick)
tests/components/        compile tests in ESPHome's layout (common.yaml + test.<platform>.yaml per
                         component) and build.py, which runs them
components/gps_pps/      the GPS/PPS reference clock (same one-folder rule)
  __init__.py time.py    namespace; the `time: - platform: gps_pps` schema and codegen
  sensor.py binary_sensor.py text_sensor.py   its entities (`platform: gps_pps`)
  gps_pps_time.*         the component (glue): PPS ISR + ring, GPSListener, 1 s tick, system clock, entities
  pps_ring.h             the PPS ring (ISR -> main loop), as a producer and a consumer end
  -- the core (no ESPHome includes; built by tests/gps_pps/gps_pps.cmake) --
  pps_labeler.*          pulse/NMEA pairing and validation
  pps_clock.*            regression + ntp's discipline -> published model; states, status; estimate() for
                         the ntp client's selection (ntp's refclock.h)
  pps_ntp_core.h         the ntp core headers it uses
tests/gps_pps/           gps_pps unit tests and the simulated GPS (gps_sim.h)
components/ntp_server/   the responder (`ntp_server:`)
  __init__.py            schema and codegen (sources, port, rate limit)
  sensor.py              its entities (`sensor: - platform: ntp_server`)
  ntp_server.*           the component (glue): picks the source once a second, stats, entities
  server_transport*      UDP: lwIP raw pcb (answers in the tcpip thread), BSD socket on the host; IPv4 + IPv6
  server_core.*          (no ESPHome includes) validation, reply, rate limit, client table
tests/ntp_server/        ntp_server unit tests
components/ntp_info/     the client's statistics as entities (`platform: ntp_info`)
  __init__.py            the platforms' shared schema (entities per server under `sources:`) and codegen
  sensor.py text_sensor.py binary_sensor.py   one platform each
  ntp_info.*             the component (glue): a polling component per platform entry, publishes the entities
  -- the core (no ESPHome includes) --
  info_core.*            reads the client core's state and turns it into chronyc's values and signs
tests/ntp_info/          ntp_info unit tests: every value against a client driven by hand-built servers
tests/host/server_test.py + ntp-server-host.yaml + ntp-relay-host.yaml   the host server against our ntp
                         client (IPv4), an IPv6 relay and raw packets (IPv4 and IPv6)
tests/test_build_components/common/   ESPHome's shared bus packages the tests use (UART)
examples/                complete device configs: client, server, GPS + PPS, RTC (see the [README](../../README.md))
tests/run.py             builds and runs the unit tests (core, gps_pps, ntp_server) and the simulator
tests/lint.py            ESPHome's lint (clang-format, ruff, pylint, ci-custom) against an ESPHome checkout
tests/requirements.txt   the ESPHome version for the host and compile tests (CI pins it here)
tests/requirements-lint.txt   the lint tools at ESPHome's pins
.github/workflows/tests.yml   CI: lint, unit, host, compile, clknetsim
```

## Licence

The licence is split the same way as ESPHome's (see LICENSE). The C++ and other runtime code (.c, .cpp, .h,
.hpp, .tcc, .ino) is under GPLv3. The Python code, such as the code generators in `__init__.py` and `time.py`,
and everything else is under MIT. As in ESPHome, the files carry no per-file headers, and LICENSE says which part
is under which licence. The exception is `tests/clknetsim/`, which is derived from chrony's and clknetsim's test
scripts. It is under GPL-2.0-or-later, and its files have headers that say so.

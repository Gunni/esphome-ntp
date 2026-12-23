# gps_pps: GPS + PPS reference clock

Part of the [esphome-ntp README](../../README.md) documentation.

The `gps_pps` time platform takes UTC from a GPS module. The module's PPS output marks each second, and its
NMEA time names that second. The NMEA time comes through ESPHome's [GPS](https://esphome.io/components/gps/)
component on a [UART](https://esphome.io/components/uart/).

On its own, gps_pps is the node's clock. Add [ntp_server](../ntp_server/README.md) and the node is a stratum 1
server for the network. With `ntp_id` it becomes a reference clock of the [ntp](../ntp/README.md) client: one
source in the client's selection beside the servers, like a `refclock` in chrony.

It runs on ESP32 with ESP-IDF only. It needs the `gps` component, and loads `ntp` for the core by itself.

Don't put ESPHome's `time: - platform: gps` on the same `gps:` hub: gps_pps is already that hub's time source, so
the combination is a config error.

```yaml
# Example configuration entry
external_components:
  - source: github://Gunni/esphome-ntp@v0.1.0
    components: [ntp, gps_pps]

uart:
  rx_pin: GPIOXX            # the module's TX
  baud_rate: 9600

gps:

time:
  - platform: gps_pps
    pps_pin: GPIOXX         # the module's PPS (3.3 V)
```

## Configuration variables

- **pps_pin** (**Required**, [Pin Schema](https://esphome.io/guides/configuration-types/#pin-schema)): The
  GPIO that the module's PPS output is wired to, as an input. The rising edge is used. Set `inverted: true`
  for an active-low pulse.
- **gps_id** (*Optional*, [ID](https://esphome.io/guides/configuration-types/#id)): The module's `gps` hub.
  Needed when there is more than one.
- **nmea_order** (*Optional*, enum): Which edge an NMEA time names. `after_pulse` means the edge before it,
  which is how u-blox and most other modules send it. `before_pulse` means the next edge. Defaults to
  `after_pulse`. A wrong setting locks exactly 1 s off, and that can't be detected from the data, so set it
  for your module.
- **nmea_window** (*Optional*, [Time](https://esphome.io/guides/configuration-types/#time)): How long after an
  edge an NMEA time may arrive and still name that edge, from 100 ms to 990 ms. Defaults to `950ms`.
- **nmea_timeout** (*Optional*, [Time](https://esphome.io/guides/configuration-types/#time)): How long the PPS
  alone keeps counting seconds without NMEA. At least `2s`, which is the 1 s period of the NMEA time plus
  margin. A shorter timeout can leave edges untrusted. Defaults to `10min`.
- **min_satellites** (*Optional*, int): The fewest satellites for an edge to be trusted, from 0 to 64.
  Defaults to `4`.
- **capture_precision** (*Optional*, [Time](https://esphome.io/guides/configuration-types/#time)): The
  uncertainty of an edge's time stamp. ntp_server sends it as the precision, and the client uses it as a
  sample's dispersion. This is chrony's `precision`. At least `1us`. Defaults to `2us`.
- **lock_max_jitter** (*Optional*, [Time](https://esphome.io/guides/configuration-types/#time)): The largest
  standard deviation of the fit at which the clock counts as locked. The standard deviation of the fit is never
  below `capture_precision`. So `capture_precision` must not exceed `lock_max_jitter`, and the config is refused
  otherwise. Equal values are allowed. Defaults to `10us`.
- **holdover** (*Optional*, [Time](https://esphome.io/guides/configuration-types/#time)): How long the clock
  stays synced after the edges stop. Defaults to `30min`.
- **holdover_max_error** (*Optional*, [Time](https://esphome.io/guides/configuration-types/#time)): In
  holdover, the clock stops being synced when its error bound reaches this, even before `holdover` runs out.
  Defaults to `1ms`.
- **set_system_time** (*Optional*, boolean): Keep the system clock in step with this clock. Defaults to
  `true`. With `ntp_id` it defaults to `false`, and `true` is a config error, because the client's clock is
  then the node's clock. If an ntp client also sets the system clock, one of the two must have `false`.
  Once this clock has synced, it keeps steering the system clock at the learned frequency after holdover has
  ended, so no other time platform can take the clock over.
- **refid** (*Optional*, string): The reference ID, 1 to 4 printable ASCII characters. ntp_server sends it
  while it serves this clock, and the client's selection uses it as the clock's name. Defaults to `PPS0`. With
  `ntp_id` it defaults to `PPS` followed by the clock's place among the client's reference clocks: `PPS0`,
  `PPS1`, and so on. Each of a client's reference clocks needs a different one.
- **update_interval** (*Optional*, [Time](https://esphome.io/guides/configuration-types/#time)): How often
  the entities are published and the status line is logged at DEBUG. Defaults to `10s`.
- **id** (*Optional*, [ID](https://esphome.io/guides/configuration-types/#id)): The ID of this clock. It is
  used by ntp_server's `gps_pps_id` and by the entity platforms' `gps_pps_id`.
- All other options of the base [time component](https://esphome.io/components/time/).

The following options are only for a reference clock of the ntp client, and are a config error without
`ntp_id`. They have chrony's names and defaults. See
[As a reference clock](#as-a-reference-clock-of-the-ntp-client-ntp_id).

- **ntp_id** (*Optional*, [ID](https://esphome.io/guides/configuration-types/#id)): The ntp client that this
  clock is a reference clock of. A client can have up to 4.
- **poll** (*Optional*, int): Update the client every 2^`poll` s, from 0 to 10. Defaults to `4` (16 s).
- **filter** (*Optional*, int): Make each update from at most this many of the latest edges, from 1 to 64.
  Defaults to `64`.
- **prefer** (*Optional*, boolean): Follow this clock rather than a server without `prefer`. Defaults to
  `false`.
- **trust** (*Optional*, boolean): This clock is never a falseticker. The servers that disagree with it are.
  Defaults to `false`.
- **require** (*Optional*, boolean): Follow nothing unless this clock is among the survivors of the selection.
  Defaults to `false`.
- **noselect** (*Optional*, boolean): Never follow this clock. Defaults to `false`.

## Sensor

```yaml
sensor:
  - platform: gps_pps
    satellites:
      name: GPS satellites
    last_offset:
      name: GPS offset
```

- **gps_pps_id** (*Optional*, [ID](https://esphome.io/guides/configuration-types/#id)): The gps_pps clock.
  Needed when there is more than one.
- **satellites** (*Optional*): The number of satellites in use. All options from
  [Sensor](https://esphome.io/components/sensor/).
- **last_offset** (*Optional*): This clock minus GPS at the last edge, in µs. It has chrony's sign, so a
  positive value means the clock was ahead. All options from [Sensor](https://esphome.io/components/sensor/).
- **jitter** (*Optional*): The standard deviation of the edges about the fit, in µs. All options from
  [Sensor](https://esphome.io/components/sensor/).
- **error** (*Optional*): The clock's error bound, in µs. All options from
  [Sensor](https://esphome.io/components/sensor/).
- **frequency** (*Optional*): The oscillator's error, in ppm. A positive value means it runs fast. All options
  from [Sensor](https://esphome.io/components/sensor/).

## Binary Sensor

```yaml
binary_sensor:
  - platform: gps_pps
    synced:
      name: GPS synced
```

- **gps_pps_id** (*Optional*, [ID](https://esphome.io/guides/configuration-types/#id)): The gps_pps clock.
  Needed when there is more than one.
- **fix** (*Optional*): On while the module has a fix. All options from
  [Binary Sensor](https://esphome.io/components/binary_sensor/).
- **pps** (*Optional*): On while the PPS edges arrive. All options from
  [Binary Sensor](https://esphome.io/components/binary_sensor/).
- **synced** (*Optional*): On while the clock is locked or in holdover (see [States](#how-it-works)). All
  options from [Binary Sensor](https://esphome.io/components/binary_sensor/).

## Text Sensor

```yaml
text_sensor:
  - platform: gps_pps
    state:
      name: GPS state
```

- **gps_pps_id** (*Optional*, [ID](https://esphome.io/guides/configuration-types/#id)): The gps_pps clock.
  Needed when there is more than one.
- **state** (*Optional*): `no fix`, `no pps`, `locking`, `locked` or `holdover`. All options from
  [Text Sensor](https://esphome.io/components/text_sensor/).

## How it works

### Capture

A rising-edge GPIO interrupt in IRAM stores `esp_timer_get_time()` in an 8-slot ring, and the main loop drains
the ring. Expect 1 to 5 µs of jitter in the time stamps.

While the flash is being written, an edge can be stamped late by up to the rest of the flash operation. A
sector erase takes about 18 ms. The interrupt can't be registered as IRAM-safe, because ESPHome installs the
GPIO ISR service without that flag. See finding 3 in [CONCURRENCY.md](../../docs/dev/CONCURRENCY.md).

Such a late edge is usually refused as a glitch, because it is more than 500 ppm off the second. An edge that
is late by less is caught in one of two ways:

- The gps_pps clock drops it with its regression's outlier test (see below).
- As a reference clock of the ntp client (`ntp_id`), the edges go to the client before that test. Only the
  client's trimmed mean keeps such an edge out, and it trims nothing from a poll of fewer than 5 edges. See
  "`poll` and `filter`" below.

"Flash writes" in [Design in brief](../../docs/dev/design.md#design-in-brief) lists the settings that remove the
stall. Hardware capture (MCPWM or ETM, under 0.1 µs and independent of interrupts) may come as an option later.

### Naming the second

This is done by `pps_labeler`.

An edge is accepted when it comes 1 s ± 500 ppm after the last one, or n whole seconds after it, which means
n - 1 edges were missed. Anything else is a glitch, and 3 glitches in a row restart the count. The status
line at DEBUG counts both, as `Glitches` and `Missed`. A glitch is measured from the last accepted edge and
doesn't replace it. So a real edge that was stamped late and refused as a glitch counts twice: once as a
glitch, and once as a missed second when the next edge comes 2 s after the last accepted one. A stray extra
edge between two good ones counts only as a glitch.

The first valid RMC within `nmea_window` after an edge names that edge. With `before_pulse` it names the next
edge. An RMC is stamped when ESPHome's gps component parses it in the main loop, not when its bytes arrived.
If the loop is held up past the next edge, for example during boot or a Wi-Fi stall, the RMC would be paired
with the wrong edge and be one second off.

So with `after_pulse`, an RMC names nothing if it may have arrived while the edge before the latest one was
still within its `nmea_window`, that is, if the gps component last read the UART before then. Such an RMC is
late. It is logged at DEBUG as `NMEA parsed too late to tell which PPS edge it names`. It gives no label, no
confirmation and no mismatch, as if it had not come. With `before_pulse` the same applies to an RMC that may
have arrived before the latest edge, which it may be announcing. After 10 late RMCs in a row the message
becomes a WARNING, logged at most once a minute. It means the loop is too slow for `nmea_window`, and a
smaller `nmea_window` gives more margin.

Once the count is labelled, it runs by itself and every RMC is checked against it. 3 consistent mismatches
relabel the count, which is how a leap second is handled. One odd sentence only makes that edge untrusted.

An edge is trusted when all of these hold:

- its label is confirmed by 2 RMCs;
- the module has a fix (status A);
- the time is not before the firmware's build time, which catches week-rollover bugs;
- enough satellites are in use;
- NMEA was seen within `nmea_timeout`. The PPS alone keeps counting until then.

### The clock

This is done by `pps_clock`.

Each trusted edge gives a point (UTC - raw) for the ntp core's regression, which holds 16 points. A point more
than max(20 µs, 5 sd) off the fit is dropped, and 3 in a row restart the fit. The regression drives the ntp
core's `Discipline`. The clock steps whenever the offset is above 1 ms, so a relabel or the first lock steps,
because GPS is the truth here. Smaller offsets are slewed over 1 s. The model is published through the seqlock
as a `PreciseClock`.

### States

- `no fix` and `no pps`.
- `locking`.
- `locked`: 8 points, a fit sd of at most `lock_max_jitter`, and |offset| of at most 50 µs.
- `holdover`: the edges stopped after a lock. The clock stays synced while its error bound is below
  `holdover_max_error`, for at most `holdover`.

`synced` means locked or in holdover, with one exception. From the first RMC that disagrees with the count,
until it agrees again or the relabelled count has stepped the clock, the clock is not synced. At a leap second,
NMEA gives no warning, so the clock is a whole second off for those 4 s or so, and it isn't served. ntp_server
(with `gps_pps_id`) serves stratum 1 only while the clock is synced. Otherwise it falls back to its next source.

### For other code

gps_pps offers `precise_clock()` (raw to UTC and back, the error and the generation), `status()`, and
`PpsClock::take_samples()`. `take_samples()` is the ntp core's `Refclock` interface. It hands every trusted edge,
with the second it marks, to the ntp client (see below).

## What the log says

The tag is `gps_pps`. At INFO it logs state changes, such as `State: locking -> locked`. It logs these
warnings:

- `NMEA relabelled the PPS count (leap second, or the module changed its mind)`
- `System clock was stepped by ... seconds`
- an NMEA time parsed too late to name its edge 10 times in a row, at most once a minute. It means the main
  loop is too slow for `nmea_window`.

Every `update_interval` it logs the status line at DEBUG:

    [D][gps_pps]: State locked, Last offset +0.000000412 seconds, Std dev 0.000002100 seconds, Frequency 20.080 ppm fast, Estimated error 0.000003000 seconds, Satellites 9, PPS pulses 600, Glitches 0, Missed 0, Outliers 0, Ring overruns 0

## As a reference clock of the ntp client (`ntp_id`)

On its own, gps_pps is the truth and nothing checks it. chrony doesn't run a GPS that way. In chrony a refclock
is one source in the selection, and the servers keep checking it. `ntp_id` does the same here:

```yaml
time:
  - platform: gps_pps
    id: gps_clock
    gps_id: gps_module
    pps_pin: GPIO4
    # set_system_time: false  # the default with ntp_id, and true is a config error: the client's clock is the node's
    ntp_id: ntp_time        # a reference clock of this client
    # refid: PPS0           # the reference ID while it is followed (chrony's refid; default PPS + index)
    # poll: 4               # an update every 2^poll s (chrony's refclock poll, 0..10)
    # filter: 64            # from at most this many of the latest edges (chrony's filter, 1..64)
    # prefer: false, trust: false, require: false, noselect: false   # chrony's options, chrony's defaults
  - platform: ntp
    id: ntp_time
    servers: [ntp1.example.com, ntp2.example.com]   # may be left out: the GPS alone is enough to run
ntp_server:
  ntp_id: ntp_time          # serves what the selection follows (not gps_pps_id: a config error then)
```

The client collects the GPS's edges and makes one filtered sample of them every 16 s. It then runs the
selection with the GPS as one candidate. The GPS's interval is the offset of its best sample ± that sample's
dispersion + skew × age, which is a few µs.

| Situation | Result |
| --- | --- |
| no server reachable | the GPS alone is followed: synced, stratum 1 (the refclock's stratum 0 + 1), reference ID `refid` |
| servers agree with it | the GPS is followed (smallest distance, lowest stratum); the servers are candidates, too far away to be averaged in (the 3x distance limit of the combination) |
| a majority of servers disagrees with it (its seconds are named wrong, say) | the GPS is a falseticker (a warning in the log), the servers are followed at their stratum |
| ... and it has `trust: true` | the GPS is followed, the servers are falsetickers: only use it if you trust the module more than your servers |
| one server, and it disagrees | no majority: not synchronised (holdover if it was) |
| the GPS stops (no fix, no edges) | after 8 polls without a sample (128 s) its reach register is empty and it leaves the selection: the servers take over from their next sample, without a step, or holdover without servers |
| two GPS modules (below) agree | one is followed, the other a candidate beside it; it takes over when the first stops |
| two GPS modules disagree, no server | no majority: not synchronised. A server, or a third module, outvotes the wrong one |
| `require: true` | nothing is followed unless the GPS is among the survivors |
| `noselect: true` | never followed (its entities still show it) |
| `prefer: true` | followed rather than a server without `prefer` (it is anyway, unless a server has `prefer`) |

### Samples

Every trusted edge is a sample. It holds the edge's time stamp, the second it marks, and `capture_precision`
as its dispersion, which is chrony's `precision`. NMEA has to name the seconds, which is what chrony's `lock`
does. A PPS without NMEA is never used, and no edge is handed over while NMEA disputes the count of seconds.
The regression, outlier test and states of gps_pps are not involved. They only feed its entities.

### `poll` and `filter`

The defaults are 4 and 64, as in chrony. Every 2^`poll` s, the edges since the last poll are reduced to one
sample, using at most the latest `filter` edges. Their offsets are detrended at the model's frequency and
sorted, and the middle 60 % are averaged. This is a 20 % trimmed mean, and its standard error becomes the
sample's dispersion. An edge that was stamped late, because an interrupt was held up, is trimmed off.

A fifth of the edges is trimmed from each end, rounded down. That is 3 of the 16 edges at the default poll,
1 of 8 at `poll: 3`, and none when there are fewer than 5 edges (`poll` 0 to 2, or `filter` under 5). In that
case a late edge that passed the glitch test goes into the sample, because gps_pps's outlier test does not
stand in front of the client.

The sample goes into the same statistics as a server's samples. The GPS becomes a candidate with its third
filtered sample, some 40 s after it locks, and then updates the clock every 16 s. A shorter `poll` follows the
crystal's temperature drift more closely, but with fewer edges per sample. `poll: 0` updates the clock on
every edge.

### Start-up

A reference clock has no `iburst`. In chrony too, `iburst` is an option of NTP sources: it sends a burst of
requests. A reference clock is never asked. It is read every 2^`poll` s.

A source can be selected once its statistics hold three samples, and for a reference clock a sample is one
poll's filtered sample. With polls at 0, 16 and 32 s, it takes 32 to 48 s from the GPS's first usable edge to
its first update. The first edge also takes about 3 s to become usable: two NMEA times must confirm the count
of seconds, and an edge waits `nmea_window` for the NMEA time that names it. A shorter `poll` is faster:
`poll: 2` takes 8 to 12 s.

Meanwhile a server sets the clock. With `iburst` a server has its three samples within seconds. The first
selection only waits for a source that answered one of its last two polls and still has too few samples. A GPS
between its 16 s polls is mostly not such a source. The GPS is taken up at its third poll, at once, because it
has stratum 0 and a distance of microseconds. This does not cause a second step. `require: true` on the GPS
keeps the servers from setting the clock without it.

### A GPS that stops

A GPS leaves the selection once 8 polls have passed without a sample, which is 128 s at `poll: 4`. Its reach
register is then empty, so it is unreachable and can't be selected. Until then it can still be the source that
is followed, but the clock is not updated from it, because it has no new samples. The clock runs on at its
frequency, and the GPS's distance grows. The servers take over from their next sample. Without servers, the
clock goes into holdover.

### chrony's refclock options

| chrony | Here |
| --- | --- |
| `refid`, `poll`, `filter`, `prefer`, `trust`, `require`, `noselect` | the same names |
| `precision` | `capture_precision` |
| `lock` (the refclock that names a PPS's seconds), `maxlockage` | built in: the module's NMEA names its PPS (`nmea_order`, `nmea_window`, two confirming times). Locking to another clock is not offered |
| `dpoll` | none: it is how often a polled driver is read; the edges come by interrupt |
| `rate` | none: the count of seconds assumes one pulse a second |
| `pps` | none: it makes a non-PPS driver (SHM, SOCK, PHC) be treated as one; gps_pps is the only driver |
| `local` | none: a PPS without a time of day, to keep a free-running clock stable. A node without UTC is out of scope |
| `tai` | none: for clocks that give TAI; NMEA gives UTC |
| `width` | not yet: tells the wrong edge of a wide pulse by its distance. The pin's `inverted` picks the edge |
| `offset` | not yet: a constant correction (cable, interrupt latency); planned as `capture_offset` |
| `delay` | none: chrony's 1 ns default is 0 here; the option widens the interval for an unknown asymmetry, which `capture_precision` can do |
| `maxdispersion` | not yet: drops a filtered sample whose spread is too large; the client's fixed limits apply (jitter 1 s, root distance 3 s) |
| `stratum` | not in YAML (always 0, chrony's default: the node is stratum 1); the core has it |
| `minsamples`, `maxsamples` | none: a reference clock's statistics keep at least 6 samples (when they drop old ones that no longer fit) and at most 64. Servers have them, as `min_samples` / `max_samples` |
| `maxunreach` | none: a source with an empty reach register is not selectable; see "A GPS that stops" above |

### Other details

- The reference ID follows chrony's default: the first three letters of the driver's name and the clock's
  index among the client's reference clocks, in the order they are configured. That gives `PPS0`, `PPS1` and
  so on. `refid` overrides it, and each clock needs a different one.
- The client's settings apply to the node's clock: `make_step`, `max_step`, `holdover` and `max_error`.
  The gps_pps settings `holdover` and `holdover_max_error`, and its `synced` and `state` entities, only
  describe the GPS itself. The node's
  state is the ntp client's. ntp_info shows it as `state`, `synchronized` and `source`, which reads
  "PPS0 (reference clock)".
- NMEA doesn't announce leap seconds, so the GPS always votes "no leap", as a chrony refclock without a leap
  source does. Arming a leap needs a majority of the agreeing sources. After the leap, the GPS is not a
  candidate until NMEA has renamed its seconds, which takes about 4 s.

### Several GPS modules

chrony accepts any number of `refclock` lines, and people do run two or three GPS modules on one server. The
modules are compared with each other, and one that goes wrong is outvoted. Here you add several `gps_pps`
entries with the same `ntp_id`, up to four. Each needs a separate `gps:` hub on a separate UART, and a
separate PPS pin. The client is built with exactly as many reference clock slots as there are, and each slot takes about 10 KB
of RAM.

```yaml
uart:
  - {id: uart_a, rx_pin: GPIO16, baud_rate: 9600}
  - {id: uart_b, rx_pin: GPIO5, baud_rate: 9600}
gps:
  - {id: gps_a, uart_id: uart_a}
  - {id: gps_b, uart_id: uart_b}
time:
  - platform: gps_pps
    id: clock_a             # PPS0
    gps_id: gps_a
    pps_pin: GPIO4
    ntp_id: ntp_time
  - platform: gps_pps
    id: clock_b             # PPS1
    gps_id: gps_b
    pps_pin: GPIO35
    ntp_id: ntp_time
  - platform: ntp
    id: ntp_time
    servers: [ntp1.example.com]
binary_sensor:
  - platform: gps_pps
    gps_pps_id: clock_b     # with several, each entity platform names its clock
    fix: {name: "GPS B fix"}
```

Each module is a separate time platform entry, as with two of any ESPHome platform. It is not a list inside one
entry, like `wifi:`'s `networks:`, because each module comes with a hub, a pin, options and entities, which
refer to it by ID. Two modules on their own can only tell that they disagree, because there is no majority. A
server or a third module decides which one is wrong. The log and ntp_info name each module by its reference ID.

## Simulated results

These come from `tests/gps_pps`, with the crystal at +20 ppm and 2 µs of gaussian capture jitter:

| Scenario | Result |
| --- | --- |
| clean, 10 min | locked within 15 s; max \|err\| 3.4 µs; frequency +20.08 ppm on the sensor, chronyd's sign (true +20.00; the core's correction is -20.08); fit sd 2.1 µs |
| 3 µs jitter, a 200 µs spike every 37 s, a glitch edge every 53 s | max \|err\| 4.8 µs; 24 outliers and 17 glitches dropped |
| missing edges (2 in a row, and one every 29 s), missing NMEA every 7 s | stays locked, max \|err\| < 5 µs |
| NMEA before the edge (`before_pulse`) | locked, < 5 µs |
| wrong `nmea_order` for the module | locked, but exactly 1 s off. This can't be detected from the streams: set it per module |
| leap second (NMEA one behind from then on) | relabel after 3 s, one 1 s step, locked again |
| fix lost at 5 min | holdover, actual error within the bound, `no fix` after 320 s (200 µs bound in the test) |
| PPS wire lost for 38 min | holdover, `no pps`; locked again within 20 s of its return |
| week-rollover date (1024 weeks back) | never labels |

These numbers are simulated and cover the logic only. gps_pps has also run for days on an ESP32-P4 GPS node.
In the [accuracy run](../../docs/accuracy.md#on-hardware-2026-12-05-to-12-07), that node's once-a-second pulse
had a median error of about 20 µs against an independent GPS PPS reference.

## See Also

- [ntp](../ntp/README.md): the client that a gps_pps can be a reference clock of
- [ntp_server](../ntp_server/README.md): serving this clock
- ESPHome's [GPS](https://esphome.io/components/gps/) and [UART](https://esphome.io/components/uart/)
  components
- [chrony.conf's refclock](https://chrony-project.org/doc/4.6/chrony.conf.html#refclock), whose options these
  follow

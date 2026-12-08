# ntp_info: the ntp client's statistics as entities

Part of the [esphome-ntp README](../../README.md) documentation.

The `ntp_info` sensor, text sensor and binary sensor platforms provide the entities of the
[ntp](../ntp/README.md) client, which has none itself. They show the client's state, source and modes,
and the values that `chronyc tracking` and `chronyc sources` show for chrony. Displays and Home Assistant can
read them by ID or as entities, without linking against this library's code.

ntp_info works like ESPHome's `wifi_info` and `openthread_info`: it has platforms only, and no block of its
own. Every entity is optional, and only the configured ones are built and published. ntp_info only reads the
client, so adding it changes nothing in how the client polls, selects or steers. It needs an `ntp` time
platform, and runs on ESP32 (ESP-IDF) and on the host.

```yaml
# Example configuration entry
external_components:
  - source: github://Gunni/esphome-ntp@v0.1.0
    components: [ntp, ntp_info]

time:
  - platform: ntp
    id: ntp_time
    servers:
      - ntp.example.com

sensor:
  - platform: ntp_info
    last_offset:
      name: NTP last offset
    sources:
      - server: 0
        reach:
          name: NTP server 0 reach

text_sensor:
  - platform: ntp_info
    state:
      name: NTP state

binary_sensor:
  - platform: ntp_info
    synchronized:
      name: NTP synchronized
```

## Configuration variables

These are the same for all three platforms:

- **ntp_id** (*Optional*, [ID](https://esphome.io/guides/configuration-types/#id)): The ntp client to read.
  Defaults to the config's ntp client. A config has at most one.
- **update_interval** (*Optional*, [Time](https://esphome.io/guides/configuration-types/#time)): How often the
  entities of this platform entry are published. Defaults to `60s`. `state`, `source`, `synchronized`
  and `paused` are also published as soon as the client's state changes.
- **sources** (*Optional*, list): Entities for each server. Each entry has:
  - **server** (**Required**, int): The server's place in the client's `servers:`, counted from 0, from 0 to
    7. The servers that DHCP offers (`dhcp: true`) come after the listed ones. A place past the listed servers
    plus `dhcp_max_servers` is a config error. Each server may appear at most once per platform entry.
  - The per-server entities of that platform, listed below.
- **id** (*Optional*, [ID](https://esphome.io/guides/configuration-types/#id)): The ID of this platform entry,
  which is a separate polling component.

Each entity takes all the options of its kind: [Sensor](https://esphome.io/components/sensor/),
[Text Sensor](https://esphome.io/components/text_sensor/) or
[Binary Sensor](https://esphome.io/components/binary_sensor/). That includes `device_id`, see
[Sub-devices](#sub-devices-grouping-the-entities-in-home-assistant). Times are in seconds, and offsets have nine
decimals. [What is published](#what-is-published) explains each value.

### Sensor

- **stratum** (*Optional*): The stratum of this clock.
- **system_time** (*Optional*): The part of the last correction still being slewed out, in s.
- **last_offset** (*Optional*): This clock minus the servers at the last update, in s.
- **rms_offset** (*Optional*): The RMS of the offsets, in s.
- **frequency** (*Optional*): The oscillator's error, in ppm (positive: fast).
- **residual_frequency** (*Optional*): The last measured frequency minus the one taken, in ppm.
- **skew** (*Optional*): The frequency's error bound, in ppm.
- **root_delay** (*Optional*): The round trip to the stratum-1 source, in s.
- **root_dispersion** (*Optional*): The dispersion to the stratum-1 source, in s.
- **clock_update_interval** (*Optional*): The time between the last two clock updates, in s.
- **estimated_error** (*Optional*): The clock's error bound now, in s.
- **jitter** (*Optional*): The selected server's jitter, in s.
- **delay** (*Optional*): The round trip to the selected server, in s.
- **poll_interval** (*Optional*): The selected server's poll interval, in s.
- Per server, under `sources:`:
  - **stratum** (*Optional*): The server's stratum.
  - **poll** (*Optional*): The poll exponent (6 = 64 s).
  - **poll_interval** (*Optional*): The poll interval, in s.
  - **reach** (*Optional*): The reach register as a number (255: the last 8 polls answered).
  - **last_rx** (*Optional*): The time since the server's last valid reply, in s.
  - **offset** (*Optional*): The last sample's offset, adjusted for slews since, in s.
  - **measured_offset** (*Optional*): The last sample's offset as measured, in s.
  - **error** (*Optional*): That sample's margin of error, in s.

### Text Sensor

- **reference_id** (*Optional*): The reference ID and the selected server's name.
- **reference_time** (*Optional*): The last clock update, as a timestamp. It is meant for debugging only,
  because it gets a new state on every clock update.
- **leap_status** (*Optional*): `Normal`, `Insert second`, `Delete second`, `Not synchronised`.
- **state** (*Optional*): `unsynced`, `syncing`, `synced`, `holdover`.
- **source** (*Optional*): The selected source, or `none`.
- Per server, under `sources:`:
  - **mode** (*Optional*): `server`.
  - **state** (*Optional*): `selected`, `candidate`, `falseticker`, `unusable`, `unreachable`, `loop`, `none`.
  - **address** (*Optional*): The name from `servers:`, or a DHCP server's address.
  - **reach** (*Optional*): The reach register in octal, like chronyc's (`377`).

### Binary Sensor

- **synchronized** (*Optional*): On while synced or in holdover.
- **paused** (*Optional*): On while paused (`ntp.pause` / `ntp.resume`).
- Per server, under `sources:`:
  - **reachable** (*Optional*): On when one of the last 8 polls was answered.
  - **selected** (*Optional*): On while the clock follows this server.

## All entities

Here is every entity, for one server:

```yaml
sensor:
  - platform: ntp_info
    ntp_id: ntp_time
    update_interval: 60s
    stratum: {name: "NTP stratum"}
    system_time: {name: "NTP system time"}
    last_offset: {name: "NTP last offset"}
    rms_offset: {name: "NTP RMS offset"}
    frequency: {name: "NTP frequency"}
    residual_frequency: {name: "NTP residual freq"}
    skew: {name: "NTP skew"}
    root_delay: {name: "NTP root delay"}
    root_dispersion: {name: "NTP root dispersion"}
    clock_update_interval: {name: "NTP update interval"}
    estimated_error: {name: "NTP estimated error"}
    jitter: {name: "NTP jitter"}
    delay: {name: "NTP delay"}
    poll_interval: {name: "NTP poll interval"}
    sources:
      - server: 0
        stratum: {name: "NTP server 0 stratum"}
        poll: {name: "NTP server 0 poll"}
        poll_interval: {name: "NTP server 0 poll interval"}
        reach: {name: "NTP server 0 reach"}
        last_rx: {name: "NTP server 0 last rx"}
        offset: {name: "NTP server 0 offset"}
        measured_offset: {name: "NTP server 0 measured offset"}
        error: {name: "NTP server 0 error"}

text_sensor:
  - platform: ntp_info
    reference_id: {name: "NTP reference ID"}
    reference_time: {name: "NTP reference time"}
    leap_status: {name: "NTP leap status"}
    state: {name: "NTP state"}
    source: {name: "NTP source"}
    sources:
      - server: 0
        mode: {name: "NTP server 0 mode"}
        state: {name: "NTP server 0 state"}
        address: {name: "NTP server 0 address"}
        reach: {name: "NTP server 0 reach (octal)"}

binary_sensor:
  - platform: ntp_info
    synchronized: {name: "NTP synced"}
    paused: {name: "NTP paused"}
    sources:
      - server: 0
        reachable: {name: "NTP server 0 reachable"}
        selected: {name: "NTP server 0 selected"}
```

## What is published

Each platform entry is a small polling component with a separate `update_interval`. A number that doesn't exist
yet is published as unknown (NaN). That is the case before the first update, and for the root delay while the
client is not synchronized. The reference time is not published until the first update. Text states are sent
when they change. `state`, `source`, `synchronized` and `paused`
are also sent as soon as the client's state changes.

`reference_time` is meant for debugging only. It changes on every clock update, so every update sends a new
state. That makes a Home Assistant logbook entry, and a line in the device log at `VERBOSE`.

The first table follows `chronyc tracking` line by line. Units and signs are the same as chronyc's, see
[its manual](https://chrony-project.org/doc/4.6/chronyc.html). Times are in seconds with nine decimals. They are
durations, so Home Assistant can show them in ms or µs.

| chronyc tracking | entity | what is published |
| --- | --- | --- |
| Reference ID | text `reference_id` | `C0000201 (ntp.example.com)`: the id in hex and, in brackets, the selected server's name from `servers:` (its address for a DHCP server; chronyc shows a reverse-DNS name, the client has none). The id is what a server synchronised to this device would send: the selected server's IPv4 address, or the first 4 bytes of the MD5 of its IPv6 address. `00000000 ()` without a reference |
| Stratum | sensor `stratum` | the selected server's + 1; 16 while not synchronised (chronyc: 0) |
| Ref time (UTC) | text `reference_time` | the last clock update as `2026-11-29T17:43:27Z` (ISO 8601, a timestamp in Home Assistant; chronyc prints `Sun Nov 29 17:43:27 2026`). Debugging only: a new state on every clock update |
| System time | sensor `system_time` | s, signed: this clock minus NTP time, the part of the last correction that is still being slewed out. chronyc prints it unsigned with "fast / slow of NTP time": positive is fast |
| Last offset | sensor `last_offset` | s: this clock minus the servers at the last update; "a positive value indicates the local time [...] was ahead of the time sources" |
| RMS offset | sensor `rms_offset` | s: the root of the mean of the squared offsets of slewed updates (the plain mean over the first 10, then an exponential average with gain 0.1) |
| Frequency | sensor `frequency` | ppm, signed: "the rate by which the system's clock would be wrong if chronyd was not correcting it". chronyc prints it unsigned with "slow / fast"; the sign is chronyd's (`client.c` prints a positive value as "fast"): positive is fast, so chronyc's "27.166 ppm slow" is -27.166 |
| Residual freq | sensor `residual_frequency` | ppm, with the frequency's sign: the frequency measured at the last update minus the one taken (the frequency taken is the Kalman update of the one before towards the measured one) |
| Skew | sensor `skew` | ppm: the error bound of the frequency |
| Root delay | sensor `root_delay` | s: the selected server's root delay plus the delay to it |
| Root dispersion | sensor `root_dispersion` | s: the total to the stratum-1 source (the selected server's plus this hop's, with no minimum per hop) |
| Update interval | sensor `clock_update_interval` | s between the last two clock updates (`update_interval` is how often the entities are published) |
| Leap status | text `leap_status` | `Normal`, `Insert second`, `Delete second`, `Not synchronised` |

These values are not in `chronyc tracking`. The client reports them itself:

| entity | what is published |
| --- | --- |
| sensor `estimated_error` | s: the clock's error bound now (unknown before the first update) |
| sensor `jitter`, `delay`, `poll_interval` | s: the selected server's jitter, round trip and poll interval (unknown while none is selected) |
| text `state` | the sync state: `unsynced`, `syncing`, `synced`, `holdover` (`unsynced` while disabled) |
| text `source` | the selected server: its name from `servers:`, or `<address> (DHCP)`; `none` |
| binary `synchronized` | synced or in holdover |
| binary `paused` | the operating mode (`ntp.pause` / `ntp.resume`), apart from the sync state as in chrony |

The next table follows `chronyc sources` column by column. These entities are set per server, under
`sources:`:

| chronyc sources | entity | what is published |
| --- | --- | --- |
| M (mode) | text `mode` | `server` (chronyc `^`). The client has no peers (`=`). A reference clock (`#`: a gps_pps with `ntp_id`) has no per-source entities yet: the `source` and `reference_id` texts name it while it is followed, and the client's log says when it is a candidate or a falseticker |
| S (state) | text `state` | the table below |
| Name/IP address | text `address` | the name from `servers:`, or the address of a DHCP server |
| Stratum | sensor `stratum` | the server's, from its last valid reply |
| Poll | sensor `poll` | the exponent, as chronyc shows it (6 = 64 s); `poll_interval` is the same in seconds |
| Reach | text `reach`, sensor `reach` | the text is octal like chronyc's (`377`: the last 8 polls answered), the sensor the same register as a number (255) |
| LastRx | sensor `last_rx` | s since the server's last valid reply |
| Last sample, adjusted | sensor `offset` | s: the last reply's offset, "adjusted to allow for any slews applied to the local clock since"; "positive offsets indicate that the local clock is ahead of the source" |
| Last sample, in brackets | sensor `measured_offset` | s: the offset as measured when the reply came |
| Last sample, +/- | sensor `error` | s: the margin of error of that sample, its root distance |

| server `state` | chronyc S | meaning |
| --- | --- | --- |
| `selected` | `*` | the clock follows it |
| `candidate` | `+` or `-` | agrees with the selected one (not available: whether it was combined, which the client doesn't keep per server) |
| `falseticker` | `x` | answers, but disagrees with the others |
| `unusable` | `?` | too few samples (under 3), a root distance over 3 s, or a jitter over 1 s (the log says which, see [What the log says](../ntp/README.md#what-the-log-says)) |
| `unreachable` | `?` | none of the last 8 polls was answered (also: its name doesn't resolve, or it answers only with a KoD DENY / RSTR), so it is not selectable (chronyc's `S`) |
| `loop` | | its latest reply says it is synchronised to this device: no samples from it while that lasts |
| `none` | | no server in that place |

Not available: chronyc's `~` state (too variable), because the client has no test for it.

## Sub-devices: grouping the entities in Home Assistant

With every entity configured, the node's entity list in Home Assistant gets long. ESPHome's sub-devices
(`esphome: devices:`) can split it up. Each ntp_info entity takes ESPHome's `device_id:`, like any other entity.
There is no `device_id` for a whole platform entry or a whole source. Nothing goes to a sub-device unless the
config says so. An entity's name is then its name on that device. For example, an entity named "Offset" shows
up in Home Assistant as "NTP server ha.local Offset". The same name may be used on two devices.

This example groups the entities the way chronyc does. The clock (`chronyc tracking`) gets one device, and
each server (`chronyc sources`) gets one device:

```yaml
esphome:
  devices:
    - {id: ntp_clock, name: "NTP clock", relation: child}
    - {id: ntp_ha, name: "NTP server ha.local", relation: child}
    - {id: ntp_pool, name: "NTP server 2.is.pool", relation: child}

time:
  - platform: ntp
    id: ntp_time
    servers:
      - ha.local
      - {address: 2.is.pool.ntp.org, min_poll: 6}

sensor:
  - platform: ntp_info
    last_offset: {name: "Last offset", device_id: ntp_clock}
    estimated_error: {name: "Estimated error", device_id: ntp_clock}
    sources:
      - server: 0
        offset: {name: "Offset", device_id: ntp_ha}
      - server: 1
        offset: {name: "Offset", device_id: ntp_pool}

text_sensor:
  - platform: ntp_info
    state: {name: "State", device_id: ntp_clock}
    source: {name: "Source", device_id: ntp_clock}
    sources:
      - server: 0
        state: {name: "State", device_id: ntp_ha}
      - server: 1
        state: {name: "State", device_id: ntp_pool}

binary_sensor:
  - platform: ntp_info
    synchronized: {name: "Synchronized", device_id: ntp_clock}
```

Home Assistant then shows three devices beside the node, each with a short list. "NTP clock" has the last
offset, estimated error, state, source and synchronized. "NTP server ha.local" and "NTP server 2.is.pool" each
have an offset and a state. To put all the servers on one device, give every server entity the same
`device_id`.

A reference clock's entities belong to gps_pps, which has separate platforms. Each of them also takes
ESPHome's `device_id:`, for example to put them on an "NTP reference clock" device.

Sub-devices don't nest. In ESPHome 2026.11 a device has an ID, a name, an area and its `relation` to the node
(`via` or `child`, in `esphome: devices:` and in the API's `DeviceInfo`). It has no parent device. So a server's
device can't sit under an "NTP servers" device. Each one hangs off the node.

## See Also

- [ntp](../ntp/README.md): the client these entities read
- [gps_pps](../gps_pps/README.md): a reference clock's entities
- ESPHome's [sub-devices](https://esphome.io/components/esphome/#sub-devices) and
  [wifi_info](https://esphome.io/components/text_sensor/wifi_info/)
- [chronyc](https://chrony-project.org/doc/4.6/chronyc.html): `tracking` and `sources`

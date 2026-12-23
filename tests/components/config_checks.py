#!/usr/bin/env python3
"""Config validation cases: configs that must be refused (with a given message) or accepted.

  python3 tests/components/config_checks.py

Each case is a small host config run through `esphome config`; the compile tests (build.py) only cover valid
configs. A case can also name texts the generated main.cpp, defines.h or build file must hold
(`esphome compile --only-generate`).
Needs ESPHome (found like build.py finds it). The configs go to build/component-tests/checks/.
"""

from __future__ import annotations

import argparse
import concurrent.futures
import os
from pathlib import Path
import shutil
import subprocess
import sys

from build import BASES, COMPONENTS, OUT, esphome_cmd

HEADER = (
    "esphome:\n  name: {name}\n\n{base}"
    "\nlogger:\n\nnetwork:\n\nexternal_components:\n  - source:\n      type: local\n"
    "      path: {components}\n    components: [ntp, ntp_server, gps_pps, ntp_info]\n\n"
)
NTP = "time:\n  - platform: ntp\n"
# Two GPS hubs, each on a separate UART, with a gps_pps each: reference clocks of one ntp client. The
# second one's options come after it.
TWO_GPS = (
    "uart:\n  - id: uart_a\n    rx_pin: GPIO16\n    baud_rate: 9600\n"
    "  - id: uart_b\n    rx_pin: GPIO17\n    baud_rate: 9600\n\n"
    "gps:\n  - id: gps_a\n    uart_id: uart_a\n  - id: gps_b\n    uart_id: uart_b\n\n"
    "time:\n  - platform: ntp\n    id: ntp_time\n"
    "  - platform: gps_pps\n    id: clock_a\n    gps_id: gps_a\n    pps_pin: GPIO4\n"
    "    set_system_time: false\n    ntp_id: ntp_time\n{first}"
    "  - platform: gps_pps\n    id: clock_b\n    gps_id: gps_b\n    pps_pin: GPIO5\n"
    "    set_system_time: false\n    ntp_id: ntp_time\n{second}"
)
# A GPS hub on a UART, and gps_pps on it (ESP32 only).
GPS = (
    "uart:\n  rx_pin: GPIO16\n  baud_rate: 9600\n\ngps:\n  id: gps_module\n\n"
    "time:\n  - platform: gps_pps\n    id: gps_clock\n    pps_pin: GPIO4\n"
)

# An Ethernet PHY (ESP32 only), for DHCP's NTP servers.
ETHERNET = (
    "ethernet:\n  type: LAN8720\n  mdc_pin: GPIO23\n  mdio_pin: GPIO18\n"
    "  clk:\n    mode: CLK_EXT_IN\n    pin: GPIO0\n\n"
)

# Build flags, in a package as the header already has `esphome:`.
FLAGS = "packages:\n  flags:\n    esphome:\n      build_flags: [{flags}]\n\n"

# ESP32 with Arduino: the package needs ESP-IDF's lwIP there. Cases named "arduino-..." build on it.
ARDUINO_BASE = "esp32:\n  board: esp32dev\n  framework:\n    type: arduino\n"

# Sub-devices for ntp_info's entities, in a package as the header already has `esphome:`.
DEVICES = (
    "packages:\n  devices:\n    esphome:\n      devices:\n"
    "        - {id: ntp_clock, name: NTP clock, relation: child}\n"
    "        - {id: ntp_servers, name: NTP servers, relation: child}\n"
    "        - {id: ntp_ha, name: NTP server ha.local, relation: child}\n\n"
    "time:\n  - platform: ntp\n    servers: [ha.local, 192.0.2.1]\n\n"
)

# Cases named "old-esphome-..." run with ESPHome reporting this version, below the minimum the components need.
# The runner starts the interpreter that runs the esphome command (its script header names it, else this one) and
# sets the version before esphome reads it, so each case shows that the schema of one platform refuses an old release.
OLD_ESPHOME = "2026.11.3"
OLD_ESPHOME_RUNNER = (
    "import sys\n"
    "import esphome.const\n"
    "esphome.const.__version__ = sys.argv.pop(1)\n"
    "from esphome.__main__ import main\n"
    "sys.exit(main())\n"
)
OLD_ESPHOME_ERROR = "This component requires at least ESPHome version 2026.12.0"


def esphome_python() -> str:
    """The Python interpreter that runs the esphome command: the one its script header names, else this one.

    Header forms: "#!/path/python3" gives that path; "#!/usr/bin/env python3" gives the token after env; a header
    naming another program, such as "#!/bin/sh" in a pip wrapper for a long venv path, gives this interpreter.
    """
    script = shutil.which(esphome_cmd())
    if script:
        with Path(script).open("rb") as f:
            head = f.readline().decode("utf-8", "replace").strip()
        tokens = head[2:].split() if head.startswith("#!") else []
        if tokens and Path(tokens[0]).name == "env" and len(tokens) > 1:
            tokens = tokens[1:]
        if tokens and Path(tokens[0]).name.startswith("python"):
            found = shutil.which(tokens[0])
            if found:
                return found
    return sys.executable


# (name, the config: the body of a `time: - platform: ntp` entry, or a whole config after the header when it
# doesn't start with an indent; the error expected (None: accepted); a text the accepted config must show,
# e.g. a warning (None: anything)). A config with `gps` or `dhcp` builds for ESP32, else for the host. A case named
# "host-..." always builds for the host, one named "arduino-..." for ESP32 with Arduino.
CASES: list[tuple[str, str, str | None, str | None]] = [
    # The README forms of ntp.pause and ntp.resume with one client: no ID, an empty value, an empty map.
    (
        "pause-resume-no-id",
        (
            "time:\n  - platform: ntp\n    servers: [192.0.2.1]\n\ninterval:\n  - interval: 1h\n    then:\n"
            "      - ntp.pause\n      - ntp.pause:\n      - ntp.pause: {}\n"
            "      - ntp.resume\n      - ntp.resume:\n      - ntp.resume: {}\n"
        ),
        None,
        None,
    ),
    (
        "pause-resume-id",
        (
            "time:\n  - platform: ntp\n    id: ntp_time\n    servers: [192.0.2.1]\n\ninterval:\n  - interval: 1h\n    then:\n"
            "      - ntp.pause: ntp_time\n      - ntp.resume:\n          id: ntp_time\n"
        ),
        None,
        None,
    ),
    # With two clients an action needs the ID.
    (
        "pause-no-id-two-clients",
        (
            "time:\n  - platform: ntp\n    id: ntp_a\n    servers: [192.0.2.1]\n  - platform: ntp\n    id: ntp_b\n    servers: [192.0.2.2]\n\n"
            "interval:\n  - interval: 1h\n    then:\n      - ntp.pause\n"
        ),
        "Too many candidates found for 'id' type 'ntp::NTPClient'",
        None,
    ),
    # ESPHome's wifi turns DHCP's NTP servers off on every connect: dhcp is Ethernet only.
    (
        "dhcp-wifi",
        "wifi:\n  ssid: x\n  password: xxxxxxxx\n\n" + NTP + "    dhcp: true\n",
        "dhcp: true can't work with `wifi:`",
        None,
    ),
    (
        "dhcp-ethernet",
        ETHERNET + NTP + "    dhcp: true\n",
        None,
        None,
    ),
    # A server's max_poll under the platform's min_poll.
    (
        "poll-range-effective",
        "    min_poll: 8\n    max_poll: 10\n    servers:\n      - address: 192.0.2.1\n        max_poll: 6\n",
        "max_poll 6 is under min_poll 8",
        None,
    ),
    # ... and the mirror case, a server min_poll above the platform's max_poll: refused too, not raised.
    (
        "poll-range-raised",
        "    max_poll: 6\n    servers:\n      - address: 192.0.2.1\n        min_poll: 8\n",
        "max_poll 6 is under min_poll 8",
        None,
    ),
    (
        "poll-range-server-both",
        (
            "    max_poll: 6\n    servers:\n      - address: 192.0.2.1\n        min_poll: 8\n"
            "        max_poll: 9\n"
        ),
        None,
        None,
    ),
    # The pool check ignores case and the trailing dot.
    (
        "pool-case-dot",
        "    servers:\n      - address: 0.Pool.NTP.org.\n        min_poll: 4\n",
        "be kind to the pool",
        None,
    ),
    # ... and is about names under pool.ntp.org only.
    (
        "pool-other-name",
        "    servers:\n      - address: mypool.ntp.org\n        min_poll: 4\n",
        None,
        None,
    ),
    # holdover and max_error of 0 would leave no holdover at all (unsynced at the first tick without a source);
    # 0 is not "off" here as it is for max_step.
    (
        "holdover-zero",
        "    holdover: 0s\n    servers:\n      - 192.0.2.1\n",
        "holdover must be more than 0",
        None,
    ),
    # holdover is a 32-bit count of milliseconds in the C++ setter: at most 49 days.
    (
        "holdover-over",
        "    holdover: 50d\n    servers:\n      - 192.0.2.1\n",
        "holdover is at most 49 days",
        None,
    ),
    (
        "holdover-most",
        "    holdover: 49d\n    servers:\n      - 192.0.2.1\n",
        None,
        None,
    ),
    (
        "max-error-zero",
        "    max_error: 0s\n    servers:\n      - 192.0.2.1\n",
        "max_error must be more than 0",
        None,
    ),
    # More agreeing sources asked for than the client can ever have: it would never synchronise.
    (
        "min-sources-over",
        "    min_sources: 2\n    servers:\n      - 192.0.2.1\n",
        "min_sources 2 is more than the 1 source",
        None,
    ),
    # A reference clock is a source too ...
    (
        "min-sources-refclock",
        GPS + "    set_system_time: false\n    ntp_id: ntp_time\n"
        "  - platform: ntp\n    id: ntp_time\n    min_sources: 2\n    servers:\n      - 192.0.2.1\n",
        None,
        None,
    ),
    # ... unless it is noselect: it is not in the selection.
    (
        "min-sources-noselect",
        GPS + "    set_system_time: false\n    ntp_id: ntp_time\n    noselect: true\n"
        "  - platform: ntp\n    id: ntp_time\n    min_sources: 2\n    servers:\n      - 192.0.2.1\n",
        "min_sources 2 is more than the 1 source",
        None,
    ),
    # The families come from `network:`: IPv6 is off unless turned on.
    (
        "ipv6-literal-off",
        "    servers:\n      - 2001:db8::123\n",
        "is an IPv6 address, but IPv6 is off",
        None,
    ),
    # ntp and gps_pps can't both steer the system clock.
    (
        "two-system-clocks",
        GPS + "  - platform: ntp\n    servers:\n      - ntp.example.com\n",
        "set_system_time",
        None,
    ),
    (
        "one-system-clock",
        GPS
        + "  - platform: ntp\n    set_system_time: false\n    servers:\n      - ntp.example.com\n",
        None,
        None,
    ),
    # gps_pps as a reference clock of the ntp client: the client then needs no server, sets the system
    # clock alone, and is what ntp_server serves.
    (
        "refclock",
        GPS
        + "    set_system_time: false\n    ntp_id: ntp_time\n    trust: true\n    refid: GPS\n"
        "    poll: 3\n    filter: 16\n"
        "  - platform: ntp\n    id: ntp_time\n\nntp_server:\n  ntp_id: ntp_time\n",
        None,
        None,
    ),
    # A reference clock's `poll` and `filter` are the client's: only with ntp_id; the filter holds 64.
    (
        "refclock-poll-no-client",
        GPS
        + "    poll: 4\n  - platform: ntp\n    set_system_time: false\n    servers:\n      - ntp.example.com\n",
        "only for a reference clock of an ntp client",
        None,
    ),
    (
        "refclock-filter-range",
        GPS + "    set_system_time: false\n    ntp_id: ntp_time\n    filter: 65\n"
        "  - platform: ntp\n    id: ntp_time\n",
        "value must be at most 64",
        None,
    ),
    # `min_samples` / `max_samples`: 0 and up (the core clamps them).
    (
        "server-max-samples-range",
        "    servers:\n      - address: ntp.example.com\n        max_samples: -1\n",
        "value must be at least 0",
        None,
    ),
    (
        "server-samples-large",
        "    servers:\n      - address: ntp.example.com\n        min_samples: 100\n        max_samples: 100\n",
        None,
        None,
    ),
    # `filter` on a server: 0 (off) to 16.
    (
        "server-filter-range",
        "    servers:\n      - address: ntp.example.com\n        filter: 17\n",
        "value must be at most 16",
        None,
    ),
    # With ntp_id, set_system_time defaults to false (the client sets the system clock); true is refused.
    (
        "refclock-systime-default",
        GPS
        + "    ntp_id: ntp_time\n  - platform: ntp\n    id: ntp_time\n    servers:\n      - ntp.example.com\n",
        None,
        "set_system_time: false",
    ),
    (
        "refclock-system-time",
        GPS + "    ntp_id: ntp_time\n    set_system_time: true\n"
        "  - platform: ntp\n    id: ntp_time\n    servers:\n      - ntp.example.com\n",
        "set set_system_time: false here",
        None,
    ),
    (
        "refclock-no-client",
        GPS
        + "    prefer: true\n  - platform: ntp\n    set_system_time: false\n    servers:\n      - ntp.example.com\n",
        "only for a reference clock of an ntp client",
        None,
    ),
    (
        "refclock-served-twice",
        GPS + "    set_system_time: false\n    ntp_id: ntp_time\n"
        "  - platform: ntp\n    id: ntp_time\n\nntp_server:\n  ntp_id: ntp_time\n  gps_pps_id: gps_clock\n",
        "is a reference clock of the ntp client",
        None,
    ),
    # Several reference clocks on one client: each a different reference ID.
    (
        "refclocks-same-refid",
        TWO_GPS.format(first="    refid: GPS\n", second="    refid: GPS\n"),
        "refid GPS is the reference ID of 2 reference clocks",
        None,
    ),
    (
        "refclocks-refid-taken",
        TWO_GPS.format(first="    refid: PPS1\n", second=""),
        "refid PPS1 is the reference ID of 2 reference clocks",
        None,
    ),
    # ntp_server has no refid or precision: they are the gps_pps's.
    (
        "server-no-refid",
        GPS + "\nntp_server:\n  gps_pps_id: gps_clock\n  refid: GPS\n",
        "[refid] is an invalid option",
        None,
    ),
    # A client with nothing to follow (a gps_pps beside it is not its reference clock without ntp_id).
    (
        "no-source",
        GPS + "  - platform: ntp\n    set_system_time: false\n",
        "give at least one server",
        None,
    ),
    # The fit never gets below the precision, so a precision above lock_max_jitter never locks.
    (
        "precision-above-jitter",
        GPS + "    capture_precision: 20us\n",
        "capture_precision (20 us) is above lock_max_jitter (10 us)",
        None,
    ),
    (
        "precision-just-over",
        GPS + "    capture_precision: 11us\n    lock_max_jitter: 10us\n",
        "capture_precision (11 us) is above lock_max_jitter (10 us)",
        None,
    ),
    (
        "precision-equals-jitter",
        GPS + "    capture_precision: 10us\n    lock_max_jitter: 10us\n",
        None,
        None,
    ),
    (
        "precision-with-jitter",
        GPS + "    capture_precision: 20us\n    lock_max_jitter: 20us\n",
        None,
        None,
    ),
    # A precision of 0 gives the fit weights that divide by 0.
    (
        "precision-zero",
        GPS + "    capture_precision: 0us\n",
        "value must be at least 1us",
        None,
    ),
    (
        "precision-minimum",
        GPS + "    capture_precision: 1us\n",
        None,
        None,
    ),
    # The NMEA time comes once a second. A timeout under 2 s (1 s plus margin) can leave edges untrusted.
    (
        "nmea-timeout-zero",
        GPS + "    nmea_timeout: 0s\n",
        "value must be at least 2s",
        None,
    ),
    (
        "nmea-timeout-just-under",
        GPS + "    nmea_timeout: 1999ms\n",
        "value must be at least 2s",
        None,
    ),
    (
        "nmea-timeout-minimum",
        GPS + "    nmea_timeout: 2s\n",
        None,
        None,
    ),
    # ESPHome's `time: platform: gps` on gps_pps's hub would never see an update.
    (
        "gps-time-same-hub",
        GPS + "  - platform: gps\n    gps_id: gps_module\n",
        "gps_pps on one gps hub",
        None,
    ),
    # ntp_info: ESPHome's per-entity `device_id`: the same name on two sub-devices is no clash ...
    (
        "info-device-names",
        DEVICES + "sensor:\n  - platform: ntp_info\n"
        "    sources:\n      - server: 0\n        offset: {name: Offset, device_id: ntp_ha}\n"
        "      - server: 1\n        offset: {name: Offset, device_id: ntp_servers}\n",
        None,
        None,
    ),
    # ... and on one device it still is.
    (
        "info-device-names-clash",
        DEVICES + "sensor:\n  - platform: ntp_info\n"
        "    sources:\n      - server: 0\n        offset: {name: Offset, device_id: ntp_servers}\n"
        "      - server: 1\n        offset: {name: Offset, device_id: ntp_servers}\n",
        "Duplicate sensor entity with name 'Offset' found on device 'ntp_servers'",
        None,
    ),
    # With an ESPHome older than the README names, each component refuses the config by itself.
    (
        "old-esphome-ntp",
        "    servers: [192.0.2.1]\n",
        OLD_ESPHOME_ERROR,
        None,
    ),
    (
        "old-esphome-ntp-server",
        "ntp_server:\n  local_stratum: 10\n",
        OLD_ESPHOME_ERROR,
        None,
    ),
    (
        "old-esphome-gps-pps",
        GPS + "    set_system_time: false\n",
        OLD_ESPHOME_ERROR,
        None,
    ),
    (
        "old-esphome-ntp-info",
        "sensor:\n  - platform: ntp_info\n    offset: {name: Offset}\n",
        OLD_ESPHOME_ERROR,
        None,
    ),
    # ntp_info's `server:` names one of the client's servers: its `servers:` ...
    (
        "info-server-past",
        NTP + "    servers: [192.0.2.1, 192.0.2.2]\n\n"
        "sensor:\n  - platform: ntp_info\n    sources:\n      - server: 2\n        offset: {name: Offset}\n",
        "server 2 is not a server of",
        None,
    ),
    # ... then the ones DHCP may add after them ...
    (
        "info-server-dhcp",
        ETHERNET + NTP + "    servers: [192.0.2.1]\n    dhcp: true\n\n"
        "sensor:\n  - platform: ntp_info\n    sources:\n      - server: 2\n        offset: {name: Offset}\n",
        None,
        None,
    ),
    # ... up to dhcp_max_servers of them.
    (
        "info-server-dhcp-past",
        ETHERNET + NTP + "    servers: [192.0.2.1]\n    dhcp: true\n\n"
        "sensor:\n  - platform: ntp_info\n    sources:\n      - server: 3\n        offset: {name: Offset}\n",
        "and up to 2 from DHCP",
        None,
    ),
    # A device that isn't declared.
    (
        "info-device-unknown",
        DEVICES + "sensor:\n  - platform: ntp_info\n"
        "    stratum: {name: Stratum, device_id: ntp_nowhere}\n",
        "Couldn't find ID 'ntp_nowhere'",
        None,
    ),
    # Every component of the package refuses a framework it doesn't build on, not only the ntp platform.
    (
        "arduino-ntp-server",
        "ntp_server:\n  local_stratum: 10\n",
        "only available with framework(s) esp-idf, host",
        None,
    ),
    (
        "arduino-gps-pps",
        GPS,
        "only available with framework(s) esp-idf, host",
        None,
    ),
    # The NTP_DISABLE_IPV4 / _IPV6 defines (build flags, in a package as the header already has `esphome:`)
    # count in the family check: IPv4 off where `network:` has no IPv6 (its default), and both off, leave no
    # family. Both flag spellings, `-DNAME` and `-D NAME`.
    (
        "no-family-v4-off",
        FLAGS.format(flags="-DNTP_DISABLE_IPV4")
        + NTP
        + "    servers: [ntp.example.com]\n",
        "no address family left",
        None,
    ),
    (
        "no-family",
        FLAGS.format(flags="-D NTP_DISABLE_IPV4, -DNTP_DISABLE_IPV6=1")
        + NTP
        + "    servers: [ntp.example.com]\n",
        "no address family left",
        None,
    ),
    # ntp: poll limits and ranges, negative ppm, an IPv6 zone, dhcp on the host, too many sources, an address
    # family that is off, two ntp platforms.
    (
        "ppm-negative",
        "    max_frequency: -5ppm\n    servers: [192.0.2.1]\n",
        "must not be negative",
        None,
    ),
    (
        "server-ipv6-zone",
        "    servers: [fe80::1%eth0]\n",
        "no zone (%...) on IPv6 server addresses",
        None,
    ),
    (
        "poll-under-minimum",
        "    min_poll: 3\n    servers: [192.0.2.1]\n",
        "is under NTP",
        None,
    ),
    (
        "poll-max-over-limit",
        "    max_poll: 13\n    servers: [192.0.2.1]\n",
        "must be at most 12 (2^12 s)",
        None,
    ),
    (
        "poll-range-platform",
        "    min_poll: 8\n    max_poll: 7\n    servers: [192.0.2.1]\n",
        "max_poll must be >= min_poll",
        None,
    ),
    (
        "host-dhcp",
        "    dhcp: true\n",
        "dhcp is only supported on ESP32",
        None,
    ),
    (
        "sources-over",
        ETHERNET
        + NTP
        + "    dhcp: true\n    dhcp_max_servers: 2\n    servers: ["
        + ", ".join(f"192.0.2.{i}" for i in range(1, 9))
        + "]\n",
        "at most 8 sources (servers + dhcp_max_servers)",
        None,
    ),
    (
        "ipv4-literal-off",
        "packages:\n  v6:\n    network:\n      enable_ipv6: true\n    esphome:\n"
        "      build_flags: [-DNTP_DISABLE_IPV4]\n\n"
        + NTP
        + "    servers: [192.0.2.1]\n",
        "is an IPv4 address, but IPv4 is off",
        None,
    ),
    (
        "dhcp-no-ipv4",
        ETHERNET
        + "packages:\n  v6:\n    network:\n      enable_ipv6: true\n    esphome:\n"
        "      build_flags: [-DNTP_DISABLE_IPV4]\n\n" + NTP + "    dhcp: true\n",
        "dhcp: true needs IPv4",
        None,
    ),
    (
        "two-clients",
        (
            "time:\n  - platform: ntp\n    id: ntp_a\n    servers: [192.0.2.1]\n"
            "  - platform: ntp\n    id: ntp_b\n    servers: [192.0.2.2]\n"
        ),
        "only one `ntp` time platform is supported",
        None,
    ),
    # gps_pps: an invalid refid, and more reference clocks than one ntp client takes.
    (
        "refid-invalid",
        GPS + "    refid: TOOLONG\n",
        "refid is 1 to 4 printable ASCII characters",
        None,
    ),
    (
        "refclocks-too-many",
        GPS
        + "    set_system_time: false\n    ntp_id: ntp_time\n"
        + "".join(
            f"  - platform: gps_pps\n    id: gps_clock_{i}\n    pps_pin: GPIO{(13, 14, 15, 21)[i - 1]}\n"
            "    set_system_time: false\n    ntp_id: ntp_time\n"
            for i in range(1, 5)
        )
        + "  - platform: ntp\n    id: ntp_time\n",
        "at most 4 reference clocks on one ntp client",
        None,
    ),
    # ntp_info and ntp_server: a server listed twice under sources, and ntp_server without a source.
    (
        "info-server-twice",
        NTP + "    servers: [192.0.2.1]\n\n"
        "sensor:\n  - platform: ntp_info\n    sources:\n      - server: 0\n        offset: {name: Offset}\n"
        "      - server: 0\n        offset: {name: Offset 2}\n",
        "each server may be listed once",
        None,
    ),
    (
        "server-no-source",
        "ntp_server:\n  port: 123\n",
        "give at least one of gps_pps_id, ntp_id, local_stratum",
        None,
    ),
]


# (name, a whole config after the header, texts the generated main.cpp, defines.h or build file must hold).
GENERATED: list[tuple[str, str, list[str]]] = [
    # A reference clock's default reference ID: the first three
    # letters of the driver's name and the clock's index, PPS0, PPS1, ...; a refid given is kept. The
    # last two arguments: the defaults for `poll` and `filter`, 4 and 64.
    # The client is built with a slot for each of its reference clocks (the NTP_MAX_REFCLOCKS define).
    (
        "generated-refid-default",
        GPS + "    set_system_time: false\n    ntp_id: ntp_time\n"
        "  - platform: ntp\n    id: ntp_time\n",
        [
            "add_refclock(gps_clock->refclock(), false, false, false, false, 0x50505330, 4, 64)",
            "#define NTP_MAX_REFCLOCKS 1",
        ],
    ),
    (
        "generated-refid-two",
        TWO_GPS.format(first="", second="    poll: 5\n    filter: 32\n"),
        [
            "add_refclock(clock_a->refclock(), false, false, false, false, 0x50505330, 4, 64)",
            "add_refclock(clock_b->refclock(), false, false, false, false, 0x50505331, 5, 32)",
            "#define NTP_MAX_REFCLOCKS 2",
        ],
    ),
    (
        "generated-refid-given",
        TWO_GPS.format(first="    refid: GPS\n", second=""),
        ["0x47505300, 4, 64)", "0x50505331, 4, 64)"],
    ),
    # A server's `filter` (default 0), then its `min_samples` and `max_samples` (defaults 6
    # and 0) are the last arguments of add_server().
    (
        "generated-server-filter",
        NTP
        + "    servers:\n      - address: ntp.example.com\n        filter: 4\n      - 192.0.2.1\n",
        ["8, 4, 6, 0);", "8, 0, 6, 0);"],
    ),
    (
        "generated-server-samples",
        NTP
        + "    servers:\n      - address: ntp.example.com\n        min_samples: 3\n        max_samples: 1\n",
        ["8, 0, 3, 1);"],
    ),
    # The `prefer` of a server is the third argument of add_server() and its `iburst` the sixth. The options of a
    # reference clock are the second to fifth arguments of add_refclock(): `prefer`, `trust`, `require`, `noselect`.
    # Over the two clocks, prefer, trust and require each get a distinct pair of values, so a swap of two arguments
    # shows.
    (
        "generated-server-iburst",
        NTP
        + "    servers:\n      - address: ntp.example.com\n        prefer: true\n        iburst: false\n"
        "      - 192.0.2.1\n",
        [
            'add_server("ntp.example.com", 123, true, 6, 10, false, 8, 0, 6, 0);',
            'add_server("192.0.2.1", 123, false, 6, 10, true, 8, 0, 6, 0);',
        ],
    ),
    (
        "generated-refclock-opts",
        TWO_GPS.format(
            first="    prefer: true\n    trust: true\n",
            second="    prefer: true\n    require: true\n",
        ),
        [
            "add_refclock(clock_a->refclock(), true, true, false, false, 0x50505330, 4, 64)",
            "add_refclock(clock_b->refclock(), true, false, true, false, 0x50505331, 4, 64)",
        ],
    ),
    (
        "generated-clock-noselect",
        TWO_GPS.format(first="    noselect: true\n", second=""),
        [
            "add_refclock(clock_a->refclock(), false, false, false, true, 0x50505330, 4, 64)"
        ],
    ),
    # A standalone gps_pps (no ntp_id) has a refid too: what ntp_server sends while it serves it. Default PPS0,
    # the default for a first reference clock. It is no reference clock of a client: no slot.
    (
        "generated-refid-own",
        GPS + "\nntp_server:\n  gps_pps_id: gps_clock\n",
        ["gps_clock->set_refid(0x50505330);", "#define NTP_MAX_REFCLOCKS 0"],
    ),
    (
        "generated-refid-own-given",
        GPS + "    refid: GPS\n\nntp_server:\n  gps_pps_id: gps_clock\n",
        ["gps_clock->set_refid(0x47505300);"],
    ),
    # ntp_info's per-entity `device_id`: an entity goes to the device it names, on the platform entry
    # or under a source, and to the main device when it names none.
    (
        "generated-info-devices",
        "wifi:\n  ssid: x\n  password: xxxxxxxx\n\n"
        + DEVICES
        + "sensor:\n  - platform: ntp_info\n"
        "    stratum: {id: clock_stratum, name: Stratum, device_id: ntp_clock}\n"
        "    skew: {id: clock_skew, name: Skew}\n"
        "    sources:\n      - server: 0\n"
        "        offset: {id: ha_offset, name: Offset, device_id: ntp_ha}\n"
        "        stratum: {id: ha_stratum, name: Stratum}\n",
        [
            "clock_stratum->set_device_(ntp_clock);",
            "ha_offset->set_device_(ntp_ha);",
        ],
    ),
]


def generated_case(name: str, body: str, texts: list[str]) -> tuple[bool, str]:
    """One generated-code check: the report text and whether it passed."""
    out = OUT / "checks"
    path: Path = out / f"{name}.yaml"
    path.write_text(
        HEADER.format(
            name=f"check-{name}", base=BASES["esp32-idf"], components=COMPONENTS
        )
        + body,
        encoding="utf-8",
    )
    r = subprocess.run(
        [esphome_cmd(), "compile", "--only-generate", str(path)],
        capture_output=True,
        text=True,
        check=False,
    )
    build = out / ".esphome" / "build" / f"check-{name}"
    code = "".join(
        f.read_text(encoding="utf-8")
        for f in (
            build / "src" / "main.cpp",
            build / "src" / "esphome" / "core" / "defines.h",
            build / "CMakeLists.txt",
        )
        if f.is_file()
    )
    missing = [t for t in texts if t not in code]
    ok = r.returncode == 0 and not missing
    lines = [f"{'ok  ' if ok else 'FAIL'} {name}: generated code"]
    if not ok:
        lines.append((r.stdout + r.stderr)[-2000:])
        lines.append(f"not in main.cpp, defines.h or CMakeLists.txt: {missing}")
        lines.append("\n".join(x for x in code.splitlines() if "add_refclock" in x))
    return ok, "\n".join(lines)


def config_case(
    name: str, body: str, error: str | None, shown: str | None
) -> tuple[bool, str]:
    """One config check: the report text and whether it passed."""
    path: Path = OUT / "checks" / f"{name}.yaml"
    esp32 = ("gps" in body or "dhcp" in body) and not name.startswith("host-")
    if name.startswith("arduino-"):
        base = ARDUINO_BASE
    else:
        base = BASES["esp32-idf" if esp32 else "host"]
    path.write_text(
        HEADER.format(
            name=f"check-{name}",
            base=base,
            components=COMPONENTS,
        )
        + (NTP + body if body.startswith(" ") else body),
        encoding="utf-8",
    )
    cmd = [esphome_cmd(), "config", str(path)]
    if name.startswith("old-esphome-"):
        cmd = [esphome_python(), "-c", OLD_ESPHOME_RUNNER, OLD_ESPHOME, *cmd[1:]]
    r = subprocess.run(cmd, capture_output=True, text=True, check=False)
    text = r.stdout + r.stderr
    if error is None:
        ok = r.returncode == 0 and (shown is None or shown in text)
        what = "accepted" + (f", shows {shown!r}" if shown else "")
    else:
        ok = r.returncode != 0 and error in text
        what = f"refused with {error!r}"
    report = f"{'ok  ' if ok else 'FAIL'} {name}: expected {what}"
    if not ok:
        report += "\n" + text[-2000:]
    return ok, report


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument(
        "-j",
        "--jobs",
        type=int,
        default=min(os.cpu_count() or 1, 8),
        help="checks run at a time (each is a separate esphome process); the report keeps the case order",
    )
    args = ap.parse_args()
    (OUT / "checks").mkdir(parents=True, exist_ok=True)
    names = [c[0] for c in CASES] + [g[0] for g in GENERATED]
    failed = []
    with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, args.jobs)) as pool:
        futures = [pool.submit(config_case, *case) for case in CASES]
        futures += [pool.submit(generated_case, *case) for case in GENERATED]
        for name, fut in zip(names, futures, strict=True):
            ok, report = fut.result()
            print(report, flush=True)
            if not ok:
                failed.append(name)
    total = len(names)
    print(f"{total - len(failed)} of {total} passed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())

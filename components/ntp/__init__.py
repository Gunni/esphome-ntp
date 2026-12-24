"""NTP client time platform. See README.md in this folder."""

import shlex

from esphome import automation
import esphome.codegen as cg
from esphome.components import time as time_
import esphome.config_validation as cv
from esphome.const import (
    CONF_BUILD_FLAGS,
    CONF_ENABLE_IPV6,
    CONF_ID,
    PLATFORM_ESP32,
    PLATFORM_HOST,
)
from esphome.core import CORE
import esphome.final_validate as fv
from esphome.types import ConfigType

CODEOWNERS = ["@Gunni"]
DOMAIN = "ntp"
# MD5 for the reference ID of an IPv6 server (ntp_client.cpp address_refid()). Here for the components that load
# ntp (ntp_server, gps_pps); time.py has the same line for `time: - platform: ntp`.
AUTO_LOAD = ["md5"]

CONF_ERROR = "error"
CONF_GPS_PPS_ID = "gps_pps_id"
CONF_HOLDOVER = "holdover"
CONF_JITTER = "jitter"
CONF_LAST_OFFSET = "last_offset"
CONF_NTP_ID = "ntp_id"
CONF_POLL = "poll"
CONF_PREFER = "prefer"
CONF_REACH = "reach"
CONF_REFID = "refid"
CONF_SET_SYSTEM_TIME = "set_system_time"
CONF_STRATUM = "stratum"
# Home Assistant's UnitOfTime.MICROSECONDS (U+03BC GREEK SMALL LETTER MU, not U+00B5 MICRO SIGN): the unit
# its duration device class accepts.
UNIT_MICROSECOND = "\u03bcs"

# The oldest ESPHome release these components are written for (README.md in this folder), as the year, month and
# patch that cv.require_esphome_version takes. It is the first validator in the schema of every component.
MIN_ESPHOME = (2026, 12, 0)

ntp_ns = cg.esphome_ns.namespace("ntp")
NTPClient = ntp_ns.class_("NTPClient", time_.RealTimeClock)

# What the package builds on, for each of its components: lwIP through ESP-IDF on ESP32, BSD sockets on host.
only_on_supported = cv.All(
    cv.only_on([PLATFORM_ESP32, PLATFORM_HOST]),
    cv.only_with_framework(["esp-idf", "host"]),
)


def validate_refid(value: object) -> str:
    """A reference ID as text (a reference clock's `refid`): 1 to 4 printable ASCII characters."""
    value = cv.string_strict(value)
    if not 1 <= len(value) <= 4 or not value.isascii() or not value.isprintable():
        raise cv.Invalid("refid is 1 to 4 printable ASCII characters")
    return value


# Address families: ESPHome's `network:` ones, and our NTP_DISABLE_IPV4 / NTP_DISABLE_IPV6 defines on top
# (ip_address.h), set as build flags (`esphome: build_flags: [-DNTP_DISABLE_IPV4]`), to build and test IPv6 only
# while ESPHome refuses `enable_ipv4: false` (esphome/issues#6535).
DISABLE_IPV4 = "NTP_DISABLE_IPV4"
DISABLE_IPV6 = "NTP_DISABLE_IPV6"


def _defined(full: ConfigType, name: str) -> bool:
    """Whether `esphome: build_flags:` defines name (`-DNAME`, `-DNAME=...` or `-D NAME`)."""
    tokens = [
        t
        for f in full.get("esphome", {}).get(CONF_BUILD_FLAGS, [])
        for t in shlex.split(str(f))
    ]
    for i, t in enumerate(tokens):
        if t == "-D" and i + 1 < len(tokens):
            t = "-D" + tokens[i + 1]
        if t.startswith("-D") and t[2:].split("=", 1)[0] == name:
            return True
    return False


def disabled_families(full: ConfigType) -> tuple[bool, bool]:
    """(IPv4 disabled, IPv6 disabled) by our defines in the config's build flags."""
    return _defined(full, DISABLE_IPV4), _defined(full, DISABLE_IPV6)


def network_families() -> tuple[bool, bool]:
    """(IPv4, IPv6) as the core will be built: `network:`'s, minus what our defines disable. Read in final
    validation. Never changes `network:`: IPv6 is on only when the user (or another component) turned it on.

    `network:` settles enable_ipv4 / enable_ipv6 (its defaults, and what other components require through
    network.require_ipv4() / require_ipv6() / request_ipv4_off() in their schemas, all done before final
    validation) in its final validation, which may run after ours. network has no public way to ask for
    the result, so its final validation runs here on a copy of its config: the result is network's, and
    nothing is changed. Where that fails, network reports it in its step, so it is not ours to.
    """
    from esphome.components import network

    full = fv.full_config.get()
    net = dict(full.get("network", {}))
    try:
        network.FINAL_VALIDATE_SCHEMA(net)
    except cv.Invalid:
        return True, True
    v4, v6 = net[network.CONF_ENABLE_IPV4], net[CONF_ENABLE_IPV6]
    no4, no6 = disabled_families(full)
    v4, v6 = bool(v4) and not no4, bool(v6) and not no6
    if not v4 and not v6:
        raise cv.Invalid(
            f"no address family left: `network:` (its enable_ipv4 / enable_ipv6 as set, defaulted or required by "
            f"other components) and the build flags -D{DISABLE_IPV4} / -D{DISABLE_IPV6} turn both off"
        )
    return v4, v6


def ota_pause() -> None:
    """Codegen of ntp and ntp_server: no requests and no replies while an OTA runs.

    Only when the config has `ota:`: without it there is no upload to make way for, and asking for the listeners
    would pull the ota component in. Asks for ESPHome's OTA state listeners, whose define (USE_OTA_STATE_LISTENER)
    builds our listeners in the glue; the core has none of it.
    """
    if "ota" not in CORE.config:
        return
    from esphome.components import ota  # pylint: disable=import-outside-toplevel

    ota.request_ota_state_listeners()


# `ntp.pause: my_ntp`, `ntp.pause: {id: my_ntp}`, or no ID with one client
_SIMPLE_ACTION_SCHEMA = automation.maybe_simple_id(
    {cv.GenerateID(CONF_ID): cv.use_id(NTPClient)}
)
automation.register_apply_action(
    "ntp.pause", _SIMPLE_ACTION_SCHEMA, automation.ApplyCall("pause()")
)
automation.register_apply_action(
    "ntp.resume", _SIMPLE_ACTION_SCHEMA, automation.ApplyCall("resume()")
)

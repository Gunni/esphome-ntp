"""`time: - platform: ntp`: the schema and code generation."""

import ipaddress
import logging

from esphome import automation
import esphome.codegen as cg
from esphome.components import time as time_
from esphome.components.const import CONF_ENABLED
import esphome.config_validation as cv
from esphome.const import (
    CONF_ADDRESS,
    CONF_FILTER,
    CONF_ID,
    CONF_PLATFORM,
    CONF_PORT,
    CONF_SERVERS,
    CONF_THRESHOLD,
)
from esphome.core import CORE
import esphome.final_validate as fv
from esphome.types import ConfigType

from . import (
    CONF_HOLDOVER,
    CONF_NTP_ID,
    CONF_PREFER,
    CONF_SET_SYSTEM_TIME,
    DISABLE_IPV4,
    DISABLE_IPV6,
    MIN_ESPHOME,
    NTPClient,
    network_families,
    only_on_supported,
    ota_pause,
)

_LOGGER = logging.getLogger(__name__)

DEPENDENCIES = ["network"]
AUTO_LOAD = ["md5"]  # the IPv6 reference ID (see __init__.py)

CONF_MIN_POLL = "min_poll"
CONF_MAX_POLL = "max_poll"
CONF_IBURST = "iburst"
CONF_POLL_TARGET = "poll_target"
CONF_MIN_SAMPLES = "min_samples"
CONF_MAX_SAMPLES = "max_samples"
# A server's `filter` holds at most 16 samples: core::MAX_NTP_FILTER (sample_filter.h).
MAX_NTP_FILTER = 16
CONF_DHCP = "dhcp"
CONF_DHCP_MAX_SERVERS = "dhcp_max_servers"
CONF_MIN_SOURCES = "min_sources"
CONF_MAKE_STEP = "make_step"
CONF_LIMIT = "limit"
CONF_MAX_STEP = "max_step"
CONF_MAX_SLEW_RATE = "max_slew_rate"
CONF_MAX_FREQUENCY = "max_frequency"
CONF_MAX_ERROR = "max_error"
CONF_SAVE_FREQUENCY = "save_frequency"
CONF_PREFER_IPV6 = "prefer_ipv6"
CONF_ON_SYNC_LOST = "on_sync_lost"
CONF_ON_STEP = "on_step"

# servers + DHCP's: the glue's 8 server slots (Transport::SLOTS, and an 8-bit mask per slot in NTPClient)
MAX_SOURCES = 8


def ppm(value: object) -> float:
    """A rate in ppm: a number or a string like "500ppm"."""
    if isinstance(value, str) and value.strip().lower().endswith("ppm"):
        value = value.strip()[:-3]
    value = cv.float_(value)
    if value < 0:
        raise cv.Invalid("must not be negative")
    return value


def _address(value: object) -> str:
    """A hostname, or an IPv4 / IPv6 literal (no zone: a link-local server takes the default interface's)."""
    value = cv.Any(cv.ipaddress, cv.domain, cv.hostname)(value)
    if isinstance(value, ipaddress.IPv6Address) and value.scope_id:
        raise cv.Invalid(f"{value}: no zone (%...) on IPv6 server addresses")
    return str(value)


def _literal_family(address: str) -> int:
    """4 or 6 for an IP literal, 0 for a name."""
    try:
        return ipaddress.ip_address(address).version
    except ValueError:
        return 0


MINPOLL = 4  # RFC 5905 7.2: the protocol's minimum poll exponent, 2^4 = 16 s


def _poll(maximum: int):
    """A poll exponent (log2 seconds) from the protocol's minimum up to `maximum`."""

    def validator(value: object) -> int:
        value = cv.int_(value)
        if value < MINPOLL:
            raise cv.Invalid(
                f"{value} is under NTP's minimum poll interval: {MINPOLL} (2^{MINPOLL} = 16 s, RFC 5905 MINPOLL)"
            )
        if value > maximum:
            raise cv.Invalid(f"must be at most {maximum} (2^{maximum} s)")
        return value

    return validator


def _effective_poll(server: ConfigType, config: ConfigType) -> tuple[int, int]:
    """A server's (min_poll, max_poll): the server's where given, else the platform's."""
    lo = server.get(CONF_MIN_POLL, config[CONF_MIN_POLL])
    hi = server.get(CONF_MAX_POLL, config[CONF_MAX_POLL])
    return lo, hi


def _is_ntp_pool(address: str) -> bool:
    """pool.ntp.org or a name under it, in any case and with or without the root's trailing dot."""
    name = address.lower().rstrip(".")
    return name == "pool.ntp.org" or name.endswith(".pool.ntp.org")


def _poll_range(config: ConfigType) -> ConfigType:
    lo, hi = config.get(CONF_MIN_POLL), config.get(CONF_MAX_POLL)
    if lo is not None and hi is not None and hi < lo:
        raise cv.Invalid(f"{CONF_MAX_POLL} must be >= {CONF_MIN_POLL}")
    return config


SERVER_SCHEMA = cv.All(
    cv.Schema(
        {
            cv.Required(CONF_ADDRESS): _address,
            cv.Optional(CONF_PORT, default=123): cv.port,
            cv.Optional(CONF_PREFER, default=False): cv.boolean,
            cv.Optional(CONF_MIN_POLL): _poll(10),
            cv.Optional(CONF_MAX_POLL): _poll(12),
            cv.Optional(CONF_IBURST, default=True): cv.boolean,
            cv.Optional(CONF_POLL_TARGET, default=8): cv.int_range(
                min=1, max=2**31 - 1
            ),
            cv.Optional(CONF_FILTER, default=0): cv.int_range(
                min=0, max=MAX_NTP_FILTER
            ),
            cv.Optional(CONF_MIN_SAMPLES, default=6): cv.int_range(
                min=0, max=2**31 - 1
            ),
            cv.Optional(CONF_MAX_SAMPLES, default=0): cv.int_range(
                min=0, max=2**31 - 1
            ),
        }
    ),
    _poll_range,
)


def _validate(config: ConfigType) -> ConfigType:
    if config[CONF_DHCP] and not CORE.is_esp32:
        raise cv.Invalid(
            f"{CONF_DHCP} is only supported on ESP32 (ESP-IDF lwIP option 42)"
        )
    total = len(config[CONF_SERVERS]) + (
        config[CONF_DHCP_MAX_SERVERS] if config[CONF_DHCP] else 0
    )
    if total > MAX_SOURCES:
        raise cv.Invalid(
            f"at most {MAX_SOURCES} sources (servers + {CONF_DHCP_MAX_SERVERS})"
        )
    for key in (CONF_HOLDOVER, CONF_MAX_ERROR):
        # 0 is not "off" (as it is for max_step): holdover would end at the first tick without a source.
        if config[key].total_microseconds == 0:
            raise cv.Invalid(
                f"{key} must be more than 0: with 0 there is no holdover, the clock is unsynced as soon as no "
                "source is selectable",
                path=[key],
            )
    for s in config[CONF_SERVERS]:
        addr = str(s[CONF_ADDRESS])
        lo, hi = _effective_poll(s, config)
        if hi < lo:
            # Raising max_poll to min_poll silently would be an implicit change (both are often the
            # platform's): refused in both directions.
            raise cv.Invalid(
                f"{addr}: {CONF_MAX_POLL} {hi} is under {CONF_MIN_POLL} {lo} (the platform's {CONF_MIN_POLL} / "
                f"{CONF_MAX_POLL} apply where the server gives none)"
            )
        if _is_ntp_pool(addr) and lo < 6:
            raise cv.Invalid(
                f"{addr}: public pool servers need {CONF_MIN_POLL} >= 6 (64 s); be kind to the pool"
            )
    return config


CONFIG_SCHEMA = cv.All(
    cv.require_esphome_version(*MIN_ESPHOME),
    time_.TIME_SCHEMA.extend(
        {
            cv.GenerateID(): cv.declare_id(NTPClient),
            cv.Optional(CONF_SERVERS, default=[]): cv.All(
                cv.ensure_list(cv.maybe_simple_value(SERVER_SCHEMA, key=CONF_ADDRESS)),
                cv.Length(max=MAX_SOURCES),
            ),
            cv.Optional(CONF_DHCP, default=False): cv.boolean,
            cv.Optional(CONF_DHCP_MAX_SERVERS, default=2): cv.int_range(min=1, max=4),
            cv.Optional(CONF_MIN_POLL, default=6): _poll(10),
            cv.Optional(CONF_MAX_POLL, default=10): _poll(12),
            cv.Optional(CONF_MIN_SOURCES, default=1): cv.int_range(
                min=1, max=MAX_SOURCES
            ),
            cv.Optional(CONF_MAKE_STEP, default={}): cv.Schema(
                {
                    cv.Optional(
                        CONF_THRESHOLD, default="1s"
                    ): cv.positive_time_period_microseconds,
                    cv.Optional(CONF_LIMIT, default=3): cv.int_range(min=-1),
                }
            ),
            cv.Optional(
                CONF_MAX_STEP, default="0s"
            ): cv.positive_time_period_microseconds,
            # The default, 1/12; at most Linux's driver limit, 100000 ppm.
            cv.Optional(CONF_MAX_SLEW_RATE, default="83333.333ppm"): cv.All(
                ppm, cv.Range(min=1, max=100000)
            ),
            cv.Optional(CONF_MAX_FREQUENCY, default="500ppm"): cv.All(
                ppm, cv.Range(min=1, max=2000)
            ),
            # At most 49 days: the setter takes a uint32 count of milliseconds (49.7 days).
            cv.Optional(CONF_HOLDOVER, default="1h"): cv.All(
                cv.positive_time_period_milliseconds,
                cv.Range(
                    max=cv.TimePeriod(days=49),
                    msg=f"{CONF_HOLDOVER} is at most 49 days",
                ),
            ),
            cv.Optional(
                CONF_MAX_ERROR, default="100ms"
            ): cv.positive_time_period_microseconds,
            cv.Optional(CONF_SAVE_FREQUENCY, default=True): cv.boolean,
            # Default: true on ESP32, false on host (setting a PC's clock needs root and isn't what a test wants).
            cv.Optional(CONF_SET_SYSTEM_TIME): cv.boolean,
            cv.Optional(CONF_PREFER_IPV6, default=True): cv.boolean,
            cv.Optional(CONF_ENABLED, default=True): cv.templatable(cv.boolean),
            cv.Optional(CONF_ON_SYNC_LOST): automation.validate_automation({}),
            cv.Optional(CONF_ON_STEP): automation.validate_automation({}),
        }
    ).extend(cv.COMPONENT_SCHEMA),
    only_on_supported,
    _poll_range,
    _validate,
)


def _refclocks(config: ConfigType, full: ConfigType) -> list[ConfigType]:
    """The reference clocks of this client: every gps_pps with our id as its ntp_id."""
    return [
        c
        for c in full.get("time", [])
        if c.get(CONF_PLATFORM) == "gps_pps"
        and str(c.get(CONF_NTP_ID)) == str(config[CONF_ID])
    ]


def _require_a_source(config: ConfigType, refclocks: list[ConfigType]) -> None:
    """A source to follow: a server, DHCP's, or a reference clock."""
    if not config[CONF_SERVERS] and not config[CONF_DHCP] and not refclocks:
        raise cv.Invalid(
            f"give at least one server, or set {CONF_DHCP}: true, or make a gps_pps "
            f"this client's reference clock (its {CONF_NTP_ID})"
        )


def _check_min_sources(config: ConfigType, refclocks: list[ConfigType]) -> None:
    """min_sources agreeing sources must be possible: servers, DHCP's, and reference clocks in the selection."""
    most = (
        len(config[CONF_SERVERS])
        + (config[CONF_DHCP_MAX_SERVERS] if config[CONF_DHCP] else 0)
        + sum(1 for c in refclocks if not c.get("noselect", False))
    )
    if config[CONF_MIN_SOURCES] > most:
        raise cv.Invalid(
            f"{CONF_MIN_SOURCES} {config[CONF_MIN_SOURCES]} is more than the {most} source"
            f"{'' if most == 1 else 's'} this client can have (servers, {CONF_DHCP_MAX_SERVERS}, reference "
            "clocks that are not noselect): it would never synchronise",
            path=[CONF_MIN_SOURCES],
        )


def _check_server_families(config: ConfigType, v4: bool, v6: bool) -> None:
    """An IP literal needs its address family on."""
    for s in config[CONF_SERVERS]:
        fam = _literal_family(s[CONF_ADDRESS])
        if fam == 6 and not v6:
            raise cv.Invalid(
                f"server {s[CONF_ADDRESS]} is an IPv6 address, but IPv6 is off (`network:` enables it only when "
                f"set or required by another component, and not with -D{DISABLE_IPV6}): set "
                "`network: enable_ipv6: true`"
            )
        if fam == 4 and not v4:
            raise cv.Invalid(
                f"server {s[CONF_ADDRESS]} is an IPv4 address, but IPv4 is off (`network: enable_ipv4` is false, "
                f"or -D{DISABLE_IPV4})"
            )


def _check_dhcp(config: ConfigType, full: ConfigType, v4: bool) -> None:
    """dhcp: true needs Ethernet and IPv4, and shares lwIP's server table with sntp."""
    if not config[CONF_DHCP]:
        return
    if "wifi" in full:
        raise cv.Invalid(
            f"{CONF_DHCP}: true can't work with `wifi:`: ESPHome's wifi turns lwIP's DHCP NTP servers (option 42) "
            "off on every connect (sntp_servermode_dhcp(false), its workaround for esphome/issues#2299), so the "
            "servers DHCP offers are dropped at the first reconnect. Use it on Ethernet; components/ntp/README.md "
            '("dhcp: true is Ethernet only") names the ESPHome issue to follow'
        )
    if not v4:
        raise cv.Invalid(
            f"{CONF_DHCP}: true needs IPv4 (option 42 is DHCPv4), but `network: enable_ipv4` is false"
        )
    # Beside sntp (or homeassistant, gps, ...) this is like any two ESPHome time platforms: each sets the system
    # clock independently. The one real interaction: lwIP keeps one SNTP server table, and DHCP option 42 lands there.
    if any(c.get(CONF_PLATFORM) == "sntp" for c in full.get("time", [])):
        _LOGGER.warning(
            "ntp: with %s: true, servers from DHCP replace the stock sntp platform's servers (one lwIP table)",
            CONF_DHCP,
        )


def _check_one_clock_owner(
    config: ConfigType, full: ConfigType, refclocks: list[ConfigType]
) -> None:
    """One owner of the system clock.

    ntp and gps_pps each step and slew it every second with set_system_time, and would undo each other's
    corrections.
    """
    if not _sets_system_time(config):
        return
    for c in full.get("time", []):
        if c in refclocks:
            continue  # our reference clock: it must leave the system clock to us (gps_pps says so)
        if c.get(CONF_PLATFORM) == "gps_pps" and c.get(CONF_SET_SYSTEM_TIME, True):
            raise cv.Invalid(
                f"ntp and gps_pps both have {CONF_SET_SYSTEM_TIME}: true (the default), and would fight "
                f"over the system clock; set {CONF_SET_SYSTEM_TIME}: false on one of them (with gps_pps as "
                "the reference, on ntp)"
            )


def _final_validate(config: ConfigType) -> ConfigType:
    full = fv.full_config.get()
    ours = [c for c in full.get("time", []) if c.get(CONF_PLATFORM) == "ntp"]
    if len(ours) > 1:
        raise cv.Invalid("only one `ntp` time platform is supported")
    refclocks = _refclocks(config, full)
    _require_a_source(config, refclocks)
    _check_min_sources(config, refclocks)
    v4, v6 = network_families()
    _check_server_families(config, v4, v6)
    _check_dhcp(config, full, v4)
    _check_one_clock_owner(config, full, refclocks)
    return config


def _sets_system_time(config: ConfigType) -> bool:
    """set_system_time as it takes effect: the default is true on ESP32, false on host."""
    return config.get(CONF_SET_SYSTEM_TIME, not CORE.is_host)


FINAL_VALIDATE_SCHEMA = _final_validate


async def to_code(config: ConfigType) -> None:
    var = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(var, config)
    await time_.register_time(var, config)

    ota_pause()  # no requests while an OTA runs (with `ota:` only)
    for s in config[CONF_SERVERS]:
        lo, hi = _effective_poll(s, config)
        cg.add(
            var.add_server(
                str(s[CONF_ADDRESS]),
                s[CONF_PORT],
                s[CONF_PREFER],
                lo,
                hi,
                s[CONF_IBURST],
                s[CONF_POLL_TARGET],
                s[CONF_FILTER],
                s[CONF_MIN_SAMPLES],
                s[CONF_MAX_SAMPLES],
            )
        )
    cg.add(var.set_poll_range(config[CONF_MIN_POLL], config[CONF_MAX_POLL]))
    sources = len(config[CONF_SERVERS])
    if config[CONF_DHCP]:
        from esphome.components.esp32 import add_idf_sdkconfig_option

        n = config[CONF_DHCP_MAX_SERVERS]
        add_idf_sdkconfig_option("CONFIG_LWIP_DHCP_GET_NTP_SRV", True)
        add_idf_sdkconfig_option("CONFIG_LWIP_DHCP_MAX_NTP_SERVERS", n)
        add_idf_sdkconfig_option("CONFIG_LWIP_SNTP_MAX_SERVERS", n)
        cg.add_define("USE_NTP_DHCP")
        cg.add(var.set_dhcp_max_servers(n))
        sources += n
    cg.add_define("NTP_MAX_SOURCES", max(sources, 1))

    mk = config[CONF_MAKE_STEP]
    cg.add(
        var.set_make_step(float(mk[CONF_THRESHOLD].total_microseconds), mk[CONF_LIMIT])
    )
    cg.add(var.set_max_step(float(config[CONF_MAX_STEP].total_microseconds)))
    cg.add(var.set_max_slew_rate(config[CONF_MAX_SLEW_RATE] * 1e-6))
    cg.add(var.set_max_frequency(config[CONF_MAX_FREQUENCY] * 1e-6))
    cg.add(var.set_holdover(config[CONF_HOLDOVER].total_milliseconds))
    cg.add(var.set_max_error(float(config[CONF_MAX_ERROR].total_microseconds)))
    cg.add(var.set_min_sources(config[CONF_MIN_SOURCES]))
    cg.add(var.set_save_frequency(config[CONF_SAVE_FREQUENCY]))
    cg.add(var.set_set_system_time(_sets_system_time(config)))
    cg.add(var.set_prefer_ipv6(config[CONF_PREFER_IPV6]))
    enabled = config[CONF_ENABLED]
    cg.add(var.set_enabled(await cg.templatable(enabled, [], cg.bool_)))

    for conf in config.get(CONF_ON_SYNC_LOST, []):
        await automation.build_callback_automation(
            var, "add_on_sync_lost_callback", [], conf
        )
    for conf in config.get(CONF_ON_STEP, []):
        await automation.build_callback_automation(
            var, "add_on_step_callback", [(cg.int64, "step_us")], conf
        )

"""`time: - platform: gps_pps`: UTC from a GPS module's PPS edge, named by its NMEA time."""

from esphome import pins
import esphome.codegen as cg
from esphome.components import gps, time as time_
from esphome.components.ntp import (
    CONF_HOLDOVER,
    CONF_NTP_ID,
    CONF_POLL,
    CONF_PREFER,
    CONF_REFID,
    CONF_SET_SYSTEM_TIME,
    MIN_ESPHOME,
    NTPClient,
    only_on_supported,
    validate_refid,
)
import esphome.config_validation as cv
from esphome.const import CONF_FILTER, CONF_ID, CONF_PLATFORM
from esphome.core import CORE
import esphome.final_validate as fv
from esphome.types import ConfigType

from . import GpsPpsTime, gps_pps_ns

DEPENDENCIES = ["gps"]
AUTO_LOAD = ["ntp"]

CONF_GPS_ID = "gps_id"
CONF_PPS_PIN = "pps_pin"
CONF_NMEA_ORDER = "nmea_order"
CONF_NMEA_WINDOW = "nmea_window"
CONF_NMEA_TIMEOUT = "nmea_timeout"
CONF_MIN_SATELLITES = "min_satellites"
CONF_CAPTURE_PRECISION = "capture_precision"
CONF_LOCK_MAX_JITTER = "lock_max_jitter"
CONF_HOLDOVER_MAX_ERROR = "holdover_max_error"
CONF_TRUST = "trust"
CONF_REQUIRE = "require"
CONF_NOSELECT = "noselect"

# A reference clock's options in the client (with ntp_id only).
REFCLOCK_OPTIONS = (
    CONF_PREFER,
    CONF_TRUST,
    CONF_REQUIRE,
    CONF_NOSELECT,
    CONF_POLL,
    CONF_FILTER,
)
DEFAULT_POLL = 4
DEFAULT_FILTER = 64  # core::SampleFilter::MAX_SAMPLES: also the most
MAX_REFCLOCKS = 4  # core::MAX_REFCLOCKS


def _refclock(config: ConfigType) -> ConfigType:
    config.setdefault(CONF_SET_SYSTEM_TIME, CONF_NTP_ID not in config)
    if CONF_NTP_ID not in config:
        given = [k for k in REFCLOCK_OPTIONS if k in config]
        if given:
            raise cv.Invalid(
                f"{', '.join(given)}: only for a reference clock of an ntp client; give {CONF_NTP_ID}"
            )
    return config


def _lock_jitter(config: ConfigType) -> ConfigType:
    precision = config[CONF_CAPTURE_PRECISION].total_microseconds
    jitter = config[CONF_LOCK_MAX_JITTER].total_microseconds
    if precision > jitter:
        raise cv.Invalid(
            f"{CONF_CAPTURE_PRECISION} ({precision} us) is above {CONF_LOCK_MAX_JITTER} ({jitter} us): "
            f"the fit never gets below the precision, so the clock never locks. Set {CONF_LOCK_MAX_JITTER} "
            f"to at least {CONF_CAPTURE_PRECISION}"
        )
    return config


def _refclocks(full: ConfigType, ntp_id: object) -> list[ConfigType]:
    """The reference clocks of one ntp client, in the order they are configured."""
    return [
        c
        for c in full.get("time", [])
        if c.get(CONF_PLATFORM) == "gps_pps" and str(c.get(CONF_NTP_ID)) == str(ntp_id)
    ]


def _refclock_slots(full: ConfigType) -> int:
    """The reference clock slots the ntp client is built with (NTP_MAX_REFCLOCKS, the ntp core's core_config.h): as
    many as its reference clocks, the gps_pps with its id as their ntp_id. 0 when no gps_pps has an ntp_id:
    the client then has no code for reference clocks at all.
    """
    clients = [
        str(c[CONF_NTP_ID])
        for c in full.get("time", [])
        if c.get(CONF_PLATFORM) == "gps_pps" and CONF_NTP_ID in c
    ]
    return max((clients.count(c) for c in clients), default=0)


def _refids(clocks: list[ConfigType]) -> list[str]:
    """Their reference IDs: the one given, else the default: the first three
    letters of the driver's name and the clock's index among the client's reference clocks (PPS0, PPS1, ...).
    """
    return [c.get(CONF_REFID, f"PPS{i}") for i, c in enumerate(clocks)]


NmeaOrder = gps_pps_ns.namespace("core").enum("NmeaOrder", is_class=True)
NMEA_ORDERS = NmeaOrder.options("after_pulse", "before_pulse", prefix="NMEA_ORDER_")

CONFIG_SCHEMA = cv.All(
    cv.require_esphome_version(*MIN_ESPHOME),
    time_.TIME_SCHEMA.extend(
        {
            cv.GenerateID(): cv.declare_id(GpsPpsTime),
            cv.GenerateID(CONF_GPS_ID): cv.use_id(gps.GPS),
            cv.Required(CONF_PPS_PIN): pins.internal_gpio_input_pin_schema,
            # Which edge an NMEA time names: the one before it (u-blox and most) or the one after it.
            cv.Optional(CONF_NMEA_ORDER, default="after_pulse"): cv.enum(
                NMEA_ORDERS, lower=True
            ),
            cv.Optional(CONF_NMEA_WINDOW, default="950ms"): cv.All(
                cv.positive_time_period_microseconds,
                cv.Range(
                    min=cv.TimePeriod(milliseconds=100),
                    max=cv.TimePeriod(milliseconds=990),
                ),
            ),
            cv.Optional(CONF_NMEA_TIMEOUT, default="10min"): cv.All(
                cv.positive_time_period_microseconds,
                cv.Range(min=cv.TimePeriod(seconds=2)),
            ),
            cv.Optional(CONF_MIN_SATELLITES, default=4): cv.int_range(min=0, max=64),
            cv.Optional(CONF_CAPTURE_PRECISION, default="2us"): cv.All(
                cv.positive_time_period_microseconds,
                cv.Range(min=cv.TimePeriod(microseconds=1)),
            ),
            cv.Optional(
                CONF_LOCK_MAX_JITTER, default="10us"
            ): cv.positive_time_period_microseconds,
            cv.Optional(
                CONF_HOLDOVER, default="30min"
            ): cv.positive_time_period_microseconds,
            cv.Optional(
                CONF_HOLDOVER_MAX_ERROR, default="1ms"
            ): cv.positive_time_period_microseconds,
            # Default: true for a standalone clock, false with ntp_id (the client's clock is then the node's).
            cv.Optional(CONF_SET_SYSTEM_TIME): cv.boolean,
            cv.Optional(CONF_NTP_ID): cv.use_id(NTPClient),
            cv.Optional(CONF_PREFER): cv.boolean,
            cv.Optional(CONF_TRUST): cv.boolean,
            cv.Optional(CONF_REQUIRE): cv.boolean,
            cv.Optional(CONF_NOSELECT): cv.boolean,
            cv.Optional(CONF_REFID): validate_refid,
            cv.Optional(CONF_POLL): cv.int_range(min=0, max=10),
            cv.Optional(CONF_FILTER): cv.int_range(min=1, max=DEFAULT_FILTER),
        }
    ).extend(cv.polling_component_schema("10s")),
    _refclock,
    _lock_jitter,
    cv.only_on_esp32,
    only_on_supported,
)


def _final_validate(config: ConfigType) -> ConfigType:
    # ESPHome's `time: platform: gps` would set the clock from the same module, a second at a time.
    for c in fv.full_config.get().get("time", []):
        if c.get(CONF_PLATFORM) == "gps" and str(c.get(CONF_GPS_ID)) == str(
            config[CONF_GPS_ID]
        ):
            raise cv.Invalid(
                f"`time: platform: gps` and gps_pps on one gps hub ({config[CONF_GPS_ID]}): gps_pps is that "
                "hub's time source; leave out platform: gps"
            )
    if CONF_NTP_ID in config:
        # The node's clock is then the client's (what its selection of this clock and the servers gives); this
        # clock's model would set the system clock to GPS time whatever the selection says.
        if config[CONF_SET_SYSTEM_TIME]:
            raise cv.Invalid(
                f"with {CONF_NTP_ID} the ntp client's clock is the node's: set {CONF_SET_SYSTEM_TIME}: false "
                f"here (the default with {CONF_NTP_ID}), and leave it to the ntp platform"
            )
        clocks = _refclocks(fv.full_config.get(), config[CONF_NTP_ID])
        if len(clocks) > MAX_REFCLOCKS:
            raise cv.Invalid(
                f"at most {MAX_REFCLOCKS} reference clocks on one ntp client"
            )
        refids = _refids(clocks)
        for refid in refids:
            if refids.count(refid) > 1:
                raise cv.Invalid(
                    f"{CONF_REFID} {refid} is the reference ID of {refids.count(refid)} reference clocks of "
                    f"{config[CONF_NTP_ID]}: give each a different refid (the default is PPS and the clock's index)"
                )
    return config


FINAL_VALIDATE_SCHEMA = _final_validate


async def to_code(config: ConfigType) -> None:
    # Without a gps_pps the define is absent and the core has no refclock slots (core_config.h).
    cg.add_define("NTP_MAX_REFCLOCKS", _refclock_slots(CORE.config))
    var = cg.new_Pvariable(config[CONF_ID])
    await time_.register_time(var, config)
    await cg.register_component(var, config)
    hub = await cg.get_variable(config[CONF_GPS_ID])
    await gps.register_listener(hub, var)
    # ESPHome's NMEA parser keeps the field ages and the fraction of the time only when asked.
    gps.request_field_age()
    gps.request_millisecond()

    pin = await cg.gpio_pin_expression(config[CONF_PPS_PIN])
    cg.add(var.set_pps_pin(pin))
    cg.add(var.set_nmea_order(config[CONF_NMEA_ORDER]))
    cg.add(var.set_nmea_window_us(config[CONF_NMEA_WINDOW].total_microseconds))
    cg.add(var.set_nmea_timeout_us(config[CONF_NMEA_TIMEOUT].total_microseconds))
    cg.add(var.set_min_satellites(config[CONF_MIN_SATELLITES]))
    cg.add(
        var.set_capture_precision_us(config[CONF_CAPTURE_PRECISION].total_microseconds)
    )
    cg.add(var.set_lock_max_jitter_us(config[CONF_LOCK_MAX_JITTER].total_microseconds))
    cg.add(var.set_holdover_us(config[CONF_HOLDOVER].total_microseconds))
    cg.add(
        var.set_holdover_max_error_us(
            config[CONF_HOLDOVER_MAX_ERROR].total_microseconds
        )
    )
    cg.add(var.set_set_system_time(config[CONF_SET_SYSTEM_TIME]))
    if CONF_NTP_ID in config:
        clocks = _refclocks(CORE.config, config[CONF_NTP_ID])
        index = [str(c[CONF_ID]) for c in clocks].index(str(config[CONF_ID]))
        name = _refids(clocks)[index]
    else:
        name = config.get(CONF_REFID, "PPS0")
    packed = int.from_bytes(name.encode("ascii").ljust(4, b"\0"), "big")
    refid = cg.RawExpression(f"0x{packed:08X}")
    cg.add(var.set_refid(refid))
    if CONF_NTP_ID in config:
        client = await cg.get_variable(config[CONF_NTP_ID])
        cg.add(var.set_refclock(True))
        cg.add(
            client.add_refclock(
                var.refclock(),
                config.get(CONF_PREFER, False),
                config.get(CONF_TRUST, False),
                config.get(CONF_REQUIRE, False),
                config.get(CONF_NOSELECT, False),
                refid,
                config.get(CONF_POLL, DEFAULT_POLL),
                config.get(CONF_FILTER, DEFAULT_FILTER),
            )
        )

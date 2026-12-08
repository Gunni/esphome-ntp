"""`sensor: - platform: ntp_info`: the clock's tracking numbers, and per server its source numbers."""

from esphome.components import sensor
from esphome.components.ntp import (
    CONF_ERROR,
    CONF_JITTER,
    CONF_LAST_OFFSET,
    CONF_POLL,
    CONF_REACH,
    CONF_STRATUM,
)
import esphome.config_validation as cv
from esphome.const import (
    CONF_DELAY,
    CONF_FREQUENCY,
    CONF_OFFSET,
    DEVICE_CLASS_DURATION,
    ENTITY_CATEGORY_DIAGNOSTIC,
    STATE_CLASS_MEASUREMENT,
    UNIT_PARTS_PER_MILLION,
    UNIT_SECOND,
)
from esphome.types import ConfigType

from . import add_sources, final_validate, new_ntp_info, ntp_info_ns, platform_schema

CONF_SYSTEM_TIME = "system_time"
CONF_RMS_OFFSET = "rms_offset"
CONF_RESIDUAL_FREQUENCY = "residual_frequency"
CONF_SKEW = "skew"
CONF_ROOT_DELAY = "root_delay"
CONF_ROOT_DISPERSION = "root_dispersion"
CONF_CLOCK_UPDATE_INTERVAL = "clock_update_interval"
CONF_POLL_INTERVAL = "poll_interval"
CONF_LAST_RX = "last_rx"
CONF_MEASURED_OFFSET = "measured_offset"
CONF_ESTIMATED_ERROR = "estimated_error"

SourceSensorKind = ntp_info_ns.enum("SourceSensorKind", is_class=True)


def _schema(unit: str | None, decimals: int, icon: str) -> cv.Schema:
    kw = {"unit_of_measurement": unit} if unit is not None else {}
    if unit == UNIT_SECOND:
        kw["device_class"] = DEVICE_CLASS_DURATION
    return sensor.sensor_schema(
        accuracy_decimals=decimals,
        icon=icon,
        state_class=STATE_CLASS_MEASUREMENT,
        entity_category=ENTITY_CATEGORY_DIAGNOSTIC,
        **kw,
    )


def _seconds(icon: str) -> cv.Schema:
    """A time in seconds with nine decimals; as a duration, Home Assistant can show it in ms or µs."""
    return sensor.sensor_schema(
        unit_of_measurement=UNIT_SECOND,
        accuracy_decimals=9,
        icon=icon,
        device_class=DEVICE_CLASS_DURATION,
        state_class=STATE_CLASS_MEASUREMENT,
        entity_category=ENTITY_CATEGORY_DIAGNOSTIC,
    )


# Units and signs: times in seconds, offsets as this clock minus the servers (positive: ahead).
SENSORS = {
    CONF_STRATUM: _schema(None, 0, "mdi:layers"),
    CONF_SYSTEM_TIME: _seconds("mdi:clock-fast"),
    CONF_LAST_OFFSET: _seconds("mdi:clock-fast"),
    CONF_RMS_OFFSET: _seconds("mdi:clock-fast"),
    CONF_FREQUENCY: _schema(UNIT_PARTS_PER_MILLION, 3, "mdi:sine-wave"),
    CONF_RESIDUAL_FREQUENCY: _schema(UNIT_PARTS_PER_MILLION, 3, "mdi:sine-wave"),
    CONF_SKEW: _schema(UNIT_PARTS_PER_MILLION, 3, "mdi:plus-minus-variant"),
    CONF_ROOT_DELAY: _seconds("mdi:timer-sand"),
    CONF_ROOT_DISPERSION: _seconds("mdi:plus-minus-variant"),
    CONF_CLOCK_UPDATE_INTERVAL: _schema(UNIT_SECOND, 1, "mdi:timer-outline"),
    CONF_ESTIMATED_ERROR: _seconds("mdi:plus-minus-variant"),
    CONF_JITTER: _seconds("mdi:sine-wave"),
    CONF_DELAY: _seconds("mdi:timer-sand"),
    CONF_POLL_INTERVAL: _schema(UNIT_SECOND, 0, "mdi:timer-outline"),
}

SOURCE_SENSORS = {
    CONF_STRATUM: _schema(None, 0, "mdi:layers"),
    CONF_POLL: _schema(None, 0, "mdi:timer-outline"),
    CONF_POLL_INTERVAL: _schema(UNIT_SECOND, 0, "mdi:timer-outline"),
    # A bit register (the last 8 polls), not a quantity: no state class, so no statistics over it.
    CONF_REACH: sensor.sensor_schema(
        accuracy_decimals=0,
        icon="mdi:lan-check",
        entity_category=ENTITY_CATEGORY_DIAGNOSTIC,
    ),
    CONF_LAST_RX: _schema(UNIT_SECOND, 0, "mdi:timer-sand"),
    CONF_OFFSET: _seconds("mdi:clock-fast"),
    CONF_MEASURED_OFFSET: _seconds("mdi:clock-fast"),
    CONF_ERROR: _seconds("mdi:plus-minus-variant"),
}
SOURCE_SENSOR_KINDS = SourceSensorKind.options(
    *SOURCE_SENSORS, prefix="SOURCE_SENSOR_KIND_"
)

CONFIG_SCHEMA = platform_schema(SENSORS, SOURCE_SENSORS)

FINAL_VALIDATE_SCHEMA = final_validate


async def to_code(config: ConfigType) -> None:
    var = await new_ntp_info(config)
    sensors = sensor.sub_sensors(config)
    await sensors(CONF_STRATUM, var.set_stratum_sensor)
    await sensors(CONF_SYSTEM_TIME, var.set_system_time_sensor)
    await sensors(CONF_LAST_OFFSET, var.set_last_offset_sensor)
    await sensors(CONF_RMS_OFFSET, var.set_rms_offset_sensor)
    await sensors(CONF_FREQUENCY, var.set_frequency_sensor)
    await sensors(CONF_RESIDUAL_FREQUENCY, var.set_residual_frequency_sensor)
    await sensors(CONF_SKEW, var.set_skew_sensor)
    await sensors(CONF_ROOT_DELAY, var.set_root_delay_sensor)
    await sensors(CONF_ROOT_DISPERSION, var.set_root_dispersion_sensor)
    await sensors(CONF_CLOCK_UPDATE_INTERVAL, var.set_clock_update_interval_sensor)
    await sensors(CONF_ESTIMATED_ERROR, var.set_estimated_error_sensor)
    await sensors(CONF_JITTER, var.set_jitter_sensor)
    await sensors(CONF_DELAY, var.set_delay_sensor)
    await sensors(CONF_POLL_INTERVAL, var.set_poll_interval_sensor)
    await add_sources(
        config,
        sensor.sub_sensors,
        SOURCE_SENSOR_KINDS,
        var.init_source_sensors,
        var.add_source_sensor,
    )

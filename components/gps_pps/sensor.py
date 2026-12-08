"""`sensor: - platform: gps_pps`: the GPS/PPS clock's numbers."""

import esphome.codegen as cg
from esphome.components import sensor
from esphome.components.ntp import (
    CONF_ERROR,
    CONF_JITTER,
    CONF_LAST_OFFSET,
    UNIT_MICROSECOND,
)
import esphome.config_validation as cv
from esphome.const import (
    CONF_FREQUENCY,
    CONF_SATELLITES,
    DEVICE_CLASS_DURATION,
    ENTITY_CATEGORY_DIAGNOSTIC,
    STATE_CLASS_MEASUREMENT,
    UNIT_PARTS_PER_MILLION,
)
from esphome.types import ConfigType

from . import CONF_GPS_PPS_ID, GPS_PPS_ID_SCHEMA

DEPENDENCIES = ["time"]


def _us_sensor(icon: str) -> cv.Schema:
    return sensor.sensor_schema(
        unit_of_measurement=UNIT_MICROSECOND,
        icon=icon,
        device_class=DEVICE_CLASS_DURATION,
        accuracy_decimals=1,
        state_class=STATE_CLASS_MEASUREMENT,
        entity_category=ENTITY_CATEGORY_DIAGNOSTIC,
    )


SENSORS = {
    CONF_SATELLITES: sensor.sensor_schema(
        icon="mdi:satellite-variant",
        accuracy_decimals=0,
        state_class=STATE_CLASS_MEASUREMENT,
        entity_category=ENTITY_CATEGORY_DIAGNOSTIC,
    ),
    # The sign: this clock minus GPS (positive: it was ahead).
    CONF_LAST_OFFSET: _us_sensor("mdi:clock-fast"),
    CONF_JITTER: _us_sensor("mdi:pulse"),
    CONF_ERROR: _us_sensor("mdi:plus-minus-variant"),
    # The sign: the oscillator's error (positive: fast).
    CONF_FREQUENCY: sensor.sensor_schema(
        unit_of_measurement=UNIT_PARTS_PER_MILLION,
        icon="mdi:sine-wave",
        accuracy_decimals=3,
        state_class=STATE_CLASS_MEASUREMENT,
        entity_category=ENTITY_CATEGORY_DIAGNOSTIC,
    ),
}

CONFIG_SCHEMA = GPS_PPS_ID_SCHEMA.extend(
    {cv.Optional(k): v for k, v in SENSORS.items()}
)


async def to_code(config: ConfigType) -> None:
    parent = await cg.get_variable(config[CONF_GPS_PPS_ID])
    for key in SENSORS:
        if conf := config.get(key):
            cg.add(getattr(parent, f"set_{key}_sensor")(await sensor.new_sensor(conf)))

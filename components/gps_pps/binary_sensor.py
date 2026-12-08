"""`binary_sensor: - platform: gps_pps`: the GPS/PPS clock's fix, pulse and sync."""

import esphome.codegen as cg
from esphome.components import binary_sensor
import esphome.config_validation as cv
from esphome.const import ENTITY_CATEGORY_DIAGNOSTIC
from esphome.types import ConfigType

from . import CONF_GPS_PPS_ID, GPS_PPS_ID_SCHEMA

DEPENDENCIES = ["time"]

CONF_FIX = "fix"
CONF_PPS = "pps"
CONF_SYNCED = "synced"

BINARY_SENSORS = (CONF_FIX, CONF_PPS, CONF_SYNCED)

CONFIG_SCHEMA = GPS_PPS_ID_SCHEMA.extend(
    {
        cv.Optional(k): binary_sensor.binary_sensor_schema(
            entity_category=ENTITY_CATEGORY_DIAGNOSTIC
        )
        for k in BINARY_SENSORS
    }
)


async def to_code(config: ConfigType) -> None:
    parent = await cg.get_variable(config[CONF_GPS_PPS_ID])
    for key in BINARY_SENSORS:
        if conf := config.get(key):
            cg.add(
                getattr(parent, f"set_{key}_binary_sensor")(
                    await binary_sensor.new_binary_sensor(conf)
                )
            )

"""`text_sensor: - platform: gps_pps`: the GPS/PPS clock's state."""

import esphome.codegen as cg
from esphome.components import text_sensor
import esphome.config_validation as cv
from esphome.const import CONF_STATE, ENTITY_CATEGORY_DIAGNOSTIC
from esphome.types import ConfigType

from . import CONF_GPS_PPS_ID, GPS_PPS_ID_SCHEMA

DEPENDENCIES = ["time"]

CONFIG_SCHEMA = GPS_PPS_ID_SCHEMA.extend(
    {
        cv.Optional(CONF_STATE): text_sensor.text_sensor_schema(
            icon="mdi:satellite-uplink", entity_category=ENTITY_CATEGORY_DIAGNOSTIC
        ),
    }
)


async def to_code(config: ConfigType) -> None:
    parent = await cg.get_variable(config[CONF_GPS_PPS_ID])
    if conf := config.get(CONF_STATE):
        cg.add(parent.set_state_text_sensor(await text_sensor.new_text_sensor(conf)))

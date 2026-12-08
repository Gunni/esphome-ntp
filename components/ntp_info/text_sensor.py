"""`text_sensor: - platform: ntp_info`: the clock's tracking texts, and per server its state and address."""

from esphome.components import text_sensor
from esphome.components.ntp import CONF_REACH
import esphome.config_validation as cv
from esphome.const import (
    CONF_ADDRESS,
    CONF_MODE,
    CONF_SOURCE,
    CONF_STATE,
    DEVICE_CLASS_TIMESTAMP,
    ENTITY_CATEGORY_DIAGNOSTIC,
)
from esphome.types import ConfigType

from . import add_sources, final_validate, new_ntp_info, ntp_info_ns, platform_schema

CONF_REFERENCE_ID = "reference_id"
CONF_REFERENCE_TIME = "reference_time"
CONF_LEAP_STATUS = "leap_status"

SourceTextKind = ntp_info_ns.enum("SourceTextKind", is_class=True)


def _schema(icon: str, **kwargs: str) -> cv.Schema:
    return text_sensor.text_sensor_schema(
        icon=icon, entity_category=ENTITY_CATEGORY_DIAGNOSTIC, **kwargs
    )


TEXT_SENSORS = {
    CONF_REFERENCE_ID: _schema("mdi:server-network"),
    # A new state on every clock update: for debugging only (components/ntp_info/README.md).
    CONF_REFERENCE_TIME: _schema(
        "mdi:clock-check-outline", device_class=DEVICE_CLASS_TIMESTAMP
    ),
    CONF_LEAP_STATUS: _schema("mdi:clock-plus-outline"),
    CONF_STATE: _schema("mdi:clock-check-outline"),
    CONF_SOURCE: _schema("mdi:server-network"),
}
SOURCE_TEXT_SENSORS = {
    CONF_STATE: _schema("mdi:server-network"),
    CONF_ADDRESS: _schema("mdi:ip-network-outline"),
    # The source's mode in words: always "server" (the client has no peers or reference clocks).
    CONF_MODE: _schema("mdi:server-network"),
    CONF_REACH: _schema("mdi:lan-check"),
}
SOURCE_TEXT_KINDS = SourceTextKind.options(
    *SOURCE_TEXT_SENSORS, prefix="SOURCE_TEXT_KIND_"
)

CONFIG_SCHEMA = platform_schema(TEXT_SENSORS, SOURCE_TEXT_SENSORS)

FINAL_VALIDATE_SCHEMA = final_validate


async def to_code(config: ConfigType) -> None:
    var = await new_ntp_info(config)
    text_sensors = text_sensor.sub_text_sensors(config)
    await text_sensors(CONF_REFERENCE_ID, var.set_reference_id_text_sensor)
    await text_sensors(CONF_REFERENCE_TIME, var.set_reference_time_text_sensor)
    await text_sensors(CONF_LEAP_STATUS, var.set_leap_status_text_sensor)
    await text_sensors(CONF_STATE, var.set_state_text_sensor)
    await text_sensors(CONF_SOURCE, var.set_source_text_sensor)
    await add_sources(
        config,
        text_sensor.sub_text_sensors,
        SOURCE_TEXT_KINDS,
        var.init_source_text_sensors,
        var.add_source_text_sensor,
    )

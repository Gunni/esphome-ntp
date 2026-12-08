"""`binary_sensor: - platform: ntp_info`: whether the clock is synchronized, and per server whether it answers
and whether the clock follows it."""

from esphome.components import binary_sensor
from esphome.const import DEVICE_CLASS_CONNECTIVITY, ENTITY_CATEGORY_DIAGNOSTIC
from esphome.types import ConfigType

from . import add_sources, final_validate, new_ntp_info, ntp_info_ns, platform_schema

CONF_REACHABLE = "reachable"
CONF_SELECTED = "selected"
CONF_SYNCHRONIZED = "synchronized"
CONF_PAUSED = "paused"

SourceBinaryKind = ntp_info_ns.enum("SourceBinaryKind", is_class=True)

SOURCE_BINARY_SENSORS = {
    CONF_REACHABLE: binary_sensor.binary_sensor_schema(
        device_class=DEVICE_CLASS_CONNECTIVITY,
        entity_category=ENTITY_CATEGORY_DIAGNOSTIC,
    ),
    CONF_SELECTED: binary_sensor.binary_sensor_schema(
        icon="mdi:clock-check", entity_category=ENTITY_CATEGORY_DIAGNOSTIC
    ),
}
SOURCE_BINARY_KINDS = SourceBinaryKind.options(
    *SOURCE_BINARY_SENSORS, prefix="SOURCE_BINARY_KIND_"
)

BINARY_SENSORS = {
    CONF_SYNCHRONIZED: binary_sensor.binary_sensor_schema(
        icon="mdi:clock-check", entity_category=ENTITY_CATEGORY_DIAGNOSTIC
    ),
    CONF_PAUSED: binary_sensor.binary_sensor_schema(
        icon="mdi:pause-circle-outline", entity_category=ENTITY_CATEGORY_DIAGNOSTIC
    ),
}

CONFIG_SCHEMA = platform_schema(BINARY_SENSORS, SOURCE_BINARY_SENSORS)

FINAL_VALIDATE_SCHEMA = final_validate


async def to_code(config: ConfigType) -> None:
    var = await new_ntp_info(config)
    binary_sensors = binary_sensor.sub_binary_sensors(config)
    await binary_sensors(CONF_SYNCHRONIZED, var.set_synchronized_binary_sensor)
    await binary_sensors(CONF_PAUSED, var.set_paused_binary_sensor)
    await add_sources(
        config,
        binary_sensor.sub_binary_sensors,
        SOURCE_BINARY_KINDS,
        var.init_source_binary_sensors,
        var.add_source_binary_sensor,
    )

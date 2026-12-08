"""`sensor: - platform: ntp_server`: the server's load and the stratum it serves."""

import esphome.codegen as cg
from esphome.components import sensor
from esphome.components.ntp import CONF_STRATUM
import esphome.config_validation as cv
from esphome.const import ENTITY_CATEGORY_DIAGNOSTIC, STATE_CLASS_MEASUREMENT
from esphome.types import ConfigType

from . import NTPServer

DEPENDENCIES = ["ntp_server"]

CONF_NTP_SERVER_ID = "ntp_server_id"
CONF_REQUESTS = "requests"
CONF_CLIENTS = "clients"


def _diag(unit: str | None, icon: str, decimals: int) -> cv.Schema:
    extra = {"unit_of_measurement": unit} if unit else {}
    return sensor.sensor_schema(
        **extra,
        icon=icon,
        accuracy_decimals=decimals,
        state_class=STATE_CLASS_MEASUREMENT,
        entity_category=ENTITY_CATEGORY_DIAGNOSTIC,
    )


SENSORS = {
    # Requests per second, over the last 10 s.
    CONF_REQUESTS: _diag("req/s", "mdi:swap-horizontal", 1),
    CONF_CLIENTS: _diag(None, "mdi:devices", 0),
    CONF_STRATUM: _diag(None, "mdi:layers-triple", 0),
}

CONFIG_SCHEMA = cv.Schema(
    {
        cv.GenerateID(CONF_NTP_SERVER_ID): cv.use_id(NTPServer),
        **{cv.Optional(k): v for k, v in SENSORS.items()},
    }
)


async def to_code(config: ConfigType) -> None:
    hub = await cg.get_variable(config[CONF_NTP_SERVER_ID])
    sensors = sensor.sub_sensors(config)
    await sensors(CONF_REQUESTS, hub.set_requests_sensor)
    await sensors(CONF_CLIENTS, hub.set_clients_sensor)
    await sensors(CONF_STRATUM, hub.set_stratum_sensor)

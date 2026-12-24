"""`ntp_server:`: an NTP responder (RFC 5905 server mode) for a gps_pps clock, an ntp client, or the local clock."""

import esphome.codegen as cg
from esphome.components.ntp import (
    CONF_GPS_PPS_ID,
    CONF_NTP_ID,
    MIN_ESPHOME,
    network_families,
    only_on_supported,
    ota_pause,
)
import esphome.config_validation as cv
from esphome.const import CONF_ID, CONF_INTERVAL, CONF_PLATFORM, CONF_PORT
import esphome.final_validate as fv
from esphome.types import ConfigType

CODEOWNERS = ["@Gunni"]
DOMAIN = "ntp_server"
DEPENDENCIES = ["network"]
# time: the ntp component's headers include it even when no ntp client is configured.
AUTO_LOAD = ["ntp", "time"]

CONF_LOCAL_STRATUM = "local_stratum"
CONF_ANSWER_WHEN_UNSYNCHRONIZED = "answer_when_unsynchronized"
CONF_RATE_LIMIT = "rate_limit"
CONF_BURST = "burst"
CONF_MAX_CLIENTS = "max_clients"

MAX_CLIENTS = 64  # core::MAX_CLIENTS

ntp_server_ns = cg.esphome_ns.namespace("ntp_server")
NTPServer = ntp_server_ns.class_("NTPServer", cg.Component)
# By name, so a config without gps_pps (or without the ntp client) doesn't need their Python modules' deps.
GpsPpsTime = cg.esphome_ns.namespace("gps_pps").class_("GpsPpsTime")
NTPClient = cg.esphome_ns.namespace("ntp").class_("NTPClient")


def _one_source(config: ConfigType) -> ConfigType:
    if not any(k in config for k in (CONF_GPS_PPS_ID, CONF_NTP_ID, CONF_LOCAL_STRATUM)):
        raise cv.Invalid(
            f"give at least one of {CONF_GPS_PPS_ID}, {CONF_NTP_ID}, {CONF_LOCAL_STRATUM}"
        )
    return config


CONFIG_SCHEMA = cv.All(
    cv.require_esphome_version(*MIN_ESPHOME),
    cv.Schema(
        {
            cv.GenerateID(): cv.declare_id(NTPServer),
            cv.Optional(CONF_GPS_PPS_ID): cv.use_id(GpsPpsTime),
            cv.Optional(CONF_NTP_ID): cv.use_id(NTPClient),
            cv.Optional(CONF_LOCAL_STRATUM): cv.int_range(min=1, max=15),
            cv.Optional(CONF_PORT, default=123): cv.port,
            cv.Optional(CONF_ANSWER_WHEN_UNSYNCHRONIZED, default=True): cv.boolean,
            cv.Optional(CONF_RATE_LIMIT, default={}): cv.Schema(
                {
                    cv.Optional(
                        CONF_INTERVAL, default="2s"
                    ): cv.positive_time_period_milliseconds,
                    cv.Optional(CONF_BURST, default=8): cv.int_range(min=1, max=64),
                }
            ),
            cv.Optional(CONF_MAX_CLIENTS, default=32): cv.int_range(
                min=1, max=MAX_CLIENTS
            ),
        }
    ).extend(cv.COMPONENT_SCHEMA),
    _one_source,
    only_on_supported,
)


def _final_validate(config: ConfigType) -> ConfigType:
    network_families()  # an error when -DNTP_DISABLE_IPV4 / _IPV6 and `network:` leave no family
    # A gps_pps that is a reference clock of the ntp client is served through that client, as its selection
    # picks it or the servers; served directly as well, it would bypass that selection.
    if CONF_GPS_PPS_ID in config:
        for c in fv.full_config.get().get("time", []):
            if (
                c.get(CONF_PLATFORM) == "gps_pps"
                and str(c.get(CONF_ID)) == str(config[CONF_GPS_PPS_ID])
                and CONF_NTP_ID in c
            ):
                raise cv.Invalid(
                    f"{CONF_GPS_PPS_ID}: {config[CONF_GPS_PPS_ID]} is a reference clock of the ntp client "
                    f"{c[CONF_NTP_ID]} (its {CONF_NTP_ID}): serve that client ({CONF_NTP_ID}: {c[CONF_NTP_ID]}) "
                    f"and leave out {CONF_GPS_PPS_ID}"
                )
    return config


FINAL_VALIDATE_SCHEMA = _final_validate


async def to_code(config: ConfigType) -> None:
    args = []
    if (ntp_id := config.get(CONF_NTP_ID)) is not None:
        cg.add_define("USE_NTP_SERVER_NTP")
        args.append(await cg.get_variable(ntp_id))
    var = cg.new_Pvariable(config[CONF_ID], *args)
    await cg.register_component(var, config)
    if CONF_GPS_PPS_ID in config:
        cg.add_define("USE_NTP_SERVER_GPS")
        cg.add(var.set_gps(await cg.get_variable(config[CONF_GPS_PPS_ID])))
    if CONF_LOCAL_STRATUM in config:
        cg.add(var.set_local_stratum(config[CONF_LOCAL_STRATUM]))
    cg.add(var.set_port(config[CONF_PORT]))
    cg.add(var.set_answer_when_unsynchronized(config[CONF_ANSWER_WHEN_UNSYNCHRONIZED]))
    rl = config[CONF_RATE_LIMIT]
    cg.add(var.set_rate_limit(rl[CONF_INTERVAL].total_milliseconds, rl[CONF_BURST]))
    cg.add(var.set_max_clients(config[CONF_MAX_CLIENTS]))
    ota_pause()  # silent while an OTA runs (with `ota:` only)

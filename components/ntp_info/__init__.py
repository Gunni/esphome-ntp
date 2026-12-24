"""ntp_info: the ntp client's statistics as entities (the clock's tracking figures and per-server source figures).

Platforms only (`sensor:`, `text_sensor:`, `binary_sensor:` with `platform: ntp_info`), like openthread_info or
wifi_info: there is no `ntp_info:` block. Every entity is optional. It reads the client and changes nothing in it.
See README.md in this folder.
"""

from collections.abc import Callable
from functools import partial

import esphome.codegen as cg
from esphome.components.const import CONF_SOURCES
from esphome.components.ntp import (
    CONF_NTP_ID,
    MIN_ESPHOME,
    NTPClient,
    only_on_supported,
)
from esphome.components.ntp.time import CONF_DHCP, CONF_DHCP_MAX_SERVERS
import esphome.config_validation as cv
from esphome.const import CONF_ID, CONF_PLATFORM, CONF_SERVERS
from esphome.core.entity_helpers import SubEntities
import esphome.final_validate as fv
from esphome.types import ConfigType

CODEOWNERS = ["@Gunni"]
DOMAIN = "ntp_info"
DEPENDENCIES = ["time"]

CONF_SERVER = "server"
MAX_SERVERS = 8  # ntp::NTPClient::SERVER_SLOTS

ntp_info_ns = cg.esphome_ns.namespace("ntp_info")
NTPInfo = ntp_info_ns.class_("NTPInfo", cg.PollingComponent)


def _unique_servers(sources: list[ConfigType]) -> list[ConfigType]:
    servers = [s[CONF_SERVER] for s in sources]
    if len(set(servers)) != len(servers):
        raise cv.Invalid(f"each {CONF_SERVER} may be listed once")
    return sources


def platform_schema(
    entities: dict[str, cv.Schema], source_entities: dict[str, cv.Schema]
) -> cv.Schema:
    """One platform's schema: its entities about the clock, and under `sources:` its entities per server.

    `server` is the server's place in the client's `servers:` list, counted from 0; the servers DHCP offers
    (`dhcp: true`) follow the listed ones. Sub-devices (`esphome: devices:`) are set per entity, with ESPHome's
    own `device_id:`.
    """
    source_schema = cv.Schema(
        {
            cv.Required(CONF_SERVER): cv.int_range(min=0, max=MAX_SERVERS - 1),
            **{cv.Optional(k): v for k, v in source_entities.items()},
        }
    )
    return cv.All(
        cv.require_esphome_version(*MIN_ESPHOME),
        cv.Schema(
            {
                cv.GenerateID(): cv.declare_id(NTPInfo),
                cv.GenerateID(CONF_NTP_ID): cv.use_id(NTPClient),
                **{cv.Optional(k): v for k, v in entities.items()},
                cv.Optional(CONF_SOURCES): cv.All(
                    cv.ensure_list(source_schema), _unique_servers
                ),
            }
        ).extend(cv.polling_component_schema("60s")),
        only_on_supported,
    )


def final_validate(config: ConfigType) -> ConfigType:
    """Every `server:` is one the client can have: its `servers:`, then up to `dhcp_max_servers` from DHCP.

    An index past them would give entities that never publish.
    """
    client = next(
        (
            c
            for c in fv.full_config.get().get("time", [])
            if c.get(CONF_PLATFORM) == "ntp"
            and str(c.get(CONF_ID)) == str(config[CONF_NTP_ID])
        ),
        None,
    )
    if client is None:
        return config  # not an ntp client: use_id has said so already
    listed = len(client.get(CONF_SERVERS, []))
    dhcp = client.get(CONF_DHCP_MAX_SERVERS, 0) if client.get(CONF_DHCP) else 0
    for i, source in enumerate(config.get(CONF_SOURCES, [])):
        if source[CONF_SERVER] >= listed + dhcp:
            raise cv.Invalid(
                f"{CONF_SERVER} {source[CONF_SERVER]} is not a server of {config[CONF_NTP_ID]}: it has "
                f"{listed} in {CONF_SERVERS}"
                + (f" and up to {dhcp} from DHCP" if dhcp else "")
                + ", counted from 0",
                path=[CONF_SOURCES, i, CONF_SERVER],
            )
    return config


async def new_ntp_info(config: ConfigType) -> cg.MockObj:
    """The NTPInfo of one platform entry; its entities are the platform's to add."""
    ntp = await cg.get_variable(config[CONF_NTP_ID])
    var = cg.new_Pvariable(config[CONF_ID], ntp)
    await cg.register_component(var, config)
    return var


async def add_sources(
    config: ConfigType,
    sub_entities: Callable[[ConfigType], SubEntities],
    kinds: dict[str, cg.MockObj],
    init: cg.MockObj,
    add: cg.MockObj,
) -> None:
    """The per-server entities of one platform entry (`sources:`): `init` with their number, then `add` each."""
    sources = config.get(CONF_SOURCES, [])
    if count := sum(1 for source in sources for key in kinds if key in source):
        cg.add(init(count))
    for source in sources:
        entities = sub_entities(source)
        for key, kind in kinds.items():
            await entities(key, partial(add, source[CONF_SERVER], kind))

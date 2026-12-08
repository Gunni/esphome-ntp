"""gps_pps: a GPS NMEA + PPS reference clock (time platform), the base of a stratum-1 node.

Its entities are separate platforms (`sensor:`, `binary_sensor:`, `text_sensor:` with `platform: gps_pps`).
"""

import esphome.codegen as cg
from esphome.components import gps, time as time_
from esphome.components.ntp import CONF_GPS_PPS_ID
import esphome.config_validation as cv

CODEOWNERS = ["@Gunni"]
DOMAIN = "gps_pps"

gps_pps_ns = cg.esphome_ns.namespace("gps_pps")
GpsPpsTime = gps_pps_ns.class_("GpsPpsTime", time_.RealTimeClock, gps.GPSListener)

GPS_PPS_ID_SCHEMA = cv.Schema({cv.GenerateID(CONF_GPS_PPS_ID): cv.use_id(GpsPpsTime)})

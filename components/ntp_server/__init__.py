"""NTP server component: answers NTP client requests from the ESP32's own SNTP-disciplined clock,
keeps a log of who asked, and serves an admin page at /ntp (see README.md)."""

import esphome.codegen as cg
from esphome.components import socket, time as time_ns, web_server_base
from esphome.components.web_server_base import CONF_WEB_SERVER_BASE_ID
import esphome.config_validation as cv
from esphome.const import (
    CONF_AUTH,
    CONF_ID,
    CONF_PASSWORD,
    CONF_PORT,
    CONF_SSID,
    CONF_TIME_ID,
    PLATFORM_ESP32,
)
import esphome.final_validate as fv

CODEOWNERS = []
DEPENDENCIES = ["wifi", "time"]
AUTO_LOAD = ["web_server_base", "socket"]

# Names of this component's YAML options.
CONF_STRATUM = "stratum"
CONF_HOLDOVER = "holdover"
CONF_RATE_LIMIT = "rate_limit"
CONF_MAX_CLIENTS = "max_clients"
CONF_LOG_SIZE = "log_size"
CONF_SETUP_NETWORK = "setup_network"

ntp_server_ns = cg.esphome_ns.namespace("ntp_server")
NTPServer = ntp_server_ns.class_("NTPServer", cg.Component)


def _wifi_password(value):
    value = cv.string(value)
    if value and not 8 <= len(value) <= 63:
        raise cv.Invalid("A Wi-Fi password must be 8 to 63 characters (or empty for an open network)")
    return value


def _consume_socket(config):
    # One UDP socket for the NTP listener; lets ESPHome check the lwIP socket budget at compile time.
    return socket.consume_sockets(1, "ntp_server", socket.SocketType.UDP)(config)


CONFIG_SCHEMA = cv.All(
    cv.Schema(
        {
            cv.GenerateID(): cv.declare_id(NTPServer),
            cv.GenerateID(CONF_WEB_SERVER_BASE_ID): cv.use_id(web_server_base.WebServerBase),
            cv.Required(CONF_TIME_ID): cv.use_id(time_ns.RealTimeClock),
            cv.Optional(CONF_PORT, default=123): cv.port,
            # SNTP on the ESP32 does not report its upstream's stratum, so we advertise a conservative one.
            cv.Optional(CONF_STRATUM, default=3): cv.int_range(min=2, max=15),
            # After this long without a successful upstream sync we stop answering instead of serving a stale clock.
            cv.Optional(CONF_HOLDOVER, default="24h"): cv.positive_time_period_seconds,
            cv.Optional(CONF_RATE_LIMIT, default=100): cv.int_range(min=1, max=1000),
            cv.Optional(CONF_MAX_CLIENTS, default=32): cv.int_range(min=4, max=256),
            cv.Optional(CONF_LOG_SIZE, default=50): cv.int_range(min=4, max=256),
            # Network that the web page's "Restore setup network" button and the BOOT-button recovery rejoin.
            cv.Optional(CONF_SETUP_NETWORK): cv.Schema(
                {
                    cv.Required(CONF_SSID): cv.All(cv.string, cv.Length(min=1, max=32)),
                    cv.Optional(CONF_PASSWORD, default=""): _wifi_password,
                }
            ),
        }
    ).extend(cv.COMPONENT_SCHEMA),
    cv.only_on([PLATFORM_ESP32]),
    _consume_socket,
)


def _final_validate(config):
    # The page can change the Wi-Fi network, so refuse to build it without authentication.
    web = fv.full_config.get().get("web_server")
    if web is None or CONF_AUTH not in web:
        raise cv.Invalid(
            "ntp_server needs 'web_server:' with an 'auth:' section (username and password); "
            "the admin page can change the Wi-Fi network and must not be open"
        )


FINAL_VALIDATE_SCHEMA = _final_validate


# Generates the C++ that creates the NTPServer and passes it the options above.
async def to_code(config):
    paren = await cg.get_variable(config[CONF_WEB_SERVER_BASE_ID])
    var = cg.new_Pvariable(config[CONF_ID], paren)
    await cg.register_component(var, config)

    clock = await cg.get_variable(config[CONF_TIME_ID])
    cg.add(var.set_time(clock))
    cg.add(var.set_port(config[CONF_PORT]))
    cg.add(var.set_stratum(config[CONF_STRATUM]))
    cg.add(var.set_holdover(int(config[CONF_HOLDOVER].total_seconds)))
    cg.add(var.set_rate_limit(config[CONF_RATE_LIMIT]))
    cg.add(var.set_max_clients(config[CONF_MAX_CLIENTS]))
    cg.add(var.set_log_size(config[CONF_LOG_SIZE]))
    if CONF_SETUP_NETWORK in config:
        net = config[CONF_SETUP_NETWORK]
        cg.add(var.set_setup_network(net[CONF_SSID], net[CONF_PASSWORD]))

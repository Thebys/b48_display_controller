import logging
import os

from esphome import pins
import esphome.codegen as cg
from esphome.components import sensor, uart, web_server_base
from esphome.components.esp32 import add_idf_component, require_vfs_dir
from esphome.components.sensor import Sensor
from esphome.components.web_server_base import CONF_WEB_SERVER_BASE_ID
import esphome.config_validation as cv
import esphome.final_validate as fv
from esphome.const import CONF_ID, CONF_UART_ID

# Requires the native ESP-IDF toolchain APIs (url_to, require_vfs_dir, esp32 partitions) of ESPHome 2026.12.
DEPENDENCIES = ["api", "uart", "sensor", "esp32"]

_LOGGER = logging.getLogger(__name__)

b48_display_controller_ns = cg.esphome_ns.namespace("b48_display_controller")
B48DisplayController = b48_display_controller_ns.class_("B48DisplayController", cg.Component)
B48WebHandler = b48_display_controller_ns.class_("B48WebHandler", cg.Component)

CONF_ENABLED = "enabled"
CONF_DATABASE_PATH = "database_path"
CONF_TRANSITION_DURATION = "transition_duration"
CONF_TIME_SYNC_INTERVAL = "time_sync_interval"
CONF_EMERGENCY_PRIORITY_THRESHOLD = "emergency_priority_threshold"
CONF_RUN_TESTS_ON_STARTUP = "run_tests_on_startup"
CONF_WIPE_DATABASE_ON_BOOT = "wipe_database_on_boot"
CONF_DISPLAY_ENABLE_PIN = "display_enable_pin"  # Test boards only: pulls a pin high to power the display
CONF_MESSAGE_QUEUE_SIZE_SENSOR = "message_queue_size_sensor"
CONF_PURGE_INTERVAL_HOURS = "purge_interval_hours"
CONF_WEB_UI = "web_ui"
CONF_WEB_HANDLER_ID = "web_handler_id"

# joltwallet/esp_littlefs: >= v1.23.2 builds with the ESP-IDF 6 toolchain (picolibc errno fix),
# v1.23.3 fixes a descriptor leak when close() fails.
ESP_LITTLEFS_REF = "v1.23.4"


def _removed_option(value):
    _LOGGER.warning(
        "b48_display_controller: 'run_tests_on_startup' was removed together with the self-tests and is ignored; "
        "please delete it from the configuration"
    )
    return value


def _final_validate(config):
    api_config = fv.full_config.get().get("api", {})
    if not api_config.get("custom_services", False):
        raise cv.Invalid(
            "b48_display_controller registers its own Home Assistant actions: "
            "set 'custom_services: true' in the 'api:' section"
        )
    return config


FINAL_VALIDATE_SCHEMA = _final_validate


WEB_UI_SCHEMA = cv.Schema(
    {
        cv.GenerateID(CONF_WEB_HANDLER_ID): cv.declare_id(B48WebHandler),
        cv.GenerateID(CONF_WEB_SERVER_BASE_ID): cv.use_id(web_server_base.WebServerBase),
        cv.Optional(CONF_ENABLED, default=True): cv.boolean,
    }
)

CONFIG_SCHEMA = cv.All(
    cv.Schema(
        {
            cv.GenerateID(): cv.declare_id(B48DisplayController),
            cv.Required(CONF_UART_ID): cv.use_id(uart.UARTComponent),
            cv.Required(CONF_DATABASE_PATH): cv.string,
            cv.Optional(CONF_TRANSITION_DURATION, default=4): cv.int_range(min=0, max=60),
            # Seconds between time updates sent to the display, 0 disables them
            cv.Optional(CONF_TIME_SYNC_INTERVAL, default=60): cv.int_range(min=0, max=3600),
            cv.Optional(CONF_EMERGENCY_PRIORITY_THRESHOLD, default=95): cv.int_range(min=0, max=100),
            cv.Optional(CONF_RUN_TESTS_ON_STARTUP): _removed_option,
            cv.Optional(CONF_WIPE_DATABASE_ON_BOOT, default=False): cv.boolean,
            cv.Optional(CONF_DISPLAY_ENABLE_PIN): pins.internal_gpio_output_pin_schema,
            cv.Optional(CONF_MESSAGE_QUEUE_SIZE_SENSOR): cv.use_id(Sensor),
            cv.Optional(CONF_PURGE_INTERVAL_HOURS, default=24): cv.int_range(min=1, max=24 * 365),
            cv.Optional(CONF_WEB_UI): WEB_UI_SCHEMA,
        }
    ).extend(cv.COMPONENT_SCHEMA),
    cv.require_esphome_version(2026, 12, 0),
    cv.only_with_framework("esp-idf"),
)


async def to_code(config):
    var = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(var, config)

    uart_dev = await cg.get_variable(config[CONF_UART_ID])
    cg.add(var.set_uart(uart_dev))

    cg.add(var.set_database_path(config[CONF_DATABASE_PATH]))
    cg.add(var.set_transition_duration(config[CONF_TRANSITION_DURATION]))
    cg.add(var.set_time_sync_interval(config[CONF_TIME_SYNC_INTERVAL]))
    cg.add(var.set_emergency_priority_threshold(config[CONF_EMERGENCY_PRIORITY_THRESHOLD]))
    cg.add(var.set_wipe_database_on_boot(config[CONF_WIPE_DATABASE_ON_BOOT]))
    cg.add(var.set_purge_interval_hours(config[CONF_PURGE_INTERVAL_HOURS]))

    if CONF_DISPLAY_ENABLE_PIN in config:
        pin = await cg.gpio_pin_expression(config[CONF_DISPLAY_ENABLE_PIN])
        cg.add(var.set_display_enable_pin(pin))

    if CONF_MESSAGE_QUEUE_SIZE_SENSOR in config:
        sens = await cg.get_variable(config[CONF_MESSAGE_QUEUE_SIZE_SENSOR])
        cg.add(var.set_message_queue_size_sensor(sens))

    # SQLite on LittleFS needs the VFS directory functions (stat, access, ...). ESPHome disables
    # CONFIG_VFS_SUPPORT_DIR by default; without it stat() is missing from the binary, which once made the
    # SQLite VFS believe the database did not exist and truncate it on every boot (see BUGS.md, BUG-001).
    require_vfs_dir()

    # Vendored siara-cc/esp32-idf-sqlite3 with our fixes (ESP-IDF 5/6 build, no truncation on open).
    # Do not replace it with upstream: upstream still truncates existing databases when stat() fails
    # (siara-cc/esp32-idf-sqlite3#40).
    add_idf_component(
        name="esp32-idf-sqlite3",
        path=os.path.join(os.path.dirname(__file__), "esp32-idf-sqlite3"),
    )
    add_idf_component(
        name="joltwallet/esp_littlefs",
        repo="https://github.com/joltwallet/esp_littlefs.git",
        ref=ESP_LITTLEFS_REF,
    )

    web_ui_config = config.get(CONF_WEB_UI)
    if web_ui_config is not None and web_ui_config[CONF_ENABLED]:
        cg.add_define("USE_B48_WEB_UI")
        base = await cg.get_variable(web_ui_config[CONF_WEB_SERVER_BASE_ID])
        web_handler = cg.new_Pvariable(web_ui_config[CONF_WEB_HANDLER_ID], base, var)
        await cg.register_component(web_handler, web_ui_config)

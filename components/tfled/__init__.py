"""ESPHome component for the TF-M3U / TF-M6UR LED sign controller (model word 0x9006).

The wire protocol comes from the reverse engineering of PowerLed.exe and was verified on the
panel with the Python tool of the same repo (tfled/protocol.py, tfled/device.py, tfled/config.py).

Services (all of them queue the work, so the call returns at once; the panel is talked to
in the main loop, one frame per loop):

    tfled.send_text     text, effect, color, align, speed, size
    tfled.send_image    a device program image (the format tfled/image.py writes)
    tfled.send_program  a device program image as a hex string (runtime upload, nothing compiled in)
    tfled.set_brightness  value, mode, windows
    tfled.set_schedule    state, mode, start_min, end_min, windows
    tfled.set_date        days or date
    tfled.get_status      read the device block and publish it to the status sensor

A message is at most 128 characters long and its scale is clamped to what fits into the
panel, so the memory a message needs stays small.
"""

import esphome.codegen as cg
import esphome.config_validation as cv
from esphome import automation
from esphome.components import time
from esphome.components import uart
from esphome.const import CONF_ID, PLATFORM_ESP32

CODEOWNERS = ["@akarl"]
DEPENDENCIES = ["uart"]
AUTO_LOAD = ["light", "text_sensor", "text", "number", "select"]

CONF_ADDRESS = "address"
CONF_TFLED_ID = "tfled_id"
CONF_TEXT = "text"
CONF_IMAGE = "image"
CONF_EFFECT = "effect"
CONF_COLOR = "color"
CONF_ALIGN = "align"
CONF_SPEED = "speed"
CONF_SIZE = "size"
CONF_VALUE = "value"
CONF_MODE = "mode"
CONF_WINDOWS = "windows"
CONF_CLEAR_WINDOWS = "clear_windows"
CONF_STATE = "state"
CONF_START_MIN = "start_min"
CONF_END_MIN = "end_min"
CONF_DAYS = "days"
CONF_DATE = "date"
CONF_TIME_ID = "time_id"

tfled_ns = cg.esphome_ns.namespace("tfled")

TFLedComponent = tfled_ns.class_(
    "TFLedComponent", cg.PollingComponent, uart.UARTDevice
)
TFLedSendTextAction = tfled_ns.class_("TFLedSendTextAction", automation.Action)
TFLedSendImageAction = tfled_ns.class_("TFLedSendImageAction", automation.Action)
TFLedSendProgramAction = tfled_ns.class_("TFLedSendProgramAction", automation.Action)
TFLedSetBrightnessAction = tfled_ns.class_(
    "TFLedSetBrightnessAction", automation.Action
)
TFLedSetRawBrightnessAction = tfled_ns.class_(
    "TFLedSetRawBrightnessAction", automation.Action
)
TFLedSetScheduleAction = tfled_ns.class_("TFLedSetScheduleAction", automation.Action)
TFLedSetDateAction = tfled_ns.class_("TFLedSetDateAction", automation.Action)
TFLedGetStatusAction = tfled_ns.class_("TFLedGetStatusAction", automation.Action)

# The effect ids of the item header (tfled/image.py::EFFECTS).
EFFECTS = {
    "stay": 2,
    "scroll-left": 3,
    "left": 4,
    "scroll-right": 5,
    "right": 6,
    "up": 7,
    "down": 8,
}
ALIGNS = {"left": 0, "center": 1, "right": 2}

CONFIG_SCHEMA = cv.All(
    cv.Schema(
        {
            cv.GenerateID(): cv.declare_id(TFLedComponent),
            cv.Optional(CONF_ADDRESS, default=1): cv.int_range(min=1, max=255),
            # The clock the date of the panel is taken from (optional).
            cv.Optional(CONF_TIME_ID): cv.use_id(time.RealTimeClock),
        }
    )
    .extend(cv.polling_component_schema("60s"))
    .extend(uart.UART_DEVICE_SCHEMA),
    # Rendering a message needs more memory than an ESP8266 has (about 40 kB of free heap).
    cv.only_on([PLATFORM_ESP32]),
)


async def to_code(config):
    var = await uart.new_uart_component(config)
    cg.add(var.set_device_addr(config[CONF_ADDRESS]))
    if CONF_TIME_ID in config:
        await cg.add_variable(var.set_time_id, config[CONF_TIME_ID])


SEND_TEXT_SCHEMA = cv.Schema(
    {
        cv.GenerateID(CONF_TFLED_ID): cv.use_id(TFLedComponent),
        cv.Required(CONF_TEXT): cv.templatable(cv.string),
        cv.Optional(CONF_EFFECT, default="stay"): cv.enum(EFFECTS),
        cv.Optional(CONF_COLOR, default="255,0,0"): cv.templatable(cv.string),
        cv.Optional(CONF_ALIGN, default="center"): cv.enum(ALIGNS),
        cv.Optional(CONF_SPEED, default=1): cv.templatable(cv.int_range(1, 255)),
        cv.Optional(CONF_SIZE, default=0): cv.templatable(cv.int_range(0, 8)),
    }
)


@automation.register_action(
    "tfled.send_text", TFLedSendTextAction, SEND_TEXT_SCHEMA, synchronous=True
)
async def tfled_send_text_to_code(config, action_id, template_arg, args):
    var = cg.new_Pvariable(action_id, template_arg)
    await cg.register_parented(var, config[CONF_TFLED_ID])
    cg.add(var.set_effect(EFFECTS[config[CONF_EFFECT]]))
    cg.add(var.set_align(ALIGNS[config[CONF_ALIGN]]))
    cg.add(var.set_text(await cg.templatable(config[CONF_TEXT], args, cg.std_string)))
    cg.add(var.set_color(await cg.templatable(config[CONF_COLOR], args, cg.std_string)))
    cg.add(var.set_speed(await cg.templatable(config[CONF_SPEED], args, cg.uint8)))
    cg.add(var.set_scale(await cg.templatable(config[CONF_SIZE], args, cg.uint8)))
    return var


def _image_bytes(value):
    """A device program image as a hex string ("aabbcc") or as a list of byte values."""
    if isinstance(value, str):
        text = "".join(value.split())
        if len(text) % 2:
            raise cv.Invalid("the hex image needs an even number of digits")
        try:
            return bytes.fromhex(text)
        except ValueError as err:
            raise cv.Invalid(f"the image is not a hex string: {err}")
    return bytes(value)


SEND_IMAGE_SCHEMA = cv.Schema(
    {
        cv.GenerateID(CONF_TFLED_ID): cv.use_id(TFLedComponent),
        cv.Required(CONF_IMAGE): cv.All(
            cv.Any(cv.string, cv.ensure_list(cv.int_range(0, 255))), _image_bytes
        ),
    }
)


@automation.register_action(
    "tfled.send_image", TFLedSendImageAction, SEND_IMAGE_SCHEMA, synchronous=True
)
async def tfled_send_image_to_code(config, action_id, template_arg, args):
    var = cg.new_Pvariable(action_id, template_arg)
    await cg.register_parented(var, config[CONF_TFLED_ID])
    await automation.templatable_bytes(
        config[CONF_IMAGE], args, var.set_image_template, var.set_image_static, "tfled_image"
    )
    return var


SEND_PROGRAM_SCHEMA = cv.Schema(
    {
        cv.GenerateID(CONF_TFLED_ID): cv.use_id(TFLedComponent),
        cv.Required(CONF_IMAGE): cv.templatable(cv.string),
    }
)


@automation.register_action(
    "tfled.send_program", TFLedSendProgramAction, SEND_PROGRAM_SCHEMA, synchronous=True
)
async def tfled_send_program_to_code(config, action_id, template_arg, args):
    var = cg.new_Pvariable(action_id, template_arg)
    await cg.register_parented(var, config[CONF_TFLED_ID])
    cg.add(var.set_image(await cg.templatable(config[CONF_IMAGE], args, cg.std_string)))
    return var


RAW_BRIGHTNESS_SCHEMA = cv.Schema(
    {
        cv.GenerateID(CONF_TFLED_ID): cv.use_id(TFLedComponent),
        # The panel's scale is 0..15; this action deliberately allows more so the
        # behaviour above 15 can be checked on the hardware.
        cv.Required(CONF_VALUE): cv.templatable(cv.int_range(0, 255)),
    }
)


@automation.register_action(
    "tfled.set_raw_brightness",
    TFLedSetRawBrightnessAction,
    RAW_BRIGHTNESS_SCHEMA,
    synchronous=True,
)
async def tfled_set_raw_brightness_to_code(config, action_id, template_arg, args):
    var = cg.new_Pvariable(action_id, template_arg)
    await cg.register_parented(var, config[CONF_TFLED_ID])
    cg.add(var.set_value(await cg.templatable(config[CONF_VALUE], args, cg.uint8)))
    return var


SET_BRIGHTNESS_SCHEMA = cv.Schema(
    {
        cv.GenerateID(CONF_TFLED_ID): cv.use_id(TFLedComponent),
        # The panel's brightness scale is 0..15 (verified on the panel: 15 is the maximum).
        cv.Required(CONF_VALUE): cv.templatable(cv.int_range(0, 15)),
        cv.Optional(CONF_MODE, default=-1): cv.templatable(cv.int_range(-1, 255)),
        cv.Optional(CONF_WINDOWS, default=""): cv.templatable(cv.string),
        cv.Optional(CONF_CLEAR_WINDOWS, default=False): cv.boolean,
    }
)


@automation.register_action(
    "tfled.set_brightness",
    TFLedSetBrightnessAction,
    SET_BRIGHTNESS_SCHEMA,
    synchronous=True,
)
async def tfled_set_brightness_to_code(config, action_id, template_arg, args):
    var = cg.new_Pvariable(action_id, template_arg)
    await cg.register_parented(var, config[CONF_TFLED_ID])
    cg.add(var.set_value(await cg.templatable(config[CONF_VALUE], args, cg.uint8)))
    cg.add(var.set_mode(await cg.templatable(config[CONF_MODE], args, cg.int_)))
    cg.add(var.set_windows(await cg.templatable(config[CONF_WINDOWS], args, cg.std_string)))
    cg.add(var.set_clear_windows(config[CONF_CLEAR_WINDOWS]))
    return var


SET_SCHEDULE_SCHEMA = cv.Schema(
    {
        cv.GenerateID(CONF_TFLED_ID): cv.use_id(TFLedComponent),
        cv.Optional(CONF_STATE, default=1): cv.templatable(cv.int_range(0, 1)),
        cv.Optional(CONF_MODE, default=1): cv.templatable(cv.int_range(1, 2)),
        cv.Optional(CONF_START_MIN, default=0): cv.templatable(cv.int_range(0, 1440)),
        cv.Optional(CONF_END_MIN, default=0): cv.templatable(cv.int_range(0, 1440)),
        cv.Optional(CONF_WINDOWS, default=""): cv.templatable(cv.string),
    }
)


@automation.register_action(
    "tfled.set_schedule",
    TFLedSetScheduleAction,
    SET_SCHEDULE_SCHEMA,
    synchronous=True,
)
async def tfled_set_schedule_to_code(config, action_id, template_arg, args):
    var = cg.new_Pvariable(action_id, template_arg)
    await cg.register_parented(var, config[CONF_TFLED_ID])
    cg.add(var.set_state(await cg.templatable(config[CONF_STATE], args, cg.uint8)))
    cg.add(var.set_mode(await cg.templatable(config[CONF_MODE], args, cg.uint8)))
    cg.add(
        var.set_start_min(await cg.templatable(config[CONF_START_MIN], args, cg.uint16))
    )
    cg.add(var.set_end_min(await cg.templatable(config[CONF_END_MIN], args, cg.uint16)))
    cg.add(var.set_windows(await cg.templatable(config[CONF_WINDOWS], args, cg.std_string)))
    return var


SET_DATE_SCHEMA = cv.Schema(
    {
        cv.GenerateID(CONF_TFLED_ID): cv.use_id(TFLedComponent),
        cv.Optional(CONF_DAYS, default=0): cv.templatable(cv.int_range(0, 100000)),
        cv.Optional(CONF_DATE, default=""): cv.templatable(cv.string),
    }
)


@automation.register_action(
    "tfled.set_date", TFLedSetDateAction, SET_DATE_SCHEMA, synchronous=True
)
async def tfled_set_date_to_code(config, action_id, template_arg, args):
    var = cg.new_Pvariable(action_id, template_arg)
    await cg.register_parented(var, config[CONF_TFLED_ID])
    cg.add(var.set_days(await cg.templatable(config[CONF_DAYS], args, cg.uint32)))
    cg.add(var.set_date(await cg.templatable(config[CONF_DATE], args, cg.std_string)))
    return var


GET_STATUS_SCHEMA = cv.Schema(
    {
        cv.GenerateID(CONF_TFLED_ID): cv.use_id(TFLedComponent),
    }
)


@automation.register_action(
    "tfled.get_status", TFLedGetStatusAction, GET_STATUS_SCHEMA, synchronous=True
)
async def tfled_get_status_to_code(config, action_id, template_arg, args):
    var = cg.new_Pvariable(action_id, template_arg)
    await cg.register_parented(var, config[CONF_TFLED_ID])
    return var

"""Text platform: the text is the message to show on the panel.

With ESPHome's web_server this is part of the network API of the sign:
    POST /text/<id>/set?value=HELLO
"""

import esphome.codegen as cg
from esphome.components import text
import esphome.config_validation as cv

from . import (
    CONF_ALIGN,
    CONF_COLOR,
    CONF_EFFECT,
    CONF_SPEED,
    CONF_TFLED_ID,
    ALIGNS,
    EFFECTS,
    TFLedComponent,
    tfled_ns,
)

DEPENDENCIES = ["tfled"]

TFLedMessageText = tfled_ns.class_("TFLedMessageText", text.Text)

# A message is at most this long, the panel shows about 16 characters of it at scale 1.
MAX_TEXT_LENGTH = 128


def _parse_color(value):
    parts = value.split(",")
    if len(parts) != 3:
        raise cv.Invalid(f"the colour must be r,g,b, got {value}")
    try:
        channels = [max(0, min(255, int(p))) for p in parts]
    except ValueError:
        raise cv.Invalid(f"the colour must be r,g,b, got {value}")
    return channels


CONFIG_SCHEMA = (
    text.text_schema(TFLedMessageText)
    .extend(
        {
            cv.GenerateID(CONF_TFLED_ID): cv.use_id(TFLedComponent),
            cv.Optional(CONF_EFFECT, default="stay"): cv.enum(EFFECTS),
            cv.Optional(CONF_ALIGN, default="center"): cv.enum(ALIGNS),
            cv.Optional(CONF_SPEED, default=1): cv.int_range(1, 255),
            cv.Optional(CONF_COLOR, default="255,0,0"): cv.string,
        }
    )
)


async def to_code(config):
    var = await text.new_text(config, max_length=MAX_TEXT_LENGTH)
    await cg.register_parented(var, config[CONF_TFLED_ID])
    cg.add(var.set_effect(EFFECTS[config[CONF_EFFECT]]))
    cg.add(var.set_align(ALIGNS[config[CONF_ALIGN]]))
    cg.add(var.set_speed(config[CONF_SPEED]))
    red, green, blue = _parse_color(config[CONF_COLOR])
    cg.add(var.set_color(red, green, blue))

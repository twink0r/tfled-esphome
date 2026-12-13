"""Number platform: the value is the brightness level of the panel (0..15).

With ESPHome's web_server this is part of the network API of the sign:
    POST /number/<id>/set?value=15
"""

import esphome.codegen as cg
from esphome.components import number
import esphome.config_validation as cv
from esphome.const import CONF_MAX_VALUE, CONF_MIN_VALUE, CONF_STEP

from . import CONF_TFLED_ID, TFLedComponent, tfled_ns

DEPENDENCIES = ["tfled"]

TFLedBrightnessNumber = tfled_ns.class_("TFLedBrightnessNumber", number.Number)


def _validate_number(config):
    """The panel's scale is 0..15, so the range has to make sense."""
    if config[CONF_MIN_VALUE] > config[CONF_MAX_VALUE]:
        raise cv.Invalid("min_value must not be greater than max_value")
    if config[CONF_STEP] <= 0:
        raise cv.Invalid("step must be greater than zero")
    return config


CONFIG_SCHEMA = cv.All(
    number.number_schema(TFLedBrightnessNumber)
    .extend(
        {
            cv.GenerateID(CONF_TFLED_ID): cv.use_id(TFLedComponent),
            cv.Optional(CONF_MIN_VALUE, default=0): cv.float_range(min=0, max=15),
            cv.Optional(CONF_MAX_VALUE, default=15): cv.float_range(min=0, max=15),
            cv.Optional(CONF_STEP, default=1): cv.positive_float,
        }
    ),
    _validate_number,
)


async def to_code(config):
    var = await number.new_number(
        config,
        min_value=config[CONF_MIN_VALUE],
        max_value=config[CONF_MAX_VALUE],
        step=config[CONF_STEP],
    )
    await cg.register_parented(var, config[CONF_TFLED_ID])

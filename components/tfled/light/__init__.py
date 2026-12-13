"""Light platform for the TF-M3U / TF-M6UR LED sign controller.

The sign has no colour support on the wire (the colour belongs to the text program), so the light
only carries the brightness.  Writing the brightness rewrites the device block, which the panel
applies with a delay of about 1.5 s.
"""

import esphome.codegen as cg
from esphome.components import light
import esphome.config_validation as cv
from esphome.const import CONF_DEFAULT_TRANSITION_LENGTH, CONF_GAMMA_CORRECT, CONF_OUTPUT_ID

from .. import CONF_TFLED_ID, TFLedComponent, tfled_ns

DEPENDENCIES = ["tfled"]

TFLedLight = tfled_ns.class_("TFLedLight", light.LightOutput, cg.Component)

CONFIG_SCHEMA = cv.All(
    light.BRIGHTNESS_ONLY_LIGHT_SCHEMA.extend(
        {
            cv.GenerateID(CONF_OUTPUT_ID): cv.declare_id(TFLedLight),
            cv.GenerateID(CONF_TFLED_ID): cv.use_id(TFLedComponent),
            # The brightness of the panel is a setting of the panel, not a value that is
            # faded in: a transition would write it again and again (every step of the
            # transition is a write of the device block).
            cv.Optional(
                CONF_DEFAULT_TRANSITION_LENGTH, default="0s"
            ): cv.positive_time_period_milliseconds,
            # The panel's scale is 0..15 and has to stay linear.
            cv.Optional(CONF_GAMMA_CORRECT, default=1.0): cv.positive_float,
        }
    ).extend(cv.COMPONENT_SCHEMA),
)


async def to_code(config):
    var = cg.new_Pvariable(config[CONF_OUTPUT_ID])
    await cg.register_component(var, config)
    await light.register_light(var, config)
    await cg.register_parented(var, config[CONF_TFLED_ID])

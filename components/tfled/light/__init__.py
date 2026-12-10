"""Light platform for the TF-M3U / TF-M6UR LED sign controller.

The sign has no colour support on the wire (the colour belongs to the text program), so the light
only carries the brightness.  Writing the brightness rewrites the device block, which the panel
applies with a delay of about 1.5 s.
"""

import esphome.codegen as cg
from esphome.components import light
import esphome.config_validation as cv
from esphome.const import CONF_OUTPUT_ID

from .. import CONF_TFLED_ID, TFLedComponent, tfled_ns

DEPENDENCIES = ["tfled"]

TFLedLight = tfled_ns.class_("TFLedLight", light.LightOutput, cg.Component)

CONFIG_SCHEMA = cv.All(
    light.BRIGHTNESS_ONLY_LIGHT_SCHEMA.extend(
        {
            cv.GenerateID(CONF_OUTPUT_ID): cv.declare_id(TFLedLight),
            cv.GenerateID(CONF_TFLED_ID): cv.use_id(TFLedComponent),
        }
    ).extend(cv.COMPONENT_SCHEMA),
)


async def to_code(config):
    var = cg.new_Pvariable(config[CONF_OUTPUT_ID])
    await cg.register_component(var, config)
    await light.register_light(var, config)
    await cg.register_parented(var, config[CONF_TFLED_ID])

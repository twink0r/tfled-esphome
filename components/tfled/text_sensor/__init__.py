"""Text sensor with the decoded device block of the TF-M3U / TF-M6UR controller.

The same platform is used twice: once for the state of the panel and once ("error: true")
for the last error.
"""

import esphome.codegen as cg
from esphome.components import text_sensor
import esphome.config_validation as cv
from esphome.const import CONF_ID

from .. import CONF_TFLED_ID, TFLedComponent, tfled_ns

DEPENDENCIES = ["tfled"]

CONF_ERROR = "error"

TFLedStatusSensor = tfled_ns.class_(
    "TFLedStatusSensor", text_sensor.TextSensor, cg.Component
)

CONFIG_SCHEMA = (
    text_sensor.text_sensor_schema()
    .extend(
        {
            cv.GenerateID(): cv.declare_id(TFLedStatusSensor),
            cv.GenerateID(CONF_TFLED_ID): cv.use_id(TFLedComponent),
            # Show the last error of the panel instead of its state.
            cv.Optional(CONF_ERROR, default=False): cv.boolean,
        }
    )
    .extend(cv.COMPONENT_SCHEMA)
)


async def to_code(config):
    var = await text_sensor.new_text_sensor(config)
    await cg.register_component(var, config)
    # set_error has to come before the registration: set_parent() decides with it whether
    # this sensor is the status sensor or the error sensor
    cg.add(var.set_error(config[CONF_ERROR]))
    await cg.register_parented(var, config[CONF_TFLED_ID])

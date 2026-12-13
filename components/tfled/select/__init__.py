"""Select platform: a dropdown with the brightness levels of the panel.

The panel's brightness scale is 0..15, so the option list is read as "level by
position": the first option is level 0, the second level 1 and so on.  The label of
an option is free ("Off", "1", "Max", ...), the position is what counts.

    select:
      - platform: tfled
        id: sign_brightness_select
        name: "LED Sign Brightness"
        options: ["Off", "1", "2", ..., "15"]
        tfled_id: sign
"""

import esphome.codegen as cg
from esphome.components import select
import esphome.config_validation as cv
from esphome.const import CONF_ID, CONF_OPTIONS

from .. import CONF_TFLED_ID, TFLedComponent, tfled_ns

DEPENDENCIES = ["tfled"]

TFLedBrightnessSelect = tfled_ns.class_(
    "TFLedBrightnessSelect", select.Select, cg.Component
)

CONFIG_SCHEMA = select.select_schema(TFLedBrightnessSelect).extend(
    {
        cv.Required(CONF_TFLED_ID): cv.use_id(TFLedComponent),
        cv.Required(CONF_OPTIONS): cv.All(cv.ensure_list(cv.string_strict), cv.Length(min=1)),
    }
)


async def to_code(config):
    var = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(var, config)
    await select.register_select(var, config, options=config[CONF_OPTIONS])
    await cg.register_parented(var, config[CONF_TFLED_ID])

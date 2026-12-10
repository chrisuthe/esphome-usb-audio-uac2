import esphome.codegen as cg
from esphome.components import select
import esphome.config_validation as cv
from esphome.const import ENTITY_CATEGORY_CONFIG
from esphome.cpp_helpers import register_component, register_parented
from esphome.types import ConfigType

from .. import (
    CONF_USB_AUDIO_ID,
    USBAudioComponent,
    final_validate_one_per_hub,
    usb_audio_ns,
)

USBAudioOutputSelect = usb_audio_ns.class_(
    "USBAudioOutputSelect", select.Select, cg.Component
)

# In the order of OutputKind
OUTPUTS = ["Automatic", "Headphones", "Speakers", "Line out", "Digital out"]

CONFIG_SCHEMA = (
    select.select_schema(USBAudioOutputSelect, entity_category=ENTITY_CATEGORY_CONFIG)
    .extend({cv.GenerateID(CONF_USB_AUDIO_ID): cv.use_id(USBAudioComponent)})
    .extend(cv.COMPONENT_SCHEMA)
)

FINAL_VALIDATE_SCHEMA = final_validate_one_per_hub("select")


async def to_code(config: ConfigType) -> None:
    var = await select.new_select(config, options=OUTPUTS)
    await register_component(var, config)
    hub = await cg.get_variable(config[CONF_USB_AUDIO_ID])
    await register_parented(var, hub)

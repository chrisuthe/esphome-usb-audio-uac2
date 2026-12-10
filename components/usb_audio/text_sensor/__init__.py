import esphome.codegen as cg
from esphome.components import text_sensor
import esphome.config_validation as cv
from esphome.const import ENTITY_CATEGORY_DIAGNOSTIC
from esphome.cpp_helpers import register_component, register_parented
from esphome.types import ConfigType

from .. import (
    CONF_USB_AUDIO_ID,
    USBAudioComponent,
    final_validate_one_per_hub,
    usb_audio_ns,
)

USBAudioOutputTextSensor = usb_audio_ns.class_(
    "USBAudioOutputTextSensor", text_sensor.TextSensor, cg.Component
)

CONFIG_SCHEMA = (
    text_sensor.text_sensor_schema(
        USBAudioOutputTextSensor, entity_category=ENTITY_CATEGORY_DIAGNOSTIC
    )
    .extend({cv.GenerateID(CONF_USB_AUDIO_ID): cv.use_id(USBAudioComponent)})
    .extend(cv.COMPONENT_SCHEMA)
)

FINAL_VALIDATE_SCHEMA = final_validate_one_per_hub("text_sensor")


async def to_code(config: ConfigType) -> None:
    var = await text_sensor.new_text_sensor(config)
    await register_component(var, config)
    hub = await cg.get_variable(config[CONF_USB_AUDIO_ID])
    await register_parented(var, hub)

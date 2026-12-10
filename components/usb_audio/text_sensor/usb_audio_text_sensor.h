#pragma once

#include "esphome/core/defines.h"

#ifdef USE_USB_AUDIO

#include "esphome/components/text_sensor/text_sensor.h"
#include "esphome/core/component.h"
#include "esphome/core/helpers.h"

#include "esphome/components/usb_audio/usb_audio.h"

namespace esphome::usb_audio {

/// The output of the connected device that is open for playback, as "interface 4 (headphones)", or "none".
class USBAudioOutputTextSensor : public text_sensor::TextSensor, public Component, public Parented<USBAudioComponent> {
 public:
  void setup() override;
  void dump_config() override;

 protected:
  /// iface is -1 when no output is open.
  void publish_output_(int iface, OutputKind kind);
};

}  // namespace esphome::usb_audio

#endif

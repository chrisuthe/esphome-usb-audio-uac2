#pragma once

#include "esphome/core/defines.h"

#ifdef USE_ESP32

#include "esphome/components/select/select.h"
#include "esphome/core/component.h"
#include "esphome/core/preferences.h"

#include "esphome/components/usb_audio/usb_audio.h"

namespace esphome::usb_audio {

/// Which output of a device with several to play on. The options are in the order of OutputKind.
class USBAudioOutputSelect : public select::Select, public Component, public Parented<USBAudioComponent> {
 public:
  void setup() override;
  void dump_config() override;

 protected:
  void control(size_t index) override;

  ESPPreferenceObject pref_;
};

}  // namespace esphome::usb_audio

#endif

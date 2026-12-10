#include "usb_audio_select.h"

#ifdef USE_ESP32

#include "esphome/core/log.h"

namespace esphome::usb_audio {

static const char *const TAG = "usb_audio.select";

void USBAudioOutputSelect::setup() {
  this->pref_ = this->make_entity_preference<uint8_t>();
  uint8_t index = 0;
  if (!this->pref_.load(&index) || !this->has_index(index))
    index = 0;
  this->publish_state(index);
  this->parent_->set_output_preference(static_cast<OutputKind>(index));
}

void USBAudioOutputSelect::control(size_t index) {
  const uint8_t saved = index;
  this->pref_.save(&saved);
  this->publish_state(index);
  this->parent_->set_output_preference(static_cast<OutputKind>(index));
}

void USBAudioOutputSelect::dump_config() { LOG_SELECT("", "USB Audio Output", this); }

}  // namespace esphome::usb_audio

#endif

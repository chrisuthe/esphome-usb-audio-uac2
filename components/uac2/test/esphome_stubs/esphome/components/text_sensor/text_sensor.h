#pragma once
// Stand-in for ESPHome's text_sensor::TextSensor with the members the USB text sensor uses. What it publishes is kept
// for the test to read.
#include <cstddef>
#include <cstring>
#include <string>
#include <vector>

#define LOG_TEXT_SENSOR(prefix, type, obj) ((void) TAG, (void) (obj))

namespace esphome::text_sensor {

class TextSensor {
 public:
  virtual ~TextSensor() = default;
  void publish_state(const std::string &state) { this->publish_state(state.data(), state.size()); }
  void publish_state(const char *state) { this->publish_state(state, strlen(state)); }
  void publish_state(const char *state, size_t len) {
    this->state.assign(state, len);
    this->published.push_back(this->state);
  }

  std::string state;
  // Each published state, in order
  std::vector<std::string> published;
};

}  // namespace esphome::text_sensor

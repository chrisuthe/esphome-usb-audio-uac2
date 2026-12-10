#pragma once
// Stand-in for ESPHome's microphone::Microphone with the members the USB microphone uses. What it publishes is kept
// for the test to read.
#include <cstdint>
#include <span>
#include <vector>

#include "esphome/components/audio/audio.h"

namespace esphome::microphone {

enum State : uint8_t {
  STATE_STOPPED = 0,
  STATE_STARTING,
  STATE_RUNNING,
  STATE_STOPPING,
};

class Microphone {
 public:
  virtual ~Microphone() = default;
  virtual void start() = 0;
  virtual void stop() = 0;
  bool is_running() const { return this->state_ == STATE_RUNNING; }
  bool is_stopped() const { return this->state_ == STATE_STOPPED; }

  // Each publish_audio_() call, in order
  std::vector<std::vector<uint8_t>> published;

 protected:
  void publish_audio_(std::span<uint8_t> data, const audio::AudioStreamInfo &stream_info) {
    this->published.emplace_back(data.begin(), data.end());
  }

  State state_{STATE_STOPPED};
  bool mute_state_{false};
  audio::AudioStreamInfo audio_stream_info_;
};

}  // namespace esphome::microphone

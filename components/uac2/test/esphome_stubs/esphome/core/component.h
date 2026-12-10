#pragma once
// Stand-in for ESPHome's Component: just enough for the speaker, microphone and hub tests to drive loop() themselves.
#include <cstdint>
#include <functional>
#include <utility>

namespace esphome {

struct LogString;

namespace setup_priority {
inline constexpr float BUS = 1000.0f;
}  // namespace setup_priority

class Component {
 public:
  virtual ~Component() = default;
  virtual void setup() {}
  virtual void loop() {}
  virtual void dump_config() {}
  virtual float get_setup_priority() const { return 0.0f; }
  virtual bool teardown() { return true; }
  void enable_loop() { this->loop_enabled = true; }
  void disable_loop() { this->loop_enabled = false; }
  void enable_loop_soon_any_context() { this->loop_enabled = true; }
  void mark_failed(const LogString *message = nullptr) {}
  bool is_failed() const { return false; }
  // The test runs a pending timeout itself
  void set_timeout(uint32_t id, uint32_t timeout, std::function<void()> &&f) { this->pending_timeout = std::move(f); }
  bool cancel_timeout(uint32_t id) {
    this->pending_timeout = nullptr;
    return true;
  }
  bool loop_enabled{true};
  std::function<void()> pending_timeout;
};

}  // namespace esphome

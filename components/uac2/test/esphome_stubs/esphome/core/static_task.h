#pragma once
namespace esphome {
// The hub test runs the worker's ops itself, and the microphone test the reads of the microphone's task
class StaticTask {
 public:
  template<typename... Args> bool create(Args...) { return true; }
  void *get_handle() const { return nullptr; }
};
}  // namespace esphome

#pragma once
namespace esphome {
// The hub test runs the worker's ops itself
class StaticTask {
 public:
  template<typename... Args> bool create(Args...) { return true; }
};
}  // namespace esphome

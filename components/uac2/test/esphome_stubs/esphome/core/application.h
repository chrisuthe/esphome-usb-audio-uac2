#pragma once
#include <cstdint>
namespace esphome {
// The test defines both
class Application {
 public:
  uint32_t get_loop_component_start_time() const;
};
extern Application App;
}  // namespace esphome

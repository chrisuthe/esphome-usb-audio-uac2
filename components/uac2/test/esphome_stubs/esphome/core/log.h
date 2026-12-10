#pragma once
#include <cstdio>
#include <string>
namespace esphome {
struct LogString;
// The lines logged so far at each level, one per line, for a test to check
inline std::string host_log_warnings;
inline std::string host_log_info;
inline std::string host_log_config;
}  // namespace esphome
#define ESPHOME_LOG_TAG(name, tag) static constexpr const char *const name = tag
#define LOG_STR(s) (reinterpret_cast<const esphome::LogString *>(s))
#define LOG_STR_ARG(s) (reinterpret_cast<const char *>(s))
#define YESNO(b) ((b) ? "YES" : "NO")
#define HOST_LOG_QUIET(tag, ...) \
  do { \
    if (0) { \
      printf(__VA_ARGS__); \
    } \
  } while (0)
#define HOST_LOG_SHOWN(level, tag, ...) \
  do { \
    char host_log_line[256]; \
    snprintf(host_log_line, sizeof(host_log_line), __VA_ARGS__); \
    printf("    [" level "][%s] %s\n", tag, host_log_line); \
    if (level[0] == 'W') { \
      esphome::host_log_warnings += std::string(host_log_line) + "\n"; \
    } \
  } while (0)
#define HOST_LOG_KEPT(lines, tag, ...) \
  do { \
    char host_log_line[256]; \
    snprintf(host_log_line, sizeof(host_log_line), __VA_ARGS__); \
    esphome::lines += std::string(host_log_line) + "\n"; \
  } while (0)
#define ESP_LOGE(tag, ...) HOST_LOG_SHOWN("E", tag, __VA_ARGS__)
#define ESP_LOGW(tag, ...) HOST_LOG_SHOWN("W", tag, __VA_ARGS__)
#define ESP_LOGI(tag, ...) HOST_LOG_KEPT(host_log_info, tag, __VA_ARGS__)
#define ESP_LOGD(tag, ...) HOST_LOG_QUIET(tag, __VA_ARGS__)
#define ESP_LOGV(tag, ...) HOST_LOG_QUIET(tag, __VA_ARGS__)
#define ESP_LOGCONFIG(tag, ...) HOST_LOG_KEPT(host_log_config, tag, __VA_ARGS__)

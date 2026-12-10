// Tests ESPHome's USB audio hub (components/usb_audio/usb_audio.cpp): which output and alternate setting it opens on a
// device, and what it tells the platform. The hub's source is the real one; the USB driver, the platforms, FreeRTOS and
// ESPHome's base classes are stand-ins. pump() plays the hub's worker task and the main loop until both are idle.
// Usage: test_hub

#include <cinttypes>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <initializer_list>
#include <string>
#include <vector>

#include "esphome/components/usb_audio/text_sensor/usb_audio_text_sensor.h"
#include "esphome/components/usb_audio/usb_audio.h"
#include "esphome/core/application.h"
#include "esphome/core/hal.h"
#include "esphome/core/log.h"

using namespace esphome;
using namespace esphome::usb_audio;

static const char *g_test = "";
static uint32_t g_time_ms;

[[noreturn]] static void fail(const char *format, ...) {
  va_list args;
  va_start(args, format);
  printf("FAIL: %s: ", g_test);
  vprintf(format, args);
  printf("\n");
  va_end(args);
  exit(1);
}

uint32_t esphome::millis() { return g_time_ms; }
uint32_t Application::get_loop_component_start_time() const { return g_time_ms; }
Application esphome::App;
extern "C" void vTaskDelay(TickType_t ticks) { g_time_ms += ticks; }

// ---- The USB driver: a device with a table of interfaces ----

struct FakeInterface {
  uint8_t number;
  bool capture;
  uint16_t terminal_type;
  std::vector<uac_host_dev_alt_param_t> alts;
};

// The driver's handle type, here one open interface
struct uac_interface {
  const FakeInterface *iface{nullptr};
  bool open{false};
  uac_host_device_event_cb_t callback{nullptr};
  void *arg{nullptr};
};

static struct FakeDriver {
  std::vector<FakeInterface> interfaces;
  bool present{true};
  uac_host_driver_event_cb_t callback{nullptr};
  void *arg{nullptr};
  uac_interface handles[8];
  int open_handles{0};
  int open_calls{0};
  int close_calls{0};
  int start_calls{0};
  uac_host_stream_config_t last_start{};
  uint8_t last_start_iface{0};
  uint32_t last_open_buffer{0};
  // The result of a start, by the setting it names; ESP_OK when unset
  std::function<esp_err_t(uint8_t alt)> start_result;
  // Runs once, inside the next uac_host_get_device_alt_param()
  std::function<void()> on_alt_param;
  // Interfaces opened and closed, and the platform told a format, in order
  std::string trace;
  // Opens of this interface fail
  uint8_t refused{0};
  // Runs inside uac_host_device_stop(), where the driver waits for its control transfer
  std::function<void()> while_stopping;
  // Calls of usb_host_lib_handle_events()
  int library_events_handled{0};
} g_driver;

static const FakeInterface *find_interface(uint8_t number) {
  for (const auto &iface : g_driver.interfaces) {
    if (iface.number == number)
      return &iface;
  }
  return nullptr;
}

static bool valid(uac_host_device_handle_t handle) {
  return handle >= g_driver.handles && handle < g_driver.handles + 8 && handle->open;
}

static void announce(uint8_t number) {
  const FakeInterface *iface = find_interface(number);
  g_driver.callback(1, number, iface->capture ? UAC_HOST_DRIVER_EVENT_RX_CONNECTED : UAC_HOST_DRIVER_EVENT_TX_CONNECTED,
                    g_driver.arg);
}

// Each open interface hears of it, as from the driver
static void unplug() {
  g_driver.present = false;
  for (auto &handle : g_driver.handles) {
    if (handle.open && handle.callback != nullptr)
      handle.callback(&handle, UAC_HOST_DRIVER_EVENT_DISCONNECTED, handle.arg);
  }
}

extern "C" {
esp_err_t uac_host_install(const uac_host_driver_config_t *config) {
  g_driver.callback = config->callback;
  g_driver.arg = config->callback_arg;
  return ESP_OK;
}
esp_err_t uac_host_uninstall(void) { return ESP_OK; }

esp_err_t uac_host_device_open(const uac_host_device_config_t *config, uac_host_device_handle_t *handle) {
  g_driver.open_calls++;
  *handle = nullptr;
  if (config->buffer_size == 0 || config->buffer_size <= config->buffer_threshold)
    return ESP_ERR_INVALID_ARG;
  const FakeInterface *iface = find_interface(config->iface_num);
  if (!g_driver.present || iface == nullptr)
    return ESP_ERR_NOT_FOUND;
  if (config->iface_num == g_driver.refused)
    return ESP_FAIL;
  for (auto &h : g_driver.handles) {
    // As the driver does, an interface that is open already is handed out again
    if (h.open && h.iface == iface) {
      *handle = &h;
      return ESP_OK;
    }
  }
  for (auto &h : g_driver.handles) {
    if (!h.open) {
      h = uac_interface{iface, true, config->callback, config->callback_arg};
      g_driver.open_handles++;
      g_driver.last_open_buffer = config->buffer_size;
      g_driver.trace += "open " + std::to_string(iface->number) + ";";
      *handle = &h;
      return ESP_OK;
    }
  }
  return ESP_ERR_NO_MEM;
}

esp_err_t uac_host_device_close(uac_host_device_handle_t handle) {
  if (!valid(handle))
    return ESP_ERR_INVALID_ARG;
  handle->open = false;
  g_driver.open_handles--;
  g_driver.close_calls++;
  g_driver.trace += "close " + std::to_string(handle->iface->number) + ";";
  return ESP_OK;
}

esp_err_t uac_host_device_start(uac_host_device_handle_t handle, const uac_host_stream_config_t *config) {
  if (!valid(handle))
    return ESP_ERR_INVALID_ARG;
  g_driver.start_calls++;
  g_driver.last_start = *config;
  g_driver.last_start_iface = handle->iface->number;
  return g_driver.start_result ? g_driver.start_result(config->alt_setting) : ESP_OK;
}

esp_err_t uac_host_device_stop(uac_host_device_handle_t handle) {
  if (!valid(handle))
    return ESP_ERR_INVALID_ARG;
  if (g_driver.while_stopping)
    g_driver.while_stopping();
  return ESP_OK;
}
esp_err_t usb_host_lib_handle_events(TickType_t timeout_ticks, uint32_t *event_flags_ret) {
  g_driver.library_events_handled++;
  *event_flags_ret = 0;
  return ESP_OK;
}
esp_err_t uac_host_device_suspend(uac_host_device_handle_t handle) {
  return valid(handle) ? ESP_OK : ESP_ERR_INVALID_ARG;
}
esp_err_t uac_host_device_resume(uac_host_device_handle_t handle) {
  return valid(handle) ? ESP_OK : ESP_ERR_INVALID_ARG;
}
esp_err_t uac_host_device_read(uac_host_device_handle_t handle, uint8_t *data, uint32_t size, uint32_t *bytes_read,
                               TickType_t timeout) {
  *bytes_read = 0;
  return ESP_ERR_TIMEOUT;
}
esp_err_t uac_host_device_write(uac_host_device_handle_t handle, uint8_t *data, uint32_t size, TickType_t timeout) {
  return ESP_OK;
}
esp_err_t uac_host_device_set_volume(uac_host_device_handle_t handle, uint8_t volume) { return ESP_OK; }
esp_err_t uac_host_device_set_mute(uac_host_device_handle_t handle, bool mute) { return ESP_OK; }
esp_err_t uac_host_device_get_tx_progress(uac_host_device_handle_t handle, uac_host_tx_progress_t *progress) {
  *progress = {};
  return ESP_OK;
}

esp_err_t uac_host_get_device_info(uac_host_device_handle_t handle, uac_host_dev_info_t *info) {
  if (!valid(handle))
    return ESP_ERR_INVALID_ARG;
  *info = {};
  info->type = handle->iface->capture ? UAC_STREAM_RX : UAC_STREAM_TX;
  info->iface_num = handle->iface->number;
  info->iface_alt_num = handle->iface->alts.size();
  info->addr = 1;
  info->terminal_type = handle->iface->terminal_type;
  return ESP_OK;
}

esp_err_t uac_host_get_device_alt_param(uac_host_device_handle_t handle, uint8_t alt, uac_host_dev_alt_param_t *param) {
  if (g_driver.on_alt_param) {
    const std::function<void()> run = std::move(g_driver.on_alt_param);
    g_driver.on_alt_param = nullptr;
    run();
  }
  if (!valid(handle) || alt == 0 || alt > handle->iface->alts.size())
    return ESP_ERR_INVALID_ARG;
  *param = handle->iface->alts[alt - 1];
  return ESP_OK;
}
}

// ---- The hub, its worker and a platform ----

class TestHub : public USBAudioComponent {
 public:
  // What the worker task does with one queued op
  bool run_one_op() {
    Op op;
    if (xQueueReceive(this->op_queue_, &op, 0) != pdTRUE)
      return false;
    this->lock_driver_();
    this->run_op_(op);
    this->unlock_driver_();
    return true;
  }
  // The interface the hub holds open for an endpoint, 0 for none
  uint8_t open_interface(Endpoint endpoint) {
    const uac_host_device_handle_t handle = this->endpoint_(endpoint).handle;
    return handle != nullptr && valid(handle) ? handle->iface->number : 0;
  }
  uint8_t output_count() const { return this->output_count_; }
  bool lists(uint8_t iface) const { return this->output_index_(iface) >= 0; }
};

// Behaves towards the hub as the speaker and microphone do
class FakePlatform : public USBAudioStream {
 public:
  FakePlatform(TestHub &hub, Endpoint endpoint) : USBAudioStream(6400), hub_(hub), endpoint_(endpoint) {}
  audio::AudioStreamInfo get_configured_stream_info() override { return this->configured; }
  void set_usb_format(const audio::AudioStreamInfo &usb_info) override {
    this->usb = usb_info;
    this->told++;
    g_driver.trace += "told;";
  }
  void on_stream_state(StreamEvent event) override {
    this->last = event;
    if (event == StreamEvent::RUNNING) {
      this->running = true;
      return;
    }
    if (event == StreamEvent::LOST)
      this->lost++;
    if (event == StreamEvent::FAILED)
      this->failed++;
    if (this->requested) {
      this->requested = false;
      this->hub_.suspend(this->endpoint_);
    }
    this->running = false;
  }
  bool stream_idle() const override { return !this->busy; }
  void resume() {
    this->requested = true;
    this->hub_.resume(this->endpoint_);
  }

  audio::AudioStreamInfo configured{16, 2, 48000};
  audio::AudioStreamInfo usb{};
  int told{0};
  int lost{0};
  int failed{0};
  StreamEvent last{StreamEvent::RUNNING};
  bool running{false};
  bool requested{false};
  // A writer is still inside the platform
  bool busy{false};

 protected:
  TestHub &hub_;
  Endpoint endpoint_;
};

static void pump(TestHub &hub) {
  for (int i = 0; i < 1000; i++) {
    bool busy = false;
    while (hub.run_one_op())
      busy = true;
    if (hub.loop_enabled) {
      hub.loop();
      busy = true;
    }
    g_time_ms += 10;
    if (!busy)
      return;
  }
  fail("the hub never settled");
}

static uac_host_dev_alt_param_t alt(uint8_t channels, uint8_t subframe, uint8_t resolution,
                                    std::initializer_list<uint32_t> rates = {44100, 48000, 96000}) {
  uac_host_dev_alt_param_t a{};
  a.format = 1;
  a.channels = channels;
  a.subframe_size = subframe;
  a.bit_resolution = resolution;
  a.sample_freq_type = rates.size();
  int i = 0;
  for (const uint32_t rate : rates)
    a.sample_freq[i++] = rate;
  return a;
}

static constexpr uint16_t SPEAKER_TERMINAL = 0x0301;
static constexpr uint16_t HEADPHONES_TERMINAL = 0x0302;

static void clear_log() {
  host_log_warnings.clear();
  host_log_info.clear();
  host_log_config.clear();
}

// CA7-like: speakers and headphones, each with settings 1: 2ch S2 R16, 2: 2ch S3 R24, 3: 2ch S2 R16
static std::vector<FakeInterface> device_a() {
  const std::vector<uac_host_dev_alt_param_t> alts = {alt(2, 2, 16), alt(2, 3, 24), alt(2, 2, 16)};
  return {{3, false, SPEAKER_TERMINAL, alts}, {4, false, HEADPHONES_TERMINAL, alts}};
}

struct Fixture {
  TestHub hub;
  FakePlatform speaker{hub, Endpoint::SPEAKER};
  FakePlatform microphone{hub, Endpoint::MICROPHONE};
  // Each call of the hub's output listener, as "4 headphones;" or "-1;"
  std::string outputs;

  Fixture(const char *name, std::vector<FakeInterface> interfaces) {
    g_test = name;
    g_driver = {};
    g_driver.interfaces = std::move(interfaces);
    clear_log();
    this->hub.register_speaker(&this->speaker);
    this->hub.register_microphone(&this->microphone);
    this->hub.add_on_output_callback([this](int iface, OutputKind kind) {
      this->outputs += iface < 0 ? "-1;" : std::to_string(iface) + " " + LOG_STR_ARG(kind_name(kind)) + ";";
    });
  }
  void setup() { this->hub.setup(); }
  void announce_all() {
    for (const auto &iface : g_driver.interfaces)
      announce(iface.number);
  }
  // Whatever the case left open is closed once the device goes away
  void done() {
    unplug();
    pump(this->hub);
    if (g_driver.open_handles != 0)
      fail("%d handles stay open after the device went away", g_driver.open_handles);
    printf("ok: %s\n", g_test);
  }
};

static int warnings() {
  int count = 0;
  for (const char c : host_log_warnings)
    count += c == '\n';
  return count;
}

static void expect_open(Fixture &f, uint8_t iface, int handles) {
  if (f.hub.open_interface(Endpoint::SPEAKER) != iface)
    fail("interface %u is open, %u was expected", f.hub.open_interface(Endpoint::SPEAKER), iface);
  if (g_driver.open_handles != handles)
    fail("%d handles are open, %d was expected", g_driver.open_handles, handles);
}

static void expect_told(Fixture &f, uint8_t bits, uint8_t channels, uint32_t rate,
                        Endpoint endpoint = Endpoint::SPEAKER) {
  const FakePlatform &platform = endpoint == Endpoint::SPEAKER ? f.speaker : f.microphone;
  const audio::AudioStreamInfo &usb = platform.usb;
  if (platform.told == 0)
    fail("the platform was never told the USB format");
  if (usb != audio::AudioStreamInfo(bits, channels, rate))
    fail("the platform was told %u/%u/%" PRIu32 ", %u/%u/%" PRIu32 " was expected", usb.get_bits_per_sample(),
         usb.get_channels(), usb.get_sample_rate(), bits, channels, rate);
}

static void expect_start(uint8_t alt, uint32_t rate) {
  if (g_driver.start_calls == 0)
    fail("no start was called");
  if (g_driver.last_start.alt_setting != alt || g_driver.last_start.sample_freq != rate)
    fail("start was called with alt_setting %u and %" PRIu32 " Hz, %u and %" PRIu32 " were expected",
         g_driver.last_start.alt_setting, g_driver.last_start.sample_freq, alt, rate);
}

static void expect_warning(const char *text) {
  if (host_log_warnings.find(text) == std::string::npos)
    fail("no WARNING says \"%s\"; the warnings were:\n%s", text, host_log_warnings.c_str());
}

// `lines`: those of one level, as host_log_config
static void expect_logged(const std::string &lines, const char *level, const std::string &text) {
  if (lines.find(text) == std::string::npos)
    fail("no %s line says \"%s\"; the %s lines were:\n%s", level, text.c_str(), level, lines.c_str());
}

static void expect_outputs(Fixture &f, const char *calls) {
  if (f.outputs != calls)
    fail("the output listener heard \"%s\", \"%s\" was expected", f.outputs.c_str(), calls);
}

static void dump_config(Fixture &f) {
  clear_log();
  f.hub.dump_config();
}

// Each WARNING, logged since the case began, is said again by the config dump in the same words
static void expect_said_again(Fixture &f, std::initializer_list<const char *> texts) {
  for (const char *text : texts)
    expect_warning(text);
  dump_config(f);
  for (const char *text : texts)
    expect_warning(text);
}

static void expect_dump_without_warnings(Fixture &f) {
  dump_config(f);
  if (!host_log_warnings.empty())
    fail("the config dump logged WARNINGs:\n%s", host_log_warnings.c_str());
}

static void test_default_output() {
  Fixture f("default output", device_a());
  f.setup();
  f.announce_all();
  pump(f.hub);
  expect_open(f, 4, 1);
  expect_told(f, 16, 2, 48000);
  const char *lines[] = {
      "Speaker: interface 4 (headphones), setting 1: 48000 Hz, 16-bit, 2 channels",
      "This output also offers 24-bit and 44100, 96000 Hz; set bits_per_sample or sample_rate on the usb_audio speaker "
      "to use them",
      "Other outputs: interface 3 (speakers)",
  };
  std::string at_plug_in, in_dump;
  for (const char *line : lines) {
    at_plug_in += std::string(line) + "\n";
    in_dump += "  " + std::string(line) + "\n";
  }
  expect_logged(host_log_info, "INFO", at_plug_in);
  expect_dump_without_warnings(f);
  expect_logged(host_log_config, "CONFIG", "Device connected: YES\n");
  expect_logged(host_log_config, "CONFIG", in_dump);
  f.done();
}

static void test_dump_without_a_device() {
  {
    Fixture f("dump without a device", device_a());
    f.hub.set_preferred_speaker_interface(9);
    f.speaker.configured = audio::AudioStreamInfo(24, 2, 48000);
    f.setup();
    f.hub.set_output_preference(OutputKind::LINE_OUT);
    pump(f.hub);
    expect_dump_without_warnings(f);
    expect_logged(host_log_config, "CONFIG", "Device connected: NO\n");
    if (host_log_config.find("Speaker:") != std::string::npos)
      fail("the config dump names an output:\n%s", host_log_config.c_str());
    f.done();
  }
  {
    Fixture f("dump without a device", {{3, false, SPEAKER_TERMINAL, {alt(1, 2, 16)}}});
    f.setup();
    f.announce_all();
    pump(f.hub);
    expect_open(f, 3, 1);
    unplug();
    pump(f.hub);
    expect_dump_without_warnings(f);
    expect_logged(host_log_config, "CONFIG", "Device connected: NO\n");
    f.done();
  }
}

static void test_late_second_output() {
  Fixture f("late second output", device_a());
  f.setup();
  announce(3);
  pump(f.hub);
  announce(4);
  pump(f.hub);
  expect_open(f, 4, 1);
  f.done();
}

static void test_config_line() {
  Fixture f("config line", device_a());
  f.hub.set_preferred_speaker_interface(3);
  f.setup();
  f.announce_all();
  pump(f.hub);
  expect_open(f, 3, 1);
  if (warnings() != 0)
    fail("%d WARNINGs logged for a speaker_interface the device has", warnings());
  f.done();
}

static void test_config_line_absent() {
  Fixture f("config line absent", device_a());
  f.hub.set_preferred_speaker_interface(9);
  f.setup();
  f.announce_all();
  pump(f.hub);
  expect_open(f, 4, 1);
  expect_warning("speaker_interface 9 is not a usable output of this device; using interface 4 (headphones)");
  f.done();
}

static void test_selector() {
  Fixture f("selector", device_a());
  f.setup();
  f.announce_all();
  pump(f.hub);
  f.hub.set_output_preference(OutputKind::SPEAKERS);
  pump(f.hub);
  expect_open(f, 3, 1);
  if (f.speaker.lost != 1)
    fail("the platform saw LOST %d times, once was expected", f.speaker.lost);
  if (f.hub.get_output_preference() != OutputKind::SPEAKERS)
    fail("the selector reads back as %u", static_cast<unsigned>(f.hub.get_output_preference()));
  f.done();
}

static void test_selector_outranks() {
  Fixture f("selector outranks", device_a());
  f.hub.set_preferred_speaker_interface(3);
  f.setup();
  f.hub.set_output_preference(OutputKind::HEADPHONES);
  f.announce_all();
  pump(f.hub);
  expect_open(f, 4, 1);
  f.done();
}

static void test_selector_without_effect() {
  {
    Fixture f("selector without effect", device_a());
    f.setup();
    f.announce_all();
    pump(f.hub);
    expect_open(f, 4, 1);
    const int closes = g_driver.close_calls;
    host_log_warnings.clear();
    f.hub.set_output_preference(OutputKind::LINE_OUT);
    pump(f.hub);
    expect_open(f, 4, 1);
    // Pin: the hub before this task made no close call here either
    if (g_driver.close_calls != closes)
      fail("%d close calls for a selector kind the device lacks", g_driver.close_calls - closes);
    expect_warning("No usable line out on this device; using interface 4 (headphones)");
    f.done();
  }
  {
    Fixture f("selector without effect", device_a());
    f.setup();
    f.hub.set_output_preference(OutputKind::SPEAKERS);
    pump(f.hub);
    if (g_driver.open_calls != 0 || warnings() != 0 || f.speaker.lost != 0)
      fail("with no device connected the selector made %d open calls, %d WARNINGs and %d LOST", g_driver.open_calls,
           warnings(), f.speaker.lost);
    f.done();
  }
}

static void test_selector_before_the_device() {
  const std::vector<uac_host_dev_alt_param_t> alts = {alt(2, 2, 16)};
  Fixture f("selector before the device", {{3, false, SPEAKER_TERMINAL, alts}});
  f.setup();
  f.hub.set_output_preference(OutputKind::HEADPHONES);
  f.announce_all();
  pump(f.hub);
  expect_open(f, 3, 1);
  if (f.hub.get_output_preference() != OutputKind::HEADPHONES)
    fail("the selector reads back as %u", static_cast<unsigned>(f.hub.get_output_preference()));
  f.done();
}

static void test_named_setting() {
  Fixture f("named setting", device_a());
  f.setup();
  f.announce_all();
  pump(f.hub);
  f.speaker.resume();
  pump(f.hub);
  expect_start(1, 48000);
  if (g_driver.last_start_iface != 4)
    fail("interface %u was started, 4 was expected", g_driver.last_start_iface);
  if (!f.speaker.running)
    fail("the platform was not told the stream runs");
  f.done();
}

static void test_24_bit_wish() {
  Fixture f("24-bit wish", device_a());
  f.speaker.configured = audio::AudioStreamInfo(24, 2, 48000);
  f.setup();
  f.announce_all();
  pump(f.hub);
  f.speaker.resume();
  pump(f.hub);
  expect_start(2, 48000);
  expect_told(f, 24, 2, 48000);
  f.done();
}

static void test_padded() {
  Fixture f("padded", {{3, false, SPEAKER_TERMINAL, {alt(2, 4, 24)}}});
  f.setup();
  f.announce_all();
  pump(f.hub);
  expect_open(f, 3, 1);
  expect_told(f, 32, 2, 48000);
  // The speaker fills the ring buffer to the whole configured frames that fit its buffer, in the USB format's bytes
  const uint32_t ring = 6400 / 4 * 8;
  if (g_driver.last_open_buffer < ring || g_driver.last_open_buffer > ring + 8)
    fail("the ring buffer was opened with %" PRIu32 " bytes, the speaker fills %" PRIu32, g_driver.last_open_buffer,
         ring);
  f.done();
}

static void test_setting_dropped() {
  Fixture f("setting dropped", device_a());
  f.setup();
  f.announce_all();
  pump(f.hub);
  g_driver.start_result = [](uint8_t alt) { return alt == 1 ? ESP_ERR_NOT_SUPPORTED : ESP_OK; };
  f.speaker.resume();
  pump(f.hub);
  expect_start(1, 48000);
  expect_warning("Speaker interface 4 setting 1 did not start; dropping it");
  f.speaker.resume();
  pump(f.hub);
  expect_start(3, 48000);
  if (g_driver.last_start_iface != 4)
    fail("interface %u was started, 4 was expected", g_driver.last_start_iface);
  if (!f.speaker.running)
    fail("the platform was not told the stream runs");
  // Closed and opened again, the output is heard of once
  expect_outputs(f, "4 headphones;");
  f.done();
}

static void test_nothing_starts() {
  Fixture f("nothing starts", device_a());
  f.setup();
  f.announce_all();
  pump(f.hub);
  g_driver.start_result = [](uint8_t alt) { return ESP_ERR_NOT_SUPPORTED; };
  int opens = 0;
  for (int i = 0; i < 10; i++) {
    // Each resume starts one setting: three on each of the two outputs, then none is left
    if (i == 7)
      opens = g_driver.open_calls;
    f.speaker.resume();
    pump(f.hub);
  }
  if (f.speaker.last != StreamEvent::FAILED)
    fail("the platform last heard %u, FAILED was expected", static_cast<unsigned>(f.speaker.last));
  if (g_driver.open_calls >= 40)
    fail("%d open calls", g_driver.open_calls);
  if (g_driver.start_calls != 6)
    fail("%d start calls, 6 were expected", g_driver.start_calls);
  if (g_driver.open_calls != opens)
    fail("%d open calls over the last three resumes", g_driver.open_calls - opens);
  if (g_driver.open_handles != 0)
    fail("%d handles are open", g_driver.open_handles);
  f.done();
}

static void test_unplug_during_probe() {
  for (const bool inside : {false, true}) {
    Fixture f("unplug during probe", device_a());
    f.setup();
    f.announce_all();
    f.hub.loop();
    if (inside) {
      // The device goes away while the worker holds the interface it probes
      g_driver.on_alt_param = unplug;
      f.hub.run_one_op();
    } else {
      f.hub.run_one_op();
      unplug();
    }
    pump(f.hub);
    // Pin, after a probe: the hub before this task left no handle open either
    if (g_driver.open_handles != 0)
      fail("%d handles are open after the device went away %s a probe", g_driver.open_handles,
           inside ? "inside" : "after");
    g_driver.present = true;
    f.announce_all();
    pump(f.hub);
    expect_open(f, 4, 1);
    f.done();
  }
}

// The driver refuses a setting whose packets exceed its endpoint's max packet size
static void test_setting_too_large() {
  Fixture f("setting too large", device_a());
  f.setup();
  f.announce_all();
  pump(f.hub);
  g_driver.start_result = [](uint8_t alt) { return alt == 1 ? ESP_ERR_INVALID_SIZE : ESP_OK; };
  f.speaker.resume();
  pump(f.hub);
  expect_start(1, 48000);
  expect_warning("Speaker interface 4 setting 1 did not start; dropping it");
  f.speaker.resume();
  pump(f.hub);
  expect_start(3, 48000);
  if (g_driver.last_start_iface != 4)
    fail("interface %u was started, 4 was expected", g_driver.last_start_iface);
  if (!f.speaker.running)
    fail("the platform was not told the stream runs");
  f.done();
}

// A switch closes the open output only once the platform is idle, and tells it the new format only after the close
static void test_switch_waits_for_the_platform() {
  Fixture f("switch waits for the platform", device_a());
  f.setup();
  f.announce_all();
  pump(f.hub);
  expect_open(f, 4, 1);
  const int closes = g_driver.close_calls;
  const int told = f.speaker.told;
  g_driver.trace.clear();
  f.speaker.busy = true;
  f.hub.set_output_preference(OutputKind::SPEAKERS);
  for (int i = 0; i < 5; i++) {
    while (f.hub.run_one_op()) {
    }
    f.hub.loop();
    g_time_ms += 10;
  }
  if (g_driver.close_calls != closes)
    fail("%d close calls while the platform was busy", g_driver.close_calls - closes);
  if (f.speaker.told != told)
    fail("the platform was told a format %d times while busy", f.speaker.told - told);
  f.speaker.busy = false;
  pump(f.hub);
  if (g_driver.trace != "close 4;told;open 3;")
    fail("the driver and the platform saw \"%s\", \"close 4;told;open 3;\" was expected", g_driver.trace.c_str());
  expect_open(f, 3, 1);
  f.done();
}

// The device goes away while the open output closes for a switch, or while an output is probed. Another device then
// comes at the same address with other interface numbers, as when DACs are swapped.
static void test_unplug_while_closing_or_probing() {
  for (const bool probing : {false, true}) {
    Fixture f("unplug while closing or probing", device_a());
    f.setup();
    f.announce_all();
    if (probing) {
      f.hub.loop();
      g_driver.on_alt_param = unplug;
      f.hub.run_one_op();
    } else {
      pump(f.hub);
      expect_open(f, 4, 1);
      f.hub.set_output_preference(OutputKind::SPEAKERS);
      f.hub.loop();
      unplug();
    }
    pump(f.hub);
    if (g_driver.open_handles != 0)
      fail("%d handles are open after the device went away while %s", g_driver.open_handles,
           probing ? "probing" : "closing");
    const std::vector<uac_host_dev_alt_param_t> alts = {alt(2, 2, 16)};
    g_driver.interfaces = {{5, false, SPEAKER_TERMINAL, alts}, {6, false, SPEAKER_TERMINAL, alts}};
    g_driver.present = true;
    f.announce_all();
    pump(f.hub);
    expect_open(f, 5, 1);
    if (f.hub.lists(3) || f.hub.lists(4) || f.hub.output_count() != 2)
      fail("the hub lists %u outputs, interface 3 %s and interface 4 %s", f.hub.output_count(),
           f.hub.lists(3) ? "among them" : "not", f.hub.lists(4) ? "among them" : "not");
    f.speaker.resume();
    pump(f.hub);
    if (!f.speaker.running || g_driver.last_start_iface != 5)
      fail("interface %u was started, 5 was expected to run", g_driver.last_start_iface);
    expect_open(f, 5, 1);
    f.done();
  }
}

static void test_rate_missing() {
  Fixture f("rate missing", {{3, false, SPEAKER_TERMINAL, {alt(2, 2, 16, {44100})}}});
  f.setup();
  f.announce_all();
  pump(f.hub);
  f.speaker.resume();
  pump(f.hub);
  if (f.speaker.last != StreamEvent::FAILED)
    fail("the platform last heard %u, FAILED was expected", static_cast<unsigned>(f.speaker.last));
  if (g_driver.start_calls != 0)
    fail("%d start calls", g_driver.start_calls);
  expect_warning("Speaker interface 3 does not offer 48000 Hz, only 44100 Hz");
  f.done();
}

// Plugged in before the network log is up, the device that cannot play says why in the config dump
static void test_rate_missing_at_boot() {
  Fixture f("rate missing, attached at boot", {{3, false, SPEAKER_TERMINAL, {alt(2, 2, 16, {44100})}}});
  f.setup();
  f.announce_all();
  pump(f.hub);
  const char *reason = "Speaker interface 3 does not offer 48000 Hz, only 44100 Hz; the speaker, resampler and media "
                       "pipeline need the same rate\n";
  dump_config(f);
  // With no interface open the hub would not hear of an unplug
  expect_logged(host_log_config, "CONFIG", "Device connected: UNKNOWN\n");
  expect_warning(reason);
  // The settings were listed at plug-in
  if (!host_log_info.empty())
    fail("the config dump logged at INFO:\n%s", host_log_info.c_str());
  unplug();
  pump(f.hub);
  dump_config(f);
  expect_logged(host_log_config, "CONFIG", "Device connected: UNKNOWN\n");
  expect_warning(reason);
  f.done();
}

static void test_nothing_starts_in_the_dump() {
  Fixture f("nothing starts, in the dump", device_a());
  f.setup();
  f.announce_all();
  pump(f.hub);
  g_driver.start_result = [](uint8_t alt) { return ESP_ERR_NOT_SUPPORTED; };
  for (int i = 0; i < 7; i++) {
    f.speaker.resume();
    pump(f.hub);
  }
  expect_open(f, 0, 0);
  expect_said_again(f, {"Speaker interface 3 has no setting left that starts\n",
                        "Speaker interface 4 has no setting left that starts\n"});
  expect_logged(host_log_config, "CONFIG", "Device connected: UNKNOWN\n");
  f.done();
}

static void test_format_missing_in_the_dump() {
  Fixture f("format missing, in the dump", {{3, false, SPEAKER_TERMINAL, {alt(6, 2, 16)}}});
  f.setup();
  f.announce_all();
  pump(f.hub);
  expect_said_again(f, {"Speaker interface 3 does not support requested format (channels=2 bits=16 sample_rate=48000 "
                        "Hz)\n"});
  expect_logged(host_log_config, "CONFIG", "Device connected: UNKNOWN\n");
  f.done();
}

// Its probe could not open it, so no reason of the other kinds is known
static void test_not_read_in_the_dump() {
  Fixture f("not read, in the dump", {{3, false, SPEAKER_TERMINAL, {alt(2, 2, 16)}}});
  g_driver.refused = 3;
  f.setup();
  f.announce_all();
  pump(f.hub);
  expect_open(f, 0, 0);
  expect_warning("Failed to open Speaker interface 3: ");
  dump_config(f);
  expect_logged(host_log_config, "CONFIG", "Device connected: UNKNOWN\n");
  expect_warning("Speaker interface 3 could not be read\n");
  if (warnings() != 1)
    fail("the config dump logged %d WARNINGs, 1 was expected:\n%s", warnings(), host_log_warnings.c_str());
  f.done();
}

// Read at plug-in, but not again after a setting was dropped
static void test_not_read_again_in_the_dump() {
  Fixture f("not read again, in the dump", {{3, false, SPEAKER_TERMINAL, {alt(2, 2, 16)}}});
  f.setup();
  f.announce_all();
  pump(f.hub);
  expect_open(f, 3, 1);
  g_driver.start_result = [](uint8_t alt) { return ESP_ERR_NOT_SUPPORTED; };
  g_driver.refused = 3;
  for (int i = 0; i < 2; i++) {
    f.speaker.resume();
    pump(f.hub);
  }
  expect_open(f, 0, 0);
  expect_warning("Failed to open Speaker interface 3: ");
  dump_config(f);
  expect_logged(host_log_config, "CONFIG", "Device connected: UNKNOWN\n");
  expect_warning("Speaker interface 3 could not be read\n");
  if (warnings() != 1)
    fail("the config dump logged %d WARNINGs, 1 was expected:\n%s", warnings(), host_log_warnings.c_str());
  f.done();
}

// The selector's kind and speaker_interface, while the output in use is another
static void test_choice_in_the_dump() {
  {
    Fixture f("kind and speaker_interface missing, in the dump", device_a());
    f.hub.set_preferred_speaker_interface(9);
    f.setup();
    f.hub.set_output_preference(OutputKind::LINE_OUT);
    f.announce_all();
    pump(f.hub);
    expect_open(f, 4, 1);
    expect_said_again(f, {
                             "No usable line out on this device; using interface 4 (headphones)\n",
                             "speaker_interface 9 is not a usable output of this device; using interface 4 "
                             "(headphones)\n",
                         });
    // The kind is met now, and outranks speaker_interface
    f.hub.set_output_preference(OutputKind::HEADPHONES);
    pump(f.hub);
    expect_open(f, 4, 1);
    expect_dump_without_warnings(f);
    f.done();
  }
  {
    Fixture f("kind and speaker_interface met, in the dump", device_a());
    f.hub.set_preferred_speaker_interface(3);
    f.setup();
    f.hub.set_output_preference(OutputKind::SPEAKERS);
    f.announce_all();
    pump(f.hub);
    expect_open(f, 3, 1);
    expect_dump_without_warnings(f);
    f.done();
  }
}

static void test_narrowing_in_the_dump() {
  {
    Fixture f("narrowing, in the dump", {{3, false, SPEAKER_TERMINAL, {alt(2, 2, 16)}}});
    f.speaker.configured = audio::AudioStreamInfo(24, 2, 48000);
    f.setup();
    f.announce_all();
    pump(f.hub);
    expect_said_again(f, {"24-bit audio is sent as 16-bit\n"});
    f.done();
  }
  {
    Fixture f("no narrowing, in the dump", device_a());
    f.speaker.configured = audio::AudioStreamInfo(24, 2, 48000);
    f.setup();
    f.announce_all();
    pump(f.hub);
    expect_dump_without_warnings(f);
    f.done();
  }
}

static void test_mixing_down_in_the_dump() {
  {
    Fixture f("mixing down, in the dump", {{3, false, SPEAKER_TERMINAL, {alt(1, 2, 16)}}});
    f.setup();
    f.announce_all();
    pump(f.hub);
    expect_said_again(f, {"Stereo audio is mixed down to mono\n"});
    f.done();
  }
  {
    Fixture f("no mixing down, in the dump", {{3, false, SPEAKER_TERMINAL, {alt(2, 2, 16)}}});
    f.setup();
    f.announce_all();
    pump(f.hub);
    expect_dump_without_warnings(f);
    f.done();
  }
}

static void test_narrowing_is_said() {
  Fixture f("narrowing is said", {{3, false, SPEAKER_TERMINAL, {alt(2, 2, 16)}}});
  f.speaker.configured = audio::AudioStreamInfo(24, 2, 48000);
  f.setup();
  f.announce_all();
  pump(f.hub);
  expect_told(f, 16, 2, 48000);
  expect_warning("24-bit audio is sent as 16-bit");
  f.done();
}

static void test_mixing_down_is_said() {
  Fixture f("mixing down is said", {{3, false, SPEAKER_TERMINAL, {alt(1, 2, 16)}}});
  f.setup();
  f.announce_all();
  pump(f.hub);
  expect_told(f, 16, 1, 48000);
  expect_warning("Stereo audio is mixed down to mono");
  f.done();
}

static constexpr uint16_t MICROPHONE_TERMINAL = 0x0201;

// Opens capture interface 1 with these settings and starts it for a microphone configured as `configured`
static void start_microphone(Fixture &f, std::vector<uac_host_dev_alt_param_t> alts,
                             audio::AudioStreamInfo configured) {
  g_driver.interfaces = {{1, true, MICROPHONE_TERMINAL, std::move(alts)}};
  f.microphone.configured = configured;
  f.setup();
  f.announce_all();
  pump(f.hub);
  f.microphone.resume();
  pump(f.hub);
}

static void test_microphone() {
  Fixture f("microphone", {});
  start_microphone(f, {alt(1, 2, 16, {48000})}, audio::AudioStreamInfo(16, 2, 48000));
  expect_start(1, 48000);
  expect_told(f, 16, 1, 48000, Endpoint::MICROPHONE);
  // Each sample is sent on both channels; nothing is lost
  if (warnings() != 0)
    fail("%d WARNINGs logged for a mono device:\n%s", warnings(), host_log_warnings.c_str());
  f.done();
}

static void test_microphone_rate_missing() {
  Fixture f("microphone rate missing", {});
  start_microphone(f, {alt(2, 2, 16, {16000})}, audio::AudioStreamInfo(16, 2, 48000));
  if (f.microphone.last != StreamEvent::FAILED)
    fail("the platform last heard %u, FAILED was expected", static_cast<unsigned>(f.microphone.last));
  if (g_driver.start_calls != 0)
    fail("%d start calls", g_driver.start_calls);
  expect_warning("Microphone interface 1 does not offer 48000 Hz, only 16000 Hz");
  if (warnings() != 1)
    fail("%d WARNINGs logged, one was expected:\n%s", warnings(), host_log_warnings.c_str());
  f.done();
}

static void test_microphone_narrowed() {
  Fixture f("microphone narrowed", {});
  start_microphone(f, {alt(2, 3, 24, {48000})}, audio::AudioStreamInfo(16, 1, 48000));
  expect_start(1, 48000);
  expect_told(f, 24, 2, 48000, Endpoint::MICROPHONE);
  expect_warning("24-bit microphone audio is narrowed to 16-bit");
  expect_warning("Stereo microphone audio is mixed down to mono");
  f.done();
}

static void test_microphone_padded() {
  Fixture f("microphone padded", {});
  start_microphone(f, {alt(2, 2, 16, {48000})}, audio::AudioStreamInfo(24, 2, 48000));
  expect_start(1, 48000);
  expect_told(f, 16, 2, 48000, Endpoint::MICROPHONE);
  if (warnings() != 0)
    fail("%d WARNINGs logged for a narrower device sample:\n%s", warnings(), host_log_warnings.c_str());
  f.done();
}

// The warning goes by the device's bit resolution; the format the platform converts from by its subframe size
static void test_microphone_resolution() {
  {
    Fixture f("microphone 24-bit in 4 bytes", {});
    start_microphone(f, {alt(2, 4, 24, {48000})}, audio::AudioStreamInfo(24, 2, 48000));
    expect_start(1, 48000);
    expect_told(f, 32, 2, 48000, Endpoint::MICROPHONE);
    if (warnings() != 0)
      fail("%d WARNINGs logged for 24-bit samples read as 24-bit:\n%s", warnings(), host_log_warnings.c_str());
    f.done();
  }
  {
    Fixture f("microphone 24-bit in 4 bytes to 16-bit", {});
    start_microphone(f, {alt(2, 4, 24, {48000})}, audio::AudioStreamInfo(16, 2, 48000));
    expect_told(f, 32, 2, 48000, Endpoint::MICROPHONE);
    expect_warning("24-bit microphone audio is narrowed to 16-bit");
    f.done();
  }
}

// iface -1: none is open
static void expect_open_output(Fixture &f, int iface, OutputKind kind = OutputKind::AUTOMATIC) {
  uint8_t open = 0;
  OutputKind open_kind = OutputKind::AUTOMATIC;
  const bool any = f.hub.get_open_output(open, open_kind);
  if (iface < 0 ? !any : any && open == iface && open_kind == kind)
    return;
  if (any)
    fail("get_open_output gives interface %u (%s)", open, LOG_STR_ARG(kind_name(open_kind)));
  fail("get_open_output gives none");
}

static void test_in_use_at_plug_in() {
  Fixture f("in use at plug-in", device_a());
  f.setup();
  f.announce_all();
  pump(f.hub);
  expect_outputs(f, "4 headphones;");
  expect_open_output(f, 4, OutputKind::HEADPHONES);
  f.done();
}

static void test_in_use_after_a_switch() {
  Fixture f("in use after a switch", device_a());
  f.setup();
  f.announce_all();
  pump(f.hub);
  f.hub.set_output_preference(OutputKind::SPEAKERS);
  pump(f.hub);
  expect_outputs(f, "4 headphones;3 speakers;");
  f.done();
}

static void test_in_use_after_unplug() {
  Fixture f("in use after unplug", device_a());
  f.setup();
  f.announce_all();
  pump(f.hub);
  unplug();
  pump(f.hub);
  expect_outputs(f, "4 headphones;-1;");
  expect_open_output(f, -1);
  f.done();
}

static void test_in_use_kind_missing() {
  Fixture f("in use, kind missing", {{1, false, SPEAKER_TERMINAL, {alt(2, 2, 16)}}});
  f.setup();
  f.hub.set_output_preference(OutputKind::HEADPHONES);
  f.announce_all();
  pump(f.hub);
  expect_outputs(f, "1 speakers;");
  f.done();
}

static void test_in_use_choice_without_effect() {
  Fixture f("in use, choice without effect", device_a());
  f.setup();
  f.announce_all();
  pump(f.hub);
  expect_open(f, 4, 1);
  f.hub.set_output_preference(OutputKind::HEADPHONES);
  pump(f.hub);
  expect_outputs(f, "4 headphones;");
  f.done();
}

// Pin: the hub before this task made no call either
static void test_not_in_use_before_a_device() {
  Fixture f("not in use before a device", device_a());
  f.setup();
  pump(f.hub);
  expect_outputs(f, "");
  expect_open_output(f, -1);
  f.done();
}

// A listener that switches the selector from inside its call, as an automation on the sensor can, while a stream start
// is due: the same as a switch just after the call
static void test_switch_from_the_listener() {
  Fixture f("switch from the listener", device_a());
  f.setup();
  // Asked of the hub directly, so the platform keeps its start across LOST, as the hub allows
  f.hub.resume(Endpoint::SPEAKER);
  bool switched = false;
  f.hub.add_on_output_callback([&f, &switched](int iface, OutputKind kind) {
    if (iface == 4 && !switched) {
      switched = true;
      f.hub.set_output_preference(OutputKind::SPEAKERS);
    }
  });
  f.announce_all();
  pump(f.hub);
  expect_outputs(f, "4 headphones;3 speakers;");
  if (f.speaker.failed != 0)
    fail("the platform was told %d times that its stream failed", f.speaker.failed);
  if (warnings() != 0)
    fail("%d WARNINGs logged:\n%s", warnings(), host_log_warnings.c_str());
  expect_open(f, 3, 1);
  if (!f.speaker.running || g_driver.last_start_iface != 3)
    fail("interface %u was started, 3 was expected to run", g_driver.last_start_iface);
  expect_start(1, 48000);
  // Setting 1 of interface 4 was not dropped
  f.hub.set_output_preference(OutputKind::HEADPHONES);
  pump(f.hub);
  if (!f.speaker.running || g_driver.last_start_iface != 4)
    fail("interface %u was started, 4 was expected to run", g_driver.last_start_iface);
  expect_start(1, 48000);
  expect_outputs(f, "4 headphones;3 speakers;4 headphones;");
  if (f.speaker.failed != 0 || warnings() != 0)
    fail("the platform was told %d times that its stream failed, and %d WARNINGs were logged:\n%s", f.speaker.failed,
         warnings(), host_log_warnings.c_str());
  f.done();
}

// The same when the listener hears -1 for an output that failed to open: as after a switch just after the call, the
// failed open waits for the next start
static void test_switch_from_the_listener_after_a_failed_open() {
  Fixture f("switch from the listener after a failed open", device_a());
  f.setup();
  f.announce_all();
  pump(f.hub);
  expect_open(f, 4, 1);
  // Interface 3 can no longer be opened
  g_driver.interfaces[0].number = 9;
  f.hub.add_on_output_callback([&f](int iface, OutputKind kind) {
    if (iface < 0)
      f.hub.set_output_preference(OutputKind::HEADPHONES);
  });
  f.hub.set_output_preference(OutputKind::SPEAKERS);
  pump(f.hub);
  expect_outputs(f, "4 headphones;-1;");
  if (g_driver.open_handles != 0)
    fail("%d handles are open before the next start", g_driver.open_handles);
  f.speaker.resume();
  pump(f.hub);
  expect_open(f, 4, 1);
  expect_outputs(f, "4 headphones;-1;4 headphones;");
  f.done();
}

static void expect_published(const USBAudioOutputTextSensor &sensor, std::initializer_list<const char *> states) {
  std::string heard;
  for (const std::string &state : sensor.published)
    heard += "\"" + state + "\" ";
  std::string expected;
  for (const char *state : states)
    expected += "\"" + std::string(state) + "\" ";
  if (heard != expected)
    fail("the sensor published %s(%zu), %s(%zu) was expected", heard.c_str(), sensor.published.size(),
         expected.c_str(), states.size());
}

static void test_sensor_follows_the_outputs() {
  Fixture f("sensor follows the outputs", device_a());
  USBAudioOutputTextSensor sensor;
  sensor.set_parent(&f.hub);
  f.setup();
  sensor.setup();
  f.announce_all();
  pump(f.hub);
  f.hub.set_output_preference(OutputKind::SPEAKERS);
  pump(f.hub);
  unplug();
  pump(f.hub);
  expect_published(sensor, {"none", "interface 4 (headphones)", "interface 3 (speakers)", "none"});
  f.done();
}

static void test_sensor_set_up_after_the_output_opened() {
  Fixture f("sensor set up after the output opened", device_a());
  USBAudioOutputTextSensor sensor;
  sensor.set_parent(&f.hub);
  f.setup();
  f.announce_all();
  pump(f.hub);
  sensor.setup();
  expect_published(sensor, {"interface 4 (headphones)"});
  f.done();
}

// A restart while a stream runs. Its stop is a control transfer, which finishes only once the USB host library's
// events are handled, and usb_host's loop(), which handles them, has stopped.
static void test_teardown_while_a_stream_runs() {
  Fixture f("teardown while a stream runs", {{3, false, SPEAKER_TERMINAL, {alt(2, 2, 16)}}});
  f.setup();
  f.announce_all();
  pump(f.hub);
  f.speaker.resume();
  pump(f.hub);
  if (!f.speaker.running)
    fail("the stream does not run");
  // The main loop's side while the worker waits in the driver: one teardown() each millisecond
  g_driver.while_stopping = [&f]() {
    const int handled = g_driver.library_events_handled;
    for (int ms = 0; g_driver.library_events_handled == handled; ms++) {
      if (ms == 1000)
        fail("nothing handled the USB host library's events for 1000 ms, so the stream's stop could not finish");
      if (f.hub.teardown())
        fail("teardown() returned true while the worker was stopping the stream");
      g_time_ms++;
    }
  };
  bool done = false;
  for (int ms = 0; ms < 1000 && !done; ms++) {
    done = f.hub.teardown();
    while (f.hub.run_one_op()) {
    }
    g_time_ms++;
  }
  if (!done)
    fail("teardown() did not finish within 1000 ms");
  if (g_driver.open_handles != 0)
    fail("%d handles stay open after teardown()", g_driver.open_handles);
  printf("ok: %s\n", g_test);
}

int main() {
  test_default_output();
  test_dump_without_a_device();
  test_late_second_output();
  test_config_line();
  test_config_line_absent();
  test_selector();
  test_selector_outranks();
  test_selector_without_effect();
  test_selector_before_the_device();
  test_named_setting();
  test_24_bit_wish();
  test_padded();
  test_setting_dropped();
  test_nothing_starts();
  test_unplug_during_probe();
  test_setting_too_large();
  test_switch_waits_for_the_platform();
  test_unplug_while_closing_or_probing();
  test_rate_missing();
  test_rate_missing_at_boot();
  test_nothing_starts_in_the_dump();
  test_format_missing_in_the_dump();
  test_not_read_in_the_dump();
  test_not_read_again_in_the_dump();
  test_choice_in_the_dump();
  test_narrowing_is_said();
  test_narrowing_in_the_dump();
  test_mixing_down_is_said();
  test_mixing_down_in_the_dump();
  test_microphone();
  test_microphone_rate_missing();
  test_microphone_narrowed();
  test_microphone_padded();
  test_microphone_resolution();
  test_in_use_at_plug_in();
  test_in_use_after_a_switch();
  test_in_use_after_unplug();
  test_in_use_kind_missing();
  test_in_use_choice_without_effect();
  test_not_in_use_before_a_device();
  test_switch_from_the_listener();
  test_switch_from_the_listener_after_a_failed_open();
  test_sensor_follows_the_outputs();
  test_sensor_set_up_after_the_output_opened();
  test_teardown_while_a_stream_runs();
  printf("PASS\n");
  return 0;
}

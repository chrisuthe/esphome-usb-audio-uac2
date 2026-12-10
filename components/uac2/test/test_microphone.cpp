// Tests ESPHome's USB microphone (components/usb_audio/microphone): what it publishes from the bytes the device sends,
// converted to the configured format. The microphone's source is the real one; ESPHome's base classes, FreeRTOS and
// the hub are stand-ins. The test plays the hub and the microphone's task: it tells the microphone the USB format,
// reports the stream running, and runs one read at a time on bytes it chooses.
// Usage: test_microphone

#include <algorithm>
#include <cinttypes>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <initializer_list>
#include <string>
#include <vector>

#include "esphome/components/usb_audio/microphone/usb_audio_microphone.h"
#include "esphome/core/log.h"

using namespace esphome;
using namespace esphome::usb_audio;

static const char *g_test = "";

[[noreturn]] static void fail(const char *format, ...) {
  va_list args;
  va_start(args, format);
  printf("FAIL: %s: ", g_test);
  vprintf(format, args);
  printf("\n");
  va_end(args);
  exit(1);
}

class TestMicrophone : public USBAudioMicrophone {
 public:
  using USBAudioMicrophone::USBAudioMicrophone;
  // One pass of the microphone's task, with the format it took when the stream started
  void read_once(const audio::AudioStreamInfo &usb_info) { this->read_once_(usb_info, this->carry_); }
  // Where a read may land
  const uint8_t *read_buffer() const { return this->read_; }
  size_t read_buffer_size() const { return this->read_size_; }
  const std::vector<uint8_t> &frame() const { return this->frame_; }

 protected:
  size_t carry_{0};
};

static TestMicrophone *g_mic;
// What each read returns; a read that asks for less takes the rest next time
static std::deque<std::vector<uint8_t>> g_reads;
static int g_resumes;
static int g_suspends;

static bool inside(const uint8_t *p, size_t n, const uint8_t *begin, size_t size) {
  return begin != nullptr && p >= begin && p + n <= begin + size;
}

// The hub, reduced to the calls the microphone makes
namespace esphome::usb_audio {
void USBAudioComponent::setup() {}
void USBAudioComponent::dump_config() {}
void USBAudioComponent::loop() {}
bool USBAudioComponent::teardown() { return true; }
void USBAudioComponent::resume(Endpoint endpoint) { g_resumes++; }
void USBAudioComponent::suspend(Endpoint endpoint) { g_suspends++; }
esp_err_t USBAudioComponent::read_microphone(uint8_t *buffer, size_t size, size_t *bytes_read, uint32_t timeout_ms) {
  *bytes_read = 0;
  if (!inside(buffer, size, g_mic->read_buffer(), g_mic->read_buffer_size()) &&
      !inside(buffer, size, g_mic->frame().data(), g_mic->frame().capacity()))
    fail("a read of %zu bytes lies outside the microphone's buffers", size);
  if (g_reads.empty())
    return ESP_ERR_TIMEOUT;
  std::vector<uint8_t> &next = g_reads.front();
  const size_t n = std::min(size, next.size());
  memcpy(buffer, next.data(), n);
  next.erase(next.begin(), next.begin() + n);
  if (next.empty())
    g_reads.pop_front();
  *bytes_read = n;
  return ESP_OK;
}
}  // namespace esphome::usb_audio

static USBAudioComponent g_hub;

static int warnings() {
  return static_cast<int>(std::count(host_log_warnings.begin(), host_log_warnings.end(), '\n'));
}

static void expect_warning(const char *text) {
  if (host_log_warnings.find(text) == std::string::npos)
    fail("no WARNING says \"%s\"; the warnings were:\n%s", text, host_log_warnings.c_str());
}

static std::string hex(const std::vector<uint8_t> &bytes) {
  std::string out;
  char byte[4];
  for (const uint8_t b : bytes) {
    snprintf(byte, sizeof(byte), "%02X ", b);
    out += byte;
  }
  return out;
}

// A microphone configured as `configured` whose stream the hub started with the device's format `usb`, as the hub
// does: the USB format first, then RUNNING
struct Case {
  TestMicrophone mic;
  audio::AudioStreamInfo usb;

  Case(const char *name, audio::AudioStreamInfo configured, audio::AudioStreamInfo usb, uint32_t buffer_size = 6400)
      : mic(configured, buffer_size), usb(usb) {
    g_test = name;
    g_mic = &this->mic;
    g_reads.clear();
    g_resumes = 0;
    g_suspends = 0;
    host_ram_exhausted = false;
    host_log_warnings.clear();
    this->mic.set_parent(&g_hub);
    this->mic.setup();
  }
  void start() {
    this->mic.start();
    this->mic.loop();
    if (g_resumes != 1)
      fail("the microphone asked the hub to resume %d times", g_resumes);
    this->mic.set_usb_format(this->usb);
    this->mic.on_stream_state(StreamEvent::RUNNING);
  }
  void expect_running() {
    if (!this->mic.is_running())
      fail("the microphone does not run");
  }
  // One read per entry of `reads`; what was published, all of it, must be `want`
  void expect_published(std::initializer_list<std::vector<uint8_t>> reads, const std::vector<uint8_t> &want) {
    for (const auto &read : reads) {
      g_reads.push_back(read);
      this->mic.read_once(this->usb);
    }
    std::vector<uint8_t> got;
    for (const auto &chunk : this->mic.published)
      got.insert(got.end(), chunk.begin(), chunk.end());
    if (got != want)
      fail("published %s, %s was expected", hex(got).c_str(), hex(want).c_str());
  }
  void done() { printf("ok: %s\n", g_test); }
};

static void test_equal_formats() {
  Case c("equal formats: the bytes as read", {16, 2, 48000}, {16, 2, 48000});
  c.start();
  c.expect_running();
  c.expect_published({{1, 2, 3, 4, 5, 6, 7, 8}}, {1, 2, 3, 4, 5, 6, 7, 8});
  if (c.mic.read_buffer_size() != 0)
    fail("a read buffer of %zu bytes for equal formats", c.mic.read_buffer_size());
  if (warnings() != 0)
    fail("%d WARNINGs:\n%s", warnings(), host_log_warnings.c_str());
  c.done();
}

static void test_conversions() {
  {
    Case c("one 16-bit channel to two", {16, 2, 48000}, {16, 1, 48000});
    c.start();
    c.expect_published({{0x34, 0x12, 0xCD, 0xAB}}, {0x34, 0x12, 0x34, 0x12, 0xCD, 0xAB, 0xCD, 0xAB});
    c.done();
  }
  {
    Case c("two channels to one", {16, 1, 48000}, {16, 2, 48000});
    c.start();
    c.expect_published({{0xE8, 0x03, 0x30, 0xF8}}, {0x0C, 0xFE});
    c.done();
  }
  {
    Case c("32-bit to 16-bit", {16, 2, 48000}, {32, 2, 48000});
    c.start();
    c.expect_published({{0x00, 0x00, 0x34, 0x12, 0x00, 0x00, 0xCD, 0xAB}}, {0x34, 0x12, 0xCD, 0xAB});
    c.done();
  }
  {
    Case c("16-bit to 32-bit", {32, 2, 48000}, {16, 2, 48000});
    c.start();
    c.expect_published({{0x34, 0x12, 0xCD, 0xAB}}, {0x00, 0x00, 0x34, 0x12, 0x00, 0x00, 0xCD, 0xAB});
    c.done();
  }
}

static void test_frame_cut_off() {
  Case c("a read that ends inside a frame", {16, 1, 48000}, {16, 2, 48000});
  c.start();
  // The first read ends after the left sample of the second frame; the next read brings its right sample
  c.expect_published({{0xE8, 0x03, 0x30, 0xF8, 0x02, 0x00}, {0x04, 0x00}}, {0x0C, 0xFE, 0x03, 0x00});
  if (c.mic.published.size() != 2)
    fail("%zu publishes, 2 were expected", c.mic.published.size());
  c.done();
}

static void test_no_memory() {
  Case c("no memory for the read buffer", {16, 2, 48000}, {16, 1, 48000});
  host_ram_exhausted = true;
  c.start();
  if (c.mic.is_running())
    fail("the microphone runs without a read buffer");
  if (warnings() != 1)
    fail("%d WARNINGs, one was expected:\n%s", warnings(), host_log_warnings.c_str());
  if (g_suspends != 1)
    fail("the microphone asked the hub to suspend %d times, once was expected", g_suspends);
  if (!c.mic.pending_timeout)
    fail("no retry is scheduled");
  // The retry finds memory
  host_ram_exhausted = false;
  const std::function<void()> retry = std::move(c.mic.pending_timeout);
  retry();
  c.mic.loop();
  if (g_resumes != 2)
    fail("the retry asked the hub to resume %d times in all, twice was expected", g_resumes);
  c.mic.on_stream_state(StreamEvent::RUNNING);
  c.expect_running();
  c.expect_published({{0x34, 0x12}}, {0x34, 0x12, 0x34, 0x12});
  c.done();
}

static void test_buffer_size() {
  {
    Case c("buffer_size too short for the device's format", {16, 1, 48000}, {32, 2, 48000});
    c.start();
    expect_warning("buffer_size 6400 holds less than 40 ms of the device's audio; set it to at least 15360");
    if (warnings() != 1)
      fail("%d WARNINGs, one was expected:\n%s", warnings(), host_log_warnings.c_str());
    c.done();
  }
  {
    Case c("buffer_size long enough for the device's format", {16, 1, 48000}, {32, 2, 48000}, 15360);
    c.start();
    if (warnings() != 0)
      fail("%d WARNINGs:\n%s", warnings(), host_log_warnings.c_str());
    c.done();
  }
}

int main() {
  test_equal_formats();
  test_conversions();
  test_frame_cut_off();
  test_buffer_size();
  test_no_memory();
  printf("PASS\n");
  return 0;
}

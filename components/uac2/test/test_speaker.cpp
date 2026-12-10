// Tests the counting in ESPHome's USB speaker (components/usb_audio/speaker) against a model of the USB driver.
// The speaker's source is the real one; ESPHome's base classes, FreeRTOS and the hub are stand-ins, and "other tasks"
// run from inside the stubbed vTaskDelay(), where a real writer would be waiting.
// Usage: test_speaker
// Built with -DSTOCK_SPEAKER against ESPHome's unchanged usb_audio, it shows what that speaker does in the same cases.

#include <cinttypes>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <vector>

#include "esphome/components/usb_audio/speaker/usb_audio_speaker.h"
#include "esphome/core/hal.h"

using namespace esphome;
using namespace esphome::usb_audio;

static constexpr uint32_t BUFFER_BYTES = 6400;   // ESPHome's default speaker buffer
static constexpr uint32_t TRANSFER_BYTES = 576;  // 3 ms of 48 kHz 16-bit stereo
static constexpr int TRANSFERS = CONFIG_UAC_NUM_ISOC_URBS;

static const char *g_test = "";
static uint32_t g_time_ms;
static std::function<void()> g_while_waiting;  // runs once, inside the next vTaskDelay()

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

extern "C" int64_t esp_timer_get_time(void) { return static_cast<int64_t>(g_time_ms) * 1000; }

static void pass_time(uint32_t ms);

extern "C" void vTaskDelay(TickType_t ticks) {
  pass_time(ticks);
  if (g_while_waiting) {
    const std::function<void()> run = std::move(g_while_waiting);
    g_while_waiting = nullptr;
    run();
  }
}

class TestSpeaker : public USBAudioSpeaker {
 public:
  using USBAudioSpeaker::USBAudioSpeaker;
  uint32_t counted() const { return this->ring_bytes_; }
#ifndef STOCK_SPEAKER
  uint32_t fill_limit() const { return this->ring_limit_; }
#endif
};

// The driver as the speaker meets it through the hub: a buffer it takes whole transfers from, a few transfers it can
// have in flight, and totals it reports after every attempt to take one.
struct FakeDriver {
  TestSpeaker *speaker{nullptr};
  bool active{false};
  uint32_t fill{0};
  int in_flight{0};
  uac_host_tx_progress_t totals{};
  int resume_requests{0};
  int suspend_requests{0};
  // A transfer in flight completes every 3 ms of the test's clock, as on the bus; otherwise only when a test says so
  bool plays_on_its_own{false};
  // The hub's worker holds the driver for a control request until this time; writes wait for it
  uint32_t busy_until_ms{0};
  // What the next transfer takes. A device's feedback can change it by a frame between two attempts, and the speaker
  // hears of the new size only at the next attempt.
  uint32_t transfer_bytes{TRANSFER_BYTES};
  // The size of the driver's ring buffer
  uint32_t buffer_bytes{BUFFER_BYTES};
  // When set, every write must be whole frames of this many bytes
  uint32_t frame_bytes{0};
  // Runs once, right after the driver has taken its next transfer
  std::function<void()> after_take;

  // One free transfer tries to take its data, and the hub tells the speaker
  void attempt() {
    const bool takes = this->fill >= this->transfer_bytes;
    if (takes) {
      this->fill -= this->transfer_bytes;
      this->in_flight++;
      this->totals.bytes_taken += this->transfer_bytes;
      this->totals.transfers_taken++;
    }
    this->totals.next_transfer_bytes = this->transfer_bytes;
#ifdef STOCK_SPEAKER
    this->speaker->on_transfer_taken();
#else
    this->speaker->on_transfer_taken(this->totals);
#endif
    if (takes && this->after_take) {
      const std::function<void()> run = std::move(this->after_take);
      this->after_take = nullptr;
      run();
    }
  }
  esp_err_t write(size_t length) {
    if (this->frame_bytes != 0 && length % this->frame_bytes != 0) {
      fail("a write of %zu bytes is not whole frames of %" PRIu32 " bytes", length, this->frame_bytes);
    }
    if (!this->active || this->fill + length > this->buffer_bytes + 4) {
      // The hub reports a stream that is not active and a full buffer alike
      return ESP_ERR_TIMEOUT;
    }
    this->fill += length;
    for (int free_transfers = TRANSFERS - this->in_flight; free_transfers > 0 && this->fill > 0; free_transfers--) {
      this->attempt();
    }
    return ESP_OK;
  }
  // The oldest transfer in flight finishes playing and tries to take the next one
  void complete() {
    if (this->active && this->in_flight > 0) {
      this->in_flight--;
      this->attempt();
    }
  }
  // What the hub's worker does for a queued suspend and resume
  void suspend() {
    this->active = false;
    this->fill = 0;
    this->in_flight = 0;
  }
  void resume() {
    this->active = true;
    this->totals.next_transfer_bytes = this->transfer_bytes;
  }
};

static FakeDriver g_driver;
// Every byte the speaker handed to the driver, silence padding included
static std::vector<uint8_t> g_sent;

static void pass_time(uint32_t ms) {
  for (uint32_t i = 0; i < ms; i++) {
    g_time_ms++;
    if (g_driver.plays_on_its_own && g_time_ms % 3 == 0) {
      g_driver.complete();
    }
  }
}

// The hub, reduced to the calls the speaker makes
namespace esphome::usb_audio {
void USBAudioComponent::setup() {}
void USBAudioComponent::dump_config() {}
void USBAudioComponent::loop() {}
bool USBAudioComponent::teardown() { return true; }
void USBAudioComponent::resume(Endpoint endpoint) { g_driver.resume_requests++; }
void USBAudioComponent::suspend(Endpoint endpoint) { g_driver.suspend_requests++; }
void USBAudioComponent::set_speaker_volume_level(float volume) {}
void USBAudioComponent::set_speaker_mute_state(bool mute_state) {}
esp_err_t USBAudioComponent::write_speaker(const uint8_t *data, size_t length, uint32_t timeout_ms) {
  // As the hub does: wait, within the timeout, until the worker is done with the driver. The bus plays on meanwhile.
  for (uint32_t waited = 0; g_time_ms < g_driver.busy_until_ms; waited++) {
    if (waited >= timeout_ms) {
      return ESP_ERR_TIMEOUT;
    }
    pass_time(1);
  }
  const esp_err_t err = g_driver.write(length);
  if (err == ESP_OK) {
    g_sent.insert(g_sent.end(), data, data + length);
  }
  return err;
}
#ifndef STOCK_SPEAKER
bool USBAudioComponent::get_speaker_progress(uac_host_tx_progress_t &progress) {
  progress = g_driver.totals;
  return true;
}
#endif
}  // namespace esphome::usb_audio

static uint8_t g_audio[32000];

static void expect_count_matches(TestSpeaker &speaker, const char *when) {
  if (speaker.counted() != g_driver.fill) {
    fail("%s the speaker counts %" PRIu32 " bytes, the driver's buffer holds %" PRIu32, when, speaker.counted(),
         g_driver.fill);
  }
}

// The main loop and the hub's worker bring a requested stream up
static void start_stream(TestSpeaker &speaker) {
  speaker.start();
  speaker.loop();
  if (g_driver.resume_requests != 1) {
    fail("the speaker asked the hub to resume %d times", g_driver.resume_requests);
  }
  g_driver.resume_requests = 0;
  g_driver.resume();
  speaker.on_stream_state(StreamEvent::RUNNING);
  if (!speaker.is_running()) {
    fail("the speaker is not running after the hub reported the stream");
  }
}

// finish() must stop the stream once the audio has played
static void expect_finish_stops(TestSpeaker &speaker) {
  speaker.finish();
  for (int i = 0; i < 500 && !speaker.is_stopped(); i++) {
    speaker.loop();
    g_driver.complete();
    g_time_ms += 3;
    if (g_driver.suspend_requests > 0) {
      g_driver.suspend_requests = 0;
      g_driver.suspend();
    }
  }
  if (!speaker.is_stopped()) {
    fail("the stream never stopped after finish(): the speaker counts %" PRIu32 " bytes, the driver's buffer holds %" PRIu32,
         speaker.counted(), g_driver.fill);
  }
}

static void new_test(const char *name, TestSpeaker &speaker) {
  g_test = name;
  g_driver = FakeDriver{};
  g_driver.speaker = &speaker;
  g_while_waiting = nullptr;
}

static void test_count_follows_the_driver() {
  const audio::AudioStreamInfo info(16, 2, 48000);
  USBAudioComponent hub;
  TestSpeaker speaker(info, BUFFER_BYTES, 100);
  speaker.set_parent(&hub);
  speaker.setup();
  new_test("the count follows the driver while playing", speaker);

  start_stream(speaker);
  for (int i = 0; i < 2000; i++) {
    speaker.play(g_audio, 1600, 0);
    expect_count_matches(speaker, "after a write");
    g_driver.complete();
    expect_count_matches(speaker, "after a transfer completed");
    speaker.loop();
    g_time_ms += 3;
  }
  expect_finish_stops(speaker);
  printf("ok: %s\n", g_test);
}

// A caller is inside play(), waiting for room in a full buffer, when the stream is stopped and another caller starts
// it again. The driver is active again before the main loop hears of it.
static void test_writer_waiting_across_a_stop_and_start() {
  const audio::AudioStreamInfo info(16, 2, 48000);
  USBAudioComponent hub;
  TestSpeaker speaker(info, BUFFER_BYTES, 100);
  speaker.set_parent(&hub);
  speaker.setup();
  new_test("a writer waiting for room across a stop and start", speaker);

  start_stream(speaker);
  bool restarted = false;
  g_while_waiting = [&]() {
    speaker.stop();
    speaker.loop();  // the main loop stops the stream and asks the hub to suspend
    g_driver.suspend_requests = 0;
    g_driver.suspend();  // the hub's worker
    speaker.start();
    speaker.loop();  // the main loop starts it again and asks the hub to resume
    g_driver.resume_requests = 0;
    g_driver.resume();  // the hub's worker; the main loop has not been told yet
    restarted = true;
  };
  speaker.play(g_audio, 20000, 100);
  if (!restarted) {
    fail("the writer never had to wait for room");
  }
  speaker.on_stream_state(StreamEvent::RUNNING);  // the main loop hears that the stream runs
  expect_count_matches(speaker, "once the restarted stream runs");
  speaker.play(g_audio, 1600, 0);
  expect_count_matches(speaker, "after a write to the restarted stream");
  expect_finish_stops(speaker);
  printf("ok: %s\n", g_test);
}

// The hub's worker holds the driver for a control request, here a volume change, for longer than the audio in the
// buffer lasts, while a writer keeps feeding the stream. Seen on hardware on 2026-11-13 with ESPHome's stock speaker:
// audio stopped at the first volume change and never came back.
static void test_volume_change_while_playing() {
  const audio::AudioStreamInfo info(16, 2, 48000);
  USBAudioComponent hub;
  TestSpeaker speaker(info, BUFFER_BYTES, 20);
  speaker.set_parent(&hub);
  speaker.setup();
  new_test("a volume change that holds the driver while playing", speaker);

  start_stream(speaker);
  g_driver.plays_on_its_own = true;
  // The writer's task, the main loop and the bus, for a while
  const auto play_for = [&](uint32_t ms) {
    size_t written = 0;
    for (const uint32_t end = g_time_ms + ms; g_time_ms < end;) {
      written += speaker.play(g_audio, 1600, 20);
      speaker.loop();
      pass_time(1);
      if (speaker.counted() > BUFFER_BYTES) {
        fail("the speaker counts %" PRIu32 " bytes in a buffer of %" PRIu32, speaker.counted(), BUFFER_BYTES);
      }
    }
    return written;
  };
  play_for(300);
  expect_count_matches(speaker, "before the volume change");
  g_driver.busy_until_ms = g_time_ms + 60;
  play_for(200);
  // 300 ms of 48 kHz 16-bit stereo is 57600 bytes
  const size_t written = play_for(300);
  if (written < 50000) {
    fail("only %zu bytes were written in the 300 ms after the volume change", written);
  }
  expect_count_matches(speaker, "after the volume change");
  g_driver.plays_on_its_own = false;
  expect_finish_stops(speaker);
  printf("ok: %s\n", g_test);
}

// A stream pauses on less than a transfer of audio, and loop() pads that tail once the bus is idle. The device's
// feedback has meanwhile made the driver's next transfer one frame shorter than the speaker was told, so the driver
// takes the transfer before the last piece of padding is written, and that last piece then finds the hub busy.
// Writers are held back while a tail is padded; they must be let through again afterwards.
static void test_tail_flush_cut_short_by_the_driver() {
  const audio::AudioStreamInfo info(16, 2, 48000);
  USBAudioComponent hub;
  TestSpeaker speaker(info, BUFFER_BYTES, 100);
  speaker.set_parent(&hub);
  speaker.setup();
  new_test("a tail flush the driver cuts short", speaker);

  start_stream(speaker);
  // The padding comes in pieces of 240 bytes: this tail needs one whole piece and a last one of 4 bytes
  const size_t tail = TRANSFER_BYTES - 244;
  if (speaker.play(g_audio, tail, 0) != tail) {
    fail("the tail of %zu bytes was not written", tail);
  }
  g_driver.transfer_bytes = TRANSFER_BYTES - 4;
  g_driver.after_take = [] { g_driver.busy_until_ms = g_time_ms + 5; };
  g_time_ms += 50;  // the bus goes idle
  speaker.loop();   // pads the tail: the driver takes its transfer after the first piece, the second finds the hub busy
  if (g_driver.totals.transfers_taken != 1 || g_driver.busy_until_ms == 0) {
    fail("the driver took %" PRIu32 " transfers during the tail flush, 1 was expected", g_driver.totals.transfers_taken);
  }
  g_time_ms += 50;
  speaker.loop();
  const size_t written = speaker.play(g_audio, 1600, 0);
  if (written != 1600) {
    fail("play() wrote %zu of 1600 bytes after the tail flush", written);
  }
  expect_count_matches(speaker, "after the write that follows the tail flush");
  expect_finish_stops(speaker);
  printf("ok: %s\n", g_test);
}

// A media player hands out 16-bit audio, and a DAC may offer only 24 or 32 bits. The speaker takes the narrower samples
// and widens them to the USB stream's size: each sample goes out with zero bytes below it, which is the same value
// at the larger size. play() answers in the caller's bytes, and the frames reported back are the caller's frames.
static void test_narrower_samples_are_widened() {
  struct Case {
    uint8_t usb_bits;
    uint8_t audio_bits;
  };
  for (const Case c : {Case{24, 16}, Case{32, 16}, Case{32, 24}}) {
    const audio::AudioStreamInfo usb(c.usb_bits, 2, 48000);
    const audio::AudioStreamInfo audio_info(c.audio_bits, 2, 48000);
    USBAudioComponent hub;
    TestSpeaker speaker(usb, BUFFER_BYTES, 100);
    speaker.set_parent(&hub);
    speaker.setup();
    new_test("narrower samples are widened", speaker);
    g_driver.transfer_bytes = usb.frames_to_bytes(144);  // 3 ms of 48 kHz
    uint32_t reported = 0;
    speaker.add_audio_output_callback([&reported](uint32_t frames, int64_t) { reported += frames; });
    speaker.set_audio_stream_info(audio_info);

    start_stream(speaker);
    const size_t in_sample = c.audio_bits / 8;
    const size_t out_sample = c.usb_bits / 8;
    const uint32_t frames = 720;  // five transfers
    const size_t in_total = audio_info.frames_to_bytes(frames);
    for (size_t i = 0; i < in_total; i++) {
      g_audio[i] = static_cast<uint8_t>(i * 7 + 1);
    }
    g_sent.clear();
    size_t written = 0;
    for (int i = 0; i < 200 && written < in_total; i++) {
      written += speaker.play(g_audio + written, in_total - written, 0);
      expect_count_matches(speaker, "after a write of narrower samples");
      g_driver.complete();
      speaker.loop();
      g_time_ms += 3;
    }
    if (written != in_total) {
      fail("%u-bit audio into a %u-bit stream: play() took %zu of %zu bytes", c.audio_bits, c.usb_bits, written, in_total);
    }
    if (g_sent.size() != usb.frames_to_bytes(frames)) {
      fail("%u-bit audio into a %u-bit stream: the driver got %zu bytes for %" PRIu32 " frames, %zu were expected",
           c.audio_bits, c.usb_bits, g_sent.size(), frames, usb.frames_to_bytes(frames));
    }
    for (size_t sample = 0; sample < frames * 2; sample++) {
      const uint8_t *out = &g_sent[sample * out_sample];
      const uint8_t *in = &g_audio[sample * in_sample];
      for (size_t b = 0; b < out_sample; b++) {
        const size_t pad = out_sample - in_sample;
        const uint8_t expected = b < pad ? 0 : in[b - pad];
        if (out[b] != expected) {
          fail("%u-bit audio into a %u-bit stream: sample %zu byte %zu is 0x%02X, 0x%02X was expected", c.audio_bits,
               c.usb_bits, sample, b, out[b], expected);
        }
      }
    }
    expect_finish_stops(speaker);
    if (reported != frames) {
      fail("%u-bit audio into a %u-bit stream: %" PRIu32 " frames were reported as played, %" PRIu32 " were written",
           c.audio_bits, c.usb_bits, reported, frames);
    }
  }
  printf("ok: %s\n", g_test);
}

// Audio the USB stream cannot carry is still refused: another rate, another channel count, or wider samples.
static void test_other_formats_are_refused() {
  struct Case {
    audio::AudioStreamInfo usb;
    audio::AudioStreamInfo audio_info;
  };
  for (const Case &c : {Case{{24, 2, 48000}, {16, 2, 44100}}, Case{{24, 2, 48000}, {16, 1, 48000}},
                        Case{{16, 2, 48000}, {24, 2, 48000}}, Case{{24, 2, 48000}, {8, 2, 48000}}}) {
    USBAudioComponent hub;
    TestSpeaker speaker(c.usb, BUFFER_BYTES, 100);
    speaker.set_parent(&hub);
    speaker.setup();
    new_test("audio the stream cannot carry is refused", speaker);
    g_driver.transfer_bytes = c.usb.frames_to_bytes(144);
    start_stream(speaker);
    speaker.set_audio_stream_info(c.audio_info);
    g_sent.clear();
    const size_t written = speaker.play(g_audio, 1200, 0);
    if (written != 0 || !g_sent.empty()) {
      fail("%u-bit %u-channel %" PRIu32 " Hz audio into a %u-bit %u-channel %" PRIu32
           " Hz stream: play() took %zu bytes and the driver got %zu",
           c.audio_info.get_bits_per_sample(), c.audio_info.get_channels(), c.audio_info.get_sample_rate(),
           c.usb.get_bits_per_sample(), c.usb.get_channels(), c.usb.get_sample_rate(), written, g_sent.size());
    }
  }
  printf("ok: %s\n", g_test);
}

// The hub tells the speaker the format of the setting it opened, which can differ from the configured one in sample
// size and channel count. The speaker converts on the way out; play() answers in the caller's bytes and the frames
// reported back are the caller's frames. The driver's ring buffer holds the configured frames that fit the speaker's
// buffer, in the USB format's bytes.
static void test_hub_sets_the_usb_format() {
  struct Case {
    audio::AudioStreamInfo configured;
    uint8_t audio_bits;
    audio::AudioStreamInfo usb;
    size_t sent;
    uint32_t driver_buffer;
  };
  for (const Case &c : {Case{{16, 2, 48000}, 16, {32, 2, 48000}, 5760, 12800},
                        Case{{16, 2, 48000}, 16, {16, 1, 48000}, 1440, 3200},
                        Case{{24, 2, 48000}, 24, {16, 2, 48000}, 2880, 4264},
                        Case{{24, 2, 48000}, 16, {16, 2, 48000}, 2880, 4264}}) {
    const audio::AudioStreamInfo audio_info(c.audio_bits, 2, 48000);
    char name[80];
    snprintf(name, sizeof(name), "%u-bit audio, configured %u/%u, USB %u/%u", c.audio_bits,
             c.configured.get_bits_per_sample(), c.configured.get_channels(), c.usb.get_bits_per_sample(),
             c.usb.get_channels());
    USBAudioComponent hub;
    TestSpeaker speaker(c.configured, BUFFER_BYTES, 100);
    speaker.set_parent(&hub);
    speaker.setup();
    new_test("the hub sets the USB format", speaker);
    speaker.set_usb_format(c.usb);
    g_driver.buffer_bytes = c.driver_buffer;
    g_driver.transfer_bytes = c.usb.frames_to_bytes(144);  // 3 ms of 48 kHz
    g_driver.frame_bytes = c.usb.frames_to_bytes(1);
    uint32_t reported = 0;
    speaker.add_audio_output_callback([&reported](uint32_t frames, int64_t) { reported += frames; });
    speaker.set_audio_stream_info(audio_info);

    start_stream(speaker);
    const uint32_t frames = 720;  // five transfers
    const size_t in_total = audio_info.frames_to_bytes(frames);
    for (size_t i = 0; i < in_total; i++) {
      g_audio[i] = static_cast<uint8_t>(i * 7 + 1);
    }
    g_sent.clear();
    size_t written = 0;
    for (int i = 0; i < 200 && written < in_total; i++) {
      written += speaker.play(g_audio + written, in_total - written, 0);
      expect_count_matches(speaker, "after a write");
      g_driver.complete();
      speaker.loop();
      g_time_ms += 3;
    }
    if (written != in_total) {
      fail("%s: play() took %zu of %zu bytes", name, written, in_total);
    }
    if (g_sent.size() != c.sent) {
      fail("%s: the driver got %zu bytes, %zu were expected", name, g_sent.size(), c.sent);
    }
    const size_t in_sample = c.audio_bits / 8;
    const size_t out_sample = c.usb.get_bits_per_sample() / 8;
    for (size_t sample = 0; sample < frames * c.usb.get_channels(); sample++) {
      const uint8_t *out = &g_sent[sample * out_sample];
      uint8_t expected[4];
      if (c.usb.get_channels() == 1) {
        // The floor of half of left plus right, both 16 bits here
        const uint8_t *in = &g_audio[sample * 2 * in_sample];
        const int left = static_cast<int16_t>(in[0] | in[1] << 8);
        const int right = static_cast<int16_t>(in[2] | in[3] << 8);
        const int mixed = (left + right) >> 1;
        expected[0] = static_cast<uint8_t>(mixed);
        expected[1] = static_cast<uint8_t>(mixed >> 8);
      } else {
        // The top bytes of the sample, with zero bytes below when the USB sample is larger
        const uint8_t *in = &g_audio[sample * in_sample];
        for (size_t b = 0; b < out_sample; b++) {
          expected[b] = b + in_sample < out_sample ? 0 : in[b + in_sample - out_sample];
        }
      }
      for (size_t b = 0; b < out_sample; b++) {
        if (out[b] != expected[b]) {
          fail("%s: sample %zu byte %zu is 0x%02X, 0x%02X was expected", name, sample, b, out[b], expected[b]);
        }
      }
    }
    expect_finish_stops(speaker);
    if (reported != frames) {
      fail("%s: %" PRIu32 " frames were reported as played, %" PRIu32 " were written", name, reported, frames);
    }
  }

  // A format the converter cannot make from the audio is refused, not spun on
  {
    const audio::AudioStreamInfo info(16, 2, 48000);
    USBAudioComponent hub;
    TestSpeaker speaker(info, BUFFER_BYTES, 100);
    speaker.set_parent(&hub);
    speaker.setup();
    new_test("the hub sets the USB format", speaker);
    speaker.set_usb_format(audio::AudioStreamInfo(8, 2, 48000));
    g_driver.transfer_bytes = 288;
    start_stream(speaker);
    g_sent.clear();
    const size_t written = speaker.play(g_audio, 1200, 0);
    if (written != 0 || !g_sent.empty()) {
      fail("16-bit audio into an 8-bit USB format: play() took %zu bytes and the driver got %zu", written,
           g_sent.size());
    }
  }
  printf("ok: %s\n", g_test);
}

// A caller is inside play(), waiting for room in a full buffer, when the stream is stopped, the hub gives the speaker
// another USB format and the stream runs again. What the driver gets afterwards is the caller's audio in the new
// format, and play() still answers in the caller's bytes.
static void test_writer_waiting_across_a_format_change() {
  const audio::AudioStreamInfo info(16, 2, 48000);
  const audio::AudioStreamInfo usb(32, 2, 48000);
  USBAudioComponent hub;
  TestSpeaker speaker(info, BUFFER_BYTES, 100);
  speaker.set_parent(&hub);
  speaker.setup();
  new_test("a writer waiting for room across a format change", speaker);

  start_stream(speaker);
  const size_t total = 20000;
  for (size_t i = 0; i < total; i++) {
    g_audio[i] = static_cast<uint8_t>(i * 7 + 1);
  }
  g_sent.clear();
  size_t sent_before = 0;
  bool restarted = false;
  g_while_waiting = [&]() {
    speaker.stop();
    speaker.loop();  // the main loop stops the stream and asks the hub to suspend
    g_driver.suspend_requests = 0;
    g_driver.suspend();  // the hub's worker
    sent_before = g_sent.size();
    speaker.set_usb_format(usb);  // the hub, on the main loop, opens a setting in another format
    g_driver.buffer_bytes = 12800;
    g_driver.transfer_bytes = usb.frames_to_bytes(144);
    g_driver.frame_bytes = usb.frames_to_bytes(1);
    speaker.start();
    speaker.loop();
    g_driver.resume_requests = 0;
    g_driver.resume();
    speaker.on_stream_state(StreamEvent::RUNNING);  // the main loop hears that the stream runs; the writer still waits
    restarted = true;
  };
  size_t written = speaker.play(g_audio, total, 100);
  if (!restarted) {
    fail("the writer never had to wait for room");
  }
  expect_count_matches(speaker, "once the writer returned");
  for (int i = 0; i < 200 && written < total; i++) {
    written += speaker.play(g_audio + written, total - written, 0);
    expect_count_matches(speaker, "after a write in the new format");
    g_driver.complete();
    speaker.loop();
    g_time_ms += 3;
  }
  if (written != total) {
    fail("play() took %zu of %zu bytes", written, total);
  }
  const size_t sent_after = g_sent.size() - sent_before;
  if (sent_after != (total - sent_before) * 2) {
    fail("the driver got %zu bytes after the format change for %zu bytes of audio, %zu were expected", sent_after,
         total - sent_before, (total - sent_before) * 2);
  }
  for (size_t sample = 0; sample < sent_after / 4; sample++) {
    const uint8_t *out = &g_sent[sent_before + sample * 4];
    const uint8_t *in = &g_audio[sent_before + sample * 2];
    if (out[0] != 0 || out[1] != 0 || out[2] != in[0] || out[3] != in[1]) {
      fail("sample %zu after the format change is %02X %02X %02X %02X, 00 00 %02X %02X was expected", sample, out[0],
           out[1], out[2], out[3], in[0], in[1]);
    }
  }
  expect_finish_stops(speaker);
  printf("ok: %s\n", g_test);
}

#ifndef STOCK_SPEAKER
// The hub can open a device and set its format before the speaker's setup() runs: ESPHome runs the loop() of the
// components set up so far while a later one waits. setup() keeps the format the hub set.
static void test_setup_keeps_the_hub_format() {
  const audio::AudioStreamInfo info(16, 2, 48000);
  const audio::AudioStreamInfo usb(32, 2, 48000);
  USBAudioComponent hub;
  TestSpeaker speaker(info, BUFFER_BYTES, 100);
  speaker.set_parent(&hub);
  new_test("setup keeps the format the hub set", speaker);
  speaker.set_usb_format(usb);
  speaker.setup();
  if (speaker.fill_limit() != 12800) {
    fail("the fill limit is %" PRIu32 " bytes, 12800 were expected", speaker.fill_limit());
  }
  g_driver.buffer_bytes = 12800;
  g_driver.transfer_bytes = usb.frames_to_bytes(144);
  g_driver.frame_bytes = usb.frames_to_bytes(1);
  start_stream(speaker);
  const uint32_t frames = 720;  // five transfers
  const size_t in_total = info.frames_to_bytes(frames);
  g_sent.clear();
  size_t written = 0;
  for (int i = 0; i < 200 && written < in_total; i++) {
    written += speaker.play(g_audio + written, in_total - written, 0);
    g_driver.complete();
    speaker.loop();
    g_time_ms += 3;
  }
  if (g_sent.size() != usb.frames_to_bytes(frames)) {
    fail("the driver got %zu bytes for %" PRIu32 " frames, %zu were expected", g_sent.size(), frames,
         usb.frames_to_bytes(frames));
  }
  expect_finish_stops(speaker);
  printf("ok: %s\n", g_test);
}
#endif

int main() {
  test_count_follows_the_driver();
#ifndef STOCK_SPEAKER
  test_writer_waiting_across_a_stop_and_start();
  test_tail_flush_cut_short_by_the_driver();
  test_narrower_samples_are_widened();
  test_other_formats_are_refused();
  test_hub_sets_the_usb_format();
  test_writer_waiting_across_a_format_change();
  test_setup_keeps_the_hub_format();
#endif
  test_volume_change_while_playing();
  printf("PASS\n");
  return 0;
}

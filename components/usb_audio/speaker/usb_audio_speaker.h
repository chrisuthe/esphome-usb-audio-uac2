#pragma once

#include "esphome/core/defines.h"

#ifdef USE_USB_AUDIO

#include "esphome/components/usb_audio/usb_audio.h"

#include "esphome/components/audio/audio.h"
#include "esphome/components/speaker/speaker.h"
#include "esphome/core/component.h"
#include "esphome/core/helpers.h"

#include <atomic>

namespace esphome::usb_audio {

class USBAudioSpeaker : public speaker::Speaker,
                        public Component,
                        public Parented<USBAudioComponent>,
                        public USBAudioStream {
 public:
  USBAudioSpeaker(const audio::AudioStreamInfo &stream_info, uint32_t buffer_size, uint32_t write_timeout_ms)
      : USBAudioStream(buffer_size),
        configured_info_(stream_info),
        write_timeout_ms_(write_timeout_ms),
        usb_info_(stream_info) {
    this->audio_stream_info_ = stream_info;
  }

  void setup() override;
  void dump_config() override;
  void loop() override;

  // Safe from any task; loop() acts on the request.
  void start() override;
  void stop() override;
  void finish() override;

  size_t play(const uint8_t *data, size_t length, TickType_t ticks_to_wait) override;
  size_t play(const uint8_t *data, size_t length) override;
  bool has_buffered_data() const override;

  void set_volume(float volume) override;
  void set_mute_state(bool mute_state) override;

  audio::AudioStreamInfo get_configured_stream_info() override { return this->configured_info_; }
  void set_usb_format(const audio::AudioStreamInfo &usb_info) override;
  void on_stream_state(StreamEvent event) override;
  bool stream_idle() const override { return this->writes_in_flight_ == 0; }
  void on_transfer_taken(const uac_host_tx_progress_t &progress) override;

 protected:
  static constexpr uint8_t COMMAND_START = 1 << 0;
  static constexpr uint8_t COMMAND_STOP = 1 << 1;
  static constexpr uint8_t COMMAND_FINISH = 1 << 2;
  void request_(uint8_t set, uint8_t clear);
  void deliver_reports_();
  void begin_finishing_();
  void stop_();
  size_t play_internal_(const uint8_t *data, size_t length, uint32_t budget_ms);
  /// Log once that play() cannot play the caller's audio, and wait out the budget.
  void refuse_audio_(uint32_t budget_ms);
  /// Write silence until a whole USB transfer is padded, so the driver sends a final partial transfer.
  void pad_with_silence_();
  /// Write to the driver, counting the bytes in ring_bytes_ (and in ring_padding_ for silence padding).
  esp_err_t write_(const uint8_t *data, size_t length, uint32_t timeout_ms, bool padding);
  /// Convert frames of the caller's audio to the USB format and write them. ESP_ERR_NOT_SUPPORTED if the converter
  /// cannot make that format.
  esp_err_t write_converted_(const uint8_t *data, size_t frames, uint8_t audio_sample_bytes, uint8_t audio_channels,
                             const audio::AudioStreamInfo &usb_info, uint32_t timeout_ms);
  /// Whole frames of frame_bytes, in bytes, that can be written without filling the driver's ring buffer past limit.
  size_t ring_room_(uint32_t limit, uint32_t frame_bytes) const;
  bool transfers_in_flight_() const;
  bool has_buffered_data_() const;
  uint32_t audio_tail_bytes_();
  bool flush_tail_();

  // The format from the configuration. Callers such as the media pipeline set audio_stream_info_ for each item, so
  // play() checks it against this instead of reopening the stream with another format. Audio with narrower samples
  // (16 bits and up) is accepted; any other difference is refused.
  const audio::AudioStreamInfo configured_info_;
  uint32_t write_timeout_ms_;
  // The format of the device's setting, from set_usb_format(); play() converts the caller's audio to it.
  // set_usb_format() changes it and the values below it up to ring_limit_ on the main loop while a writer may be in
  // play() on another task, so both sides hold taken_lock_ for them.
  audio::AudioStreamInfo usb_info_;
  // Frame-aligned size of each driver write.
  uint32_t write_chunk_{0};
  // Bytes in one USB frame.
  uint32_t frame_bytes_{0};
  // The batch of frames reported at a time.
  uint32_t report_frames_{0};
  // The ring buffer is filled to the whole configured frames that fit buffer_size_, in USB bytes.
  uint32_t ring_limit_{0};
  // How long one USB transfer plays and how long all the driver keeps in flight play; set in setup().
  uint32_t transfer_us_{0};
  uint32_t in_flight_us_{0};
  uint32_t pad_remaining_{0};  // Silence still to write while finishing or flushing a tail.
  // Bytes in the driver's ring buffer: added before each write, since the driver can take a transfer inside it, and
  // taken off for each transfer it takes. ring_padding_ is the silence padding at its end.
  std::atomic<uint32_t> ring_bytes_{0};
  std::atomic<uint32_t> ring_padding_{0};
  // Bytes the driver's ring buffer must hold before the driver takes its next transfer, as the driver last reported
  // it; transfers vary in size. 0 until a stream has run.
  std::atomic<uint32_t> next_transfer_size_{0};
  // Low 32 bits of esp_timer_get_time() when the driver last took a transfer.
  std::atomic<uint32_t> last_taken_us_{0};
  // on_transfer_taken() runs on the USB driver's task, which must not block, and inside writes, so its state is
  // guarded by a spinlock and the reports it collects are delivered from loop(). Reset while the stream is stopped.
  portMUX_TYPE taken_lock_ = portMUX_INITIALIZER_UNLOCKED;
  // The driver's totals of bytes and transfers taken when last seen; what it took since is the difference. Taken as
  // the starting point each time the stream starts running.
  uint32_t taken_bytes_seen_{0};
  uint32_t taken_transfers_seen_{0};
  uint32_t unreported_frames_{0};
  uint32_t report_frames_pending_{0};
  int64_t report_finish_us_{0};
  // When the last transfer taken finishes playing; reset on a start, so the next one starts the chain from now.
  int64_t last_finish_us_{0};
  std::atomic<uint8_t> commands_{0};
  // play() calls and silence padding that may be using the device handle; the hub closes a lost device only at zero.
  std::atomic<uint8_t> writes_in_flight_{0};
  // Set by loop() while it pads a tail; play_internal_() waits instead of writing after the padding.
  std::atomic<bool> flushing_{false};
  // Set while play() rejects audio it cannot play, so the error is logged once; cleared once audio is written.
  std::atomic<bool> format_mismatch_{false};
  bool finishing_{false};
  // finish() arrived while the stream was still starting.
  bool finish_after_start_{false};
  // millis() when loop() last logged how full the ring buffer is.
  uint32_t last_ring_log_ms_{0};
};

}  // namespace esphome::usb_audio

#endif

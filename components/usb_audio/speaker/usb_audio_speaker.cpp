#include "usb_audio_speaker.h"

#ifdef USE_USB_AUDIO

#include <algorithm>
#include <cinttypes>

#include "esphome/components/usb_audio/convert.h"
#include "esphome/core/hal.h"
#include "esphome/core/log.h"
#include "esp_err.h"
#include "esp_timer.h"
#include "sdkconfig.h"

namespace esphome::usb_audio {

ESPHOME_LOG_TAG(TAG, "usb_audio.spk");

static constexpr size_t MAX_TIMEOUT_RETRIES = 4;
// How often loop() logs how full the driver's ring buffer is while the stream runs.
static constexpr uint32_t RING_LOG_INTERVAL_MS = 10000;
// Zeros are silence for the signed PCM the driver streams; 240 is a whole number of frames for every format.
static constexpr uint8_t SILENCE[240] = {};
// Converted frames go to the driver in pieces of this size; a whole number of frames for every format.
static constexpr size_t CONVERT_BYTES = 960;
// Narrower audio than this is unsigned and is not widened.
static constexpr uint8_t MIN_WIDENED_BITS = 16;

void USBAudioSpeaker::setup() {
  // The configured format, unless the hub opened a device before this setup() ran.
  this->set_usb_format(this->usb_info_);
  // The driver groups its packets into transfers of CONFIG_UAC_NUM_PACKETS_PER_URB milliseconds and keeps
  // CONFIG_UAC_NUM_ISOC_URBS of them in flight. How many bytes a transfer takes is the driver's to say.
  this->transfer_us_ = CONFIG_UAC_NUM_PACKETS_PER_URB * 1000;
  this->in_flight_us_ = CONFIG_UAC_NUM_ISOC_URBS * this->transfer_us_;
  // start(), stop() and finish() wake the loop.
  this->disable_loop();
}

void USBAudioSpeaker::set_usb_format(const audio::AudioStreamInfo &usb_info) {
  // As many frames as of the configured format, counted in the USB format's bytes.
  const uint32_t chunk_frames = std::max<uint32_t>(this->configured_info_.bytes_to_frames(this->buffer_size_ / 4), 1);
  const uint32_t limit_frames = this->configured_info_.bytes_to_frames(this->buffer_size_);
  portENTER_CRITICAL(&this->taken_lock_);
  this->usb_info_ = usb_info;
  this->write_chunk_ = usb_info.frames_to_bytes(chunk_frames);
  this->frame_bytes_ = usb_info.frames_to_bytes(1);
  // About 10 ms per report, like the I2S speaker's DMA buffers.
  this->report_frames_ = std::max<uint32_t>(usb_info.get_sample_rate() / 100, 1);
  this->ring_limit_ = usb_info.frames_to_bytes(limit_frames);
  portEXIT_CRITICAL(&this->taken_lock_);
}

void USBAudioSpeaker::dump_config() {
  ESP_LOGCONFIG(TAG,
                "USB Speaker:\n"
                "  Sample rate: %" PRIu32 " Hz\n"
                "  Bits per sample: %u\n"
                "  Channels: %u\n"
                "  Buffer size: %" PRIu32 "\n"
                "  Write timeout: %" PRIu32 " ms",
                this->configured_info_.get_sample_rate(), this->configured_info_.get_bits_per_sample(),
                this->configured_info_.get_channels(), this->buffer_size_, this->write_timeout_ms_);
}

void USBAudioSpeaker::loop() {
  this->deliver_reports_();
  const uint8_t commands = this->commands_.exchange(0);
  if (commands & COMMAND_STOP) {
    this->stop_();
  }
  if ((commands & COMMAND_START) && this->state_ == speaker::STATE_STOPPED) {
    // Suspending flushed the driver's ring buffer. The driver's totals are taken up in on_stream_state() once the
    // stream runs.
    portENTER_CRITICAL(&this->taken_lock_);
    this->ring_bytes_ = 0;
    this->ring_padding_ = 0;
    this->unreported_frames_ = 0;
    this->report_frames_pending_ = 0;
    this->last_finish_us_ = 0;
    // The idle window for a tail flush starts now, not at the last take of the previous stream.
    this->last_taken_us_ = static_cast<uint32_t>(esp_timer_get_time());
    portEXIT_CRITICAL(&this->taken_lock_);
    this->state_ = speaker::STATE_STARTING;
    // Answers through on_stream_state() now or once the device connects.
    this->parent_->resume(Endpoint::SPEAKER);
  }

  if (commands & COMMAND_FINISH) {
    if (this->state_ == speaker::STATE_RUNNING) {
      this->begin_finishing_();
    } else if (this->state_ == speaker::STATE_STARTING) {
      // The stream is still starting; on_stream_state() finishes it once it runs.
      this->finish_after_start_ = true;
    }
  }
  if (this->finishing_ && this->pad_remaining_ > 0) {
    this->pad_with_silence_();
  }
  // has_buffered_data_() turns false once the driver has taken the last whole transfer and it has had time to play.
  if (this->finishing_ && this->pad_remaining_ == 0 && !this->has_buffered_data_()) {
    this->stop_();
  }
  if (this->state_ == speaker::STATE_RUNNING) {
    // The count must stay within the buffer size for as long as a stream runs.
    const uint32_t now = millis();
    if (now - this->last_ring_log_ms_ >= RING_LOG_INTERVAL_MS) {
      this->last_ring_log_ms_ = now;
      ESP_LOGD(TAG, "Ring buffer: %" PRIu32 " of %" PRIu32 " bytes, next transfer %" PRIu32, this->ring_bytes_.load(),
               this->ring_limit_, this->next_transfer_size_.load());
    }
  }
  if (!this->finishing_ && !this->flush_tail_()) {
    this->disable_loop();
  }
}

// Less than the next transfer of the caller's audio: the driver parks its transfers until the ring holds a whole one.
uint32_t USBAudioSpeaker::audio_tail_bytes_() {
  const uint32_t ring = this->ring_bytes_;
  // 0 while the driver has not said what its next transfer needs; there is no tail to pad then.
  const uint32_t next = this->next_transfer_size_;
  if (this->state_ != speaker::STATE_RUNNING || ring >= next || ring <= this->ring_padding_) {
    return 0;
  }
  return next - ring;
}

// Pads an audio tail to a whole transfer once the bus has gone idle, so the driver takes it and the frames get
// reported; a caller that stops mid-transfer (the mixer at the end of a stream) would otherwise wait for them forever.
// Returns true while a tail is still pending, so loop() keeps running.
bool USBAudioSpeaker::flush_tail_() {
  if (this->audio_tail_bytes_() == 0) {
    // Also reached when the driver took the tail before its padding was complete; writers must not stay held back.
    this->flushing_ = false;
    return false;
  }
  if (this->transfers_in_flight_()) {
    return true;
  }
  // Padding must sit at the end of the ring, so no caller write may interleave with it: the flag is raised before the
  // in-flight count is read and play_internal_() reads it after raising the count, so one side always sees the other.
  if (!this->flushing_) {
    this->flushing_ = true;
    if (this->writes_in_flight_ > 0) {
      this->flushing_ = false;
      return true;
    }
    this->pad_remaining_ = this->audio_tail_bytes_();
  }
  // A busy driver can cut the padding short; the hold stays until the rest is written on a later pass.
  this->pad_with_silence_();
  if (this->pad_remaining_ > 0) {
    return true;
  }
  // The ring now holds exactly the next transfer (or nothing, if the driver took it meanwhile): no tail is left.
  this->flushing_ = false;
  return false;
}

void USBAudioSpeaker::request_(uint8_t set, uint8_t clear) {
  this->commands_.fetch_and(static_cast<uint8_t>(~clear));
  this->commands_.fetch_or(set);
  this->enable_loop_soon_any_context();
}

void USBAudioSpeaker::start() {
  if (this->state_ == speaker::STATE_STARTING || this->state_ == speaker::STATE_RUNNING) {
    return;
  }
  this->request_(COMMAND_START, COMMAND_STOP);
}

void USBAudioSpeaker::stop() { this->request_(COMMAND_STOP, COMMAND_START | COMMAND_FINISH); }

void USBAudioSpeaker::finish() { this->request_(COMMAND_FINISH, 0); }

void USBAudioSpeaker::begin_finishing_() {
  if (this->finishing_) {
    return;
  }
  this->finishing_ = true;
  // finish() pads the last transfer itself, so a tail flush that was cut short hands over to it.
  this->flushing_ = false;
  // A whole transfer of silence pushes out whatever audio is left in the ring.
  this->pad_remaining_ = this->next_transfer_size_;
  // loop() pads the last transfer and stops once the audio has played.
  this->enable_loop();
}

void USBAudioSpeaker::stop_() {
  this->finishing_ = false;
  this->flushing_ = false;
  this->finish_after_start_ = false;
  this->pad_remaining_ = 0;
  if (this->state_ == speaker::STATE_STOPPED) {
    return;
  }
  this->parent_->suspend(Endpoint::SPEAKER);
  this->state_ = speaker::STATE_STOPPED;
}

void USBAudioSpeaker::on_stream_state(StreamEvent event) {
  if (event == StreamEvent::RUNNING) {
    if (this->state_ == speaker::STATE_STARTING) {
      // The driver's totals are this stream's starting point. They do not start at zero: the driver keeps counting
      // across streams, and for a moment after a stop it still takes transfers of the stream before.
      uac_host_tx_progress_t progress{};
      if (!this->parent_->get_speaker_progress(progress)) {
        // Without them nothing the driver takes can be counted; the next play() starts again.
        ESP_LOGW(TAG, "Could not read the USB driver's playback totals");
        this->stop_();
        return;
      }
      portENTER_CRITICAL(&this->taken_lock_);
      this->taken_bytes_seen_ = progress.bytes_taken;
      this->taken_transfers_seen_ = progress.transfers_taken;
      portEXIT_CRITICAL(&this->taken_lock_);
      this->next_transfer_size_ = progress.next_transfer_bytes;
      this->state_ = speaker::STATE_RUNNING;
      if (this->finish_after_start_) {
        this->finish_after_start_ = false;
        this->begin_finishing_();
      }
    }
    return;
  }
  // Playback stops on a lost device as well as a failed start; the next start() opens it again.
  if (event == StreamEvent::LOST && this->state_ == speaker::STATE_RUNNING) {
    ESP_LOGW(TAG, "USB device disconnected, stopping playback");
  }
  this->stop_();
}

size_t USBAudioSpeaker::play(const uint8_t *data, size_t length, TickType_t ticks_to_wait) {
  // 0 ticks is one non-blocking pass; portMAX_DELAY is capped by the configured write timeout.
  const uint32_t budget_ms = ticks_to_wait == portMAX_DELAY ? this->write_timeout_ms_ : pdTICKS_TO_MS(ticks_to_wait);
  return this->play_internal_(data, length, budget_ms);
}

// Callers such as voice_assistant and rtttl call this from loop(), so it never blocks.
size_t USBAudioSpeaker::play(const uint8_t *data, size_t length) { return this->play(data, length, 0); }

size_t USBAudioSpeaker::play_internal_(const uint8_t *data, size_t length, uint32_t budget_ms) {
  const uint8_t audio_bits = this->audio_stream_info_.get_bits_per_sample();
  const uint8_t audio_channels = this->audio_stream_info_.get_channels();
  const uint8_t configured_bits = this->configured_info_.get_bits_per_sample();
  // Narrower samples are accepted: a media player hands out 16-bit audio, and a DAC may offer only 24 or 32 bits.
  const bool narrower = audio_bits < configured_bits;
  if (this->audio_stream_info_.get_sample_rate() != this->configured_info_.get_sample_rate() ||
      audio_channels != this->configured_info_.get_channels() || audio_bits > configured_bits ||
      (narrower && (audio_bits < MIN_WIDENED_BITS || audio_bits % 8 != 0))) {
    // Playing it through the configured stream would change the speed and channel layout.
    this->refuse_audio_(budget_ms);
    return 0;
  }

  if (this->state_ != speaker::STATE_RUNNING) {
    this->start();
    // Wait out the budget so a pipeline task retrying play() does not spin.
    if (budget_ms > 0) {
      vTaskDelay(pdMS_TO_TICKS(budget_ms));
    }
    return 0;
  }

  // Counted before the hub's handle is read, so the hub never closes the device under this call.
  this->writes_in_flight_.fetch_add(1);

  // What the caller counts in.
  const size_t audio_frame_bytes = this->audio_stream_info_.frames_to_bytes(1);
  // Runs on the caller's task, so the cached loop time does not apply.
  const uint32_t start_ms = millis();
  uint32_t now = start_ms;
  size_t written = 0;
  size_t timeout_retries = 0;
  bool refused = false;
  // Only while the stream runs: after a stop and a new start the driver is active again before the count has its
  // starting point, and nothing it takes until then is counted.
  while (written < length && this->state_ == speaker::STATE_RUNNING) {
    const uint32_t elapsed = now - start_ms;
    if (budget_ms > 0 && elapsed >= budget_ms) {
      break;
    }
    // A writer waiting across a stop can find another USB format once the stream runs again, so each write takes the
    // format and the values derived from it afresh, all of one format.
    portENTER_CRITICAL(&this->taken_lock_);
    const audio::AudioStreamInfo usb_info = this->usb_info_;
    const uint32_t usb_frame_bytes = this->frame_bytes_;
    const uint32_t write_chunk = this->write_chunk_;
    const uint32_t ring_limit = this->ring_limit_;
    portEXIT_CRITICAL(&this->taken_lock_);
    const bool convert = audio_bits != usb_info.get_bits_per_sample() || audio_channels != usb_info.get_channels();
    // In the USB format's bytes. Converted audio goes out in whole frames of the caller's.
    size_t chunk = 0;
    if (!this->flushing_) {
      const size_t room = this->ring_room_(ring_limit, usb_frame_bytes);
      chunk = convert ? std::min<size_t>({(length - written) / audio_frame_bytes * usb_frame_bytes, write_chunk, room,
                                          CONVERT_BYTES})
                      : std::min<size_t>({length - written, write_chunk, room});
    }
    if (chunk == 0) {
      // Back-pressure: wait for the driver to take a transfer, or for loop() to finish padding a tail.
      if (budget_ms == 0) {
        break;
      }
      vTaskDelay(1);
      now = millis();
      continue;
    }
    const uint32_t timeout_ms = budget_ms > 0 ? budget_ms - elapsed : 0;
    const esp_err_t err = convert ? this->write_converted_(data + written, chunk / usb_frame_bytes, audio_bits / 8,
                                                           audio_channels, usb_info, timeout_ms)
                                  : this->write_(data + written, chunk, timeout_ms, false);
    now = millis();
    if (err == ESP_OK) {
      written += chunk / usb_frame_bytes * audio_frame_bytes;
      timeout_retries = 0;
    } else if (err == ESP_ERR_NOT_SUPPORTED) {
      refused = true;
      break;
    } else if (err == ESP_ERR_INVALID_STATE) {
      // The device went away.
      break;
    } else if (err != ESP_ERR_TIMEOUT) {
      ESP_LOGW(TAG, "Write error: %s", esp_err_to_name(err));
      break;
    } else if (budget_ms == 0 || ++timeout_retries >= MAX_TIMEOUT_RETRIES) {
      // A full driver buffer is back-pressure; the caller retries.
      break;
    }
  }
  this->writes_in_flight_.fetch_sub(1);
  if (this->audio_tail_bytes_() > 0) {
    this->enable_loop_soon_any_context();
  }
  if (refused) {
    // The converter cannot make the USB format from this audio.
    this->refuse_audio_(budget_ms);
  } else if (written > 0) {
    this->format_mismatch_ = false;
  }
  return written;
}

void USBAudioSpeaker::refuse_audio_(uint32_t budget_ms) {
  if (!this->format_mismatch_.exchange(true)) {
    const auto &info = this->audio_stream_info_;
    ESP_LOGE(TAG,
             "Audio format (%" PRIu32 " Hz, %u bits, %u channels) does not match the USB stream; use a resampler "
             "speaker",
             info.get_sample_rate(), info.get_bits_per_sample(), info.get_channels());
  }
  // Wait out the budget so a pipeline task retrying play() does not spin.
  if (budget_ms > 0) {
    vTaskDelay(pdMS_TO_TICKS(budget_ms));
  }
}

size_t USBAudioSpeaker::ring_room_(uint32_t limit, uint32_t frame_bytes) const {
  // ring_bytes_ is never below the real fill, so a write of this much does not wait.
  const uint32_t ring = this->ring_bytes_;
  const uint32_t room = ring < limit ? limit - ring : 0;
  return room - room % frame_bytes;
}

esp_err_t USBAudioSpeaker::write_(const uint8_t *data, size_t length, uint32_t timeout_ms, bool padding) {
  // Counted first: the driver submits transfers inside the write, and on_transfer_taken() must see these bytes then.
  // A failed write stores nothing, since the driver only writes whole chunks.
  this->ring_bytes_.fetch_add(length);
  if (padding) {
    this->ring_padding_.fetch_add(length);
  }
  const esp_err_t err = this->parent_->write_speaker(data, length, timeout_ms);
  if (err != ESP_OK) {
    this->ring_bytes_.fetch_sub(length);
    if (padding) {
      this->ring_padding_.fetch_sub(length);
    }
  }
  return err;
}

esp_err_t USBAudioSpeaker::write_converted_(const uint8_t *data, size_t frames, uint8_t audio_sample_bytes,
                                            uint8_t audio_channels, const audio::AudioStreamInfo &usb_info,
                                            uint32_t timeout_ms) {
  // On the caller's stack, and only when the formats differ.
  uint8_t converted[CONVERT_BYTES];
  const size_t bytes = convert_frames(data, audio_sample_bytes, audio_channels, converted,
                                      usb_info.get_bits_per_sample() / 8, usb_info.get_channels(), frames);
  if (bytes == 0) {
    return ESP_ERR_NOT_SUPPORTED;
  }
  return this->write_(converted, bytes, timeout_ms, false);
}

void USBAudioSpeaker::pad_with_silence_() {
  if (this->state_ != speaker::STATE_RUNNING) {
    this->pad_remaining_ = 0;
    return;
  }
  // Counted before the hub's handle is read, so the hub never closes the device under this call.
  this->writes_in_flight_.fetch_add(1);
  // The USB format changes only on this loop, so it is read without the lock.
  const size_t piece = sizeof(SILENCE) - sizeof(SILENCE) % this->frame_bytes_;
  while (this->pad_remaining_ > 0) {
    const size_t chunk =
        std::min<size_t>({this->pad_remaining_, piece, this->ring_room_(this->ring_limit_, this->frame_bytes_)});
    if (chunk == 0 || this->write_(SILENCE, chunk, 0, true) != ESP_OK) {
      // A full buffer; the rest is written on a later loop().
      break;
    }
    this->pad_remaining_ -= chunk;
  }
  this->writes_in_flight_.fetch_sub(1);
}

void USBAudioSpeaker::on_transfer_taken(const uac_host_tx_progress_t &progress) {
  // A stopped or starting stream keeps no count: the driver winds the old stream down for a moment after a stop, and
  // on_stream_state() takes the new one's starting point when it runs.
  if (this->state_ != speaker::STATE_RUNNING) {
    return;
  }
  bool report = false;
  bool tail = false;
  portENTER_CRITICAL(&this->taken_lock_);
  // The driver takes a transfer only when the ring buffer holds all of it; otherwise it parks the transfer until the
  // next write and the totals stay as they were.
  const uint32_t transfers = progress.transfers_taken - this->taken_transfers_seen_;
  // Two callbacks can race, one on the USB driver's task and one inside a write. Totals older than the last ones seen
  // carry nothing new; the counters wrap, so older shows as a negative difference.
  if (static_cast<int32_t>(transfers) >= 0) {
    const uint32_t taken = progress.bytes_taken - this->taken_bytes_seen_;
    this->taken_transfers_seen_ = progress.transfers_taken;
    this->taken_bytes_seen_ = progress.bytes_taken;
    const uint32_t next = progress.next_transfer_bytes;
    this->next_transfer_size_ = next;
    const uint32_t ring = this->ring_bytes_;
    // Never more than was counted in: after a restart the driver can still hold audio this count never saw.
    const uint32_t size = std::min(taken, ring);
    const uint32_t left = ring - size;
    // A tail left behind (less than the next transfer of the caller's audio) is flushed from loop() once the bus idles.
    tail = left < next && left > this->ring_padding_;
    if (transfers > 0) {
      this->ring_bytes_.fetch_sub(size);
      // Padding sits at the end of the ring buffer and is not audio from the caller, so it is not reported.
      const uint32_t padding = std::min<uint32_t>(this->ring_padding_, ring);
      const uint32_t audio = std::min(size, ring - padding);
      if (audio < size) {
        this->ring_padding_.fetch_sub(std::min(size - audio, padding));
      }
      const int64_t now_us = esp_timer_get_time();
      this->last_taken_us_ = static_cast<uint32_t>(now_us);
      // The bus plays without gaps, so while it streams a transfer finishes one transfer time after the one taken
      // before it, however late this callback runs. It cannot finish later than now plus the transfers in flight, so
      // a callback that runs on time pulls back any lateness the chain picked up. When the bus is idle, after a start
      // (the driver submits nothing until the first write) or once it ran dry, the transfer plays right away. These
      // totals usually cover one transfer; after two racing callbacks they cover two.
      const int64_t start_us = std::max(this->last_finish_us_, now_us);
      const int64_t finish_us = std::min<int64_t>(start_us + static_cast<int64_t>(transfers) * this->transfer_us_,
                                                  now_us + this->in_flight_us_);
      this->last_finish_us_ = finish_us;
      this->unreported_frames_ += this->usb_info_.bytes_to_frames(audio);
      // Batched like the I2S speaker's DMA buffers: about every 10 ms, and once the caller's audio runs out.
      if (this->unreported_frames_ > 0 &&
          (this->unreported_frames_ >= this->report_frames_ || audio == ring - padding)) {
        this->report_frames_pending_ += this->unreported_frames_;
        this->report_finish_us_ = finish_us;
        this->unreported_frames_ = 0;
        report = true;
      }
    }
  }
  portEXIT_CRITICAL(&this->taken_lock_);
  if (report || tail) {
    // The listeners can block, so loop() calls them; the frames and their finish time travel together, so the delay
    // does not change what they compute.
    this->enable_loop_soon_any_context();
  }
}

void USBAudioSpeaker::deliver_reports_() {
  portENTER_CRITICAL(&this->taken_lock_);
  const uint32_t frames = this->report_frames_pending_;
  const int64_t finish_us = this->report_finish_us_;
  this->report_frames_pending_ = 0;
  portEXIT_CRITICAL(&this->taken_lock_);
  if (frames > 0) {
    this->audio_output_callback_(frames, finish_us);
  }
}

bool USBAudioSpeaker::transfers_in_flight_() const {
  // The take time is read before the clock, so a take that lands in between cannot make the difference negative.
  const uint32_t taken_us = this->last_taken_us_;
  return static_cast<uint32_t>(esp_timer_get_time()) - taken_us < this->in_flight_us_;
}

bool USBAudioSpeaker::has_buffered_data_() const {
  // The driver still holds a whole transfer to take, or one it took has not finished playing. Less than a transfer
  // stays in the ring buffer until the next write.
  const uint32_t next = this->next_transfer_size_;
  return this->state_ == speaker::STATE_RUNNING &&
         ((next != 0 && this->ring_bytes_ >= next) || this->transfers_in_flight_());
}

bool USBAudioSpeaker::has_buffered_data() const { return this->has_buffered_data_(); }

// The hub's worker sends volume and mute to the device.
void USBAudioSpeaker::set_volume(float volume) {
  speaker::Speaker::set_volume(volume);
  this->parent_->set_speaker_volume_level(volume);
}

void USBAudioSpeaker::set_mute_state(bool mute_state) {
  speaker::Speaker::set_mute_state(mute_state);
  this->parent_->set_speaker_mute_state(mute_state);
}

}  // namespace esphome::usb_audio

#endif

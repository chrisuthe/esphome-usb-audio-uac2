#include "usb_audio.h"

#ifdef USE_USB_AUDIO

#include <algorithm>
#include <cinttypes>
#include <cmath>
#include <cstdarg>
#include <cstdio>

#include "esphome/core/application.h"
#include "esphome/core/hal.h"
#include "esphome/core/log.h"

extern "C" {
#include "esp_err.h"
#include "usb/usb_host.h"
}

namespace esphome::usb_audio {

ESPHOME_LOG_TAG(TAG, "usb_audio");

// The driver task completes and resubmits the speaker's transfers, with only CONFIG_UAC_NUM_ISOC_URBS of them
// queued on the bus, so it runs above the network stack like the I2S speaker task; each wakeup is short.
static constexpr UBaseType_t UAC_TASK_PRIORITY = 19;
static constexpr uint32_t UAC_TASK_STACK_SIZE = 4096;
// Below the driver's task, so its transfers are not held up by control requests.
static constexpr UBaseType_t WORKER_TASK_PRIORITY = 5;
static constexpr uint32_t WORKER_TASK_STACK_SIZE = 4096;
// The worker retries volume and mute up to this many times, this far apart.
static constexpr uint8_t MAX_CONTROL_ATTEMPTS = 5;
static constexpr uint32_t CONTROL_RETRY_MS = 100;
// A failed close is retried up to this many times, this far apart, before the handle is given up.
static constexpr uint8_t MAX_CLOSE_ATTEMPTS = 5;
static constexpr uint32_t CLOSE_RETRY_MS = 500;
// A probe never streams, so its ring buffer stays small.
static constexpr uint32_t PROBE_RING_BYTES = 64;

static const LogString *endpoint_name(Endpoint endpoint) {
  return endpoint == Endpoint::SPEAKER ? LOG_STR("Speaker") : LOG_STR("Microphone");
}

const LogString *kind_name(OutputKind kind) {
  switch (kind) {
    case OutputKind::HEADPHONES:
      return LOG_STR("headphones");
    case OutputKind::SPEAKERS:
      return LOG_STR("speakers");
    case OutputKind::LINE_OUT:
      return LOG_STR("line out");
    case OutputKind::DIGITAL_OUT:
      return LOG_STR("digital out");
    default:
      return LOG_STR("unknown");
  }
}

// Appends to a log line; what does not fit is cut off.
static void __attribute__((format(printf, 4, 5))) append(char *line, size_t size, size_t &pos, const char *format,
                                                         ...) {
  if (pos >= size) {
    return;
  }
  va_list args;
  va_start(args, format);
  const int written = vsnprintf(line + pos, size - pos, format, args);
  va_end(args);
  if (written > 0) {
    pos = std::min(size, pos + written);
  }
}

static uint8_t discrete_rate_count(const uac_host_dev_alt_param_t &alt) {
  return std::min<uint8_t>(alt.sample_freq_type, UAC_FREQ_NUM_MAX);
}

// True when no setting offers sample_rate but others are offered.
static bool rate_missing(const uac_host_dev_alt_param_t *alts, uint8_t count, uint32_t sample_rate,
                         const Offers &offers) {
  return offers.rate_count > 0 && std::none_of(alts, alts + count, [sample_rate](const uac_host_dev_alt_param_t &alt) {
           return alt_offers_rate(alt, sample_rate);
         });
}

// The offered rates, as "44100, 96000".
static void list_rates(const Offers &offers, char *rates, size_t size) {
  size_t pos = 0;
  for (uint8_t i = 0; i < offers.rate_count; i++) {
    append(rates, size, pos, "%s%" PRIu32, i > 0 ? ", " : "", offers.rates[i]);
  }
}

void USBAudioComponent::setup() {
  this->event_queue_ = xQueueCreateStatic(EVENT_QUEUE_LENGTH, sizeof(USBAudioEvent), this->event_queue_storage_.data(),
                                          &this->event_queue_struct_);
  this->op_queue_ =
      xQueueCreateStatic(OP_QUEUE_LENGTH, sizeof(Op), this->op_queue_storage_.data(), &this->op_queue_struct_);

  uac_host_driver_config_t uac_cfg = {
      .create_background_task = true,
      .task_priority = UAC_TASK_PRIORITY,
      .stack_size = UAC_TASK_STACK_SIZE,
      .core_id = 0,
      .callback = &USBAudioComponent::driver_event_stub,
      .callback_arg = this,
  };

  esp_err_t err = uac_host_install(&uac_cfg);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "uac_host_install failed: %s", esp_err_to_name(err));
    this->mark_failed();
    return;
  }
  this->uac_installed_ = true;

  // Opening, starting, suspending and closing streams and setting volume are control transfers that can block for
  // seconds, so they run here instead of on the main loop.
  if (!this->worker_.create(&USBAudioComponent::worker_task, "usb_audio", WORKER_TASK_STACK_SIZE, this,
                            WORKER_TASK_PRIORITY, false)) {
    this->mark_failed(LOG_STR("Failed to create worker task"));
    return;
  }
  // The USB callbacks and the worker wake the loop when there is work.
  this->disable_loop();
}

void USBAudioComponent::loop() {
  this->process_events_(App.get_loop_component_start_time());

  if (const uint32_t errors = this->transfer_errors_.exchange(0); errors != 0) {
    ESP_LOGW(TAG, "%" PRIu32 " USB transfer errors", errors);
  }

  // Stay awake while a lost device still waits to be closed.
  if (std::any_of(this->endpoints_.begin(), this->endpoints_.end(),
                  [](const EndpointState &ep) { return ep.closing != nullptr; })) {
    return;
  }
  this->disable_loop();
}

void USBAudioComponent::process_events_(uint32_t now) {
  this->finish_closes_(now);

  USBAudioEvent event;
  // Only the events already queued: one posted again while this runs waits for the next loop().
  for (UBaseType_t queued = uxQueueMessagesWaiting(this->event_queue_);
       queued > 0 && xQueueReceive(this->event_queue_, &event, 0) == pdTRUE; queued--) {
    this->process_event_(event, now);
  }
}

void USBAudioComponent::dump_config() {
  const auto &speaker = this->endpoint_(Endpoint::SPEAKER);
  const auto &microphone = this->endpoint_(Endpoint::MICROPHONE);
  // An unplug is heard only through an open interface
  const char *connected = "NO";
  if (speaker.handle.load() != nullptr || microphone.handle.load() != nullptr) {
    connected = "YES";
  } else if (this->output_count_ > 0) {
    connected = "UNKNOWN";
  }
  ESP_LOGCONFIG(TAG,
                "USB Audio:\n"
                "  Device connected: %s\n"
                "  Speaker registered: %s\n"
                "  Microphone registered: %s",
                connected, YESNO(speaker.platform != nullptr), YESNO(microphone.platform != nullptr));
  // Lines logged at plug-in during boot are gone before the network log is up
  if (speaker.handle.load() != nullptr) {
    this->log_speaker_output_(true);
    if (const int index = this->output_index_(speaker.iface); index >= 0) {
      this->warn_choice_(this->outputs_[index].output);
      this->warn_conversion_(this->outputs_[index]);
    }
    return;
  }
  for (uint8_t i = 0; i < this->output_count_; i++) {
    const SpeakerOutput &out = this->outputs_[i];
    if (out.probed && out.output.alt == 0 && out.cannot_play == CannotPlay::NONE) {
      // Its probe could not open it or read its settings
      ESP_LOGW(TAG, "Speaker interface %u could not be read", out.output.iface);
    } else {
      this->warn_cannot_play_(out.output.iface, out);
    }
  }
}

bool USBAudioComponent::teardown() {
  if (this->event_queue_ == nullptr) {
    return true;
  }
  // usb_host's loop() has stopped, and the stop of a running stream is a control transfer that completes only when the
  // USB host library's events are handled.
  uint32_t event_flags;
  usb_host_lib_handle_events(0, &event_flags);
  // Stop the platforms first, then let the worker close each device once its platform is idle. Without outputs nothing
  // is opened again.
  this->clear_outputs_();
  this->begin_close_(Endpoint::SPEAKER);
  this->begin_close_(Endpoint::MICROPHONE);
  // The loop time does not advance while components tear down.
  const uint32_t now = millis();
  this->process_events_(now);
  if (!this->finish_closes_(now)) {
    return false;
  }
  // Wait for the worker to finish whatever it was still running.
  if (uxQueueMessagesWaiting(this->op_queue_) != 0 || this->driver_busy_) {
    return false;
  }
  xQueueReset(this->event_queue_);

  if (this->uac_installed_) {
    esp_err_t err = uac_host_uninstall();
    if (err == ESP_ERR_INVALID_STATE) {
      return false;
    }
    if (err != ESP_OK) {
      ESP_LOGW(TAG, "uac_host_uninstall returned %s", esp_err_to_name(err));
    }
    this->uac_installed_ = false;
  }
  return true;
}

void USBAudioComponent::resume(Endpoint endpoint) {
  auto &ep = this->endpoint_(endpoint);
  ep.active = true;
  ep.request_seq++;
  const uac_host_device_handle_t handle = ep.handle;
  if (handle == nullptr) {
    if (endpoint == Endpoint::SPEAKER && this->output_count_ > 0) {
      // Opens the chosen output, a failed open again, or fails the start when no output can play.
      ep.open_failed = false;
      this->choose_speaker_();
      return;
    }
    if (ep.open_failed && !ep.open_pending) {
      // The device is still plugged in but its last open failed; try again for this start.
      ep.open_failed = false;
      this->open_stream_(endpoint, ep.failed_addr, ep.failed_iface);
      return;
    }
    ESP_LOGD(TAG, "%s interface not connected yet", LOG_STR_ARG(endpoint_name(endpoint)));
    return;
  }
  if (ep.start_pending) {
    // The pending start reports back to the platform, and checks `active` first.
    return;
  }
  if (!ep.stream_started) {
    if (ep.start_rejected) {
      // Already probed and logged for this device; a retrying caller must not flood the log.
      this->stream_failed_(endpoint);
      return;
    }
    this->start_stream_(endpoint);
    return;
  }
  // Queued even while an earlier resume or suspend is pending: the worker runs them in order, so the driver ends in
  // the latest requested state, and only this request's RESUMED reports back.
  Op op;
  op.type = Op::Type::RESUME;
  op.endpoint = endpoint;
  op.handle = handle;
  op.seq = ep.request_seq;
  if (!this->queue_op_(op)) {
    this->stream_failed_(endpoint);
  }
}

void USBAudioComponent::suspend(Endpoint endpoint) {
  auto &ep = this->endpoint_(endpoint);
  ep.active = false;
  ep.request_seq++;
  const uac_host_device_handle_t handle = ep.handle;
  // A start still running on the worker is suspended once its STARTED arrives.
  if (!ep.stream_started || handle == nullptr) {
    return;
  }
  Op op;
  op.type = Op::Type::SUSPEND;
  op.endpoint = endpoint;
  op.handle = handle;
  this->queue_op_(op);
}

bool USBAudioComponent::enter_driver_(uint32_t &timeout_ms) {
  const uint32_t start = millis();
  while (true) {
    // Counted before the busy check, so the worker waits for this call to leave the driver before it takes it.
    this->driver_users_.fetch_add(1);
    if (!this->driver_busy_) {
      const uint32_t waited = millis() - start;
      timeout_ms = waited < timeout_ms ? timeout_ms - waited : 0;
      return true;
    }
    this->driver_users_.fetch_sub(1);
    // A control request takes a few milliseconds, so go on as soon as the worker is done with it.
    if (millis() - start >= timeout_ms) {
      return false;
    }
    vTaskDelay(1);
  }
}

esp_err_t USBAudioComponent::read_microphone(uint8_t *buffer, size_t size, size_t *bytes_read, uint32_t timeout_ms) {
  *bytes_read = 0;
  if (!this->enter_driver_(timeout_ms)) {
    return ESP_ERR_TIMEOUT;
  }
  uac_host_device_handle_t handle = this->endpoint_(Endpoint::MICROPHONE).handle;
  if (handle == nullptr) {
    this->driver_users_.fetch_sub(1);
    return ESP_ERR_INVALID_STATE;
  }
  // The driver collects up to `size` bytes for the whole timeout and returns what it got, or ESP_ERR_TIMEOUT when
  // nothing arrived.
  uint32_t actual = 0;
  esp_err_t err = uac_host_device_read(handle, buffer, static_cast<uint32_t>(size), &actual, pdMS_TO_TICKS(timeout_ms));
  this->driver_users_.fetch_sub(1);
  *bytes_read = actual;
  return err;
}

esp_err_t USBAudioComponent::write_speaker(const uint8_t *data, size_t length, uint32_t timeout_ms) {
  if (!this->enter_driver_(timeout_ms)) {
    // A non-blocking caller retries later.
    return ESP_ERR_TIMEOUT;
  }
  uac_host_device_handle_t handle = this->endpoint_(Endpoint::SPEAKER).handle;
  if (handle == nullptr) {
    this->driver_users_.fetch_sub(1);
    return ESP_ERR_INVALID_STATE;
  }
  esp_err_t err = uac_host_device_write(handle, const_cast<uint8_t *>(data), static_cast<uint32_t>(length),
                                        pdMS_TO_TICKS(timeout_ms));
  this->driver_users_.fetch_sub(1);
  if (err == ESP_FAIL || err == ESP_ERR_INVALID_STATE) {
    // Ring buffer full or stream inactive; report as timeout so callers back off and retry.
    err = ESP_ERR_TIMEOUT;
  }
  return err;
}

bool USBAudioComponent::get_speaker_progress(uac_host_tx_progress_t &progress) {
  const uac_host_device_handle_t handle = this->endpoint_(Endpoint::SPEAKER).handle;
  return handle != nullptr && uac_host_device_get_tx_progress(handle, &progress) == ESP_OK;
}

void USBAudioComponent::process_event_(const USBAudioEvent &event, uint32_t now) {
  switch (event.type) {
    case USBAudioEvent::Type::CONNECTED: {
      if (event.endpoint == Endpoint::SPEAKER) {
        this->add_output_(event.addr, event.iface_num);
        break;
      }
      auto &ep = this->endpoint_(event.endpoint);
      if (ep.closing != nullptr) {
        // A device that came back waits until its old handle is closed; the queue keeps draining meanwhile, so the
        // worker's CLOSED can arrive.
        ep.connect_deferred = true;
        ep.deferred_addr = event.addr;
        ep.deferred_iface = event.iface_num;
        break;
      }
      this->open_stream_(event.endpoint, event.addr, event.iface_num);
      break;
    }
    case USBAudioEvent::Type::DISCONNECTED:
      this->handle_disconnect_(event.handle);
      break;
    case USBAudioEvent::Type::OPENED:
      this->on_opened_(event);
      break;
    case USBAudioEvent::Type::STARTED:
      this->on_started_(event);
      break;
    case USBAudioEvent::Type::RESUMED:
      this->on_resumed_(event);
      break;
    case USBAudioEvent::Type::CLOSED:
      this->on_closed_(event, now);
      break;
    case USBAudioEvent::Type::PROBED:
      this->on_probed_(event);
      break;
  }
}

void USBAudioComponent::set_output_preference(OutputKind kind) {
  this->selector_ = kind;
  this->say_choice_ = true;
  this->choose_speaker_();
}

void USBAudioComponent::add_on_output_callback(std::function<void(int iface, OutputKind kind)> &&callback) {
  this->output_callback_.add(std::move(callback));
}

bool USBAudioComponent::get_open_output(uint8_t &iface, OutputKind &kind) const {
  if (this->reported_iface_ < 0) {
    return false;
  }
  iface = this->reported_iface_;
  kind = this->reported_kind_;
  return true;
}

void USBAudioComponent::report_output_(int iface, OutputKind kind) {
  if (iface == this->reported_iface_ && (iface < 0 || kind == this->reported_kind_)) {
    return;
  }
  this->reported_iface_ = iface;
  this->reported_kind_ = kind;
  this->output_callback_(iface, kind);
}

void USBAudioComponent::add_output_(uint8_t addr, uint8_t iface) {
  if (this->endpoint_(Endpoint::SPEAKER).platform == nullptr) {
    ESP_LOGD(TAG, "Speaker interface connected but not configured");
    return;
  }
  if (this->output_index_(iface) >= 0 || addr != this->device_addr_) {
    // A new plug-in; whatever is still open belongs to the device before it.
    this->begin_close_(Endpoint::SPEAKER);
    this->clear_outputs_();
    this->device_addr_ = addr;
  }
  if (this->output_count_ == MAX_OUTPUTS) {
    ESP_LOGW(TAG, "Speaker interface %u ignored; the first %u of a device are used", iface,
             static_cast<unsigned>(MAX_OUTPUTS));
    return;
  }
  SpeakerOutput &out = this->outputs_[this->output_count_++];
  out = SpeakerOutput{};
  out.output.iface = iface;
  this->say_choice_ = true;
  this->choose_speaker_();
}

void USBAudioComponent::clear_outputs_() {
  this->output_count_ = 0;
  this->outputs_gen_++;
  // A failed open was for an output of that list.
  this->endpoint_(Endpoint::SPEAKER).open_failed = false;
  this->report_output_(-1, OutputKind::AUTOMATIC);
}

int USBAudioComponent::output_index_(uint8_t iface) const {
  for (uint8_t i = 0; i < this->output_count_; i++) {
    if (this->outputs_[i].output.iface == iface) {
      return i;
    }
  }
  return -1;
}

void USBAudioComponent::choose_speaker_() {
  auto &ep = this->endpoint_(Endpoint::SPEAKER);
  // An interface is probed and opened only while no other open or close of the speaker is under way, so a probe never
  // meets the open interface; each finishing chooses again.
  if (this->output_count_ == 0 || this->probe_pending_ || ep.open_pending || ep.closing != nullptr) {
    return;
  }
  for (uint8_t i = 0; i < this->output_count_; i++) {
    const SpeakerOutput &out = this->outputs_[i];
    if (out.probed) {
      continue;
    }
    Op op;
    op.type = Op::Type::PROBE;
    op.endpoint = Endpoint::SPEAKER;
    op.addr = this->device_addr_;
    op.iface_num = out.output.iface;
    op.seq = this->outputs_gen_;
    op.dropped = out.dropped;
    // When the queue is full, the next resume() or change tries again.
    this->probe_pending_ = this->queue_op_(op);
    return;
  }

  std::array<Output, MAX_OUTPUTS> outputs{};
  for (uint8_t i = 0; i < this->output_count_; i++) {
    outputs[i] = this->outputs_[i].output;
  }
  const int chosen = choose_output(outputs.data(), this->output_count_, this->selector_, this->preferred_iface_);
  const bool open = ep.handle.load() != nullptr;
  if (open && (chosen < 0 || outputs[chosen].iface != ep.iface)) {
    // The platform hears LOST and stops; the other output is opened once this one is closed. A selector change comes
    // from outside loop(), which finishes the close.
    ESP_LOGI(TAG, "Speaker: leaving interface %u", ep.iface);
    this->begin_close_(Endpoint::SPEAKER);
    this->enable_loop();
    return;
  }
  if (chosen < 0) {
    // Each output's settings were logged by its probe.
    if (ep.active) {
      this->stream_failed_(Endpoint::SPEAKER);
    }
    this->report_output_(-1, OutputKind::AUTOMATIC);
    return;
  }

  const Output &use = outputs[chosen];
  if (this->say_choice_) {
    this->say_choice_ = false;
    this->warn_choice_(use);
  }
  if (open || ep.open_failed) {
    // A failed open is tried again by the next resume().
    return;
  }

  const SpeakerOutput &out = this->outputs_[chosen];
  const audio::AudioStreamInfo usb(out.bits, out.channels, ep.platform->get_configured_stream_info().get_sample_rate());
  // Nothing is open or closing, and a handle is closed only once the platform is idle, so no write is under way.
  ep.platform->set_usb_format(usb);
  Op op;
  op.type = Op::Type::OPEN;
  op.endpoint = Endpoint::SPEAKER;
  op.addr = this->device_addr_;
  op.iface_num = use.iface;
  op.seq = this->outputs_gen_;
  op.frame_bytes = usb.frames_to_bytes(1);
  // When the queue is full, the next resume() or change tries again.
  ep.open_pending = this->queue_op_(op);
}

void USBAudioComponent::on_probed_(const USBAudioEvent &event) {
  this->probe_pending_ = false;
  const int index = this->output_index_(event.iface_num);
  if (event.seq == this->outputs_gen_ && index >= 0) {
    SpeakerOutput &out = this->outputs_[index];
    // An output that cannot be opened cannot play.
    out.output.alt = event.ok ? this->probe_result_.output.alt : 0;
    out.cannot_play = event.ok ? this->probe_result_.cannot_play : CannotPlay::NONE;
    if (event.ok) {
      out.output.kind = this->probe_result_.output.kind;
      out.bits = this->probe_result_.bits;
      out.channels = this->probe_result_.channels;
      out.offers = this->probe_result_.offers;
    }
    out.probed = true;
  }
  this->choose_speaker_();
}

void USBAudioComponent::drop_setting_() {
  auto &ep = this->endpoint_(Endpoint::SPEAKER);
  const int index = this->output_index_(ep.iface);
  if (index >= 0) {
    SpeakerOutput &out = this->outputs_[index];
    ESP_LOGW(TAG, "Speaker interface %u setting %u did not start; dropping it", ep.iface, out.output.alt);
    // choose_alt() chooses settings 1 to 31 only.
    out.dropped |= 1u << out.output.alt;
    out.probed = false;
    this->say_choice_ = true;
  }
  this->begin_close_(Endpoint::SPEAKER);
}

void USBAudioComponent::log_speaker_output_(bool config) {
  const auto &ep = this->endpoint_(Endpoint::SPEAKER);
  const int index = this->output_index_(ep.iface);
  if (index < 0) {
    return;
  }
  const SpeakerOutput &out = this->outputs_[index];
  const auto say = [config](const char *line) {
    if (config) {
      ESP_LOGCONFIG(TAG, "  %s", line);
    } else {
      ESP_LOGI(TAG, "%s", line);
    }
  };
  char line[256];
  size_t pos = 0;
  append(line, sizeof(line), pos, "Speaker: interface %u (%s), setting %u: %" PRIu32 " Hz, %u-bit, %u channel%s",
         out.output.iface, LOG_STR_ARG(kind_name(out.output.kind)), out.output.alt,
         ep.platform->get_configured_stream_info().get_sample_rate(), out.bits, out.channels,
         out.channels == 1 ? "" : "s");
  say(line);

  const Offers &offers = out.offers;
  if (offers.bits_count > 0 || offers.rate_count > 0) {
    pos = 0;
    append(line, sizeof(line), pos, "This output also offers ");
    for (uint8_t i = 0; i < offers.bits_count; i++) {
      append(line, sizeof(line), pos, "%s%u-bit", i > 0 ? ", " : "", offers.bits[i]);
    }
    if (offers.bits_count > 0 && offers.rate_count > 0) {
      append(line, sizeof(line), pos, " and ");
    }
    for (uint8_t i = 0; i < offers.rate_count; i++) {
      append(line, sizeof(line), pos, "%s%" PRIu32, i > 0 ? ", " : "", offers.rates[i]);
    }
    append(line, sizeof(line), pos, "%s; set bits_per_sample or sample_rate on the usb_audio speaker to use them",
           offers.rate_count > 0 ? " Hz" : "");
    say(line);
  }

  if (this->output_count_ > 1) {
    pos = 0;
    append(line, sizeof(line), pos, "Other outputs:");
    const char *separator = " ";
    for (uint8_t i = 0; i < this->output_count_; i++) {
      const Output &other = this->outputs_[i].output;
      if (static_cast<int>(i) != index) {
        append(line, sizeof(line), pos, "%sinterface %u (%s)", separator, other.iface,
               LOG_STR_ARG(kind_name(other.kind)));
        separator = ", ";
      }
    }
    say(line);
  }
}

void USBAudioComponent::warn_choice_(const Output &use) {
  const bool kind_met = this->selector_ != OutputKind::AUTOMATIC && use.kind == this->selector_;
  if (this->selector_ != OutputKind::AUTOMATIC && !kind_met) {
    ESP_LOGW(TAG, "No usable %s on this device; using interface %u (%s)", LOG_STR_ARG(kind_name(this->selector_)),
             use.iface, LOG_STR_ARG(kind_name(use.kind)));
  }
  if (!kind_met && this->preferred_iface_ >= 0 && use.iface != this->preferred_iface_) {
    ESP_LOGW(TAG, "speaker_interface %d is not a usable output of this device; using interface %u (%s)",
             this->preferred_iface_, use.iface, LOG_STR_ARG(kind_name(use.kind)));
  }
}

void USBAudioComponent::warn_conversion_(const SpeakerOutput &out) {
  const audio::AudioStreamInfo configured =
      this->endpoint_(Endpoint::SPEAKER).platform->get_configured_stream_info();
  if (out.bits < configured.get_bits_per_sample()) {
    ESP_LOGW(TAG, "%u-bit audio is sent as %u-bit", configured.get_bits_per_sample(), out.bits);
  }
  if (out.channels < configured.get_channels()) {
    ESP_LOGW(TAG, "Stereo audio is mixed down to mono");
  }
}

void USBAudioComponent::warn_cannot_play_(uint8_t iface, const SpeakerOutput &out) {
  const audio::AudioStreamInfo info = this->endpoint_(Endpoint::SPEAKER).platform->get_configured_stream_info();
  switch (out.cannot_play) {
    case CannotPlay::RATE_MISSING: {
      char rates[96];
      list_rates(out.offers, rates, sizeof(rates));
      ESP_LOGW(TAG,
               "Speaker interface %u does not offer %" PRIu32 " Hz, only %s Hz; the speaker, resampler and media "
               "pipeline need the same rate",
               iface, info.get_sample_rate(), rates);
      break;
    }
    case CannotPlay::NOTHING_STARTS:
      ESP_LOGW(TAG, "Speaker interface %u has no setting left that starts", iface);
      break;
    case CannotPlay::FORMAT_MISSING:
      ESP_LOGW(TAG,
               "Speaker interface %u does not support requested format (channels=%u bits=%u sample_rate=%" PRIu32
               " Hz)",
               iface, info.get_channels(), info.get_bits_per_sample(), info.get_sample_rate());
      break;
    case CannotPlay::NONE:
      break;
  }
}

void USBAudioComponent::open_stream_(Endpoint endpoint, uint8_t addr, uint8_t iface_num) {
  auto &ep = this->endpoint_(endpoint);
  const LogString *name = endpoint_name(endpoint);
  if (ep.platform == nullptr) {
    ESP_LOGD(TAG, "%s interface connected but not configured", LOG_STR_ARG(name));
    return;
  }
  if (ep.open_pending) {
    // Either a duplicate, or a replacement for a device that went away during the pending open; on_opened_() tells
    // them apart and replays a replacement.
    ep.connect_deferred = true;
    ep.deferred_addr = addr;
    ep.deferred_iface = iface_num;
    return;
  }
  if (ep.handle.load() != nullptr) {
    ESP_LOGW(TAG, "%s interface already open, ignoring duplicate event", LOG_STR_ARG(name));
    return;
  }
  Op op;
  op.type = Op::Type::OPEN;
  op.endpoint = endpoint;
  op.addr = addr;
  op.iface_num = iface_num;
  if (!this->queue_op_(op)) {
    // The event is already off the queue, so post it again for a later loop() instead of losing the device.
    USBAudioEvent event;
    event.type = USBAudioEvent::Type::CONNECTED;
    event.endpoint = endpoint;
    event.addr = addr;
    event.iface_num = iface_num;
    this->post_event_(event);
    return;
  }
  ep.open_pending = true;
}

void USBAudioComponent::on_opened_(const USBAudioEvent &event) {
  auto &ep = this->endpoint_(event.endpoint);
  ep.open_pending = false;
  bool lost_meanwhile = false;
  for (auto &lost : this->lost_while_opening_) {
    if (event.ok && lost == event.handle) {
      lost = nullptr;
      lost_meanwhile = true;
    }
  }
  if (std::none_of(this->endpoints_.begin(), this->endpoints_.end(),
                   [](const EndpointState &other) { return other.open_pending; })) {
    // Only a pending open can still claim an entry; a failed one reports no handle, so its entry would stay behind
    // and could match a later device that reuses the freed handle.
    this->lost_while_opening_.fill(nullptr);
  }
  if (!event.ok) {
    if (ep.connect_deferred) {
      // A newer connect arrived during the failed open; try that one.
      ep.connect_deferred = false;
      this->open_stream_(event.endpoint, ep.deferred_addr, ep.deferred_iface);
      return;
    }
    // Keep where the device is, so the next start() retries the open without a replug.
    ep.open_failed = true;
    ep.failed_addr = event.addr;
    ep.failed_iface = event.iface_num;
    if (ep.active) {
      this->stream_failed_(event.endpoint);
    }
    if (event.endpoint == Endpoint::SPEAKER) {
      this->report_output_(-1, OutputKind::AUTOMATIC);
    }
    return;
  }
  ep.open_failed = false;
  ep.handle = event.handle;
  ep.iface = event.iface_num;
  ESP_LOGI(TAG, "%s interface %u connected (addr=%u)", LOG_STR_ARG(endpoint_name(event.endpoint)), ep.iface,
           event.addr);
  if (lost_meanwhile) {
    // It went away while the worker was opening it; a connect deferred meanwhile is opened once it is closed.
    this->handle_disconnect_(event.handle);
    return;
  }
  // The device that was being opened is still here, so a connect deferred meanwhile was a duplicate.
  ep.connect_deferred = false;
  OutputKind kind = OutputKind::AUTOMATIC;
  if (event.endpoint == Endpoint::SPEAKER) {
    const int index = this->output_index_(ep.iface);
    if (event.seq != this->outputs_gen_ || index < 0) {
      // A new plug-in replaced the list it was opened for.
      this->begin_close_(Endpoint::SPEAKER);
      return;
    }
    this->log_speaker_output_(false);
    const audio::AudioStreamInfo configured = ep.platform->get_configured_stream_info();
    const SpeakerOutput &out = this->outputs_[index];
    if (out.bits > configured.get_bits_per_sample()) {
      ESP_LOGI(TAG, "%u-bit audio is sent as %u-bit", configured.get_bits_per_sample(), out.bits);
    }
    this->warn_conversion_(out);
    // The selector or the list may have changed while it opened.
    this->choose_speaker_();
    if (ep.handle.load() == nullptr) {
      return;
    }
    kind = out.output.kind;
  }
  if (ep.active) {
    this->start_stream_(event.endpoint);
  }
  if (event.endpoint == Endpoint::SPEAKER) {
    this->report_output_(ep.iface, kind);
  }
}

void USBAudioComponent::start_stream_(Endpoint endpoint) {
  auto &ep = this->endpoint_(endpoint);
  Op op;
  op.type = Op::Type::START;
  op.endpoint = endpoint;
  op.handle = ep.handle;
  if (endpoint == Endpoint::SPEAKER) {
    // An open speaker handle's output stays listed: the handle is given up before the list is replaced.
    const int index = this->output_index_(ep.iface);
    if (index < 0) {
      this->stream_failed_(endpoint);
      return;
    }
    op.alt = this->outputs_[index].output.alt;
  }
  if (!this->queue_op_(op)) {
    this->stream_failed_(endpoint);
    return;
  }
  ep.start_pending = true;
}

void USBAudioComponent::on_started_(const USBAudioEvent &event) {
  auto &ep = this->endpoint_(event.endpoint);
  ep.start_pending = false;
  if (event.handle != ep.handle.load()) {
    // The device went away meanwhile; the platform was already told.
    return;
  }
  if (!event.ok) {
    // The speaker tries its other settings and outputs instead.
    ep.start_rejected = event.rejected && event.endpoint != Endpoint::SPEAKER;
    if (ep.active) {
      this->stream_failed_(event.endpoint);
    }
    if (event.rejected && event.endpoint == Endpoint::SPEAKER) {
      this->drop_setting_();
    }
    return;
  }
  ep.stream_started = true;
  if (event.endpoint == Endpoint::SPEAKER) {
    // The speaker's stream was started suspended (see run_op_()), so the current volume and mute reach the device
    // before any audio does. A request that arrived while its stream was starting left a Schiit Modi+ silent for that
    // whole stream.
    this->volume_.pending = true;
    this->mute_.pending = true;
    this->queue_controls_();
  } else {
    const audio::AudioStreamInfo configured = ep.platform->get_configured_stream_info();
    const audio::AudioStreamInfo usb(event.bits, event.channels, configured.get_sample_rate());
    if (event.resolution > configured.get_bits_per_sample()) {
      ESP_LOGW(TAG, "%u-bit microphone audio is narrowed to %u-bit", event.resolution,
               configured.get_bits_per_sample());
    }
    if (usb.get_channels() > configured.get_channels()) {
      ESP_LOGW(TAG, "Stereo microphone audio is mixed down to mono");
    }
    // The microphone reads only once it hears RUNNING, and a new start follows a close, which waits until it is idle.
    ep.platform->set_usb_format(usb);
  }
  if (!ep.active) {
    // The platform stopped while the stream was starting.
    this->suspend(event.endpoint);
    return;
  }
  if (event.endpoint == Endpoint::SPEAKER) {
    // The worker runs this after the controls, and its RESUMED reports the running stream to the platform.
    Op op;
    op.type = Op::Type::RESUME;
    op.endpoint = event.endpoint;
    op.handle = ep.handle;
    op.seq = ep.request_seq;
    if (!this->queue_op_(op)) {
      this->stream_failed_(event.endpoint);
    }
    return;
  }
  ep.platform->on_stream_state(StreamEvent::RUNNING);
}

void USBAudioComponent::on_resumed_(const USBAudioEvent &event) {
  auto &ep = this->endpoint_(event.endpoint);
  if (event.handle != ep.handle.load() || event.seq != ep.request_seq || !ep.active) {
    // The device went away, or a later suspend or resume is queued behind this one and decides the state.
    return;
  }
  if (!event.ok) {
    this->stream_failed_(event.endpoint);
    return;
  }
  ep.platform->on_stream_state(StreamEvent::RUNNING);
}

void USBAudioComponent::stream_failed_(Endpoint endpoint) {
  auto &ep = this->endpoint_(endpoint);
  // The platform goes back to stopped, so a reconnect must not restart the stream; its next start() retries.
  ep.active = false;
  ep.platform->on_stream_state(StreamEvent::FAILED);
}

void USBAudioComponent::set_speaker_volume_level(float volume) {
  this->speaker_volume_ = static_cast<uint8_t>(std::lround(std::clamp(volume, 0.0f, 1.0f) * 100.0f));
  this->volume_.pending = true;
  this->queue_controls_();
}

void USBAudioComponent::set_speaker_mute_state(bool mute_state) {
  this->speaker_muted_ = mute_state;
  this->mute_.pending = true;
  this->queue_controls_();
}

void USBAudioComponent::queue_controls_() {
  if (this->op_queue_ == nullptr) {
    return;
  }
  if (this->controls_queued_.exchange(true)) {
    // The queued op sends the latest values, so lifecycle ops keep their queue slots.
    return;
  }
  Op op;
  op.type = Op::Type::CONTROLS;
  if (xQueueSend(this->op_queue_, &op, 0) != pdTRUE) {
    // The controls stay pending and the next start or change queues them again.
    this->controls_queued_ = false;
  }
}

void USBAudioComponent::handle_disconnect_(uac_host_device_handle_t handle) {
  auto &speaker = this->endpoint_(Endpoint::SPEAKER);
  if (handle != nullptr && (handle == speaker.closing || this->probe_pending_)) {
    // The device went away while its output closed or another was probed; its list goes with it.
    this->clear_outputs_();
    if (handle == speaker.closing) {
      return;
    }
  }
  for (size_t i = 0; i < this->endpoints_.size(); i++) {
    auto &ep = this->endpoints_[i];
    if (handle != nullptr && ep.handle.load() == handle) {
      const auto endpoint = static_cast<Endpoint>(i);
      ESP_LOGI(TAG, "%s interface %u disconnected", LOG_STR_ARG(endpoint_name(endpoint)), ep.iface);
      if (endpoint == Endpoint::SPEAKER) {
        this->clear_outputs_();
      }
      this->begin_close_(endpoint);
      return;
    }
  }
  if (std::any_of(this->endpoints_.begin(), this->endpoints_.end(),
                  [](const EndpointState &ep) { return ep.open_pending; })) {
    // Its open is still running on the worker; close it once it reports back.
    for (auto &lost : this->lost_while_opening_) {
      if (lost == nullptr || lost == handle) {
        lost = handle;
        return;
      }
    }
    // Both endpoints are already waiting on a lost open; the oldest one is the least likely to still report back.
    this->lost_while_opening_[0] = handle;
    return;
  }
  ESP_LOGD(TAG, "Disconnect event for an interface with no active stream");
}

void USBAudioComponent::begin_close_(Endpoint endpoint) {
  auto &ep = this->endpoint_(endpoint);
  // Platform reads and writes see nullptr from here on and return at once.
  const uac_host_device_handle_t handle = ep.handle.exchange(nullptr);
  if (handle == nullptr) {
    return;
  }
  ep.closing = handle;
  ep.close_queued = false;
  // `active` is kept, so the stream restarts when the device returns.
  ep.platform->on_stream_state(StreamEvent::LOST);
}

bool USBAudioComponent::finish_closes_(uint32_t now) {
  bool done = true;
  for (size_t i = 0; i < this->endpoints_.size(); i++) {
    auto &ep = this->endpoints_[i];
    if (ep.closing == nullptr) {
      continue;
    }
    done = false;
    // Closing frees the driver's interface, so wait until no platform task can still be using the handle.
    if (ep.close_queued || !ep.platform->stream_idle()) {
      continue;
    }
    if (ep.close_attempts > 0 && static_cast<int32_t>(now - ep.close_retry_ms) < 0) {
      // A failed close waits a moment before it is retried.
      continue;
    }
    Op op;
    op.type = Op::Type::CLOSE;
    op.endpoint = static_cast<Endpoint>(i);
    op.handle = ep.closing;
    op.stop = ep.stream_started;
    ep.close_queued = this->queue_op_(op);
  }
  return done;
}

void USBAudioComponent::on_closed_(const USBAudioEvent &event, uint32_t now) {
  auto &ep = this->endpoint_(event.endpoint);
  ep.close_queued = false;
  if (!event.ok && ++ep.close_attempts < MAX_CLOSE_ATTEMPTS) {
    // Keep the handle, so finish_closes_() retries the close.
    ep.close_retry_ms = now + CLOSE_RETRY_MS;
    return;
  }
  if (!event.ok) {
    ESP_LOGE(TAG, "Giving up closing the %s interface after %u attempts", LOG_STR_ARG(endpoint_name(event.endpoint)),
             ep.close_attempts);
  }
  ep.close_attempts = 0;
  ep.closing = nullptr;
  ep.stream_started = false;
  ep.start_rejected = false;
  ep.start_pending = false;
  if (ep.connect_deferred) {
    // The device came back while its old handle was closing.
    ep.connect_deferred = false;
    this->open_stream_(event.endpoint, ep.deferred_addr, ep.deferred_iface);
  }
  if (event.endpoint == Endpoint::SPEAKER) {
    // A switch, a dropped setting or a new plug-in waited for this close.
    this->choose_speaker_();
  }
}

bool USBAudioComponent::queue_op_(const Op &op) {
  if (xQueueSend(this->op_queue_, &op, 0) != pdTRUE) {
    ESP_LOGW(TAG, "USB audio work queue full, dropping %s request", LOG_STR_ARG(endpoint_name(op.endpoint)));
    return false;
  }
  return true;
}

void USBAudioComponent::post_event_(const USBAudioEvent &event) {
  if (xQueueSend(this->event_queue_, &event, 0) != pdTRUE) {
    ESP_LOGW(TAG, "USB audio event queue full, dropping event");
  }
  this->enable_loop_soon_any_context();
}

void USBAudioComponent::worker_task(void *param) {
  auto *self = static_cast<USBAudioComponent *>(param);
  Op op;
  while (true) {
    if (xQueueReceive(self->op_queue_, &op, portMAX_DELAY) != pdTRUE) {
      continue;
    }
    self->lock_driver_();
    self->run_op_(op);
    self->unlock_driver_();
  }
}

void USBAudioComponent::lock_driver_() {
  this->driver_busy_ = true;
  // Reads and writes give up within their timeout; wait for those already inside the driver.
  while (this->driver_users_ != 0) {
    vTaskDelay(1);
  }
}

void USBAudioComponent::unlock_driver_() { this->driver_busy_ = false; }

void USBAudioComponent::run_op_(const Op &op) {
  const LogString *name = endpoint_name(op.endpoint);
  USBAudioEvent result;
  result.endpoint = op.endpoint;
  result.handle = op.handle;

  switch (op.type) {
    case Op::Type::OPEN: {
      USBAudioStream *platform = this->endpoint_(op.endpoint).platform;
      uint32_t buffer_size = platform->get_buffer_size();
      uint32_t threshold = std::max<uint32_t>(buffer_size / 4, 1U);
      if (op.endpoint == Endpoint::SPEAKER) {
        // The speaker fills the ring buffer to the whole configured frames that fit its buffer_size, counted in the USB
        // format's bytes. The driver raises TX_DONE after taking a transfer only while the ring buffer holds at most
        // the threshold, and it needs the threshold below the size. The speaker never fills past that, so it hears
        // about every transfer even when a waiting write lands right after one.
        buffer_size = platform->get_configured_stream_info().bytes_to_frames(buffer_size) * op.frame_bytes;
        threshold = buffer_size;
        buffer_size += SPEAKER_RING_SLACK;
      }
      uac_host_device_config_t dev_cfg = {
          .addr = op.addr,
          .iface_num = op.iface_num,
          .buffer_size = buffer_size,
          .buffer_threshold = threshold,
          .callback = &USBAudioComponent::device_event_stub,
          .callback_arg = this,
      };
      uac_host_device_handle_t handle{nullptr};
      esp_err_t err = uac_host_device_open(&dev_cfg, &handle);
      if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to open %s interface: %s", LOG_STR_ARG(name), esp_err_to_name(err));
      }
      result.type = USBAudioEvent::Type::OPENED;
      result.ok = err == ESP_OK;
      result.handle = handle;
      result.addr = op.addr;
      result.iface_num = op.iface_num;
      result.seq = op.seq;
      this->post_event_(result);
      return;
    }
    case Op::Type::START: {
      result.type = USBAudioEvent::Type::STARTED;
      uac_host_stream_config_t stm_cfg{};
      bool ready = true;
      if (op.endpoint == Endpoint::SPEAKER) {
        // The driver takes the named setting's channels and sample size.
        stm_cfg.alt_setting = op.alt;
        stm_cfg.sample_freq = this->endpoint_(op.endpoint).platform->get_configured_stream_info().get_sample_rate();
        // Started suspended: on_started_() sends volume and mute, then resumes it.
        stm_cfg.flags = FLAG_STREAM_SUSPEND_AFTER_START;
      } else {
        ready = this->populate_stream_config_(op.handle, stm_cfg, result);
      }
      if (ready) {
        esp_err_t err = uac_host_device_start(op.handle, &stm_cfg);
        // Already started or active is ESP_OK; ESP_ERR_INVALID_STATE means the interface is not ready.
        result.ok = err == ESP_OK;
        // The host cannot allocate the endpoint's pipe, for example when its max packet size exceeds the USB FIFO, or
        // the driver refuses the named setting.
        result.rejected = err == ESP_ERR_NOT_SUPPORTED || err == ESP_ERR_NOT_FOUND || err == ESP_ERR_INVALID_ARG ||
                          err == ESP_ERR_INVALID_SIZE;
        if (!result.ok) {
          ESP_LOGW(TAG, "Failed to start %s stream: %s", LOG_STR_ARG(name), esp_err_to_name(err));
        }
      }
      this->post_event_(result);
      return;
    }
    case Op::Type::RESUME: {
      esp_err_t err = uac_host_device_resume(op.handle);
      result.type = USBAudioEvent::Type::RESUMED;
      result.seq = op.seq;
      // Already started or active is ESP_OK; ESP_ERR_INVALID_STATE means the interface is not ready.
      result.ok = err == ESP_OK;
      if (!result.ok) {
        ESP_LOGW(TAG, "Failed to resume %s stream: %s", LOG_STR_ARG(name), esp_err_to_name(err));
      }
      this->post_event_(result);
      return;
    }
    case Op::Type::SUSPEND: {
      esp_err_t err = uac_host_device_suspend(op.handle);
      if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "Failed to suspend %s stream: %s", LOG_STR_ARG(name), esp_err_to_name(err));
      }
      return;
    }
    case Op::Type::CLOSE: {
      if (op.stop) {
        esp_err_t err = uac_host_device_stop(op.handle);
        if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
          ESP_LOGW(TAG, "Failed to stop %s stream: %s", LOG_STR_ARG(name), esp_err_to_name(err));
        }
      }
      esp_err_t err = uac_host_device_close(op.handle);
      result.type = USBAudioEvent::Type::CLOSED;
      result.ok = err == ESP_OK;
      if (!result.ok) {
        // The interface may still be held, so the main loop keeps the handle and retries.
        ESP_LOGW(TAG, "uac_host_device_close failed: %s", esp_err_to_name(err));
        this->post_event_(result);
        return;
      }
      if (op.endpoint == Endpoint::SPEAKER) {
        // A reconnected device may support different controls.
        for (ControlState *control : {&this->volume_, &this->mute_}) {
          control->supported = true;
          control->attempts = 0;
        }
      }
      this->post_event_(result);
      return;
    }
    case Op::Type::CONTROLS: {
      // Cleared first, so a change made during the transfer queues another op.
      this->controls_queued_ = false;
      if (this->apply_pending_speaker_controls_()) {
        // Give the device a moment before retrying; the queue keeps any other work in order.
        this->unlock_driver_();
        vTaskDelay(pdMS_TO_TICKS(CONTROL_RETRY_MS));
        this->lock_driver_();
        this->queue_controls_();
      }
      return;
    }
    case Op::Type::PROBE: {
      result.type = USBAudioEvent::Type::PROBED;
      result.iface_num = op.iface_num;
      result.seq = op.seq;
      uac_host_device_config_t dev_cfg = {
          .addr = op.addr,
          .iface_num = op.iface_num,
          .buffer_size = PROBE_RING_BYTES,
          .buffer_threshold = 0,
          .callback = &USBAudioComponent::device_event_stub,
          .callback_arg = this,
      };
      uac_host_device_handle_t handle{nullptr};
      esp_err_t err = uac_host_device_open(&dev_cfg, &handle);
      if (err != ESP_OK) {
        ESP_LOGW(TAG, "Failed to open Speaker interface %u: %s", op.iface_num, esp_err_to_name(err));
        this->post_event_(result);
        return;
      }
      result.ok = this->probe_output_(handle, op.dropped);
      err = uac_host_device_close(handle);
      if (err != ESP_OK) {
        ESP_LOGW(TAG, "uac_host_device_close failed: %s", esp_err_to_name(err));
      }
      this->post_event_(result);
      return;
    }
  }
}

bool USBAudioComponent::populate_stream_config_(uac_host_device_handle_t handle,
                                                uac_host_stream_config_t &stream_config, USBAudioEvent &result) {
  uac_host_dev_info_t dev_info{};
  esp_err_t err = uac_host_get_device_info(handle, &dev_info);
  if (err != ESP_OK) {
    ESP_LOGW(TAG, "Failed to query Microphone interface info: %s", esp_err_to_name(err));
    return false;
  }
  const uint8_t count = this->read_settings_(handle, dev_info.iface_alt_num);
  const uac_host_dev_alt_param_t *alts = this->alts_.data();
  const audio::AudioStreamInfo info = this->endpoint_(Endpoint::MICROPHONE).platform->get_configured_stream_info();
  const uint32_t sample_rate = info.get_sample_rate();
  const uint8_t alt = choose_alt(alts, count, sample_rate, info.get_bits_per_sample(), info.get_channels(), 0);
  if (alt != 0) {
    // The driver takes the named setting's channels and sample size.
    stream_config.alt_setting = alt;
    stream_config.sample_freq = sample_rate;
    result.bits = alts[alt - 1].subframe_size * 8;
    result.resolution = std::min(alts[alt - 1].bit_resolution, result.bits);
    result.channels = alts[alt - 1].channels;
    ESP_LOGI(TAG, "Microphone: interface %u, setting %u: %" PRIu32 " Hz, %u-bit, %u channel%s", dev_info.iface_num,
             alt, sample_rate, result.bits, result.channels, result.channels == 1 ? "" : "s");
    return true;
  }

  result.rejected = true;
  const Offers offers = other_offers(alts, count, sample_rate, info.get_bits_per_sample());
  if (rate_missing(alts, count, sample_rate, offers)) {
    char rates[96];
    list_rates(offers, rates, sizeof(rates));
    ESP_LOGW(TAG, "Microphone interface %u does not offer %" PRIu32 " Hz, only %s Hz", dev_info.iface_num, sample_rate,
             rates);
  } else {
    ESP_LOGW(TAG,
             "Microphone interface %u does not support requested format (channels=%u bits=%u sample_rate=%" PRIu32
             " Hz)",
             dev_info.iface_num, info.get_channels(), info.get_bits_per_sample(), sample_rate);
  }
  this->log_settings_(handle, dev_info.iface_alt_num);
  return false;
}

uint8_t USBAudioComponent::read_settings_(uac_host_device_handle_t handle, uint8_t alt_num) {
  const uint8_t count = std::min(alt_num, MAX_SETTINGS);
  for (uint8_t i = 0; i < count; i++) {
    // A setting that cannot be read has no channels, so it is never chosen.
    if (uac_host_get_device_alt_param(handle, i + 1, &this->alts_[i]) != ESP_OK) {
      this->alts_[i] = {};
    }
  }
  return count;
}

bool USBAudioComponent::probe_output_(uac_host_device_handle_t handle, uint32_t dropped) {
  uac_host_dev_info_t dev_info{};
  esp_err_t err = uac_host_get_device_info(handle, &dev_info);
  if (err != ESP_OK) {
    ESP_LOGW(TAG, "Failed to query Speaker interface info: %s", esp_err_to_name(err));
    return false;
  }
  const uint8_t count = this->read_settings_(handle, dev_info.iface_alt_num);
  const uac_host_dev_alt_param_t *alts = this->alts_.data();
  const audio::AudioStreamInfo info = this->endpoint_(Endpoint::SPEAKER).platform->get_configured_stream_info();
  const uint32_t sample_rate = info.get_sample_rate();
  SpeakerOutput &out = this->probe_result_;
  out.output.kind = kind_of_terminal(dev_info.terminal_type);
  out.output.alt = choose_alt(alts, count, sample_rate, info.get_bits_per_sample(), info.get_channels(), dropped);
  out.bits = out.output.alt != 0 ? alts[out.output.alt - 1].subframe_size * 8 : 0;
  out.channels = out.output.alt != 0 ? alts[out.output.alt - 1].channels : 0;
  out.offers = other_offers(alts, count, sample_rate, info.get_bits_per_sample());
  out.cannot_play = CannotPlay::NONE;
  if (out.output.alt != 0) {
    return true;
  }

  if (rate_missing(alts, count, sample_rate, out.offers)) {
    out.cannot_play = CannotPlay::RATE_MISSING;
  } else if (dropped != 0) {
    out.cannot_play = CannotPlay::NOTHING_STARTS;
  } else {
    out.cannot_play = CannotPlay::FORMAT_MISSING;
  }
  this->warn_cannot_play_(dev_info.iface_num, out);
  this->log_settings_(handle, dev_info.iface_alt_num);
  return true;
}

void USBAudioComponent::log_settings_(uac_host_device_handle_t handle, uint8_t count) {
  // Wider than count, so 255 settings end the loop.
  for (unsigned alt = 1; alt <= count; alt++) {
    uac_host_dev_alt_param_t alt_param{};
    if (uac_host_get_device_alt_param(handle, alt, &alt_param) != ESP_OK) {
      continue;
    }
    if (alt_param.sample_freq_type == 0) {
      ESP_LOGI(TAG, "  alt %u: channels=%u bits=%u subframe=%u bytes sample rate range=%" PRIu32 "-%" PRIu32 " Hz", alt,
               alt_param.channels, alt_param.bit_resolution, alt_param.subframe_size, alt_param.sample_freq_lower,
               alt_param.sample_freq_upper);
      continue;
    }
    ESP_LOGI(TAG, "  alt %u: channels=%u bits=%u subframe=%u bytes sample rates:", alt, alt_param.channels,
             alt_param.bit_resolution, alt_param.subframe_size);
    const uint8_t count = discrete_rate_count(alt_param);
    for (uint8_t i = 0; i < count; i++) {
      // Some devices list a rate more than once.
      if (std::find(alt_param.sample_freq, alt_param.sample_freq + i, alt_param.sample_freq[i]) ==
          alt_param.sample_freq + i) {
        ESP_LOGI(TAG, "    %" PRIu32 " Hz", alt_param.sample_freq[i]);
      }
    }
  }
}

bool USBAudioComponent::apply_pending_speaker_controls_() {
  const uac_host_device_handle_t handle = this->endpoint_(Endpoint::SPEAKER).handle;
  if (handle == nullptr) {
    // Sent once the stream starts.
    return false;
  }
  bool retry = false;
  if (this->volume_.pending.exchange(false) && this->volume_.supported) {
    retry |= this->apply_control_(this->volume_, uac_host_device_set_volume(handle, this->speaker_volume_),
                                  LOG_STR("volume"));
  }
  if (this->mute_.pending.exchange(false) && this->mute_.supported) {
    retry |= this->apply_control_(this->mute_, uac_host_device_set_mute(handle, this->speaker_muted_), LOG_STR("mute"));
  }
  return retry;
}

bool USBAudioComponent::apply_control_(ControlState &control, esp_err_t err, const LogString *name) {
  if (err == ESP_OK) {
    control.attempts = 0;
    return false;
  }
  if (err == ESP_ERR_NOT_SUPPORTED) {
    ESP_LOGW(TAG, "Speaker %s control not supported by device", LOG_STR_ARG(name));
    control.supported = false;
    return false;
  }
  if (err == ESP_ERR_INVALID_STATE) {
    // The stream is not started yet; starting it queues the controls again.
    control.pending = true;
    return false;
  }
  if (++control.attempts >= MAX_CONTROL_ATTEMPTS) {
    ESP_LOGW(TAG, "Failed to set speaker %s: %s", LOG_STR_ARG(name), esp_err_to_name(err));
    control.attempts = 0;
    return false;
  }
  control.pending = true;
  return true;
}

void USBAudioComponent::driver_event_stub(uint8_t addr, uint8_t iface_num, const uac_host_driver_event_t event,
                                          void *user_data) {
  auto *self = static_cast<USBAudioComponent *>(user_data);
  USBAudioEvent evt;
  switch (event) {
    case UAC_HOST_DRIVER_EVENT_TX_CONNECTED:
      evt.endpoint = Endpoint::SPEAKER;
      break;
    case UAC_HOST_DRIVER_EVENT_RX_CONNECTED:
      evt.endpoint = Endpoint::MICROPHONE;
      break;
    default:
      return;
  }
  evt.type = USBAudioEvent::Type::CONNECTED;
  evt.addr = addr;
  evt.iface_num = iface_num;
  self->post_event_(evt);
}

void USBAudioComponent::device_event_stub(uac_host_device_handle_t handle, const uac_host_device_event_t event,
                                          void *user_data) {
  auto *self = static_cast<USBAudioComponent *>(user_data);
  if (event == UAC_HOST_DEVICE_EVENT_TX_DONE) {
    auto &speaker = self->endpoint_(Endpoint::SPEAKER);
    // Only the speaker's own interface; the handle is cleared first when the device goes away.
    if (speaker.platform != nullptr && handle == speaker.handle.load()) {
      uac_host_tx_progress_t progress;
      // Without the driver's totals there is nothing to tell the speaker.
      if (uac_host_device_get_tx_progress(handle, &progress) == ESP_OK) {
        speaker.platform->on_transfer_taken(progress);
      }
    }
  } else if (event == UAC_HOST_DEVICE_EVENT_TRANSFER_ERROR) {
    self->transfer_errors_.fetch_add(1, std::memory_order_relaxed);
    self->enable_loop_soon_any_context();
  } else if (event == UAC_HOST_DRIVER_EVENT_DISCONNECTED) {
    USBAudioEvent evt;
    evt.type = USBAudioEvent::Type::DISCONNECTED;
    evt.handle = handle;
    self->post_event_(evt);
  }
}

}  // namespace esphome::usb_audio

#endif

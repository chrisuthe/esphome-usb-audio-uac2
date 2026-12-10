#pragma once

#include "esphome/core/defines.h"

#ifdef USE_USB_AUDIO

#include <array>
#include <atomic>

#include "esphome/components/audio/audio.h"
#include "esphome/components/usb_audio/format_choice.h"
#include "esphome/core/component.h"
#include "esphome/core/helpers.h"
#include "esphome/core/static_task.h"

extern "C" {
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "usb/uac_host.h"
}

namespace esphome::usb_audio {

/// The words the log uses for an output kind.
const LogString *kind_name(OutputKind kind);

enum class Endpoint : uint8_t {
  SPEAKER,
  MICROPHONE,
};

/// What the hub reports to a platform about its stream.
enum class StreamEvent : uint8_t {
  // The stream runs.
  RUNNING,
  // The device went away; the hub restarts the stream when it returns while the platform still wants it.
  LOST,
  // The stream failed to start; the platform goes back to stopped and its next start() retries.
  FAILED,
};

/// A speaker or microphone platform that streams through the hub. The hub calls it on the main loop only.
class USBAudioStream {
 public:
  explicit USBAudioStream(uint32_t buffer_size) : buffer_size_(buffer_size) {}

  uint32_t get_buffer_size() const { return this->buffer_size_; }
  /// The format from the configuration; the hub opens the setting nearest to it.
  virtual audio::AudioStreamInfo get_configured_stream_info() = 0;
  /// The format of the setting the hub opened; bits are the subframe size times 8. Called on the main loop while the
  /// stream is stopped. A platform never told streams its configured format.
  virtual void set_usb_format(const audio::AudioStreamInfo &usb_info) {}
  virtual void on_stream_state(StreamEvent event) = 0;
  /// No platform task is inside a read or write call on the device; the hub closes a lost device only then.
  virtual bool stream_idle() const = 0;
  /// Speaker only: the driver tried to take its next transfer from the ring buffer, which it does each time a transfer
  /// completes and on each write, and takes it only when the ring buffer holds all of it. `progress` holds the
  /// driver's totals after that attempt. Called on the USB driver's task or inside a write.
  virtual void on_transfer_taken(const uac_host_tx_progress_t &progress) {}

 protected:
  uint32_t buffer_size_;
};

/// Posted to the main loop, by the USB driver task (CONNECTED, DISCONNECTED) or the hub's worker (the results).
struct USBAudioEvent {
  enum class Type : uint8_t {
    CONNECTED,
    // The driver reports disconnects through the device callback, not the driver callback.
    DISCONNECTED,
    OPENED,
    STARTED,
    RESUMED,
    CLOSED,
    // A speaker output was probed; the result is in USBAudioComponent::probe_result_.
    PROBED,
  };

  uac_host_device_handle_t handle{nullptr};
  uint8_t addr{0};
  uint8_t iface_num{0};
  // RESUMED: the request it answers; only the latest request's result is acted on. Speaker OPENED and PROBED: the
  // output list they were asked for, see USBAudioComponent::outputs_gen_.
  uint8_t seq{0};
  Type type{Type::CONNECTED};
  Endpoint endpoint{Endpoint::SPEAKER};
  bool ok{false};
  // STARTED: the start will fail the same way until the device reconnects: the device does not support the configured
  // format, or the host cannot allocate its pipe.
  bool rejected{false};
  // Microphone STARTED: the started setting's subframe size in bits, its bit resolution (at most the subframe size),
  // and its channels.
  uint8_t bits{0};
  uint8_t resolution{0};
  uint8_t channels{0};
};

class USBAudioComponent : public Component {
 public:
  void setup() override;
  void dump_config() override;
  void loop() override;
  // Just after usb_host, which installs the USB host library that uac_host_install needs.
  float get_setup_priority() const override { return setup_priority::BUS - 1.0f; }
  bool teardown() override;

  void register_speaker(USBAudioStream *speaker) { this->endpoint_(Endpoint::SPEAKER).platform = speaker; }
  void register_microphone(USBAudioStream *microphone) { this->endpoint_(Endpoint::MICROPHONE).platform = microphone; }

  // A device's playback interfaces past this many are ignored.
  static constexpr size_t MAX_OUTPUTS = 4;
  /// The speaker plays on this interface when the device has it and it can play, unless the selector's kind is found.
  void set_preferred_speaker_interface(uint8_t iface) { this->preferred_iface_ = iface; }
  /// The selector's kind; main loop only. A change switches the output when another one matches.
  void set_output_preference(OutputKind kind);
  OutputKind get_output_preference() const { return this->selector_; }
  /// Called in the main loop when the output open for playback changes; iface is -1 when none is open.
  void add_on_output_callback(std::function<void(int iface, OutputKind kind)> &&callback);
  /// The output the listeners were last told of, so one that reads it first stays in step; false when that was none.
  bool get_open_output(uint8_t &iface, OutputKind &kind) const;

  /// Start streaming as soon as the device is connected; the platform hears back through on_stream_state().
  void resume(Endpoint endpoint);
  void suspend(Endpoint endpoint);

  /// Safe from any task; the worker sends the values to the device.
  void set_speaker_volume_level(float volume);
  void set_speaker_mute_state(bool mute_state);

  // Safe from any task. While the worker holds the driver for a control transfer, these wait for it within timeout_ms
  // and return ESP_ERR_TIMEOUT if it is still busy, instead of blocking on the driver's interface lock for seconds.
  esp_err_t read_microphone(uint8_t *buffer, size_t size, size_t *bytes_read, uint32_t timeout_ms);
  esp_err_t write_speaker(const uint8_t *data, size_t length, uint32_t timeout_ms);
  /// The driver's playback totals for the open speaker device; false when none is open or the driver refuses. Never
  /// blocks; safe from any task.
  bool get_speaker_progress(uac_host_tx_progress_t &progress);

 protected:
  static constexpr size_t EVENT_QUEUE_LENGTH = 16;
  static constexpr size_t OP_QUEUE_LENGTH = 8;
  // Extra driver ring buffer space above the speaker's buffer_size, see Op::Type::OPEN.
  static constexpr uint32_t SPEAKER_RING_SLACK = 4;
  // The settings of an interface that choose_alt() looks at.
  static constexpr uint8_t MAX_SETTINGS = 31;

  /// Why a probed output has no setting that can play; NONE when it has one or its probe failed.
  enum class CannotPlay : uint8_t { NONE, RATE_MISSING, NOTHING_STARTS, FORMAT_MISSING };

  /// A playback interface of the connected device, as its last probe found it.
  struct SpeakerOutput {
    // The chosen setting is 0 when none can play.
    Output output{};
    // The chosen setting's subframe size in bits, and its channels.
    uint8_t bits{0};
    uint8_t channels{0};
    bool probed{false};
    CannotPlay cannot_play{CannotPlay::NONE};
    Offers offers{};
    // Bit n: setting n failed to start for good on this connection.
    uint32_t dropped{0};
  };

  struct EndpointState {
    // Read by the platform tasks and the worker; cleared first when the device goes away.
    std::atomic<uac_host_device_handle_t> handle{nullptr};
    // A lost device, closed by the worker once the platform reports stream_idle().
    uac_host_device_handle_t closing{nullptr};
    USBAudioStream *platform{nullptr};
    uint8_t iface{0};
    bool stream_started{false};
    // The platform asked for the stream and has not stopped it.
    bool active{false};
    // Starting the connected device failed for good (see USBAudioEvent::rejected); cleared when it is closed.
    bool start_rejected{false};
    // An open or start is queued on the worker; its result event clears it.
    bool open_pending{false};
    bool start_pending{false};
    bool close_queued{false};
    // Counts resume() and suspend() calls, so a RESUMED that a later suspend overtook is ignored.
    uint8_t request_seq{0};
    // A connect that arrived while the old handle was still opening or closing; opened once that finishes.
    bool connect_deferred{false};
    uint8_t deferred_addr{0};
    uint8_t deferred_iface{0};
    // The last open failed; the next resume() retries it at this address and interface.
    bool open_failed{false};
    uint8_t failed_addr{0};
    uint8_t failed_iface{0};
    // A failed close keeps `closing` and is retried after this time, a limited number of times.
    uint8_t close_attempts{0};
    uint32_t close_retry_ms{0};
  };

  struct ControlState {
    std::atomic<bool> pending{false};
    // Only touched by the worker, and reset while the speaker is closed.
    bool supported{true};
    uint8_t attempts{0};
  };

  /// A blocking driver call, run on the worker.
  struct Op {
    enum class Type : uint8_t {
      OPEN,
      START,
      RESUME,
      SUSPEND,
      CLOSE,
      CONTROLS,
      // Open a speaker output, read its kind and settings, close it.
      PROBE,
    };

    uac_host_device_handle_t handle{nullptr};
    uint8_t addr{0};
    uint8_t iface_num{0};
    // RESUME: copied to the result, see EndpointState::request_seq. Speaker OPEN and PROBE: outputs_gen_.
    uint8_t seq{0};
    Type type{Type::OPEN};
    Endpoint endpoint{Endpoint::SPEAKER};
    // CLOSE: stop the stream before closing.
    bool stop{false};
    // Speaker START: the output's setting.
    uint8_t alt{0};
    // Speaker OPEN: bytes in one frame of the USB format.
    uint8_t frame_bytes{0};
    // PROBE: the output's dropped settings.
    uint32_t dropped{0};
  };

  EndpointState &endpoint_(Endpoint endpoint) { return this->endpoints_[static_cast<size_t>(endpoint)]; }
  const EndpointState &endpoint_(Endpoint endpoint) const { return this->endpoints_[static_cast<size_t>(endpoint)]; }
  void process_events_(uint32_t now);
  void process_event_(const USBAudioEvent &event, uint32_t now);
  void open_stream_(Endpoint endpoint, uint8_t addr, uint8_t iface_num);
  void on_opened_(const USBAudioEvent &event);
  void on_started_(const USBAudioEvent &event);
  void on_resumed_(const USBAudioEvent &event);
  void on_closed_(const USBAudioEvent &event, uint32_t now);
  void start_stream_(Endpoint endpoint);
  void stream_failed_(Endpoint endpoint);
  void handle_disconnect_(uac_host_device_handle_t handle);
  void begin_close_(Endpoint endpoint);
  bool finish_closes_(uint32_t now);
  bool queue_op_(const Op &op);
  void queue_controls_();
  void post_event_(const USBAudioEvent &event);
  /// A playback announcement; a listed interface or another address means a new plug-in.
  void add_output_(uint8_t addr, uint8_t iface);
  void clear_outputs_();
  /// The listed output with this interface, or -1.
  int output_index_(uint8_t iface) const;
  /// Probe what is not known yet, then open the output choose_output() picks, closing another one first.
  void choose_speaker_();
  void on_probed_(const USBAudioEvent &event);
  /// The open output's setting failed to start for good: drop it, close the output and probe it again.
  void drop_setting_();
  /// The open output, its setting and what else the device offers; at INFO, or in the config dump.
  void log_speaker_output_(bool config);
  // The WARNINGs that say what is lost or why nothing plays; when it happens, and again in the config dump.
  /// The selector's kind or speaker_interface is not usable, and `use` is played on instead.
  void warn_choice_(const Output &use);
  /// The open output's setting is narrower, or has fewer channels, than the configured format.
  void warn_conversion_(const SpeakerOutput &out);
  /// Why this output cannot play.
  void warn_cannot_play_(uint8_t iface, const SpeakerOutput &out);
  /// Tell the listeners the output open for playback, iface -1 for none, unless it is what they heard last. Called last,
  /// as a listener may change the selector.
  void report_output_(int iface, OutputKind kind);

  // Worker side: the only place that makes blocking driver calls after setup().
  static void worker_task(void *param);
  void run_op_(const Op &op);
  /// Keep platform reads and writes out of the driver while the worker uses it.
  void lock_driver_();
  /// Platform side: wait, within timeout_ms, until the worker is not using the driver, and count the caller as a
  /// driver user; timeout_ms is reduced by the wait. Returns false when the worker still holds it.
  bool enter_driver_(uint32_t &timeout_ms);
  void unlock_driver_();
  /// Name the microphone's setting nearest to its configured format in stream_config, and its format in result. False
  /// when the interface cannot be read, or, with result.rejected, when no setting qualifies.
  bool populate_stream_config_(uac_host_device_handle_t handle, uac_host_stream_config_t &stream_config,
                               USBAudioEvent &result);
  /// Read up to MAX_SETTINGS of an open interface's settings into alts_; returns how many.
  uint8_t read_settings_(uac_host_device_handle_t handle, uint8_t alt_num);
  /// Fill probe_result_ for an open speaker interface; false when its info cannot be read.
  bool probe_output_(uac_host_device_handle_t handle, uint32_t dropped);
  /// Log each alternate setting of an interface at INFO.
  void log_settings_(uac_host_device_handle_t handle, uint8_t count);
  /// Send pending volume and mute; returns true when one should be retried later.
  bool apply_pending_speaker_controls_();
  bool apply_control_(ControlState &control, esp_err_t err, const LogString *name);

  static void driver_event_stub(uint8_t addr, uint8_t iface_num, uac_host_driver_event_t event, void *user_data);
  static void device_event_stub(uac_host_device_handle_t handle, uac_host_device_event_t event, void *user_data);

  StaticTask worker_;
  // Filled from the USB driver task and the worker, drained on the main loop.
  QueueHandle_t event_queue_{nullptr};
  // Filled on the main loop (and by volume/mute changes from any task), drained by the worker.
  QueueHandle_t op_queue_{nullptr};
  std::array<EndpointState, 2> endpoints_{};
  // Disconnects for devices whose open is still running on the worker, one per endpoint since a speakerphone opens
  // two interfaces; each is closed once its OPENED arrives.
  std::array<uac_host_device_handle_t, 2> lost_while_opening_{};
  // Counted on the USB driver task, logged from loop().
  std::atomic<uint32_t> transfer_errors_{0};
  StaticQueue_t event_queue_struct_{};
  StaticQueue_t op_queue_struct_{};
  std::array<uint8_t, EVENT_QUEUE_LENGTH * sizeof(USBAudioEvent)> event_queue_storage_{};
  std::array<uint8_t, OP_QUEUE_LENGTH * sizeof(Op)> op_queue_storage_{};
  ControlState volume_{};
  ControlState mute_{};
  std::atomic<uint8_t> speaker_volume_{100};
  std::atomic<bool> speaker_muted_{false};
  // A CONTROLS op is queued; the pending flags carry the latest values, so one is enough.
  std::atomic<bool> controls_queued_{false};
  // Set while the worker runs a driver call; platform reads and writes counted in driver_users_ back off.
  std::atomic<bool> driver_busy_{false};
  std::atomic<uint8_t> driver_users_{0};
  bool uac_installed_{false};
  // The connected device's playback interfaces, main loop only.
  std::array<SpeakerOutput, MAX_OUTPUTS> outputs_{};
  uint8_t output_count_{0};
  uint8_t device_addr_{0};
  // Counts new lists, so a probe or open asked for an earlier one is told apart.
  uint8_t outputs_gen_{0};
  bool probe_pending_{false};
  // The list or the selector changed since the choice was last logged.
  bool say_choice_{false};
  int16_t preferred_iface_{-1};
  OutputKind selector_{OutputKind::AUTOMATIC};
  CallbackManager<void(int, OutputKind)> output_callback_;
  // The output the listeners heard last, -1 for none; get_open_output() gives it, so a listener that reads it first
  // stays in step with the calls.
  int16_t reported_iface_{-1};
  OutputKind reported_kind_{OutputKind::AUTOMATIC};
  // Written by the worker during a probe, read on the main loop when its PROBED arrives; one probe runs at a time.
  SpeakerOutput probe_result_{};
  // The worker's copy of an interface's settings, for a probe or a microphone start.
  std::array<uac_host_dev_alt_param_t, MAX_SETTINGS> alts_{};
};

}  // namespace esphome::usb_audio

#endif

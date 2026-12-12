# USB Audio Class 2.0 for ESPHome

ESPHome's `usb_audio` works with USB Audio Class 1.0 devices only, because the Espressif driver it builds on
(`espressif/usb_host_uac`) refuses anything else. The two external components here make it play to and record from
UAC 2.0 devices on an ESP32 with a USB host port, including DACs that run on their own clock and steer the host
through a feedback endpoint.

This is experimental. It has run on one board with five USB audio devices, and it is published so that others can
try their own boards and devices: [Reporting what you find](#reporting-what-you-find) says what helps.

The aim is for this repository to become unnecessary: its parts are being offered to Espressif and to ESPHome
(see [Upstream](#upstream)). Until they are released there, this is a way to use them.

## Status

| | Run on hardware |
| --- | --- |
| Chip | ESP32-S31 (ESP32-S31-Function-CoreBoard-1), High-Speed USB host port |
| Software | Earlier runs: ESPHome 2026.11.0b4, ESP-IDF 6.1.0, `espressif/usb` 1.4.1. Runs with no format lines (below): ESPHome 2026.11.2, ESP-IDF 6.1.0, `espressif/usb` version not recorded |
| Devices | Schiit Modi+ (30BE:100C, asynchronous with a feedback endpoint), CUBILUX CA7 (0BDA:4F25), StarTech ICUSBAUDIO7D (0D8C:0102, UAC 1.0, Full-Speed), a UGREEN USB-C audio adapter cable (UAC 1.0, Full-Speed), an iFi headphone DAC and amplifier (UAC 2.0, High-Speed, with a feedback endpoint) |
| Playback | CA7: 44.1, 48 and 96 kHz at 16 bits, 48 and 96 kHz at 24 bits (see [Formats tested](#formats-tested)). Modi+: 48 kHz, 16-bit. All five: 48 kHz, 16-bit with no format lines, sent to the iFi in 32-bit slots |
| Recording | 48 kHz, 16-bit, stereo, from the CA7's line input |

- **Playback** has had the most use, nearly all of it at 48 kHz, 16-bit: the longest run was 3 hours 39 minutes of
  music with no packet lost. The other formats had runs of about two minutes each. Playback has one known fault
  that stops it (see [Known issues](#known-issues)).
- **Recording** has had little: the CA7's line input, sent to a server through Sendspin's source role and heard on
  another player, for 45 minutes, 32 of them while the CA7 was also playing. Sendspin's source dropped three chunks
  of audio in that time, about one every 18 minutes. Nothing counts lost recording packets yet.
- **With no format lines** on the speaker (its defaults: 48 kHz, 16-bit, stereo), each device was plugged in while
  the board ran as a Sendspin player and listened to for about a minute, with no skipped or failed packet in the
  log: the CA7 on its headphone output, setting 1; the StarTech on setting 2; the Modi+ on setting 1, with its
  feedback endpoint; the UGREEN cable; and the iFi, whose settings all have 32-bit slots, so the 16-bit audio was
  sent in 32-bit slots. The runs in the bullets above and under [Formats tested](#formats-tested) were made earlier,
  with the format set in the configuration.
- **The output selector** was built into the firmware and started, and it showed as an entity with the iFi, a DAC
  with one output, attached; the iFi went on playing. On the board's web server, with a DAC with one output
  attached, the text sensor showed `interface 1 (speakers)` and the select showed `Automatic`. On the CA7 the select
  was changed twice while music played, between Speakers and Automatic. Each time the log shows the output closed
  and the other opened and resumed within about a second, with no skipped or failed packet after. At the first
  switch, to the headphone output, the sound was heard to move after a short gap, and the text sensor then showed
  `interface 4 (headphones)`; at the second, back to interface 3, nothing was recorded by ear, and the text sensor
  was not read before the board was restarted 11 seconds later. After a restart with Speakers chosen, the select
  showed `Speakers`, the text sensor `interface 3 (speakers)`, and it was heard playing on that output. When the CA7
  was unplugged, the text sensor showed `none`. No other device with several outputs has been run with the
  selector, and Line out and Digital out have not been chosen on a device that has them.
- **Reported by another user, not run here:** an ESP32-S3 (Full-Speed port) and an ESP32-S31, with ESPHome
  2026.11.3, ESP-IDF 6.1.0 and both components from `main`. The driver ran as UAC 2.0 on the S31 (the rate set on
  the clock) and as UAC 1.0 on the S3 (the rate set on the endpoint), and volume and mute worked on both. On the S3
  the 24- and 32-bit settings did not start; the log line quoted was `EP MPS (582) exceeds supported limit (448)`.
  The hub went on to the 16-bit setting, which played. With `CONFIG_USB_HOST_HW_BUFFER_BIAS_PERIODIC_OUT` set, the
  24-bit setting started (see [The USB FIFO on Full-Speed chips](#the-usb-fifo-on-full-speed-chips)). The log also
  had about ten `skipped packets 0 to 0 of a transfer of 3` a minute (see [Known issues](#known-issues)). The
  device and the length of the runs were not given.
- **Not run on hardware:** the ESP32-P4, Full-Speed ports (ESP32-S2, ESP32-S3; for the S3 there is only the report
  above), UAC 2.0 on a Full-Speed port, ESP-IDF 5.x, devices behind a hub, and the formats listed as untested under
  [Formats tested](#formats-tested). [minimal.yaml](examples/minimal.yaml) compiles for the ESP32-P4 and the
  ESP32-S3 with ESP-IDF 5.5.6; with that report for the S3, this is all that is known about them. A device that
  refuses a rate change has only run in the offline tests. So have recording
  through a device that needs conversion (the microphone's nearest setting and its conversion), a device that plays
  mono only, and the ASUS/Realtek card whose descriptor is in the tests. Recording has not been run on hardware since
  the microphone began to take the nearest setting, start it by naming it and convert from it; the recording runs
  above were made before that. The offline tests start a recording by naming its setting, through the driver copy,
  from the CA7's and a webcam's descriptors. Whether samples narrower than their slot (24 bits in 4 bytes) have
  played on hardware is not known: they have run in the offline tests, and none of the devices whose descriptors are
  in the tests has them, but how many bits of its 32-bit slots the iFi uses was not recorded and its descriptor was
  not captured. Feedback has been read on hardware from two devices, the Modi+ and the iFi (`feedback 47999 to 48000
  Hz in 1024 reads, 1 ignored` in the iFi's minute). Which unit the iFi sends it in was not recorded, so whether
  feedback in any unit but the Modi+'s has run on hardware is not known.

Started by its format, a UAC 1.0 device gets the same requests and packets from the driver copy as from the original
driver; the offline tests compare the two on a UAC 1.0 speaker, a Beosound A1's descriptor and a webcam microphone.
In the copy its playback transfers are sized for the stream, and settings the copy cannot stream are skipped (see
[What the components change](#what-the-components-change)). The components start each stream by naming its
setting, which the original cannot do, and their choice can differ from the original's format match: of the
StarTech's two stereo 16-bit settings with 48 kHz, they take setting 2, the original setting 5.

## Use

Start from a configuration that already works on your board, with ESPHome 2026.11 or later, and add:

```yaml
external_components:
  - source: github://chrisuthe/esphome-usb-audio-uac2
    components: [uac2, usb_audio]

esp32:
  framework:
    type: esp-idf
    # ESPHome hides the USB driver's own lines unless this is INFO: which interface it starts, the rate it sets on
    # the device's clock, and its warnings about skipped packets
    log_level: INFO

usb_audio:

uac2:
  # Only for a device with several outputs: the playback interface to prefer, when the select below is Automatic
  # speaker_interface: 4

speaker:
  - platform: usb_audio

# Only to record from the device
microphone:
  - platform: usb_audio
    sample_rate: 48000
    bits_per_sample: 16bit
    num_channels: 2

select:
  # Which output of a device with several to play on; the choice is kept over restarts
  - platform: usb_audio
    name: "Preferred USB output"

text_sensor:
  # The output of the connected device that is in use
  - platform: usb_audio
    name: "USB output in use"
```

The format lines are optional; the `speaker` defaults to 48000 Hz, 16-bit, 2 channels. Without them the `microphone`
asks for 16000 Hz, 16-bit, mono, and few devices offer 16000 Hz, so the block above keeps the microphone's
`sample_rate` line. Sample size and channel count are a wish: the hub takes the device's nearest alternate setting (the
same channel count first, then the same sample size, then the next wider, then the next narrower), and the `speaker`
and the `microphone` convert to and from it. An 8-bit wish is the exception: only an 8-bit setting with the same
channel count meets it. A conversion that loses something logs a warning (wider samples to narrower, stereo mixed down
to mono); narrower samples are widened without one. The rate is a requirement, as nothing converts it: a device
without the configured rate stays silent, and the log names the rates it offers (`Speaker interface <N> does not offer
<rate> Hz, only <rates> Hz; the speaker, resampler and media pipeline need the same rate`). Put a `resampler` speaker
in front of the `speaker` for sources at other rates.

When a device is plugged in, and in the configuration dump, the log shows the output in use and its setting, what
else that output offers, and the device's other outputs:

```
Speaker: interface 4 (headphones), setting 1: 48000 Hz, 16-bit, 2 channels
This output also offers 24-bit and 44100, 96000 Hz; set bits_per_sample or sample_rate on the usb_audio speaker to use them
Other outputs: interface 3 (speakers)
```

A connected device that cannot play has its reason in the configuration dump too, in the words of the warning logged
when its settings were read: the missing rate and the rates it offers, no setting left that starts, or no setting for
the requested format; an output whose interface could not be read is said to be so. With none of its interfaces
open the hub is not told when such a device is unplugged, so the dump reads
`Device connected: UNKNOWN` and can go on showing the reason after the device is unplugged; a restart clears it.
While they apply to the output in use, the dump also repeats the warnings for a kind on the select or a
`speaker_interface` the device cannot use, for narrower samples and for stereo mixed down to mono. A device plugged in
at boot logs them before the network log is up.

The `usb_audio` here replaces the one in your ESPHome. It is a copy of ESPHome 2026.11.0b4's, so it lacks whatever
later ESPHome versions change in theirs.

[examples](examples) has three configurations:

- [minimal.yaml](examples/minimal.yaml): the block above as a whole file, for any chip. It has no network and
  nothing that plays, so it is a starting point and a build check.
- [esp32-s31-function-coreboard.yaml](examples/esp32-s31-function-coreboard.yaml): the configuration playback was
  tested with, a Sendspin player.
- [esp32-s31-function-coreboard-line-in.yaml](examples/esp32-s31-function-coreboard-line-in.yaml): the same with the
  device's input offered to the server as a Sendspin source.

`uac2` has one option:

- **speaker_interface** (optional, 0 to 255): the AudioStreaming interface number to prefer for playback. `usb_audio`
  plays on the select's kind of output if the device has a usable one, else on this interface if it is usable, else
  on the headphone output, else on the first usable playback interface the device announces. A kind or interface the
  device lacks logs a warning, and the next rule applies. The CUBILUX CA7 has two outputs, and its headphone jack,
  interface 4, is chosen without the option. The log lists a device's outputs when it connects.

  Earlier versions played a device with several playback interfaces on the first one it announced, unless
  `speaker_interface` named another; now the headphone output comes first. On the CA7 without the option that moves
  the sound from the rear output (interface 3) to the headphone jack (interface 4). To keep the rear output, set
  `speaker_interface: 3`, or choose Speakers on the select.

There is no such option for recording yet: `usb_audio` opens the first recording interface a device announces.

The `select` prefers a kind of output: Automatic, Headphones, Speakers, Line out or Digital out. Its choice is kept
over restarts, and a change while playing closes the output and opens the other, with a short gap. It is only worth
adding for a device with several outputs: on a device with one output every choice plays on that output.

The `text_sensor` is read-only and diagnostic. Its state is the output in use, `interface <N> (<kind>)`, for example
`interface 4 (headphones)`, or `none` when no output is open. During a switch it keeps the old output until the new
one is open.

## Which devices

Not every UAC 2.0 device. The driver follows the specification and has no per-device workarounds, so a device that
needs one (Linux carries a long list of them) may not work. Apart from the devices above, a device should play when
all of this holds:

- It offers mono or stereo PCM at a rate from 8 to 96 kHz, and the `speaker` is configured with one of its rates. A
  device that only offers more channels, DSD or faster rates has nothing the speaker can select.
- It is adaptive or synchronous, or it is asynchronous with a feedback endpoint of its own. A device that expects the
  host to take the rate from its recording stream (implicit feedback) is sent the nominal rate and will drift.
- Its clock source is fixed, or it is the first input of its clock selector. The driver does not ask the device which
  input is selected and does not switch it.

The same limits on format and clock apply to recording.

## Formats tested

ESPHome sets the outer limits, and in 2026.11.0b4 they are narrower than the `usb_audio` options suggest:

- The `usb_audio` speaker takes 8 to 96 kHz, 8 to 32 bits, mono or stereo.
- The `resampler` speaker stops at 48 kHz.
- A `speaker_source` media player only accepts a speaker that takes 16-bit audio. ESPHome's own `usb_audio` speaker
  takes nothing but its configured sample size, so there a 24- or 32-bit USB speaker needs a `resampler` speaker in
  front of it, and with that 48 kHz is the end.
- Sendspin's media source takes 16 to 96 kHz and 16 or 24 bits.

The speaker here takes samples from 16 bits up to its configured size and widens the narrower ones itself, so it
needs no `resampler` speaker for that. With it a Sendspin stream can reach the DAC at up to 96 kHz and 24 bits.

These were played on the CUBILUX CA7's headphone jack, as a Sendspin player on the ESP32-S31 with a Music Assistant
server. Each run was listened to and checked in the log, for 80 to 140 seconds unless the table says otherwise.
No run had a skipped packet, a failed packet or a stall.

| On USB | Stream from the server | Resampler speaker | Result |
| --- | --- | --- | --- |
| 48 kHz, 16-bit | 48 kHz, 16-bit | passes it through | clean; longest run 3 h 39 min |
| 48 kHz, 24-bit | 48 kHz, 16-bit | widens to 24 bits | clean |
| 48 kHz, 24-bit | 48 kHz, 24-bit | passes it through | clean |
| 96 kHz, 16-bit | 96 kHz, 16-bit | none | clean |
| 96 kHz, 24-bit | 96 kHz, 24-bit | none | clean, with `buffer_size: 19200` |
| 44.1 kHz, 16-bit | 44.1 kHz, 16-bit | none | clean |
| 44.1 kHz, 16-bit | 48 kHz, 16-bit | converts the rate | plays, but Sendspin lost sync once in 100 s |
| 44.1 kHz, 24-bit | 48 kHz, 16-bit | converts the rate and widens | plays, but Sendspin lost sync 4 times in 90 s |

What follows from it:

- **For 44.1 kHz, let the server deliver 44.1 kHz.** Converting 48 to 44.1 kHz on the board loses sync
  (see [Known issues](#known-issues)).
- **Check the log when a format stays silent.** The CA7 does not offer 88.2 kHz, and the log said so:
  `Speaker interface 4 does not support requested format`, followed by the formats it does offer (44.1, 48, 96,
  176.4, 192, 352.8 and 384 kHz at 16 bits). A missing rate now has a line of its own (see [Use](#use)). A UAC 2.0
  device's rates are not in its configuration descriptor; it answers a request for them, so only a real connection
  shows the list.
- **A refused format has an after-effect.** With no speaker to play to, Sendspin's player overran its buffer and
  closed its connection several times, and the server then took two minutes to reconnect to the next, working
  firmware.

Untested: 32 bits other than the iFi's minute in 32-bit slots under [Status](#status), where how many of the bits
the iFi uses is not known (the CA7 has no 32-bit setting; the Modi+ does and comes next), every format on the Modi+
other than 48 kHz, 16-bit, and mono, 8 bits and rates below 44.1 kHz, which neither the CA7 nor the Modi+ offers. The
speaker's own widening (a 16-bit stream into a 24- or 32-bit USB stream) has run on hardware only in that minute,
16 bits into 32-bit slots: in the 24-bit runs above the samples reached the speaker already 24 bits wide.

For a real 24-bit stream, the player has to ask the server for 24 bits. At 48 kHz with the `resampler` speaker
kept, these are the parts of [the example](examples/esp32-s31-function-coreboard.yaml) that change:

```yaml
speaker:
  - platform: usb_audio
    id: usb_speaker
    sample_rate: 48000
    bits_per_sample: 24bit
    num_channels: 2

  - platform: resampler
    id: media_resampling_speaker
    output_speaker: usb_speaker
    sample_rate: 48000
    bits_per_sample: 24

media_source:
  - platform: sendspin
    id: sendspin_source
    bits_per_sample: 24
```

For 96 kHz (or 44.1 kHz), the server has to deliver that rate and the `resampler` speaker is left out. This is
the 96 kHz, 24-bit configuration; for 16 bits drop the two `bits_per_sample` lines and `buffer_size`:

```yaml
speaker:
  - platform: usb_audio
    id: usb_speaker
    sample_rate: 96000
    bits_per_sample: 24bit
    num_channels: 2
    # 33 ms at this format; the default 6400 bytes would hold 11 ms
    buffer_size: 19200

media_source:
  - platform: sendspin
    id: sendspin_source
    sample_rate: 96000
    bits_per_sample: 24

media_player:
  - platform: speaker_source
    id: usb_media_player
    name: "Player"
    media_pipeline:
      speaker: usb_speaker
      format: FLAC
      num_channels: 2
      sample_rate: 96000
      sources:
        - sendspin_source
```

## Reporting what you find

Reports from other boards and devices are the point of publishing this, whether it worked or not. Please open an
issue on this repository with:

- the chip or board, and the ESPHome version;
- the USB device: its name and its vendor and product ID;
- the log from the moment the device connects until a few seconds into playing or recording, with `log_level: INFO`
  as in the block above;
- what you heard: clean audio, clicks, silence, and after how long if it changed.

A device's configuration descriptor is enough to add it to the offline tests, also when it does not work.
[dump_desc.py](components/uac2/test/dump_desc.py) writes it to a file on a computer the device is plugged into
(it needs Python with `pyusb` and `libusb-package`, and has been used on Windows). Attach the file to the issue.

## What the components change

**`uac2`** replaces the USB driver that `usb_audio` builds with the copy in
[components/uac2/usb_host_uac](components/uac2/usb_host_uac). That copy is `espressif/usb_host_uac` 1.5.1 with
these changes:

- UAC 2.0 descriptors: the AudioControl header, clock sources behind selectors and multipliers, AudioStreaming
  formats, Feature Units.
- The sample rate is set on the clock source: the driver reads the rates it offers, changes the rate only when it
  differs, and waits until the device calls the clock valid. A change the device refuses is asked for up to three
  times. If the clock then still runs at another rate, the stream does not start, because it would play at the wrong
  speed.
- Volume and mute through the UAC 2.0 requests.
- Packet pacing from the bus speed and the endpoint's `bInterval`. The original assumes 1000 packets a second; a
  High-Speed endpoint takes up to 8000.
- A feedback endpoint for asynchronous devices. The driver sends as many frames per packet as the device asks for,
  kept in 16.16 fixed point. Devices do not agree on the unit they report in (10.14 or 16.16, per frame or per
  microframe), so the driver takes it from the first value of a stream: the one that puts the value nearest the
  nominal rate.
- `uac_host_device_get_tx_progress()`: what playback has really taken from the buffer, and what the next transfer
  needs.
- The caller can name the alternate setting to stream (`alt_setting` in `uac_host_stream_config_t`), and the driver
  reports the type of the terminal an interface is wired to (`terminal_type` in `uac_host_dev_info_t`), such as
  headphones or speakers. The original only matches a setting by channels, bit resolution and rate.
- A setting that cannot be streamed is kept with no channels, so it is never streamed: one without a data endpoint
  in its interface's direction, in UAC 1.0 one with an encoded format, a format type other than I or a descriptor
  too short for its fields, and in UAC 2.0 one that is not Type I PCM or whose general descriptor is too short. A
  UAC 2.0 setting whose format type descriptor is too short or not Type I keeps its channels and gets a subframe size
  of 0 instead, which the driver refuses to start and the hub does not choose. The UAC 1.0 and endpoint cases log a
  warning; the UAC 2.0 ones do not. A broken AudioControl header, or an interface
  without setting 0, is rejected; units, terminals and class-specific descriptors that do not fit their descriptor
  or block are not read. The offline tests replay descriptors broken on purpose under AddressSanitizer, and none of
  them stops the driver copy or makes it read outside the configuration descriptor.
- Playback transfers are sized for the stream, not for the endpoint's largest packet. A DAC whose endpoint allows
  large packets (the Modi+: 512 bytes for packets of about 24 bytes) took about 74 KB of internal memory for six
  transfers and could fail to start; now it takes under 5 KB. Recording transfers keep the endpoint's packet size.
- Once a second the driver logs a warning if playback packets were skipped or failed, if a transfer had to wait for
  data, if the device's feedback moved far from the nominal rate, or if none of its feedback could be used.
- It sets `CONFIG_USB_HOST_CONTROL_TRANSFER_MAX_SIZE` to 4096 (UAC 2.0 configuration descriptors are long) and keeps
  eight sample rates for each alternate setting.
- On the chips with a High-Speed port (ESP32-P4, ESP32-S31) it selects the USB FIFO split that favours playback
  (`CONFIG_USB_HOST_HW_BUFFER_BIAS_PERIODIC_OUT`). A UAC 2.0 playback endpoint is sized for the device's fastest
  sample rate and can exceed the 512 bytes the default split gives it. A split set in the configuration's own
  `sdkconfig_options` is left alone. On Full-Speed chips ESPHome's `usb_host` sizes the FIFO from the configured
  formats, and `uac2` leaves that alone (see
  [The USB FIFO on Full-Speed chips](#the-usb-fifo-on-full-speed-chips)).

Recording goes through the original driver's receive path. What is new for it is the descriptor parsing, the named
setting and the sample rate request above.

**`usb_audio`** is ESPHome 2026.11.0b4's component with a changed hub, speaker and microphone, and the `select` and
`text_sensor` described under [Use](#use). The hub chooses the output and its setting. The speaker:

- It counts what is in the driver's buffer from the driver's own reports. The stock speaker assumes a fixed transfer
  size, which no longer holds once a device's feedback changes the packet sizes.
- A volume change while playing no longer stops the audio for good. The stock speaker counts a write that is still
  waiting as written, and after a failed write its count wraps.
- It takes audio with samples from 16 bits up to its configured size and converts it to the sample size and channel
  count of the device's setting. ESPHome's media players hand out 16-bit audio, and a DAC may offer only 24 or 32
  bits; the stock speaker needs a `resampler` speaker in between, which stops at 48 kHz.

The microphone opens the first recording interface at its nearest setting and converts after each read. The USB
FIFO request and `buffer_size` stay on the configured format, so a device that only offers a wider format than the
configured one can need a larger `buffer_size`: a warning at the start names the smallest value that fits.

### The lost packets at High Speed

The USB host library halts an isochronous channel after every transfer and enables it again in its interrupt
handler, which has one microframe (125 µs) for that at High Speed. The handler runs from flash, and on the ESP32-S31
it is sometimes too slow: the next transfer then loses its first packet. Here that cost 61 packets a minute.
The details are in [esp-usb issue 654](https://github.com/espressif/esp-usb/issues/654). Espressif's fix for the
library, [esp-usb pull request 659](https://github.com/espressif/esp-usb/pull/659), adds
`CONFIG_USB_HOST_ISR_HANDLER_IN_IRAM` (off by default) and was not in a released `espressif/usb` in December 2026.

Until it is, the driver copy places the handler's code in RAM with its own linker fragment
(`CONFIG_UAC_USB_INTERRUPT_PATH_IN_RAM`, on by default, about 11 KB of RAM). With it, no packet was lost in
4,387,645 transfers. The fragment names the library as ESP-IDF 6 builds it (`libespressif__usb.a`,
`libesp_hal_usb.a`). Where the USB host library is part of ESP-IDF itself (ESP-IDF 5.x), it has no effect; a
High-Speed port on such a build (ESP32-P4) is untested and may lose packets.
[check_ram.sh](components/uac2/test/check_ram.sh) reads a build's symbol table and says where the code ended up.

### The USB FIFO on Full-Speed chips

The ESP32-S2 and ESP32-S3 have 800 bytes of USB FIFO for everything: received packets, control and bulk packets
out, and periodic packets out, which is where playback goes. The USB host library refuses an endpoint whose largest
packet (`wMaxPacketSize`) is more than its share, whatever the stream would send, and a device sizes each setting's
endpoint for its fastest rate: 388 bytes for 16-bit stereo and 582 for 24-bit stereo when the setting goes up to
96 kHz. ESPHome's `usb_host` sets the shares from the configured formats. What is left over goes to playback, or
half each to playback and recording when a `microphone` is configured too:

| Configured | Playback packets up to | Recording packets up to |
| --- | --- | --- |
| Speaker only (48 kHz, 16-bit, stereo or larger) | 600 bytes | 128 bytes |
| Speaker (48 kHz, 16-bit, stereo) and microphone (48 kHz, 16-bit, mono) | 400 bytes | 328 bytes |
| Speaker (48 kHz, 16-bit, stereo) and microphone (48 kHz, 16-bit, stereo) | 364 bytes | 364 bytes |
| Speaker (48 kHz, 24-bit, stereo) and microphone (48 kHz, 16-bit, mono) | 448 bytes | 280 bytes |
| `CONFIG_USB_HOST_HW_BUFFER_BIAS_PERIODIC_OUT` in `sdkconfig_options` | 600 bytes | 128 bytes |

A setting that does not fit logs `EP MPS (582) exceeds supported limit (448)` and does not start. The hub drops it
and takes the next one that starts, as in the report under [Status](#status). To give playback the room instead,
set the option yourself:

```yaml
esp32:
  framework:
    sdkconfig_options:
      CONFIG_USB_HOST_HW_BUFFER_BIAS_PERIODIC_OUT: "y"
```

`uac2` does not set it on these chips, because it leaves 128 bytes for a recording packet. That is enough for
48 kHz, 16-bit mono (98 bytes), and `usb_host` rejects a configuration whose microphone needs more, such as 48 kHz
stereo (196 bytes). A 582-byte playback endpoint and 196-byte recording packets do not fit in 800 bytes together.

By these numbers, with the stereo microphone of the block under [Use](#use) a 16-bit setting that goes up to
96 kHz (388 bytes) does not fit in the 364, and a device with no smaller setting stays silent. That has not been
tried on hardware.

The numbers follow from ESPHome 2026.11.0b4's `usb_host` and ESP-IDF 6.1.0. Only the 448 has been seen on
hardware, in the report.

## Known issues

- **Playback can stop for good.** The USB host controller stops sending in the middle of a stream, and nothing gets
  through to the device until the board is restarted. With the Modi+ this happened about every 75 minutes of music on
  average, sometimes after a few minutes; with the CA7 once in more than 15 hours. The cause is not known, and the
  RAM placement above does not remove it.
- **Skipped packets were reported from a build with the RAM placement.** With ESP-IDF 6.1.0, another user's log had
  about ten `Playback: skipped packets 0 to 0 of a transfer of 3` a minute, with no failed packet and no transfer
  that waited, and nothing of it was heard in music. Whether that was on their ESP32-S3 or their ESP32-S31 was not
  said, and [check_ram.sh](components/uac2/test/check_ram.sh) has not been run on that build. By the reasoning
  above, at Full Speed the handler has a 1 ms frame where High Speed leaves it 125 µs, so there the RAM placement
  would not be what decides it. The cause is not known.
- **Converting 48 kHz to 44.1 kHz on the board loses sync.** With a `resampler` speaker converting the rate in front
  of the USB speaker, Sendspin lost sync every 10 to 70 seconds, each time about 80 to 90 ms off. With the server
  delivering 44.1 kHz and no `resampler` speaker there was no loss. Where in the resampler path it arises is not
  known.
- The USB speaker's buffer is ESPHome's 6,400 bytes for every format: 33 ms of audio at 48 kHz, 16-bit, but 17 ms at
  96 kHz. The driver's once-a-second warning then counts more transfers that waited for data (7 in 140 seconds at
  96 kHz, none at 48 kHz after the start). `buffer_size` on the speaker raises it: with 19,200 bytes at 96 kHz,
  24-bit there was no wait in 90 seconds.
- A volume change while playing gives a brief click. It has been seen on a Full-Speed device only, the StarTech.
- Nothing reports recording packets the host controller skipped, and the recording interface cannot be chosen.
- A feedback endpoint that asks to be read less often than every 32 (micro)frames (`bInterval` above 6) is ignored,
  and the device is sent the nominal rate.
- Two playback reports that arrive out of order can put an older transfer size back until the driver's next attempt
  corrects it.
- A writer that is held up for a whole stop and start of the stream can write into the restarted stream early.
- **A device unplugged while the hub closes one of its interfaces** meets a race in the driver. The hub closes an
  interface of a connected device after each probe at plug-in and at each switch of output; earlier versions did so
  only when the board restarted. `uac_host_device_close()` keeps the interface's lock through a 50 ms wait and frees
  the interface, and with the device's last open interface the device too. The driver's disconnect handler closes
  each interface of the device as well: it can fail its `assert` that the device is still listed, wait on the lock
  that the hub's close then deletes, or use the freed interface. It has not been seen on hardware.
- **A restart while audio plays** took about a second longer and logged one warning, `usb_audio did not complete
  teardown within 1000 ms`. Seen once, on 2026-12-10 with the CUBILUX CA7: the board then restarted, kept the
  chosen output, and the CA7 played afterwards. Restarts made while nothing played logged no such line. Whether
  earlier versions do the same has not been tried.

## Tests

[components/uac2/test](components/uac2/test) builds the driver, the hub, the speaker and the microphone natively
against stand-ins for the USB host library, FreeRTOS and ESPHome, and replays descriptors captured from six devices
through them. It needs Docker:

```sh
sh components/uac2/test/docker.sh
```

It ends with `ALL PASSED`. On its first run it fetches the headers of Espressif's USB host library from GitHub. The
header of [docker.sh](components/uac2/test/docker.sh) says how it builds a firmware from an example, for example
`sh components/uac2/test/docker.sh build minimal -s variant esp32s3`.

## Upstream

- UAC 2.0 in Espressif's driver has been asked for since 2025:
  [esp-usb issue 173](https://github.com/espressif/esp-usb/issues/173).
- The crash in `uac_host_device_open()`: [esp-usb issue 650](https://github.com/espressif/esp-usb/issues/650),
  fixed in `usb_host_uac` 1.5.1.
- The lost packets: [esp-usb issue 654](https://github.com/espressif/esp-usb/issues/654), fixed by
  [pull request 659](https://github.com/espressif/esp-usb/pull/659), which took the place of
  [pull request 656](https://github.com/espressif/esp-usb/pull/656).
- ESPHome takes the driver from Espressif's component registry, so its `usb_audio` can only follow once Espressif
  has released the driver side.

## Licence

- [components/uac2](components/uac2) is under the Apache License 2.0. The driver in it is Espressif's, with the
  changes listed above; the files changed are `uac_host.c`, `include/usb/uac_host.h`, `Kconfig`, `CMakeLists.txt`,
  and `linker.lf` is new.
- [components/usb_audio](components/usb_audio) is ESPHome's, with the changes listed above, under ESPHome's licence:
  GPLv3 for the C++ files and MIT for the Python files.

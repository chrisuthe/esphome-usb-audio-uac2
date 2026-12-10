#!/bin/sh
# Offline tests of the driver copy. Builds it natively against stubs of the USB host library and FreeRTOS, replays
# captured descriptors through it and compares what it prints with expected/. RECORD=1 rewrites expected/.
# Runs inside the ESPHome image, on the volume docker.sh fills; see docker.sh.
set -e
cd "$(dirname "$0")"
# Only the headers and usb_helpers.c of the USB host library are used. Without USB=, take them from a firmware build
# in the volume, and without one fetch the release that expected/ was recorded with.
USB_COMMIT=babe3b1523e7b986952b9cbdb4f6caa8e4e65497 # espressif/usb 1.4.1
if [ -z "$USB" ]; then
  USB=$(ls -d /config/.esphome/build/*/managed_components/espressif__usb 2>/dev/null | head -1)
  if [ -z "$USB" ]; then
    if [ ! -f /config/esp-usb/host/usb/src/usb_helpers.c ]; then
      echo "Fetching the USB host library from espressif/esp-usb"
      rm -rf /config/esp-usb
      git init -q /config/esp-usb
      git -C /config/esp-usb fetch -q --depth 1 https://github.com/espressif/esp-usb "$USB_COMMIT"
      git -C /config/esp-usb checkout -q FETCH_HEAD
    fi
    USB=/config/esp-usb/host/usb
  fi
fi
[ -f "$USB/src/usb_helpers.c" ] || { echo "No USB host library at '$USB'"; exit 1; }
FLAGS="-std=gnu17 -Wall -Wno-unused-function -Wno-unused-variable -Wno-unused-but-set-variable -Istubs \
  -I$USB/include -I../usb_host_uac/include \
  -DUSB_HOST_UAC_VER_MAJOR=1 -DUSB_HOST_UAC_VER_MINOR=5 -DUSB_HOST_UAC_VER_PATCH=1"

build() { # NAME SOURCE DRIVER_DIR [-DPATCHED]
  gcc $FLAGS $4 -I"$3" "$2" "$USB/src/usb_helpers.c" -lm -o "/tmp/$1" 2> "/tmp/$1.warn" || { cat "/tmp/$1.warn"; exit 1; }
}
replay() { # NAME ARGS...
  name=$1; shift
  /tmp/parse_new "$@" > "/tmp/$name.txt" || { status=$?; tail -3 "/tmp/$name.txt"; echo "FAIL: $name stops (exit $status)"; exit 1; }
  if [ -n "$RECORD" ]; then mkdir -p expected; cp "/tmp/$name.txt" "expected/$name.txt"; fi
  diff "expected/$name.txt" "/tmp/$name.txt" > /dev/null || { echo "FAIL: $name differs from expected/$name.txt"; exit 1; }
  echo "ok: $name"
}

build parse_orig test_parse.c orig
build parse_new test_parse.c ../usb_host_uac -DPATCHED
[ "$(grep -c warning: /tmp/parse_new.warn)" -le "$(grep -c warning: /tmp/parse_orig.warn)" ] \
  || { echo "FAIL: the driver copy compiles with more warnings than the original"; cat /tmp/parse_new.warn; exit 1; }

replay ca7_high_48000 descriptors/0bda_4f25.bin high 48000 16 2
replay ca7_high_44100 descriptors/0bda_4f25.bin high 44100 16 2
replay modi_high_48000 descriptors/30be_100c.bin high 48000 16 2
replay modi_full_48000 descriptors/30be_100c.bin full 48000 16 2
replay realtek_high_48000 descriptors/0b05_1b9b.bin high 48000 16 2
replay webcam_full descriptors/046d_085b.bin full
# StarTech: the driver's own pick is the last match (setting 5, which this card mislabels: 96 kHz listed as 48 kHz); the hub names setting 2
replay startech_full_48000 descriptors/0d8c_0102.bin full 48000 16 2
replay startech_full_48000_alt2 descriptors/0d8c_0102.bin full 48000 16 2 2
replay a1_full descriptors/0cd4_102e.bin full

# The terminal type each interface is wired to, read from the descriptors by hand
terminal_types() { grep "terminal type" "/tmp/$1.txt" | sed 's/.*terminal type //' | paste -sd' '; }
check_terminal_types() { # NAME EXPECTED...
  name=$1; shift
  [ "$(terminal_types "$name")" = "$*" ] || { echo "FAIL: $name terminal types are '$(terminal_types "$name")', not '$*'"; exit 1; }
}
check_terminal_types ca7_high_48000 0x0603 0x0201 0x0301 0x0302
check_terminal_types modi_high_48000 0x0301
check_terminal_types realtek_high_48000 0x0601 0x0603 0x0201 0x0301 0x0302 0x0605
check_terminal_types webcam_full 0x0201
check_terminal_types a1_full 0x0203 0x0301
check_terminal_types startech_full_48000 0x0301 0x0201
echo "ok: terminal types"

# A UAC 1.0 device must come out of the driver copy exactly as it does out of the original
/tmp/parse_orig descriptors/046d_085b.bin full > /tmp/webcam_orig.txt
grep -v -e "UAC version" -e "clock 0, feedback" -e "terminal type" /tmp/webcam_full.txt | diff /tmp/webcam_orig.txt - > /dev/null \
  || { echo "FAIL: the webcam (UAC 1.0) differs between the original and the driver copy"; exit 1; }
echo "ok: webcam identical to the original driver"

# The A1 descriptor with its AudioControl terminal descriptors reordered so the microphone's input terminal comes last,
# and wTotalLength cut to 0x45 so that terminal keeps 5 of its 12 bytes inside the block. Under AddressSanitizer
# the driver copy must not read the rest.
build parse_asan test_parse.c ../usb_host_uac "-DPATCHED -fsanitize=address -g"
ASAN_OPTIONS=detect_leaks=0 /tmp/parse_asan descriptors/0cd4_102e_terminal_cut.bin full > /tmp/terminal_cut.txt 2> /tmp/terminal_cut.err \
  || { echo "FAIL: a terminal cut off by the AudioControl length is read past the block"; head -20 /tmp/terminal_cut.err; exit 1; }
[ "$(terminal_types terminal_cut)" = "0x0000 0x0301" ] \
  || { echo "FAIL: a terminal cut off by the AudioControl length reports '$(terminal_types terminal_cut)'"; exit 1; }
echo "ok: a terminal cut off by the AudioControl length is not read"
# The A1 descriptor cut after setting 1 of the speaker, whose FORMAT_TYPE descriptor is a 9-byte one of type II with
# a non-zero byte 7. It must not be read as Type I, whose rate table would lie past the configuration descriptor.
ASAN_OPTIONS=detect_leaks=0 /tmp/parse_asan descriptors/0cd4_102e_type2_short.bin full > /tmp/type2_short.txt 2> /tmp/type2_short.err   || { echo "FAIL: a FORMAT_TYPE descriptor of type II is read as Type I"; head -20 /tmp/type2_short.err; exit 1; }
echo "ok: a type II FORMAT_TYPE descriptor is not read as Type I"

# A Feature Unit that claims controls of 0 bytes must be skipped, not divided by. The input is the webcam's
# descriptor with that one byte changed.
ASAN_OPTIONS=detect_leaks=0 /tmp/parse_asan descriptors/046d_085b_fu_control_size_0.bin full > /tmp/fu_zero.txt 2>&1 \
  || { echo "FAIL: a Feature Unit with bControlSize 0 stops the driver copy (exit $?)"; exit 1; }
grep -q -F "Invalid Feature Unit descriptor" /tmp/fu_zero.txt && grep -q "feature unit 0 vol 0x00 mute 0x00" /tmp/fu_zero.txt \
  || { echo "FAIL: a Feature Unit with bControlSize 0 is not skipped"; exit 1; }
echo "ok: Feature Unit with bControlSize 0 is skipped"

# Playback through the driver's write path
build stream_orig test_stream.c orig
build stream_new test_stream.c ../usb_host_uac -DPATCHED
[ "$(grep -c warning: /tmp/stream_new.warn)" -le "$(grep -c warning: /tmp/stream_orig.warn)" ] \
  || { echo "FAIL: test_stream compiles with more warnings against the driver copy"; cat /tmp/stream_new.warn; exit 1; }
capture() { # FILE COMMAND...
  file=$1; shift
  "$@" > "$file" || { tail -5 "$file"; echo "FAIL: $*"; exit 1; }
}
expect() { # FILE TEXT...
  file=$1; shift
  for text in "$@"; do grep -q -F -- "$text" "$file" || { echo "FAIL: $file lacks: $text"; exit 1; }; done
}

# A UAC 1.0 speaker must get the same requests and the same packets from the driver copy as from the original
for rate in 44100 48000; do
  capture /tmp/uac1_orig_$rate.txt /tmp/stream_orig @uac1 full $rate 16 2 sizes
  capture /tmp/uac1_new_$rate.txt /tmp/stream_new @uac1 full $rate 16 2 sizes
  diff /tmp/uac1_orig_$rate.txt /tmp/uac1_new_$rate.txt > /dev/null \
    || { echo "FAIL: the UAC 1.0 speaker at $rate differs between the original and the driver copy"; exit 1; }
  expect /tmp/uac1_new_$rate.txt "start result: OK"
  echo "ok: UAC 1.0 speaker $rate identical to the original driver"
done
expect /tmp/uac1_new_44100.txt "sizes: 120000 packets in 40000 transfers, 21168000 bytes" "176 bytes: 108000" "180 bytes: 12000"
expect /tmp/uac1_new_48000.txt "sizes: 120000 packets in 40000 transfers, 23040000 bytes"
# The Beosound A1 (UAC 1.0) lists the class-specific endpoint descriptor before the standard one. A driver that stops
# reading at the class-specific one never learns the endpoint's packet size and cannot start the stream.
capture /tmp/a1_orig.txt /tmp/stream_orig descriptors/0cd4_102e.bin full 48000 16 2 sizes
capture /tmp/a1_new.txt /tmp/stream_new descriptors/0cd4_102e.bin full 48000 16 2 sizes
diff /tmp/a1_orig.txt /tmp/a1_new.txt > /dev/null \
  || { echo "FAIL: the Beosound A1 differs between the original and the driver copy"; exit 1; }
expect /tmp/a1_new.txt "start result: OK" "192 bytes: 120000"
echo "ok: Beosound A1, class-specific endpoint descriptor first, identical to the original driver"
capture /tmp/ca7_sizes.txt /tmp/stream_new descriptors/0bda_4f25.bin high 44100 16 2 sizes
expect /tmp/ca7_sizes.txt "sizes: 120000 packets in 5000 transfers, 2646000 bytes" "20 bytes: 58500" "24 bytes: 61500"
echo "ok: CA7 High-Speed 44100 sizes"

# A named alternate setting is streamed as asked, whatever channels and bits are passed
capture /tmp/alt_ca7.txt /tmp/parse_new descriptors/0bda_4f25.bin high 48000 16 2 2
expect /tmp/alt_ca7.txt "streaming alt 2, nominal packet 36 bytes"
[ "$(grep -c 'streaming alt 2, nominal packet 36 bytes' /tmp/alt_ca7.txt)" = 2 ]   || { echo "FAIL: the CA7 does not stream alt 2 on both playback interfaces"; exit 1; }
capture /tmp/alt_a1.txt /tmp/parse_new descriptors/0cd4_102e.bin full 48000 16 2 1
expect /tmp/alt_a1.txt "streaming alt 1, nominal packet 192 bytes"
capture /tmp/alt_rate.txt /tmp/parse_new descriptors/0bda_4f25.bin high 32000 16 2 1
[ "$(grep -c 'start result: FAILED (0x105)' /tmp/alt_rate.txt)" = 2 ]   || { echo "FAIL: an alt setting without the rate is not refused with ESP_ERR_NOT_FOUND"; exit 1; }
capture /tmp/alt_range.txt /tmp/parse_new descriptors/0bda_4f25.bin high 48000 16 2 99
[ "$(grep -c 'start result: FAILED (0x102)' /tmp/alt_range.txt)" = 2 ]   || { echo "FAIL: an alt setting past the last is not refused with ESP_ERR_INVALID_ARG"; exit 1; }
echo "ok: named alternate setting"

# A UAC 1.0 setting the driver cannot stream is kept with 0 channels and does not fail the interface. The inputs are the
# A1's descriptor with one byte changed: setting 1's format tag to 0x2001 (AC-3), and its format type to III.
capture /tmp/ac3_tag.txt /tmp/parse_new descriptors/0cd4_102e_ac3_tag.bin full 48000 16 2
expect /tmp/ac3_tag.txt "interface 2: speaker, 1 alternate setting(s)" "alt 1: format 0, 0 ch," "start result: FAILED (0x105)"
capture /tmp/type3.txt /tmp/parse_new descriptors/0cd4_102e_type3.bin full 48000 16 2
expect /tmp/type3.txt "interface 2: speaker, 1 alternate setting(s)" "alt 1: format 0, 0 ch," "start result: FAILED (0x105)"
! grep -q "interface 2 rejected" /tmp/type3.txt \
  || { echo "FAIL: a Type III setting still fails its UAC 1.0 interface"; exit 1; }
# ac3_tag with setting 1's two class-specific descriptors swapped: the format type comes before the format tag.
capture /tmp/ac3_reversed.txt /tmp/parse_new descriptors/0cd4_102e_ac3_reversed.bin full 48000 16 2
expect /tmp/ac3_reversed.txt "interface 2: speaker, 1 alternate setting(s)" "alt 1: format 0, 0 ch," "start result: FAILED (0x105)"
echo "ok: UAC 1.0 settings that cannot be streamed"

# Descriptors broken on purpose, each described in bad_descriptors.py. The driver copy must refuse or skip what is
# broken and, under AddressSanitizer, read nothing outside the configuration descriptor. A replay that does not end
# within 10 s counts as stopped.
python3 bad_descriptors.py /tmp/bad
bad() { # NAME "ARGS" TEXT...
  name=$1; args=$2; shift 2
  ASAN_OPTIONS=detect_leaks=0 timeout 10 /tmp/parse_asan /tmp/bad/$name.bin $args > /tmp/bad_$name.txt 2> /tmp/bad_$name.err     || { status=$?; grep -m3 -E 'ERROR:|Assertion|#0 ' /tmp/bad_$name.err
         echo "FAIL: broken descriptor $name stops the driver copy (exit $status)"; exit 1; }
  expect /tmp/bad_$name.txt "$@"
}
SPEAKER_OFF="alt 1: format 0, 0 ch,"
bad ac_last full
tail -n +2 expected/a1_full.txt > /tmp/a1_full_tail.txt
tail -n +2 /tmp/bad_ac_last.txt | diff /tmp/a1_full_tail.txt - > /dev/null || { echo "FAIL: ac_last differs from a1_full"; exit 1; }
echo "ok: an AudioControl interface last in the configuration descriptor"
for name in ac_len_long ac_len_short ac_header_short ac_header_cut uac2_header_short; do
  bad $name full "device rejected: 0x104"
done
echo "ok: a broken AudioControl header is rejected"
for name in ot_cut ot_short selector_pins mixer_pins selector_short; do
  bad $name full
done
for name in fu_cut fu_short; do
  bad $name full "terminal 1, feature unit 0 vol 0x00 mute 0x00"
done
bad uac2_clock_cut "high 48000 16 2"
bad uac2_clock_id_cut "high 48000 16 2"
echo "ok: units, terminals and clocks that do not fit their descriptor or the AudioControl block are not read"
bad cycle_playback full "terminal 1, feature unit 0 vol 0x00 mute 0x00"
bad cycle_capture full "terminal 6, feature unit 0 vol 0x00 mute 0x00"
echo "ok: unit links that form a cycle are given up"
for name in ac_cs_2byte ac_cs_cut as_cs_2byte; do
  bad $name full
  tail -n +2 /tmp/bad_$name.txt | diff /tmp/a1_full_tail.txt - > /dev/null || { echo "FAIL: $name differs from a1_full"; exit 1; }
done
bad uac2_as_cs_2byte "high 48000 16 2"
tail -n +2 expected/ca7_high_48000.txt > /tmp/ca7_tail.txt
tail -n +2 /tmp/bad_uac2_as_cs_2byte.txt | diff /tmp/ca7_tail.txt - > /dev/null   || { echo "FAIL: uac2_as_cs_2byte differs from ca7_high_48000"; exit 1; }
echo "ok: a 2-byte class-specific descriptor is skipped"
bad uac2_as_cut high
bad ep_cut full "$SPEAKER_OFF 0-bit in 0 byte(s), endpoint 0x00"
echo "ok: a descriptor cut off by the end of the configuration descriptor is not read"
bad no_alt0 "full add 2" "interface 2 add: 0x105"
echo "ok: an interface without setting 0 is refused"
for name in as_alt0_only_last as_alt0_only_next; do
  bad $name "full check" "event: interface 1 RX" "interface check: 0x0"
  ! grep -q "event: interface 2" /tmp/bad_$name.txt || { echo "FAIL: $name sends an event for interface 2"; exit 1; }
done
echo "ok: an interface with only setting 0 sends no event"
bad as_general_short full "$SPEAKER_OFF" "AS_GENERAL descriptor too short"
[ "$(sed -n 2,7p /tmp/bad_as_general_short.txt)" = "$(sed -n 2,7p expected/a1_full.txt)" ]   || { echo "FAIL: as_general_short changes the microphone"; exit 1; }
for name in type1_short format_type_short type1_range_short; do
  bad $name full "$SPEAKER_OFF"
done
bad type1_rates_cut full
[ "$(grep 'rates:' /tmp/bad_type1_rates_cut.txt | tail -1)" = "$(grep 'rates:' expected/a1_full.txt | tail -1)" ]   || { echo "FAIL: type1_rates_cut reads$(grep 'rates:' /tmp/bad_type1_rates_cut.txt | tail -1)"; exit 1; }
bad ep_short full "$SPEAKER_OFF 0-bit in 0 byte(s), endpoint 0x00"
bad cs_ep_short full "$(grep 'endpoint 0x83' expected/a1_full.txt | sed 's/^ *//')"
echo "ok: UAC 1.0 descriptors too short for a field are not read past their end"
bad no_endpoint full "$SPEAKER_OFF"
bad mixed_direction high "interface 3: speaker, 8 alternate setting(s)" "alt 8: format 0, 0 ch,"
echo "ok: a setting without a data endpoint in its interface's direction cannot be streamed"
# The StarTech with speaker setting 2 tagged AC-3: that setting cannot be streamed, and the others parse as before
bad startech_ac3 "full 48000 16 2" "interface 1: speaker, 5 alternate setting(s)" "alt 2: format 0, 0 ch,"
but_alt2() { tail -n +2 "$1" | grep -v "Interface 1->2, format tag" | sed '/alt 2:/,+1d'; }
but_alt2 expected/startech_full_48000.txt > /tmp/startech_but_alt2.txt
but_alt2 /tmp/bad_startech_ac3.txt | diff /tmp/startech_but_alt2.txt - > /dev/null \
  || { echo "FAIL: startech_ac3 differs from startech_full_48000 outside setting 2"; exit 1; }
echo "ok: an encoded setting beside PCM settings"

# The driver's playback totals must match what it really took, with and without feedback, at both speeds
progress() { # TEXT ARGS...
  text=$1; shift
  capture /tmp/progress.txt /tmp/stream_new "$@"
  expect /tmp/progress.txt "$text" "PASS"
  echo "ok: progress $* ($(grep 'progress:' /tmp/progress.txt | sed 's/^ *progress: //'))"
}
progress "feedback moving" descriptors/30be_100c.bin high 48000 16 2 progress
progress "feedback moving" descriptors/30be_100c.bin high 44100 16 2 progress
progress "feedback moving" descriptors/30be_100c.bin full 48000 16 2 progress
progress "wrapped yes" descriptors/30be_100c.bin full 44100 16 2 progress wrap
progress "feedback none, wrapped no, capture interfaces refused 2" descriptors/0bda_4f25.bin high 48000 16 2 progress
progress "wrapped yes" descriptors/0bda_4f25.bin high 44100 16 2 progress wrap
progress "feedback none" @uac1 full 44100 16 2 progress

# Each playback transfer is allocated for the stream's largest packet, not for the endpoint's
alloc() { # BYTES ARGS...
  bytes=$1; shift
  capture /tmp/alloc.txt /tmp/stream_new "$@"
  expect /tmp/alloc.txt ", $bytes bytes each"
  echo "ok: transfer buffer $* ($(grep 'transfers:' /tmp/alloc.txt | sed 's/^ *transfers: //'))"
}
alloc 672 descriptors/30be_100c.bin high 48000 16 2 alloc
alloc 672 descriptors/30be_100c.bin high 44100 16 2 alloc
alloc 648 descriptors/30be_100c.bin full 48000 16 2 alloc
alloc 576 descriptors/0d8c_0102.bin full 48000 16 2 alloc 2
alloc 540 descriptors/0d8c_0102.bin full 44100 16 2 alloc 2
# The largest feedback value the driver takes: what it asks for goes out, in packets of at most 7 frames
capture /tmp/limit.txt /tmp/stream_new descriptors/30be_100c.bin high 48000 16 2 limit
expect /tmp/limit.txt "largest packet 28 bytes" "PASS"
echo "ok: feedback at its limit ($(grep 'limit:' /tmp/limit.txt | sed 's/^ *limit: //'))"

# A UAC 2.0 stream start: read the clock, change its rate only when it differs, wait until the device calls it valid
capture /tmp/clock.txt /tmp/stream_new descriptors/30be_100c.bin high 48000 16 2 clock
expect /tmp/clock.txt "PASS"
echo "ok: clock requests at a stream start"
capture /tmp/clock_novalid.txt /tmp/stream_new descriptors/30be_100c.bin high 48000 16 2 clock novalid
expect /tmp/clock_novalid.txt "PASS"
echo "ok: clock requests for a clock without a validity control"

# The feedback of an asynchronous device is taken in every unit devices report it in, and a second of playback
# without one usable value shows as a warning
for speed in high full; do
  capture /tmp/feedback_$speed.txt /tmp/stream_new descriptors/30be_100c.bin $speed 48000 16 2 feedback
  expect /tmp/feedback_$speed.txt "[W][uac-host] Playback: of" \
    "0 transfers waited for data; feedback 0 to 0 Hz in 0 reads, 33 ignored" "PASS"
  echo "ok: feedback units, $speed speed"
done

# Packets the host controller skipped: the driver names each run of them and where in its transfer it sat
capture /tmp/skips.txt /tmp/stream_new descriptors/0bda_4f25.bin high 48000 16 2 skips
expect /tmp/skips.txt "Playback: skipped packets 0 to 1 of a transfer of 24" \
  "Playback: skipped packets 10 to 12 of a transfer of 24" \
  "Playback: skipped packets 0 to 0 of a transfer of 24" \
  "Playback: skipped packets 20 to 20 of a transfer of 24" \
  "Playback: skipped packets 23 to 23 of a transfer of 24" \
  "of 7992 packets, 8 were skipped and 0 failed" "PASS"
[ "$(grep -c 'Playback: skipped packets' /tmp/skips.txt)" = 5 ] \
  || { echo "FAIL: the driver names $(grep -c 'Playback: skipped packets' /tmp/skips.txt) runs of skipped packets, 5 were made"; exit 1; }
echo "ok: positions of skipped packets"

# Recording through the driver's read path. A UAC 1.0 microphone must come out of the driver copy as it does out of
# the original; a UAC 2.0 one at High Speed has only the copy to go through.
build capture_orig test_capture.c orig
build capture_new test_capture.c ../usb_host_uac -DPATCHED
capture /tmp/mic1_orig.txt /tmp/capture_orig descriptors/046d_085b.bin full 16000 16 2
capture /tmp/mic1_new.txt /tmp/capture_new descriptors/046d_085b.bin full 16000 16 2
diff /tmp/mic1_orig.txt /tmp/mic1_new.txt > /dev/null \
  || { echo "FAIL: the webcam's microphone differs between the original and the driver copy"; exit 1; }
expect /tmp/mic1_new.txt "PASS"
echo "ok: UAC 1.0 microphone identical to the original driver ($(grep 'capture:' /tmp/mic1_new.txt | sed 's/^ *capture: //'))"
for rate in 44100 48000; do
  capture /tmp/ca7_capture_$rate.txt /tmp/capture_new descriptors/0bda_4f25.bin high $rate 16 2
  expect /tmp/ca7_capture_$rate.txt "PASS"
  echo "ok: CA7 capture at High Speed, $rate Hz ($(grep 'capture:' /tmp/ca7_capture_$rate.txt | sed 's/^ *capture: //'))"
done
# Recording transfers keep the endpoint's packet size: 24 packets of 28 bytes
expect /tmp/ca7_capture_48000.txt "transfers: 6 of 24 packets, 672 bytes each"
echo "ok: CA7 capture transfers allocated for the endpoint's packets"
# Started as the hub starts a recording, by naming the setting the format match picks
capture /tmp/ca7_capture_alt.txt /tmp/capture_new descriptors/0bda_4f25.bin high 48000 16 2 1
expect /tmp/ca7_capture_alt.txt "interface 1 alt 1:" "transfers: 6 of 24 packets, 672 bytes each" "PASS"
capture /tmp/mic1_alt.txt /tmp/capture_new descriptors/046d_085b.bin full 16000 16 2 1
diff /tmp/mic1_new.txt /tmp/mic1_alt.txt > /dev/null \
  || { echo "FAIL: the webcam's microphone started by its setting differs from the run started by its format"; exit 1; }
echo "ok: capture started by a named setting"

# The choice of output and alternate setting, on hand-written settings and on saved descriptors
gcc $FLAGS -DPATCHED -I../usb_host_uac -c choice_desc.c -o /tmp/choice_desc.o 2> /tmp/choice_desc.warn \
  || { cat /tmp/choice_desc.warn; exit 1; }
gcc $FLAGS -c "$USB/src/usb_helpers.c" -o /tmp/usb_helpers.o 2> /tmp/usb_helpers.warn || { cat /tmp/usb_helpers.warn; exit 1; }
g++ -std=gnu++20 -Wall -Istubs -I"$USB/include" -I../usb_host_uac/include -I../../usb_audio -I. test_choice.cpp \
  /tmp/choice_desc.o /tmp/usb_helpers.o -lm -o /tmp/test_choice 2> /tmp/test_choice.warn || { cat /tmp/test_choice.warn; exit 1; }
capture /tmp/choice.txt /tmp/test_choice
expect /tmp/choice.txt "PASS"
echo "ok: choice of output and alternate setting ($(grep -c '^ok:' /tmp/choice.txt) checks)"

# The counting in ESPHome's speaker (the local usb_audio copy), against a model of the driver
mkdir -p /tmp/inc/esphome/components
ln -sfn "$(cd ../../usb_audio && pwd)" /tmp/inc/esphome/components/usb_audio
g++ -std=gnu++20 -Wall -Wno-unused-function -DHOST_TEST_OWN_DELAY -Iesphome_stubs -I/tmp/inc -Istubs -I"$USB/include" \
  -I../usb_host_uac/include test_speaker.cpp ../../usb_audio/speaker/usb_audio_speaker.cpp -o /tmp/test_speaker \
  2> /tmp/test_speaker.warn || { cat /tmp/test_speaker.warn; exit 1; }
capture /tmp/speaker.txt /tmp/test_speaker
expect /tmp/speaker.txt "PASS"
grep '^ok:' /tmp/speaker.txt | sed 's/^ok: /ok: speaker: /'

# What ESPHome's microphone (the local usb_audio copy) publishes from the bytes a device sends
g++ -std=gnu++20 -Wall -Wno-unused-function -Iesphome_stubs -I/tmp/inc -Istubs -I"$USB/include" \
  -I../usb_host_uac/include test_microphone.cpp ../../usb_audio/microphone/usb_audio_microphone.cpp \
  -o /tmp/test_microphone 2> /tmp/test_microphone.warn || { cat /tmp/test_microphone.warn; exit 1; }
capture /tmp/microphone.txt /tmp/test_microphone
expect /tmp/microphone.txt "PASS"
grep '^ok:' /tmp/microphone.txt | sed 's/^ok: /ok: microphone: /'

# The hub's choice of output and setting, against a model of the driver and the platforms
g++ -std=gnu++20 -Wall -Wno-unused-function -Ihub_stubs -Iesphome_stubs -I/tmp/inc -Istubs -I"$USB/include" \
  -I../usb_host_uac/include test_hub.cpp ../../usb_audio/usb_audio.cpp \
  ../../usb_audio/text_sensor/usb_audio_text_sensor.cpp -o /tmp/test_hub \
  2> /tmp/test_hub.warn || { cat /tmp/test_hub.warn; exit 1; }
capture /tmp/hub.txt /tmp/test_hub
expect /tmp/hub.txt "PASS"
grep '^ok:' /tmp/hub.txt | sed 's/^ok: /ok: hub: /'

# usb_audio without its uac2 entry must be rejected when the configuration is checked, with a message that names the
# fix. Otherwise the build takes Espressif's driver and stops in the compiler, on functions that driver lacks.
# The input is the minimal example with that one line removed; the example itself must stay valid.
sed -e '/^uac2:$/d' -e 's|path: components|path: /config/components|' /config/minimal.yaml > /tmp/no_uac2.yaml
grep -q '^usb_audio:$' /tmp/no_uac2.yaml && ! grep -q '^uac2:' /tmp/no_uac2.yaml \
  || { echo "FAIL: could not take the uac2 entry out of minimal.yaml"; exit 1; }
if esphome config /tmp/no_uac2.yaml > /tmp/no_uac2.txt 2>&1; then
  echo "FAIL: a configuration with usb_audio and no uac2 entry is accepted"; exit 1
fi
expect /tmp/no_uac2.txt "Add 'uac2:' to the configuration"
esphome config /config/minimal.yaml > /tmp/minimal_config.txt 2>&1 \
  || { tail -5 /tmp/minimal_config.txt; echo "FAIL: minimal.yaml is not a valid configuration"; exit 1; }
echo "ok: usb_audio without a uac2 entry is rejected with the fix named"
grep -A1 '^select:' /tmp/minimal_config.txt | grep -q -F "platform: usb_audio" \
  || { echo "FAIL: minimal.yaml's configuration has no usb_audio select"; exit 1; }
echo "ok: minimal.yaml has the output select"
grep -A1 '^text_sensor:' /tmp/minimal_config.txt | grep -q -F "platform: usb_audio" \
  || { echo "FAIL: minimal.yaml's configuration has no usb_audio text sensor"; exit 1; }
echo "ok: minimal.yaml has the output text sensor"
# A configuration written for main must still load: speaker_interface under uac2, and the format on the speaker
sed -e 's|^uac2:$|&\n  speaker_interface: 4|' -e 's|path: components|path: /config/components|' \
  -e '/^speaker:$/,/platform: usb_audio/s|^  - platform: usb_audio$|&\n    sample_rate: 48000\n    bits_per_sample: 16bit\n    num_channels: 2|' \
  /config/minimal.yaml > /tmp/main_shaped.yaml
grep -q '^  speaker_interface: 4$' /tmp/main_shaped.yaml && [ "$(grep -c '^    num_channels: 2$' /tmp/main_shaped.yaml)" = 2 ] \
  || { echo "FAIL: could not add the lines of main to minimal.yaml"; exit 1; }
esphome config /tmp/main_shaped.yaml > /tmp/main_shaped.txt 2>&1 \
  || { tail -5 /tmp/main_shaped.txt; echo "FAIL: a configuration written for main is not valid"; exit 1; }
expect /tmp/main_shaped.txt "speaker_interface: 4"
echo "ok: a configuration written for main is valid"

# STOCK=1 also runs the speaker tests against ESPHome's unchanged usb_audio in this image and prints what it does.
# It is not part of the result: 2026.11.0b4's speaker fails the volume change test.
if [ -n "$STOCK" ]; then
  mkdir -p /tmp/inc_stock/esphome/components
  ln -sfn /esphome/esphome/components/usb_audio /tmp/inc_stock/esphome/components/usb_audio
  g++ -std=gnu++20 -Wall -Wno-unused-function -DHOST_TEST_OWN_DELAY -DSTOCK_SPEAKER -Iesphome_stubs -I/tmp/inc_stock \
    -Istubs -I"$USB/include" -I../usb_host_uac/include test_speaker.cpp \
    /esphome/esphome/components/usb_audio/speaker/usb_audio_speaker.cpp -o /tmp/test_speaker_stock \
    2> /tmp/test_speaker_stock.warn || { cat /tmp/test_speaker_stock.warn; exit 1; }
  echo "stock ESPHome speaker: $(/tmp/test_speaker_stock | tail -1)"
fi

echo "ALL PASSED"

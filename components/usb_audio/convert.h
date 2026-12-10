#pragma once

// Converts frames between the sample size and channel count of the audio pipeline and those of a USB device.
// Free of ESPHome so that it can be tested on a PC.

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace esphome::usb_audio {

/// Converts frames of signed little-endian PCM between sample sizes of 2 to 4 bytes and between mono and stereo.
/// A sample keeps its top bytes: zero bytes are added below or low bytes dropped. Stereo to mono is the floor of half
/// the sum, taken at the source size; mono to stereo repeats the sample. Returns the bytes written, 0 for sizes it
/// does not convert. dst may be src when an output frame is no larger than an input frame.
inline size_t convert_frames(const uint8_t *src, uint8_t src_sample_bytes, uint8_t src_channels, uint8_t *dst,
                             uint8_t dst_sample_bytes, uint8_t dst_channels, size_t frames) {
  if (src_sample_bytes == dst_sample_bytes && src_channels == dst_channels) {
    size_t bytes = frames * src_sample_bytes * src_channels;
    if (dst != src)
      memmove(dst, src, bytes);
    return bytes;
  }
  if (src_sample_bytes < 2 || src_sample_bytes > 4 || dst_sample_bytes < 2 || dst_sample_bytes > 4 ||
      src_channels < 1 || src_channels > 2 || dst_channels < 1 || dst_channels > 2)
    return 0;

  const unsigned src_shift = 8 * (4 - src_sample_bytes);  // sample at the top of 32 bits
  const unsigned dst_shift = 8 * (4 - dst_sample_bytes);
  for (size_t f = 0; f < frames; f++) {
    int32_t samples[2];
    for (uint8_t c = 0; c < src_channels; c++) {
      uint32_t v = 0;
      for (uint8_t i = 0; i < src_sample_bytes; i++)
        v |= static_cast<uint32_t>(*src++) << (src_shift + 8 * i);
      samples[c] = static_cast<int32_t>(v);
    }
    int32_t left = samples[0];
    int32_t right = src_channels == 2 ? samples[1] : left;
    if (src_channels == 2 && dst_channels == 1) {
      int64_t half = (static_cast<int64_t>(left) + right) >> (src_shift + 1);
      left = right = static_cast<int32_t>(half * (int64_t(1) << src_shift));
    }
    for (uint8_t c = 0; c < dst_channels; c++) {
      uint32_t v = static_cast<uint32_t>(c == 0 ? left : right);
      for (uint8_t i = 0; i < dst_sample_bytes; i++)
        *dst++ = static_cast<uint8_t>(v >> (dst_shift + 8 * i));
    }
  }
  return frames * dst_sample_bytes * dst_channels;
}

}  // namespace esphome::usb_audio

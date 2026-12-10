#pragma once

// Chooses the output of a USB sound card and the alternate setting of that output nearest to the configured format.
// Free of ESPHome so that it can be tested on a PC against saved descriptors.

#include <cstddef>
#include <cstdint>

#include "usb/uac_host.h"

namespace esphome::usb_audio {

enum class OutputKind : uint8_t { AUTOMATIC, HEADPHONES, SPEAKERS, LINE_OUT, DIGITAL_OUT };

/// Never AUTOMATIC. 0x0302, 0x0402: HEADPHONES. 0x0601, 0x0603, 0x0604: LINE_OUT. 0x0602, 0x0605: DIGITAL_OUT. Else
/// SPEAKERS.
inline OutputKind kind_of_terminal(uint16_t terminal_type) {
  switch (terminal_type) {
    case 0x0302:
    case 0x0402:
      return OutputKind::HEADPHONES;
    case 0x0601:
    case 0x0603:
    case 0x0604:
      return OutputKind::LINE_OUT;
    case 0x0602:
    case 0x0605:
      return OutputKind::DIGITAL_OUT;
    default:
      return OutputKind::SPEAKERS;
  }
}

inline bool alt_offers_rate(const uac_host_dev_alt_param_t &alt, uint32_t sample_rate) {
  if (alt.sample_freq_type == 0)
    return sample_rate >= alt.sample_freq_lower && sample_rate <= alt.sample_freq_upper;
  for (uint8_t i = 0; i < alt.sample_freq_type && i < UAC_FREQ_NUM_MAX; i++) {
    if (alt.sample_freq[i] == sample_rate)
      return true;
  }
  return false;
}

/// The setting nearest to the wanted format, numbered from 1; 0 when none qualifies. Bit n of `dropped` excludes
/// setting n. Settings numbered 32 or more are not considered, as `dropped` cannot name them.
inline uint8_t choose_alt(const uac_host_dev_alt_param_t *alts, uint8_t count, uint32_t sample_rate, uint8_t bits,
                          uint8_t channels, uint32_t dropped) {
  if (count > 31)
    count = 31;
  uint8_t best = 0;
  uint32_t best_rank = 0;
  for (uint8_t i = 0; i < count; i++) {
    const uint8_t number = i + 1;
    const uac_host_dev_alt_param_t &alt = alts[i];
    if ((dropped >> number) & 1)
      continue;
    if (alt.channels != 1 && alt.channels != 2)
      continue;
    // 8-bit USB PCM is unsigned and nothing converts it or its channel count, so only an 8-bit wish with the same
    // channel count meets it
    const bool eight = alt.subframe_size == 1 && alt.bit_resolution == 8 && alt.channels == channels;
    if (bits == 8 ? !eight : (alt.subframe_size < 2 || alt.subframe_size > 4))
      continue;
    if (!alt_offers_rate(alt, sample_rate))
      continue;
    const uint32_t width = alt.subframe_size * 8u;
    const bool exact = width == bits && alt.bit_resolution == bits;
    // Lower is better: channel count, then exact, then the smallest width at least as wide, then the widest narrower
    uint32_t size_rank;
    if (exact)
      size_rank = 0;
    else if (width >= bits)
      size_rank = 0x100 + width;
    else
      size_rank = 0x200 + (0x100 - width);
    const uint32_t rank = ((alt.channels == channels ? 0u : 1u) << 16) | size_rank;
    if (best == 0 || rank < best_rank) {
      best = number;
      best_rank = rank;
    }
  }
  return best;
}

struct Output {
  uint8_t iface;
  OutputKind kind;
  uint8_t alt;  // 0: not usable
};

/// Index of the output to use, or -1. preferred_iface is -1 when unset.
inline int choose_output(const Output *outputs, size_t count, OutputKind selector, int preferred_iface) {
  if (selector != OutputKind::AUTOMATIC) {
    for (size_t i = 0; i < count; i++) {
      if (outputs[i].alt != 0 && outputs[i].kind == selector)
        return static_cast<int>(i);
    }
  }
  if (preferred_iface >= 0) {
    for (size_t i = 0; i < count; i++) {
      if (outputs[i].alt != 0 && outputs[i].iface == preferred_iface)
        return static_cast<int>(i);
    }
  }
  for (size_t i = 0; i < count; i++) {
    if (outputs[i].alt != 0 && outputs[i].kind == OutputKind::HEADPHONES)
      return static_cast<int>(i);
  }
  for (size_t i = 0; i < count; i++) {
    if (outputs[i].alt != 0)
      return static_cast<int>(i);
  }
  return -1;
}

struct Offers {
  uint8_t bits[3];
  uint8_t bits_count;
  uint32_t rates[8];
  uint8_t rate_count;
};

/// Sample sizes of 16, 24 and 32 bits above `bits`, and rates from 8000 to 96000 other than `sample_rate`, that
/// settings with 1 or 2 channels offer; ascending, no repeats. A rate range counts for 44100, 48000, 88200, 96000.
/// Settings numbered 32 or more are not considered.
inline Offers other_offers(const uac_host_dev_alt_param_t *alts, uint8_t count, uint32_t sample_rate, uint8_t bits) {
  if (count > 31)
    count = 31;
  Offers offers{};
  auto add_rate = [&](uint32_t rate) {
    if (rate < 8000 || rate > 96000 || rate == sample_rate)
      return;
    uint8_t at = 0;
    while (at < offers.rate_count && offers.rates[at] < rate)
      at++;
    if (at < offers.rate_count && offers.rates[at] == rate)
      return;
    if (at == 8)
      return;
    const uint8_t last = offers.rate_count < 8 ? offers.rate_count : 7;
    for (uint8_t j = last; j > at; j--)
      offers.rates[j] = offers.rates[j - 1];
    offers.rates[at] = rate;
    if (offers.rate_count < 8)
      offers.rate_count++;
  };
  for (uint8_t i = 0; i < count; i++) {
    const uac_host_dev_alt_param_t &alt = alts[i];
    if (alt.channels != 1 && alt.channels != 2)
      continue;
    for (const uint8_t size : {16, 24, 32}) {
      bool known = false;
      for (uint8_t j = 0; j < offers.bits_count; j++)
        known |= offers.bits[j] == size;
      if (size > bits && alt.bit_resolution == size && !known)
        offers.bits[offers.bits_count++] = size;
    }
    if (alt.sample_freq_type == 0) {
      for (const uint32_t rate : {44100u, 48000u, 88200u, 96000u}) {
        if (rate >= alt.sample_freq_lower && rate <= alt.sample_freq_upper)
          add_rate(rate);
      }
    } else {
      for (uint8_t j = 0; j < alt.sample_freq_type && j < UAC_FREQ_NUM_MAX; j++)
        add_rate(alt.sample_freq[j]);
    }
  }
  // Bits were added in the order found; sort ascending
  for (uint8_t a = 1; a < offers.bits_count; a++) {
    for (uint8_t b = a; b > 0 && offers.bits[b - 1] > offers.bits[b]; b--) {
      const uint8_t t = offers.bits[b];
      offers.bits[b] = offers.bits[b - 1];
      offers.bits[b - 1] = t;
    }
  }
  return offers;
}

}  // namespace esphome::usb_audio

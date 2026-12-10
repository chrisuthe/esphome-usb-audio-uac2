// Tests the choice of output and alternate setting (components/usb_audio/format_choice.h), on hand-written settings and
// on saved descriptors replayed through the driver copy.
// Usage: test_choice, from the test directory

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <vector>

#include "choice_desc.h"
#include "format_choice.h"

using namespace esphome::usb_audio;

[[noreturn]] static void fail(const char *format, ...) {
  va_list args;
  va_start(args, format);
  printf("FAIL: ");
  vprintf(format, args);
  printf("\n");
  va_end(args);
  exit(1);
}

static void check(const char *name, long got, long want) {
  if (got != want)
    fail("%s: got %ld, expected %ld", name, got, want);
  printf("ok: %s\n", name);
}

static uac_host_dev_alt_param_t alt(uint8_t channels, uint8_t subframe, uint8_t resolution,
                                    std::initializer_list<uint32_t> rates = {44100, 48000}) {
  uac_host_dev_alt_param_t a{};
  a.format = 1;
  a.channels = channels;
  a.subframe_size = subframe;
  a.bit_resolution = resolution;
  a.sample_freq_type = rates.size();
  int i = 0;
  for (const uint32_t rate : rates)
    a.sample_freq[i++] = rate;
  return a;
}

static void alt_case(const char *name, const std::vector<uac_host_dev_alt_param_t> &alts, uint32_t rate, uint8_t bits,
                     uint8_t channels, int want, uint32_t dropped = 0) {
  check(name, choose_alt(alts.data(), alts.size(), rate, bits, channels, dropped), want);
}

static void test_alts() {
  const auto s16 = alt(2, 2, 16), s24 = alt(2, 3, 24), s32 = alt(2, 4, 32);
  alt_case("alt: exact", {s16, s24, s32}, 48000, 16, 2, 1);
  alt_case("alt: exact 24", {s16, s24, s32}, 48000, 24, 2, 2);
  alt_case("alt: padded for 16", {alt(2, 4, 24)}, 48000, 16, 2, 1);
  alt_case("alt: padded for 24", {alt(2, 4, 24), alt(2, 4, 32)}, 48000, 24, 2, 1);
  alt_case("alt: wider only", {s24}, 48000, 16, 2, 1);
  alt_case("alt: narrower only", {s16}, 48000, 24, 2, 1);
  alt_case("alt: smallest wider", {s32, s24}, 48000, 16, 2, 2);
  alt_case("alt: channels before size", {alt(1, 2, 16), s24}, 48000, 16, 2, 2);
  alt_case("alt: mono device", {alt(1, 2, 16)}, 48000, 16, 2, 1);
  alt_case("alt: twins", {alt(2, 2, 16), alt(0, 0, 0), alt(0, 0, 0), alt(0, 0, 0), alt(2, 2, 16)}, 48000, 16, 2, 1);
  alt_case("alt: dropped", {s16, alt(2, 3, 24), s16}, 48000, 16, 2, 3, 1u << 1);
  alt_case("alt: multichannel only", {alt(8, 2, 16)}, 48000, 16, 2, 0);
  alt_case("alt: rate missing", {alt(2, 2, 16, {44100})}, 48000, 16, 2, 0);
  alt_case("alt: encoded setting skipped", {alt(0, 0, 0), s16}, 48000, 16, 2, 2);
  alt_case("alt: 8-bit not for 16", {alt(2, 1, 8)}, 48000, 16, 2, 0);
  alt_case("alt: 8-bit for 8", {alt(2, 1, 8)}, 48000, 8, 2, 1);
  alt_case("alt: 8-bit wish, 16-bit device", {s16}, 48000, 8, 2, 0);

  const auto none = alt(0, 0, 0);
  std::vector<uac_host_dev_alt_param_t> many(32, none);
  many[31] = s16;
  alt_case("alt: setting 32 is never chosen", many, 48000, 16, 2, 0);
  many[30] = alt(2, 4, 24);
  many[31] = s16;
  alt_case("alt: a lower setting wins over a better setting 32", many, 48000, 16, 2, 31);
  many[30] = none;
  many[29] = s16;
  alt_case("alt: setting 30 chosen", many, 48000, 16, 2, 30);
  many[29] = none;
  many[30] = s16;
  alt_case("alt: setting 31 can be chosen", many, 48000, 16, 2, 31);
  alt_case("alt: setting 31 can be dropped", many, 48000, 16, 2, 0, 1u << 31);
}

static void test_output() {
  const Output ca7[] = {{3, OutputKind::SPEAKERS, 1}, {4, OutputKind::HEADPHONES, 1}};
  const Output no4[] = {{3, OutputKind::SPEAKERS, 1}, {4, OutputKind::HEADPHONES, 0}};
  const Output none[] = {{3, OutputKind::SPEAKERS, 0}, {4, OutputKind::HEADPHONES, 0}};
  check("output: automatic", choose_output(ca7, 2, OutputKind::AUTOMATIC, -1), 1);
  check("output: speakers", choose_output(ca7, 2, OutputKind::SPEAKERS, -1), 0);
  check("output: line out missing", choose_output(ca7, 2, OutputKind::LINE_OUT, -1), 1);
  check("output: automatic, preferred 3", choose_output(ca7, 2, OutputKind::AUTOMATIC, 3), 0);
  check("output: headphones, preferred 3", choose_output(ca7, 2, OutputKind::HEADPHONES, 3), 1);
  check("output: preferred 9 missing", choose_output(ca7, 2, OutputKind::AUTOMATIC, 9), 1);
  check("output: interface 4 unusable", choose_output(no4, 2, OutputKind::AUTOMATIC, -1), 0);
  check("output: none usable", choose_output(none, 2, OutputKind::AUTOMATIC, -1), -1);
}

static void test_kinds() {
  check("kind: 0x0302", static_cast<int>(kind_of_terminal(0x0302)), static_cast<int>(OutputKind::HEADPHONES));
  check("kind: 0x0402", static_cast<int>(kind_of_terminal(0x0402)), static_cast<int>(OutputKind::HEADPHONES));
  check("kind: 0x0601", static_cast<int>(kind_of_terminal(0x0601)), static_cast<int>(OutputKind::LINE_OUT));
  check("kind: 0x0603", static_cast<int>(kind_of_terminal(0x0603)), static_cast<int>(OutputKind::LINE_OUT));
  check("kind: 0x0604", static_cast<int>(kind_of_terminal(0x0604)), static_cast<int>(OutputKind::LINE_OUT));
  check("kind: 0x0602", static_cast<int>(kind_of_terminal(0x0602)), static_cast<int>(OutputKind::DIGITAL_OUT));
  check("kind: 0x0605", static_cast<int>(kind_of_terminal(0x0605)), static_cast<int>(OutputKind::DIGITAL_OUT));
  check("kind: 0", static_cast<int>(kind_of_terminal(0)), static_cast<int>(OutputKind::SPEAKERS));
  check("kind: 0x0304", static_cast<int>(kind_of_terminal(0x0304)), static_cast<int>(OutputKind::SPEAKERS));
}

struct Wish {
  uint32_t rate = 48000;
  uint8_t bits = 16;
  uint8_t channels = 2;
  OutputKind selector = OutputKind::AUTOMATIC;
  int preferred = -1;
  int dropped_iface = -1;  // interface whose setting 1 is dropped
};

struct Pick {
  int iface = -1;
  int alt = 0;
  int channels = 0;
  int subframe = 0;
};

static desc_iface g_ifaces[8];

static Pick pick(const char *path, bool high, const Wish &wish) {
  const int n = load_descriptor(path, high, g_ifaces, 8);
  if (n < 0)
    fail("%s does not load", path);
  std::vector<Output> outputs;
  std::vector<const desc_iface *> sources;
  for (int i = 0; i < n; i++) {
    const desc_iface &d = g_ifaces[i];
    if (d.info.type != UAC_STREAM_TX)
      continue;
    const uint32_t dropped = d.info.iface_num == wish.dropped_iface ? 1u << 1 : 0;
    outputs.push_back({d.info.iface_num, kind_of_terminal(d.info.terminal_type),
                       choose_alt(d.alts, d.info.iface_alt_num, wish.rate, wish.bits, wish.channels, dropped)});
    sources.push_back(&d);
  }
  const int at = choose_output(outputs.data(), outputs.size(), wish.selector, wish.preferred);
  Pick result;
  if (at >= 0) {
    const uac_host_dev_alt_param_t &a = sources[at]->alts[outputs[at].alt - 1];
    result = {outputs[at].iface, outputs[at].alt, a.channels, a.subframe_size};
  }
  return result;
}

static void desc_case(const char *name, const char *path, bool high, const Wish &wish, int iface, int alt_number,
                      int channels = -1, int subframe = -1) {
  const Pick p = pick(path, high, wish);
  if (p.iface != iface || p.alt != alt_number || (channels >= 0 && p.channels != channels) ||
      (subframe >= 0 && p.subframe != subframe))
    fail("%s: got interface %d setting %d (%d ch, %d bytes), expected interface %d setting %d (%d ch, %d bytes)", name,
         p.iface, p.alt, p.channels, p.subframe, iface, alt_number, channels, subframe);
  printf("ok: %s\n", name);
}

static const desc_iface *find(int n, int iface) {
  for (int i = 0; i < n; i++) {
    if (g_ifaces[i].info.iface_num == iface)
      return &g_ifaces[i];
  }
  return nullptr;
}

static void test_descriptors() {
  const char *ca7 = "descriptors/0bda_4f25.bin", *realtek = "descriptors/0b05_1b9b.bin";
  desc_case("ca7: automatic", ca7, true, {}, 4, 1, 2, 2);
  Wish w;
  w.selector = OutputKind::SPEAKERS;
  desc_case("ca7: speakers", ca7, true, w, 3, 1, 2, 2);
  w = {};
  w.bits = 24;
  desc_case("ca7: 24-bit", ca7, true, w, 4, 2, 2, 3);
  w.rate = 96000;
  desc_case("ca7: 96000 Hz 24-bit", ca7, true, w, 4, 2, 2, 3);
  w = {};
  w.dropped_iface = 4;
  desc_case("ca7: setting 1 of interface 4 dropped", ca7, true, w, 4, 3, 2, 2);
  w = {};
  w.preferred = 3;
  desc_case("ca7: preferred interface 3", ca7, true, w, 3, 1, 2, 2);
  desc_case("realtek: automatic", realtek, true, {}, 5, 1);
  w = {};
  w.selector = OutputKind::DIGITAL_OUT;
  desc_case("realtek: digital out", realtek, true, w, 6, 1);
  w = {};
  w.bits = 32;
  desc_case("modi: 32-bit", "descriptors/30be_100c.bin", true, w, 1, 3, 2, 4);
  w = {};
  w.bits = 24;
  desc_case("a1: 24-bit", "descriptors/0cd4_102e.bin", false, w, 2, 1, 2, 2);

  const char *webcam = "descriptors/046d_085b.bin";
  desc_case("webcam: no output", webcam, false, {}, -1, 0);
  w = {};
  w.selector = OutputKind::SPEAKERS;
  desc_case("webcam: no output, speakers", webcam, false, w, -1, 0);
  const int n = load_descriptor(webcam, false, g_ifaces, 8);
  const desc_iface *mic = find(n, 3);
  if (!mic || mic->info.type != UAC_STREAM_RX)
    fail("the webcam's interface 3 is not a capture interface");
  check("webcam: capture 16000 Hz mono", choose_alt(mic->alts, mic->info.iface_alt_num, 16000, 16, 1, 0), 1);
  check("webcam: capture setting is 2 channels", mic->alts[0].channels, 2);
  check("webcam: capture 48000 Hz", choose_alt(mic->alts, mic->info.iface_alt_num, 48000, 16, 1, 0), 0);
  desc_case("a1 with an encoded setting: no output", "descriptors/0cd4_102e_ac3_tag.bin", false, {}, -1, 0);
}

static void test_offers() {
  int n = load_descriptor("descriptors/0bda_4f25.bin", true, g_ifaces, 8);
  const desc_iface *d = find(n, 4);
  if (!d)
    fail("the CA7 has no interface 4");
  Offers o = other_offers(d->alts, d->info.iface_alt_num, 48000, 16);
  check("offers: ca7 bit count", o.bits_count, 1);
  check("offers: ca7 bits", o.bits[0], 24);
  check("offers: ca7 rate count", o.rate_count, 3);
  check("offers: ca7 rate 1", o.rates[0], 44100);
  check("offers: ca7 rate 2", o.rates[1], 88200);
  check("offers: ca7 rate 3", o.rates[2], 96000);
  n = load_descriptor("descriptors/0cd4_102e.bin", false, g_ifaces, 8);
  d = find(n, 2);
  if (!d)
    fail("the A1 has no interface 2");
  o = other_offers(d->alts, d->info.iface_alt_num, 48000, 16);
  check("offers: a1 bit count", o.bits_count, 0);
  check("offers: a1 rate count", o.rate_count, 1);
  check("offers: a1 rate", o.rates[0], 44100);
  std::vector<uac_host_dev_alt_param_t> many(32, alt(0, 0, 0));
  many[31] = alt(2, 3, 24, {96000});
  o = other_offers(many.data(), many.size(), 48000, 16);
  check("offers: ignores setting 32", o.bits_count + o.rate_count, 0);
}

int main() {
  test_alts();
  test_output();
  test_kinds();
  test_descriptors();
  test_offers();
  printf("PASS\n");
  return 0;
}

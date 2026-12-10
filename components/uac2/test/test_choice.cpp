// Tests the choice of output and alternate setting (components/usb_audio/format_choice.h), on hand-written settings and
// on saved descriptors replayed through the driver copy.
// Usage: test_choice, from the test directory

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <vector>

#include "choice_desc.h"
#include "convert.h"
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
  alt_case("alt: 8-bit wish, other channel count", {alt(2, 1, 8)}, 48000, 8, 1, 0);
  alt_case("alt: 8-bit wish, other channel count, mono setting", {alt(1, 1, 8)}, 48000, 8, 2, 0);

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
  desc_case("startech: automatic", "descriptors/0d8c_0102.bin", false, {}, 1, 2, 2, 2);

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
  const int startech = load_descriptor("descriptors/0d8c_0102.bin", false, g_ifaces, 8);
  const desc_iface *capture = find(startech, 2);
  if (!capture || capture->info.type != UAC_STREAM_RX)
    fail("the StarTech's interface 2 is not a capture interface");
  check("startech: capture 48000 Hz", choose_alt(capture->alts, capture->info.iface_alt_num, 48000, 16, 2, 0), 1);
  desc_case("a1 with an encoded setting: no output", "descriptors/0cd4_102e_ac3_tag.bin", false, {}, -1, 0);
  // Written by bad_descriptors.py before run.sh runs this
  desc_case("startech with an encoded setting 2: automatic", "/tmp/bad/startech_ac3.bin", false, {}, 1, 5, 2, 2);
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

// Converts `in` and compares the bytes written and the count. Bytes past the output must stay untouched.
static void check_convert(const char *name, uint8_t src_bytes, uint8_t src_channels, std::vector<uint8_t> in,
                          uint8_t dst_bytes, uint8_t dst_channels, const std::vector<uint8_t> &want,
                          bool in_place = false) {
  size_t frames = in.size() / (src_bytes * src_channels);
  std::vector<uint8_t> buf(in);
  buf.resize(std::max(in.size(), want.size()) + 4, 0xEE);
  std::vector<uint8_t> out(want.size() + 4, 0xEE);
  uint8_t *dst = in_place ? buf.data() : out.data();
  size_t n = convert_frames(buf.data(), src_bytes, src_channels, dst, dst_bytes, dst_channels, frames);
  if (n != want.size())
    fail("%s: wrote %zu bytes, expected %zu", name, n, want.size());
  for (size_t i = 0; i < want.size(); i++) {
    if (dst[i] != want[i])
      fail("%s: byte %zu is 0x%02X, expected 0x%02X", name, i, dst[i], want[i]);
  }
  if (!in_place && out[want.size()] != 0xEE)
    fail("%s: wrote past the output", name);
  printf("ok: %s\n", name);
}

static void test_convert() {
  check_convert("convert: 16 to 24 stereo", 2, 2, {0x34, 0x12, 0xCD, 0xAB}, 3, 2, {0x00, 0x34, 0x12, 0x00, 0xCD, 0xAB});
  check_convert("convert: 16 to 32 stereo", 2, 2, {0x34, 0x12, 0xCD, 0xAB}, 4, 2,
                {0x00, 0x00, 0x34, 0x12, 0x00, 0x00, 0xCD, 0xAB});
  check_convert("convert: 24 to 16 stereo", 3, 2, {0x56, 0x34, 0x12, 0x01, 0xEF, 0xCD}, 2, 2, {0x34, 0x12, 0xEF, 0xCD});
  check_convert("convert: stereo to mono", 2, 2, {0xE8, 0x03, 0x30, 0xF8}, 2, 1, {0x0C, 0xFE});
  check_convert("convert: mono floor, positive", 2, 2, {0x01, 0x00, 0x02, 0x00}, 2, 1, {0x01, 0x00});
  check_convert("convert: mono floor, negative", 2, 2, {0xFF, 0xFF, 0xFE, 0xFF}, 2, 1, {0xFE, 0xFF});
  check_convert("convert: mono no overflow, 16-bit", 2, 2, {0xFF, 0x7F, 0xFF, 0x7F}, 2, 1, {0xFF, 0x7F});
  check_convert("convert: mono no overflow, 32-bit", 4, 2, {0xFF, 0xFF, 0xFF, 0x7F, 0xFF, 0xFF, 0xFF, 0x7F}, 4, 1,
                {0xFF, 0xFF, 0xFF, 0x7F});
  check_convert("convert: mono to stereo", 2, 1, {0x34, 0x12}, 2, 2, {0x34, 0x12, 0x34, 0x12});
  check_convert("convert: both at once", 2, 2, {0xE8, 0x03, 0x30, 0xF8}, 4, 1, {0x00, 0x00, 0x0C, 0xFE});
  std::vector<uint8_t> same = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
  check_convert("convert: equal formats", 3, 2, same, 3, 2, same);
  check_convert("convert: in place", 3, 2, {0x56, 0x34, 0x12, 0x01, 0xEF, 0xCD}, 2, 2, {0x34, 0x12, 0xEF, 0xCD}, true);

  const uint8_t in[8] = {1, 2, 3, 4, 5, 6, 7, 8};
  const uint8_t sizes[][4] = {{1, 2, 2, 2}, {2, 2, 5, 2}, {0, 2, 2, 2}, {2, 3, 2, 2}, {2, 2, 2, 0}, {2, 2, 2, 3}};
  for (const auto &s : sizes) {
    uint8_t out[16];
    memset(out, 0xEE, sizeof(out));
    if (convert_frames(in, s[0], s[1], out, s[2], s[3], 2) != 0 || out[0] != 0xEE || out[15] != 0xEE)
      fail("convert: unsupported sizes write nothing: %u bytes x %u ch to %u bytes x %u ch", s[0], s[1], s[2], s[3]);
  }
  printf("ok: convert: unsupported sizes write nothing\n");
}

int main() {
  test_alts();
  test_output();
  test_kinds();
  test_descriptors();
  test_offers();
  test_convert();
  printf("PASS\n");
  return 0;
}

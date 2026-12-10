"""Write configuration descriptors that are broken or changed on purpose, for run.sh, into OUTDIR.

Each is made from a saved one in descriptors/ by the edits named in its comment. The configuration descriptor's
wTotalLength is always set to the file size.
Usage: bad_descriptors.py OUTDIR
"""

import sys
from pathlib import Path

HERE = Path(__file__).parent
AUDIO_CONTROL_HEADER = (0x24, 0x01)


def load(name):
    """The descriptors of descriptors/NAME.bin, one bytearray each."""
    raw = (HERE / "descriptors" / f"{name}.bin").read_bytes()
    descs, i = [], 0
    while i < len(raw):
        descs.append(bytearray(raw[i : i + raw[i]]))
        i += raw[i]
    return descs


def where(descs, *key, after=0):
    """Index of the first descriptor from index AFTER on whose bytes from bDescriptorType on start with KEY."""
    return next(i for i in range(after, len(descs)) if tuple(descs[i][1 : 1 + len(key)]) == key)


def offset(descs, index):
    return sum(len(d) for d in descs[:index])


def interface(descs, number, alt):
    return where(descs, 0x04, number, alt)


def ac_end(descs):
    """Index of the first descriptor after the AudioControl block (the class-specific descriptors from the header on)."""
    start = where(descs, *AUDIO_CONTROL_HEADER)
    return next(i for i in range(start, len(descs)) if descs[i][1] != 0x24)


def set_ac_total(descs, total):
    """Set the AudioControl header's wTotalLength, which UAC 2.0 places one byte later."""
    header = descs[where(descs, *AUDIO_CONTROL_HEADER)]
    at = 6 if header[3:5] == b"\x00\x02" else 5
    header[at : at + 2] = total.to_bytes(2, "little")


def fix_ac_total(descs, cut=0):
    """Set the AudioControl wTotalLength to the block's length, less CUT bytes."""
    start = where(descs, *AUDIO_CONTROL_HEADER)
    set_ac_total(descs, offset(descs, ac_end(descs)) - offset(descs, start) - cut)


def to_ac_end(descs, index, desc=None):
    """Move the descriptor at INDEX, or DESC in its place, to the end of the AudioControl block."""
    old = descs.pop(index)
    descs.insert(ac_end(descs), desc if desc is not None else old)


def shorten(desc, length):
    """Make DESC a real LENGTH bytes long: bLength and the bytes both change."""
    del desc[length:]
    desc[0] = length


def write(outdir, name, descs, cut=None):
    raw = bytearray(b"".join(descs)[:cut])
    raw[2:4] = len(raw).to_bytes(2, "little")
    (outdir / f"{name}.bin").write_bytes(raw)


def main():
    out = Path(sys.argv[1])
    out.mkdir(parents=True, exist_ok=True)
    a1 = lambda: load("0cd4_102e")  # Beosound A1, UAC 1.0: microphone interface 1, speaker interface 2
    ca7 = lambda: load("0bda_4f25")  # CA7, UAC 2.0: speaker interfaces 3 and 4

    # The AudioControl interface and its class-specific descriptors moved to the end
    d = a1()
    start, end = interface(d, 0, 0), interface(d, 1, 0)
    write(out, "ac_last", d[:start] + d[end:] + d[start:end])

    # AudioControl wTotalLength one more than what is left of the configuration descriptor
    d = a1()
    set_ac_total(d, sum(map(len, d)) - offset(d, where(d, *AUDIO_CONTROL_HEADER)) + 1)
    write(out, "ac_len_long", d)

    # AudioControl wTotalLength 4
    d = a1()
    set_ac_total(d, 4)
    write(out, "ac_len_short", d)

    # AudioControl header bLength 4
    d = a1()
    d[where(d, *AUDIO_CONTROL_HEADER)][0] = 4
    write(out, "ac_header_short", d)

    # Cut 5 bytes into the AudioControl header
    d = a1()
    write(out, "ac_header_cut", d, cut=offset(d, where(d, *AUDIO_CONTROL_HEADER)) + 5)

    # The microphone's output terminal 6 moved to the end of the AudioControl block, which is cut to keep 5 of its bytes
    d = a1()
    to_ac_end(d, where(d, 0x24, 0x03, 6))
    fix_ac_total(d, cut=4)
    write(out, "ot_cut", d)

    # The same with output terminal 6 a real 5 bytes, all inside the block
    d = a1()
    to_ac_end(d, where(d, 0x24, 0x03, 6))
    shorten(d[ac_end(d) - 1], 5)
    fix_ac_total(d)
    write(out, "ot_short", d)

    # The speaker's feature unit 2 moved to the end of the AudioControl block, which is cut to keep 4 of its bytes
    d = a1()
    to_ac_end(d, where(d, 0x24, 0x06, 2))
    fix_ac_total(d, cut=9)
    write(out, "fu_cut", d)

    # The same with feature unit 2 a real 5 bytes, all inside the block
    d = a1()
    to_ac_end(d, where(d, 0x24, 0x06, 2))
    shorten(d[ac_end(d) - 1], 5)
    fix_ac_total(d)
    write(out, "fu_short", d)

    # The speaker's output terminal 3, last in the AudioControl block, replaced by a 6-byte selector unit (then a mixer
    # unit) with bNrInPins 255 whose only source in bLength is not unit 2
    for name, subtype in (("selector_pins", 0x05), ("mixer_pins", 0x04)):
        d = a1()
        to_ac_end(d, where(d, 0x24, 0x03, 3), bytearray([6, 0x24, subtype, 7, 255, 9]))
        fix_ac_total(d)
        write(out, name, d)

    # The microphone's feature unit 5 replaced by a 5-byte selector unit 5, moved to the end of the AudioControl block
    d = a1()
    to_ac_end(d, where(d, 0x24, 0x06, 5), bytearray([5, 0x24, 0x05, 5, 1]))
    fix_ac_total(d)
    write(out, "selector_short", d)

    # The speaker's feature unit 2 replaced by a selector unit 2 whose sources are unit 1 and itself: the playback
    # chain from terminal 1 loops on unit 2
    d = a1()
    d[where(d, 0x24, 0x06, 2)] = bytearray([8, 0x24, 0x05, 2, 2, 1, 2, 0])
    fix_ac_total(d)
    write(out, "cycle_playback", d)

    # The microphone's feature unit 5 replaced by a selector unit 5 whose first source is itself: the capture chain
    # from terminal 6 loops on unit 5
    d = a1()
    d[where(d, 0x24, 0x06, 5)] = bytearray([7, 0x24, 0x05, 5, 1, 5, 0])
    fix_ac_total(d)
    write(out, "cycle_capture", d)

    # A 2-byte class-specific interface descriptor ending the configuration descriptor: after the AudioControl
    # descriptors of ac_last, after the A1 speaker's last setting (the HID interfaces cut), and after the CA7's last
    # setting (its HID interface cut)
    d = a1()
    start, end = interface(d, 0, 0), interface(d, 1, 0)
    write(out, "ac_cs_2byte", d[:start] + d[end:] + d[start:end] + [bytearray([2, 0x24])])
    d = a1()
    write(out, "as_cs_2byte", d[: interface(d, 3, 0)] + [bytearray([2, 0x24])])
    d = ca7()
    write(out, "uac2_as_cs_2byte", d[: interface(d, 5, 0)] + [bytearray([2, 0x24])])

    # ac_last ending in the first 2 bytes of a class-specific interface descriptor that claims 9
    d = a1()
    start, end = interface(d, 0, 0), interface(d, 1, 0)
    write(out, "ac_cs_cut", d[:start] + d[end:] + d[start:end] + [bytearray([9, 0x24])])

    # Clock source 6 moved to the end of the AudioControl block, which is cut to keep 5 of its 8 bytes (bmControls
    # outside), then 3 (bClockID outside)
    for name, cut in (("uac2_clock_cut", 3), ("uac2_clock_id_cut", 5)):
        d = ca7()
        to_ac_end(d, where(d, 0x24, 0x0A, 6))
        fix_ac_total(d, cut=cut)
        write(out, name, d)

    # AudioControl header bLength 7, which leaves out the second byte of the UAC 2.0 wTotalLength
    d = ca7()
    d[where(d, *AUDIO_CONTROL_HEADER)][0] = 7
    write(out, "uac2_header_short", d)

    # Cut 6 bytes into the AS_GENERAL descriptor of the last setting
    d = ca7()
    write(out, "uac2_as_cut", d, cut=offset(d, where(d, 0x24, 0x01, after=interface(d, 4, 14))) + 6)

    # Setting 0 of the speaker interface removed
    d = a1()
    del d[interface(d, 2, 0)]
    write(out, "no_alt0", d)

    # Cut right after setting 0 of the last AudioStreaming interface
    d = a1()
    write(out, "as_alt0_only_last", d, cut=offset(d, interface(d, 2, 0) + 1))

    # Setting 1 of the speaker interface and its descriptors removed: setting 0 is followed by the HID interface 3,
    # whose endpoint is IN
    d = a1()
    del d[interface(d, 2, 1) : interface(d, 3, 0)]
    write(out, "as_alt0_only_next", d)

    # The speaker's AS_GENERAL a real 6 bytes
    d = a1()
    shorten(d[where(d, 0x24, 0x01, after=interface(d, 2, 1))], 6)
    write(out, "as_general_short", d)

    # The speaker's Type I FORMAT_TYPE a real 7 bytes, without bSamFreqType
    d = a1()
    shorten(d[where(d, 0x24, 0x02, after=interface(d, 2, 1))], 7)
    write(out, "type1_short", d)

    # The speaker's FORMAT_TYPE with bLength 3, and the descriptor cut after those 3 bytes
    d = a1()
    fmt = where(d, 0x24, 0x02, after=interface(d, 2, 1))
    d[fmt][0] = 3
    write(out, "format_type_short", d, cut=offset(d, fmt) + 3)

    # The speaker's bSamFreqType one higher, bLength unchanged
    d = a1()
    d[where(d, 0x24, 0x02, after=interface(d, 2, 1))][7] += 1
    write(out, "type1_rates_cut", d)

    # The speaker's bSamFreqType 0 (a range), the FORMAT_TYPE a real 11 bytes: only the lower limit inside
    d = a1()
    fmt = d[where(d, 0x24, 0x02, after=interface(d, 2, 1))]
    fmt[7] = 0
    shorten(fmt, 11)
    write(out, "type1_range_short", d)

    # Cut 6 bytes into the speaker's endpoint descriptor, that of the last AudioStreaming setting
    d = a1()
    write(out, "ep_cut", d, cut=offset(d, where(d, 0x05, after=interface(d, 2, 1))) + 6)

    # The speaker's endpoint descriptor a real 6 bytes, without bInterval
    d = a1()
    shorten(d[where(d, 0x05, after=interface(d, 2, 1))], 6)
    write(out, "ep_short", d)

    # The microphone's class-specific endpoint descriptor a real 3 bytes, without bmAttributes
    d = a1()
    shorten(d[where(d, 0x25, after=interface(d, 1, 1))], 3)
    write(out, "cs_ep_short", d)

    # The data endpoint of the last setting of speaker interface 3 turned into an IN endpoint. The A1 has one speaker
    # setting, so this one is made from the CA7.
    d = ca7()
    d[where(d, 0x05, after=interface(d, 3, 8))][2] |= 0x80
    write(out, "mixed_direction", d)

    # The speaker's standard and class-specific endpoint descriptors removed
    d = a1()
    first, last = interface(d, 2, 1), interface(d, 3, 0)
    d = d[:first] + [x for x in d[first:last] if x[1] not in (0x05, 0x25)] + d[last:]
    write(out, "no_endpoint", d)

    # Not broken: the StarTech's speaker setting 2, the one chosen for 48000 Hz 16-bit stereo, with format tag 0x2001
    # (AC-3), beside its PCM settings
    d = load("0d8c_0102")
    d[where(d, 0x24, 0x01, after=interface(d, 1, 2))][5:7] = (0x2001).to_bytes(2, "little")
    write(out, "startech_ac3", d)


main()

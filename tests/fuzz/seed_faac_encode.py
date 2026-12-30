#!/usr/bin/env python3
"""Seed fuzz_faac_encode's parameter header and PCM chunks with valid PS streams."""

import math
from pathlib import Path
import random
import struct
import sys


# The byte after the 12-byte header picks drc_profile (low 3 bits) and the
# level (high 5 bits; 31 keeps the default -23 LUFS).
def drc(profile=0):
    return bytes([(31 << 3) | profile])


def main():
    corpus = Path(sys.argv[1])
    # Stereo 48 kHz, 16-bit PCM: correlated and antiphase material exercise
    # both the ordinary downmix and the spectral carrier.
    for name, rate_per_channel, cbr, phase in (
        ("ps-low", 6000, False, 1),
        ("ps-cbr", 8000, True, -1),
    ):
        target = corpus / name
        if target.exists():
            continue
        # Header format is consumed by fuzz_faac_encode.c: object selector 3 is
        # HE-AAC v2, input selector 1 is 16-bit PCM, rate selector 8 is 48 kHz,
        # rate-control selector 1 is VBR and 2 is CBR.
        flags = (3 << 2) | (1 << 12) | ((2 if cbr else 1) << 17)
        # bit_rate is whole-stream; the non-CBR seed rides VBR with bit_rate 0.
        header = struct.pack(">IBBHHH", flags, 8, 1,
                             0 if not cbr else rate_per_channel // 2,
                             0,
                             100 if not cbr else 0)
        chunks = bytearray()
        for frame in range(8):
            chunks.extend(struct.pack(">H", 4096))
            for i in range(2048):
                sample = int(8000 * math.sin(2 * math.pi * 1000 * (frame * 2048 + i) / 48000))
                chunks.extend(struct.pack("<hh", sample, phase * sample))
        target.write_bytes(header + drc() + chunks)

    # USAC with parametric stereo, with SBR and without; bit 31 with
    # object selector 0 is USAC and the bitrate field counts in fours.
    for name, rate in (("usac-ps", 16000), ("usac-sbr", 32000), ("usac-core", 128000)):
        target = corpus / name
        if target.exists():
            continue
        header = struct.pack(">IBBHHH", (1 << 31) | (1 << 12), 8, 1, rate // 4, 0, 0)
        chunks = bytearray()
        for frame in range(8):
            chunks.extend(struct.pack(">H", 4096))
            for i in range(2048):
                sample = int(8000 * math.sin(2 * math.pi * 1000 * (frame * 2048 + i) / 48000))
                chunks.extend(struct.pack("<hh", sample, i % 512 * 20))
        target.write_bytes(header + drc() + chunks)

    # USAC on music-like input: a chord with clicks and noise, partly shared by the
    # channels. Joint stereo (selector 3), TNS.
    for name, rate_index, channels, rate, shared in (
        ("usac-stereo-core", 8, 2, 128000, 0.6), ("usac-stereo-sbr", 8, 2, 40000, 0.6),
        ("usac-stereo-ps", 8, 2, 16000, 0.3),
        ("usac-speech-16k", 3, 1, 16000, 1.0), ("usac-speech-24k", 5, 1, 32000, 1.0),
    ):
        target = corpus / name
        if target.exists():
            continue
        flags = (1 << 31) | (1 << 12) | (1 << 8) | (3 << 4) | (2 << 17)
        header = struct.pack(">IBBHHH", flags, rate_index, channels - 1, rate // 4, 0, 0)
        noise = random.Random(1)
        chunks = bytearray()
        for frame in range(32768 // (2048 * channels)):
            chunks.extend(struct.pack(">H", 2048 * channels))
            for i in range(frame * 2048, (frame + 1) * 2048):
                loud = 1.0 if i // 3000 % 3 else 0.05
                common = sum(math.sin(2 * math.pi * f * i / 48000) for f in (150, 440, 1870)) * 3000 + 20000 * (i % 200 == 0)
                chunks.extend(struct.pack("<%dh" % channels, *(int(loud * max(-32000, min(32000,
                    shared * common + (1 - shared) * noise.uniform(-12000, 12000)))) for _ in range(channels))))
        target.write_bytes(header + drc() + chunks)

    # AAC on the same kind of input: coarse bands in long blocks and around clicks,
    # joint stereo, TNS. Object selector 2 is HE-AAC, 1 is LC.
    for name, selector, rate, size in (
        ("lc-music", 1, 96000, 1024), ("lc-music-low", 1, 48000, 1024), ("he-music", 2, 32000, 2048),
    ):
        target = corpus / name
        if target.exists():
            continue
        flags = (selector << 2) | (1 << 12) | (1 << 8) | (3 << 4) | (2 << 17)
        header = struct.pack(">IBBHHH", flags, 8, 1, rate // 4, 0, 0)
        noise = random.Random(1)
        chunks = bytearray()
        for frame in range(16384 // size):
            chunks.extend(struct.pack(">H", 2 * size))
            for i in range(frame * size, (frame + 1) * size):
                click = 20000 if i % 5000 < 8 else 0
                common = sum(math.sin(2 * math.pi * f * i / 48000) for f in (150, 440, 1870)) * 3000 + click
                chunks.extend(struct.pack("<hh", *(int(max(-32000, min(32000,
                    0.6 * common + 0.4 * noise.uniform(-12000, 12000)))) for _ in range(2))))
        target.write_bytes(header + drc() + chunks)

    # USAC with gains: a tone that turns quiet and loud again, in every core mode
    # and, for the reservoir, at a constant rate.
    for name, rate_index, channels, rate, cbr, profile in (
        ("usac-drc-ps", 8, 2, 16000, False, 5), ("usac-drc-sbr", 8, 1, 24000, True, 3),
        ("usac-drc-core", 8, 2, 128000, True, 1), ("usac-drc-speech", 3, 1, 16000, True, 5),
    ):
        target = corpus / name
        if target.exists():
            continue
        flags = (1 << 31) | (1 << 12) | ((2 if cbr else 0) << 17)
        header = struct.pack(">IBBHHH", flags, rate_index, channels - 1, rate // 4, 0, 0)
        chunks = bytearray()
        for frame in range(24):
            amp = 300 if 8 <= frame < 16 else 20000
            chunks.extend(struct.pack(">H", 2048 * channels))
            for i in range(2048):
                sample = int(amp * math.sin(2 * math.pi * 997 * (frame * 2048 + i) / 48000))
                chunks.extend(struct.pack("<h", sample) * channels)
        target.write_bytes(header + drc(profile) + chunks)

    # Eight channels are the PCE layout: ADTS frames carry the PCE in the first
    # frame and the ASC carries it for raw streams.
    for name, stream_format in (("lc-8ch-adts", 1), ("lc-8ch-raw", 0)):
        target = corpus / name
        if target.exists():
            continue
        flags = (1 << 2) | (stream_format << 10) | (1 << 12) | (1 << 17)
        header = struct.pack(">IBBHHH", flags, 8, 8, 0, 0, 100)
        chunks = bytearray()
        for frame in range(2):
            chunks.extend(struct.pack(">H", 1024 * 8))
            for i in range(1024 * 8):
                sample = int(12000 * math.sin(2 * math.pi * 440 * (frame * 1024 + i) / 48000))
                chunks.extend(struct.pack("<h", sample))
        target.write_bytes(header + drc() + chunks)

    # The named PCE layouts: channel_layout sits in flag bits 7, 28 and 31, and
    # the harness sets the channel count to match.
    for layout in range(2, 8):
        target = corpus / f"lc-layout{layout}"
        if target.exists():
            continue
        flags = ((1 << 2) | (1 << 10) | (1 << 12) | (1 << 17) |
                 ((layout & 1) << 7) | ((layout >> 1 & 1) << 28) | ((layout >> 2 & 1) << 31))
        header = struct.pack(">IBBHHH", flags, 8, 0, 0, 0, 100)
        chunk = struct.pack(">H", 4096) + struct.pack("<h", 6000) * 2048
        target.write_bytes(header + drc() + chunk * 2)

    # 5.1.2 has a selector of its own and no ADTS form.
    target = corpus / "lc-5.1.2"
    if not target.exists():
        flags = (1 << 2) | (1 << 12) | (1 << 17) | (14 << 24)
        header = struct.pack(">IBBHHH", flags, 8, 0, 0, 0, 100)
        chunk = struct.pack(">H", 8192) + struct.pack("<h", 6000) * 4096
        target.write_bytes(header + drc() + chunk * 2)

    # One seed per DRC profile so the analyzer and the fill element are always
    # replayed: stereo 48 kHz LC with a loud-then-quiet tone.
    for profile in range(1, 6):
        target = corpus / ("drc-%d" % profile)
        if target.exists():
            continue
        header = struct.pack(">IBBHHH", (1 << 2) | (1 << 12) | (1 << 17), 8, 2, 0, 0, 100)
        chunks = bytearray()
        for frame in range(24):
            amp = 20000 if frame < 12 else 500
            chunks.extend(struct.pack(">H", 2048))
            for i in range(1024):
                sample = int(amp * math.sin(2 * math.pi * 997 * (frame * 1024 + i) / 48000))
                chunks.extend(struct.pack("<hh", sample, sample))
        target.write_bytes(header + drc(profile) + chunks)


if __name__ == "__main__":
    main()

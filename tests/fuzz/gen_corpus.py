#!/usr/bin/env python3
# Writes the seed corpus for the fuzz harnesses into <outdir>/<harness>/.
# Encoder-derived seeds need the faac CLI. Add past crash reproducers below as
# byte literals.
# usage: gen_corpus.py <outdir> <stamp> [faac-binary max-channels encoder-usac]
import math
import random
import subprocess
import sys
import tempfile
from pathlib import Path

here = Path(__file__).resolve().parent
out = Path(sys.argv[1])
stamp = Path(sys.argv[2])
faac = sys.argv[3] if len(sys.argv) > 3 else None
max_channels = int(sys.argv[4]) if len(sys.argv) > 4 else 2
encoder_usac = len(sys.argv) > 5 and sys.argv[5] == 'true'

names = ['faad_adts', 'faad_elements', 'faad_raw960', 'faac_encode', 'faac_faad_pce', 'faac_faad_usac',
         'faam_demux', 'faam_tags', 'faam_roundtrip', 'faam_annexb',
         'faad_mp4', 'frontend_wav', 'frontend_adts_header', 'frontend_avcc', 'faar_resampler']
for n in names:
    (out / n).mkdir(parents=True, exist_ok=True)


def put(harness, name, data):
    (out / harness / name).write_bytes(data)


def box(name, *body):
    data = b''.join(body)
    return (8 + len(data)).to_bytes(4, 'big') + name + data


def words(*values):
    return b''.join(v.to_bytes(4, 'big') for v in values)


def with_mvex(m4a):
    # A trailing mvex marks the file fragmented; builds without fragment
    # support must reject it cleanly instead of misparsing the rest.
    pos, moov = 0, None
    while pos + 8 <= len(m4a):
        size = int.from_bytes(m4a[pos:pos + 4], 'big')
        if m4a[pos + 4:pos + 8] == b'moov':
            moov = pos
        if size < 8:
            break
        pos += size
    if moov is None or moov + int.from_bytes(m4a[moov:moov + 4], 'big') != len(m4a):
        sys.exit('seed layout changed: moov is not the last box')
    trex = (32).to_bytes(4, 'big') + b'trex' + bytes(4) + (1).to_bytes(4, 'big') + bytes(16)
    mvex = (8 + len(trex)).to_bytes(4, 'big') + b'mvex' + trex
    size = int.from_bytes(m4a[moov:moov + 4], 'big') + len(mvex)
    return m4a[:moov] + size.to_bytes(4, 'big') + m4a[moov + 4:] + mvex


def faststart(m4a, open_ended=False):
    """m4a with its moov first, its chunk offsets moved, and optionally an mdat of size 0."""
    boxes, pos = {}, 0
    while pos + 8 <= len(m4a):
        size = int.from_bytes(m4a[pos:pos + 4], 'big')
        boxes[m4a[pos + 4:pos + 8]] = (pos, m4a[pos:pos + size])
        pos += size
    ftyp, moov, (at, mdat) = boxes[b'ftyp'][1], bytearray(boxes[b'moov'][1]), boxes[b'mdat']
    delta = len(ftyp) + len(moov) - at
    stco = moov.index(b'stco') + 4
    for i in range(int.from_bytes(moov[stco + 4:stco + 8], 'big')):
        o = stco + 8 + 4 * i
        moov[o:o + 4] = (int.from_bytes(moov[o:o + 4], 'big') + delta).to_bytes(4, 'big')
    return ftyp + bytes(moov) + (bytes(4) + mdat[4:] if open_ended else mdat)


def encode(tmp, name, pcm, *args, channels=None):
    path = Path(tmp) / name
    channels = channels or min(2, max_channels)
    r = subprocess.run([faac, '-P', '-C', str(channels), *args, '-o', str(path), '-'],
                       input=pcm, capture_output=True)
    if r.returncode != 0:
        sys.exit('faac failed for %s: %s' % (name, r.stderr.decode(errors='replace')))
    return path.read_bytes()


subprocess.run([sys.executable, str(here / 'seed_faac_encode.py'),
                str(out / 'faac_encode')], check=True)

put('faac_faad_pce', 'seed_8ch', b'\x01\x03' + b'A' * 4096)
put('faac_faad_pce', 'seed_8ch_raw', b'\x05\x03' + b'B' * 4096)
put('faac_faad_pce', 'seed_6ch', b'\x02\x03' + b'C' * 4096)
# Must outgrow the splitter's initial buffer to reach its growth path.
put('faam_annexb', 'large_sample', b'\x00\x00\x00\x01\x65' + b'A' * 200000)
# Minimal 16-bit mono PCM header with an empty data chunk.
put('frontend_wav', 'seed_empty.wav',
    b'RIFF\x24\x00\x00\x00WAVEfmt \x10\x00\x00\x00\x01\x00\x01\x00'
    b'\x40\x1f\x00\x00\x80\x3e\x00\x00\x02\x00\x10\x00data\x00\x00\x00\x00')
put('faar_resampler', 'seed_zeros', bytes(256))


def bursts(frames, channels, shared):
    # 16-bit noise that switches between loud and quiet; shared is what the channels
    # have in common.
    rng = random.Random(1)
    out = bytearray()
    for i in range(frames):
        amp = 9000 if i // 2500 % 3 else 200
        common = shared * rng.uniform(-1, 1)
        for _ in range(channels):
            out += int(amp * (common + (1 - shared) * rng.uniform(-1, 1))).to_bytes(2, 'little', signed=True)
    return bytes(out)


def notes(frames, right, click):
    # 750 and 1500 Hz, the right channel at another level.
    out = bytearray()
    for i in range(frames):
        v = 6000 * (math.sin(math.pi * i / 32) + math.sin(math.pi * i / 16)) + 4000 * (click and i % 1024 < 8)
        out += int(v).to_bytes(2, 'little', signed=True) + int(right * v).to_bytes(2, 'little', signed=True)
    return bytes(out)


# Two bytes for the mode, rate, channels and bitrate, then PCM.
if max_channels >= 2:
    for name, head in (('core', b'\x49\x3f'), ('sbr', b'\x09\x12'), ('ps', b'\x09\x04')):
        put('faac_faad_usac', 'seed_' + name, head + bursts(12000, 2, 0.6))
    # Repeated: one sound at two levels, which becomes one channel, and clear tones,
    # which start SBR higher.
    put('faac_faad_usac', 'seed_one_sound', b'\x1a\x18' + notes(8192, 0.4, True))
    put('faac_faad_usac', 'seed_clear_tones', b'\x19\x20' + notes(8192, 0.9, False))
put('faac_faad_usac', 'seed_speech_16k', b'\x02\x04' + bursts(12000, 1, 1.0))
put('faac_faad_usac', 'seed_speech_24k', b'\x03\x08' + bursts(12000, 1, 1.0))

# OSS-Fuzz 590542602: a tfhd base of 2^63 with a negative trun data offset.
put('faam_demux', 'ossfuzz_590542602',
    b'\x00\x00\x00\x74moov\x00\x00\x00\x64trak\x00\x00\x00\x5ctkhd' + bytes(15) + b'\x01' +
    bytes(68) + b'\x00\x00\x00\x08mvex'
    b'\x00\x00\x00\x3cmoof\x00\x00\x00\x34traf'
    b'\x00\x00\x00\x18tfhd\x00\x00\x00\x01\x00\x00\x00\x01\x80' + bytes(7) +
    b'\x00\x00\x00\x14trun\x00\x00\x00\x01\x00\x00\x00\x01\xff\xff\xfc\x18')
# OSS-Fuzz 590497771: an overlong moov whose only tkhd-less trak names chapter track 0.
put('faam_tags', 'ossfuzz_590497771',
    b'\xff \xff   \x00\x00\x02\x64moov\x00\x00\x00\x40mvhd' + b' ' * 12 + b'\x00' + b' ' * 7 +
    b'\xff\xff\xff \xff \xff' + b' ' * 29 +
    b'\x00\x00\x02\x1ctrak\x00\x00\x00\x1ctrak' + b' ' * 20 +
    b'\x00\x00\x00\x20tref\x00\x00\x00\x0cchap')

# OSS-Fuzz 591290786: two traks with ID 1, the frames in the second. The first
# is a decodable AAC track, so the faad reader walks the file.
tkhd = box(b'tkhd', words(0, 0, 0, 1), bytes(68))
esds = box(b'esds', words(0), b'\x03\x16\x00\x00\x00\x04\x11\x40\x15', bytes(11),
           b'\x05\x02\x12\x10')
aac = box(b'trak', tkhd, box(b'mdia', box(b'hdlr', bytes(8), b'soun'), box(b'minf', box(
    b'stbl', box(b'stsd', words(0, 1), box(b'mp4a', bytes(28), esds))))))


def with_frames(chunk_offset):
    stbl = box(b'stbl', box(b'stsz', words(0, 4, 1)), box(b'stsc', words(0, 1, 1, 1, 1)),
               box(b'stco', words(0, 1, chunk_offset)))
    return box(b'moov', aac, box(b'trak', tkhd, box(b'mdia', box(b'minf', stbl))))


dup_id = with_frames(len(with_frames(0)) + 8) + box(b'mdat', bytes(4))
put('faad_mp4', 'ossfuzz_591290786', dup_id)
put('faam_demux', 'ossfuzz_591290786', dup_id)

# OSS-Fuzz 594166942: two AAC traks that both have ID 0. ID 0 never counted as
# selected, so the second trak's ASC replaced the first's. The mixed seed puts
# a valid trak after an ID 0 one; it has no samples, so it only guards against
# leaks and crashes, not against the valid trak being skipped.
aac0 = aac.replace(tkhd, box(b'tkhd', words(0, 0, 0, 0), bytes(68)))
put('faad_mp4', 'ossfuzz_594166942', box(b'moov', aac0, aac0))
put('faad_mp4', 'ossfuzz_594166942_mixed', box(b'moov', aac0, aac))

# ffmpeg's .mov muxer writes v1 sound entries whose frma and esds sit past any
# version formula; the demuxer scans the entry for the esds.
qt_payload = bytearray(28)
qt_payload[8:10] = b'\x00\x01'
qt_payload[16:18] = b'\x00\x02'
qt_payload[24:28] = (44100 << 16).to_bytes(4, 'big')
qt_payload += bytes(24) + box(b'frma', b'mp4a') + bytes(8) + esds
qt_moov = box(b'moov', box(b'trak', tkhd, box(b'mdia', box(b'minf', box(
    b'stbl', box(b'stsd', words(0, 1),
                 (8 + len(qt_payload)).to_bytes(4, 'big') + b'mp4a' + bytes(qt_payload)))))))
put('faam_demux', 'qt_mov_mp4a_scan', qt_moov)
put('faad_mp4', 'qt_mov_mp4a_scan', qt_moov)

# OSS-Fuzz 591884486: an mvex ahead of eight audio traks, so a chapter edit
# puts its text trak first.
soun = [box(b'trak', box(b'tkhd', words(0, 0, 0, i), bytes(68)),
            box(b'mdia', box(b'hdlr', bytes(8), b'soun', bytes(13)))) for i in range(1, 9)]
put('faam_tags', 'ossfuzz_591884486', b'\x01' + bytes(5) + box(
    b'moov', box(b'mvhd', words(0, 0, 0, 1000, 1000), bytes(80)), box(b'mvex'), *soun))

# xHE-AAC tracks: the mode, the frame count, then a size and that many bytes for each frame.
# The first two bits of a frame say whether it is a sync sample.
for name, mode in (('usac', 16), ('usac_late_config', 48), ('usac_fragmented', 17), ('usac_faststart', 20)):
    put('faam_roundtrip', 'seed_' + name, bytes([mode, 7]) + b''.join(
        bytes([9, 0x40 if i % 3 else 0x80 if i == 3 else 0xC0]) + bytes(9) for i in range(8)))

if faac:
    with tempfile.TemporaryDirectory() as tmp:
        m4a = encode(tmp, 's.m4a', bytes(40000), '--title', 'seed')
        adts = encode(tmp, 's.aac', bytes(40000))
        # Seven-plus-one channels exercise the PCE path in encoder and decoder.
        adts8 = m4a8 = None
        if max_channels >= 8:
            adts8 = encode(tmp, 's8.aac', bytes(300000), '-R', '48000', '-a', channels=8)
            m4a8 = encode(tmp, 's8.m4a', bytes(300000), '-R', '48000', channels=8)
        if m4a:
            for h in ('faam_demux', 'faam_roundtrip', 'faad_mp4'):
                put(h, 'seed_m4a', m4a)
            # What the harness takes off the front: options, then the key and type of an entry.
            entry = b'\x00\xa9cmt\x01'
            put('faam_tags', 'seed_m4a', entry + m4a)
            put('faam_tags', 'seed_faststart', entry + faststart(m4a))
            put('faam_tags', 'seed_open_mdat', entry + faststart(m4a, True))
            frag = with_mvex(m4a)
            for h in ('faam_demux', 'faad_mp4'):
                put(h, 'seed_mvex_m4a', frag)
            put('faam_tags', 'seed_mvex_m4a', entry + frag)
        if m4a8:
            put('faad_mp4', 'seed_8ch_m4a', m4a8)
        if encoder_usac:
            for name, rate, channels, kbps in (
                    ('core', 48000, 2, 128), ('sbr', 48000, 2, 40), ('ps', 48000, 2, 16),
                    ('speech_16k', 16000, 1, 16), ('speech_24k', 24000, 1, 32)):
                if channels <= max_channels:
                    usac_m4a = encode(
                        tmp, 'usac.m4a', bursts(rate // 4, channels, 0.6), '--overwrite', '-R', str(rate),
                        '--profile', 'usac', '-b', str(kbps), '--cbr', channels=channels)
                    for h in ('faam_demux', 'faad_mp4'):
                        put(h, 'seed_usac_' + name, usac_m4a)
        if adts:
            put('faad_adts', 'seed_adts', b'\x01' + bytes(3) + adts)
            put('frontend_adts_header', 'seed_adts', adts[:64])
        if adts8:
            pce = Path(tmp) / 'pce'
            src = Path(tmp) / 's8.aac'
            subprocess.run([sys.executable, str(here / 'seed_faad_pce.py'),
                            str(src), str(pce)], check=True)
            put('faad_adts', 'pce8_adts', (pce / 'pce8_adts').read_bytes())
            put('faad_raw960', 'pce8_raw960',
                (pce / 'pce8_raw960').read_bytes())

# A 5.1 frame, then a mono one, each behind its program config element.
surround, mono = bytes([0, 5, 0x2b, 0, 1, 9, 3, 7]), bytes([0, 5, 1, 0, 7])
put('faad_elements', 'surround', b'\x00' + surround * 2)
put('faad_elements', 'switch', b'\x00' + surround + mono + surround)

def bits(*fields):
    # (value, width) pairs, most significant bit first, zeros behind
    assert all(0 <= v < 1 << w for v, w in fields)
    text = ''.join(format(v, '0%db' % w) for v, w in fields)
    text += '0' * (-len(text) % 8)
    return int(text, 2).to_bytes(len(text) // 8, 'big')


def usac(selector, config, *frames, extensions=((0, 1),), settings=b''):
    # 48 kHz
    asc = bits((31, 5), (10, 6), (3, 4), (1, 4), (3, 5), *config, *extensions)
    return bytes([0x80 | selector, len(asc)]) + asc + settings + b''.join(
        len(f).to_bytes(2, 'little') + f for f in frames)


def usac_speech(subframes, after_speech):
    # Four speech quarters, then frequency sets that repeat the last one.
    same = [(1, 1), (15, 4), (0x36, 6)]
    fields = [(0, 3), (0, 5), (1, 1), (after_speech, 1), (0, 1)]
    for _ in range(4):
        fields.append((1, 2))
        for n in range(subframes):
            fields += [(5, 9 if n in (0, subframes - 2) and n != 1 else 6), (0, 1), (0x12345, 20), (60, 7)]
    fields += [(40, 8)] + same[1:] + (1 if after_speech else 2) * same
    return fields + [(3, 2), (7, 3), (15, 4), (0, 2)]


# A normal channel: gain, noise filling at full level, a long window without bands,
# no aliasing data.
usac_noise = [(100, 8), (7, 3), (16, 5), (0, 9), (0, 1)]
usac_frame = bits((1, 1), (0, 2), *usac_noise)
put('faad_raw960', 'usac_single', usac(
    0, [(0, 3), (1, 5), (0, 4), (0, 2), (1, 2)], usac_frame,
    bits((0, 1), (1, 1), *usac_speech(3, 0)), bits((0, 1), (1, 1), *usac_speech(3, 1)), usac_frame))
put('faad_raw960', 'usac_pair', usac(
    1, [(1, 3), (2, 5), (0, 4), (1, 2), (1, 2)], bits((1, 1), (0, 4), *usac_noise, *usac_noise),
    bits((1, 1), (2, 2), *usac_speech(4, 0), (0, 1), *usac_noise)))
# 5.1, which faac does not write.
put('faad_raw960', 'usac_surround', usac(
    0, [(1, 3), (6, 5), (3, 4), (0, 2), (1, 2), *2 * [(1, 2), (1, 2)], (2, 2)],
    *2 * [bits((1, 1), (0, 2), *usac_noise, *2 * [(0, 4), *usac_noise, *usac_noise], (100, 8), (0, 9), (0, 1))]))


# Shared TNS, before or after complex prediction, which faac does not write: a frame to
# start from, then ones that predict from the previous downmix and code the
# coefficients along time. Whatever the bits behind say is spectrum.
def usac_predicted(independent, sequence, tns_last, tail):
    is_long = sequence != 2
    window = [(sequence, 2), (1, 1), *([(8, 6)] if is_long else [(8, 4), (0x5b, 7)])]
    groups = 1 if is_long else 3
    tns = [(1, 2), (1, 1), (63, 6), (4, 4), (0, 1), (0, 1), (5, 4), (12, 4), (3, 4), (14, 4)] if is_long else \
        8 * [(1, 1), (1, 1), (15, 4), (2, 3), (1, 1), (0, 1), (5, 4), (12, 4)]
    return bits((independent, 1), (0, 2), (1, 1), (1, 1), *window, (1, 1), (3, 2), (1, 1), (tns_last, 1), (1, 1),
                *([] if independent else [(1, 1), (1, 1)]), *groups * 4 * [(4, 3), (10, 4)],
                (1, 1), (tns_last, 1), *tns, (120, 8), (7, 3), (16, 5), (0, groups * 8 - 1), *((b, 8) for b in tail))


tail = random.Random(2)
put('faad_raw960', 'usac_predicted', usac(
    1, [(1, 3), (2, 5), (0, 4), (1, 2), (1, 2)], *(
        usac_predicted(int(i % 4 == 0), (0, 1, 2, 3)[i % 4], i >> 2 & 1, tail.randbytes(60)) for i in range(64))))

# An extension element with a random access point's earlier frames, then a single.
pre_roll = bits((0, 4), (0, 2), (2, 2), *2 * [(len(usac_frame), 16), *((b, 8) for b in usac_frame)])
put('faad_raw960', 'usac_pre_roll', usac(
    0, [(1, 3), (1, 5), (1, 4), (3, 2), (3, 4), (0, 6), (0, 2), (1, 2)],
    bits((1, 1), (1, 1), (0, 1), (len(pre_roll), 8), *((b, 8) for b in pre_roll), (0, 2), *usac_noise)))

# MPEG-D DRC. A gain set with five curves: linear, spline, clipping with aligned nodes,
# constant, fading; a set for general use that needs one against clipping, one for the
# night, one that ducks. Then version 1 coefficients and a set with other characteristics.
def drc_set(number, effect, gain_set, depends, *uses):
    peak = [] if effect & 0xc00 else [(1, 1), (16, 8)]
    scaling = [(1, 1), (2, 3), (1, 1)] if effect & 0xc00 else []
    return [(number, 6), (1, 4), (0, 7), (0, 1), (effect, 16), *peak, (1, 1), (50, 6), (1, 1), (20, 6),
            *([(1, 1), (depends, 6)] if depends else [(0, 2)]), (gain_set + 1, 6), *scaling, (0, 1), *uses]


drc_use = [(1, 1), (4, 4), (12, 4), (1, 1), (0, 1), (3, 5)]
curve = [(1, 4), (5, 7)]
drc_v1 = [(0, 1), (1, 1), (1, 3), (2, 4), (0, 1),
          *2 * [(1, 1), (2, 4), (0, 1), (30, 6), (4, 4), (5, 4), (0, 1), (1, 1), (1, 2), (4, 5), (148, 8), (9, 5), (110, 8)],
          (0, 1), (1, 6), (1, 6), (0, 2), (1, 1), (0, 3), (1, 4), (1, 1), (0, 6), (1, 1), (0, 1), (0x11, 8),
          (0, 6), (0, 2)]
drc_config = bits(
    (0, 1), (0, 7), (0, 1), (1, 3), (4, 6), (1, 7), (0, 1),
    (1, 4), (0, 1), (5, 6),
    (0, 2), (1, 1), (0, 3), *curve, (0, 2), (0, 4), *curve, (2, 2), (1, 1), (0, 1), (1, 1), (0, 1), *curve,
    (3, 2), (1, 1), (0, 3), (1, 2), (1, 1), (0, 3), *curve,
    *drc_set(1, 0x20, 0, 2, *drc_use), *drc_set(2, 0x100, 2, 0, *drc_use), *drc_set(3, 1, 1, 0, *drc_use),
    *drc_set(4, 0x400, 4, 0),
    (1, 1), (2, 4), (4, 4), (sum(w for _, w in drc_v1) - 1, 8), *drc_v1, (0, 4))
drc_loudness = bits((0, 6), (1, 6), (0, 6), (0, 7), (1, 1), (640, 12), (1, 1), (650, 12), (1, 4), (3, 2),
                    (2, 4), (1, 4), (150, 8), (5, 4), (3, 2), (2, 4), (140, 8), (4, 4), (3, 2), (0, 1))
# Several nodes, one of them late for the frame before; then a single node each; then nothing.
drc_gains = [
    bits((1, 1), (1, 2), (1, 1), (0, 2), (0, 1), (40, 8), (3, 2),
         (1, 1), (1, 3), (0x18, 6), (1, 1), (0x33, 7), (1, 1), (0, 2), (3, 2), (22, 6), (0, 1), (40, 8), (3, 2), (2, 2),
         (0, 1), (1, 1), (30, 8), (0, 1), (1, 1), (100, 10), (0, 1)),
    bits((0, 1), (1, 1), (60, 8), (0, 1), (0, 9), (0, 1), (0, 1), (0, 1), (0, 1), (0, 1)), b'']
drc_frames = [bits((1, 1), (0, 2), *usac_noise, (1, 1), (0, 1), (len(g), 8), *((b, 8) for b in g)) if g
              else bits((1, 1), (0, 2), *usac_noise, (0, 1)) for g in drc_gains]


def sized(data):
    return [(len(data), 4)] if len(data) < 15 else [(15, 4), (len(data) - 15, 8)]


drc_extension = [(1, 1), (0, 2), (2, 4), *sized(drc_loudness), *((b, 8) for b in drc_loudness)]
for name, settings in (('general', b'\x7f\x7f\x5c'), ('night', b'\xff\x40\x40'), ('level', b'\x00\x00\x2c')):
    put('faad_raw960', 'usac_drc_' + name, usac(
        0x40, [(1, 3), (1, 5), (1, 4), (0, 2), (1, 2), (3, 2), (4, 4), *sized(drc_config), (0, 2),
               *((b, 8) for b in drc_config)], *2 * drc_frames, settings=settings,
        extensions=drc_extension))

# Gains made with a standard curve and applied with others: a sigmoid up, nodes down.
curves = bits(
    (0, 1), (1, 1), (1, 3), (1, 4), (0, 1),
    (1, 1), (1, 4), (0, 1), (20, 6), (4, 4), (2, 4), (0, 1),
    (1, 1), (1, 4), (1, 1), (1, 2), (9, 5), (100, 8), (9, 5), (60, 8), (0, 1),
    (1, 6), (1, 6), (0, 2), (1, 1), (0, 3), (1, 4), (0, 1), (1, 1), (1, 1), (5, 7),
    (1, 6), (1, 6), (0, 4), (1, 4), (0, 1), (0x20, 16), (1, 1), (16, 8), (0, 1), (0, 2), (0, 1), (1, 6), (0, 1),
    (1, 1), (1, 4), (1, 1), (1, 4), (0, 3))
curve_config = bits((0, 1), (0, 7), (0, 1), (0, 3), (0, 6), (1, 7), (0, 1),
                    (1, 1), (2, 4), (4, 4), (8 * len(curves) - 1, 8), *((b, 8) for b in curves), (0, 4))
curve_frames = [bits((1, 1), (0, 2), *usac_noise, (1, 1), (0, 1), (2, 8), (sign, 2), (60, 7), (0, 7)) for sign in (0, 1)]
put('faad_raw960', 'usac_drc_curves', usac(
    0x40, [(1, 3), (1, 5), (1, 4), (0, 2), (1, 2), (3, 2), (4, 4), *sized(curve_config), (0, 2),
           *((b, 8) for b in curve_config)], *2 * curve_frames,
    settings=b'\x7f\x7f\x5c', extensions=drc_extension))

# A tone with SBR, then with parametric stereo in each order of the two tools, then the
# harmonic transposer and predicted envelopes: the configuration and two frames, as
# test_usac_sbr.c writes them.
for name, *parts in (
    ('sbr_mono_4_1', 'f94e2381000b40',
     '9182b00000000003edaf2d296e021000e00000000000',
     '1182b00000000003f6d79694b7020007000000000000'),
    ('sbr_pair_8_3', 'f94e2342040b20',
     '8460a40000000003edaf2d296e841480000000007db5e5a52dc041080001c00000000e00000000000000',
     '0460a40000000003f6d79694b7420a40000000003f6d79694b7010800001c00000000e00000000000000'),
    ('stereo_1', 'f94e2362040b224000',
     '9182f000000000003edaf2d296e021003800000000033d00',
     '1182f000000000003f6d79694b702001c0000000000cf400'),
    ('stereo_2', 'f94e2382040b44400280',
     '8460ac0000000000fb6bcb4a5ba105600000000000c042001c0000000000cf40',
     '0460ac0000000000fdb5e5a52dd082b000000000023020007000000000019e80'),
    ('stereo_3', 'f94e2342040b26400280',
     '8460a40000000003edaf2d296e841480000000000c041080001c00000000e00000000000067a00',
     '0460a40000000003f6d79694b7420a400000000023010800001c00000000e00000000000033d00'),
    ('harmonic_2_1', 'f94e2361008b20',
     '9182f000000000003edaf2d296e024e8400e0000000000',
     '1182f000000000003f6d79694b709d0800700000000000'),
    ('harmonic_pair_8_3', 'f94e2342048b20',
     '8460a40000000003edaf2d296e841480000000007db5e5a52dc044e93a1080001c00000000e0000000000000',
     '0460a40000000003f6d79694b7420a40000000003f6d79694b704e93a10800001c00000000e0000000000000'),
    ('harmonic_stereo_4_1', 'f94e2382048b44400280',
     '8460ac0000000000fb6bcb4a5ba105600000000000c049d08007000000000033d0',
     '0460ac0000000000fdb5e5a52dd082b00000000002309d08001c000000000067a0'),
    ('predicted_2_1', 'f94e236100ab20',
     '9182f000000000003edaf2d296e0193ab40126a1e6c80001000498',
     '1182f000000000003f6d79694b709d5a005a25f00001000498'),
    ('predicted_4_1', 'f94e2381002b40',
     '9182b00000000003edaf2d296e02ad00126a1e6c800004001260',
     '1182b00000000003f6d79694b7168005a25f000004001260')):
    asc, *frames = map(bytes.fromhex, parts)
    put('faad_raw960', 'usac_' + name, bytes([0x80, len(asc)]) + asc + b''.join(
        len(f).to_bytes(2, 'little') + f for f in frames))

# Stereo cues in every coding, by chance: noise for cues, and for the configuration of them.
for name, asc, start, kept in (
        ('cues_1', 'f94e2362040b224000', '9182f000000000003edaf2d296e021003800000000033d00', 21),
        ('cues_2', 'f94e2382040b44400280', '8460ac0000000000fb6bcb4a5ba105600000000000c042001c0000000000cf40', 29),
        ('cues_3', 'f94e2342040b26400280', '8460a40000000003edaf2d296e841480000000000c041080001c00000000e00000000000067a00', 36)):
    for k in range(8):
        config = bytes.fromhex(asc)[:-2] + tail.randbytes(2) + bytes(2)
        put('faad_raw960', 'usac_%s_%d' % (name, k), bytes([0x80, len(config)]) + config + b''.join(
            (kept + 80).to_bytes(2, 'little') + bytes.fromhex(start)[:kept] + tail.randbytes(80) for _ in range(48)))

# Two NAL units, each behind its length.
put('frontend_avcc', 'two_nals', words(5) + b'\x65\x88\x80\x10\x20' + words(2) + b'\x41\x9a')

# A fragment whose samples all take the defaults, so its trun has no entries.
put('faam_demux', 'frag_defaults', box(
    b'moov', box(b'trak', box(b'tkhd', words(0, 0, 0, 1), bytes(68))), box(b'mvex')) + box(
    b'moof', box(b'traf', box(b'tfhd', words(0x20010, 1, 12)), box(b'trun', words(0, 5)),
                 box(b'trun', words(0, 5)))) + box(b'mdat', bytes(200)))

# libFuzzer and the replay driver both need a non-empty directory.
for n in names:
    d = out / n
    if not any(d.iterdir()):
        put(n, 'seed_empty', b'\x00')

stamp.write_text('')

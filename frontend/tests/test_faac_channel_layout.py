#!/usr/bin/env python3
# FAAC - Freeware Advanced Audio Coder
# Copyright (C) 2026 Nils Schimmelmann
#
# This library is free software; you can redistribute it and/or
# modify it under the terms of the GNU Lesser General Public
# License as published by the Free Software Foundation; either
# version 2.1 of the License, or (at your option) any later version.
#
# This library is distributed in the hope that it will be useful,
# but WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
# Lesser General Public License for more details.

"""WAVE channel mask warning and the faad -> faac layout round trip.

Usage: test_faac_channel_layout.py <faac> <faad> <max-channels> <usac: true|false>
"""
import os
import struct
import subprocess
import sys
import tempfile

import harness

WARNING = 'the WAVE channel mask'
PCM_GUID = bytes.fromhex('0100000000001000800000aa00389b71')

# (channels, mask) pairs FAAC reads without comment, and ones it warns about.
QUIET = [(3, 0x7), (4, 0x107), (5, 0x37), (5, 0x607), (6, 0x3F), (6, 0x60F), (8, 0x63F), (6, 0),
         (4, 0x33), (4, 0x603), (6, 0x137), (6, 0x707), (7, 0x13F), (7, 0x70F), (7, 0x637),
         (8, 0x560F), (8, 0x503F)]
LOUD = [(6, 0x1F7), (3, 0xB), (8, 0x3F), (8, 0x2D00F)]


def write_wav(path, channels, mask, rate=48000, frames=4800, take=None):
    """take lists which channel of the usual signal each file channel holds."""
    data = b''.join(struct.pack('<%dh' % channels, *[(i * 7 + c * 1000) % 8000 - 4000
                                                     for c in (take or range(channels))])
                    for i in range(frames))
    if mask:
        fmt = struct.pack('<HHIIHHHHI16s', 0xFFFE, channels, rate, rate * channels * 2,
                          channels * 2, 16, 22, 16, mask, PCM_GUID)
    else:
        fmt = struct.pack('<HHIIHH', 1, channels, rate, rate * channels * 2, channels * 2, 16)
    with open(path, 'wb') as f:
        f.write(b'RIFF' + struct.pack('<I', 4 + 8 + len(fmt) + 8 + len(data)) + b'WAVEfmt ')
        f.write(struct.pack('<I', len(fmt)) + fmt + b'data' + struct.pack('<I', len(data)) + data)


def encode(faac, src, dst, *extra):
    r = subprocess.run([faac, '-b', '128', *extra, '-o', dst, src], capture_output=True)
    return r.returncode, r.stderr.decode(errors='replace')


def mask_of(path):
    data = open(path, 'rb').read()
    pos = data.find(b'fmt ')
    tag = struct.unpack_from('<H', data, pos + 8)[0]
    return struct.unpack_from('<I', data, pos + 8 + 20)[0] if tag == 0xFFFE else 0


def main():
    faac, faad = sys.argv[1:3]
    max_channels = int(sys.argv[3])
    with tempfile.TemporaryDirectory() as d:
        for channels, mask in QUIET + LOUD:
            if channels > max_channels:
                continue
            src = os.path.join(d, 'in-%d-%x.wav' % (channels, mask))
            write_wav(src, channels, mask)
            rc, err = encode(faac, src, src + '.m4a')
            assert rc == 0, err
            has = WARNING in err
            assert has == ((channels, mask) in LOUD), (channels, hex(mask), err)
            if (channels, mask) in LOUD and channels >= 6:
                assert 'LFE' in err, err
                # --channels replaces the mask, so nothing is left to warn about.
                rc, err = encode(faac, src, src + '.c.m4a', '--channels', '5.1' if channels == 6 else '5.1.2')
                assert rc == 0 and WARNING not in err, err

        # Whatever faad writes for a layout, faac must read back without a warning.
        for channels, mask in ((3, 0x7), (4, 0x107), (5, 0x37), (6, 0x3F), (8, 0x63F),
                               (4, 0x33), (6, 0x137), (6, 0x707), (7, 0x13F), (7, 0x70F), (7, 0x637),
                               (8, 0x560F), (8, 0x503F)):
            if channels > max_channels:
                continue
            src = os.path.join(d, 'rt-%d-%x.wav' % (channels, mask))
            write_wav(src, channels, mask)
            # ADTS cannot signal 5.1.2.
            top = mask in (0x560F, 0x503F)
            if top:
                rc, err = encode(faac, src, src + '.aac', '-a')
                assert rc != 0 and '5.1.2' in err, err
            coded = src + ('.mp4' if top else '.aac')
            rc, err = encode(faac, src, coded, *([] if top else ['-a']))
            assert rc == 0, err
            out = src + '.dec.wav'
            r = subprocess.run([faad, '-o', out, coded], capture_output=True)
            assert r.returncode == 0, r.stderr.decode(errors='replace')
            # 6.1 and 5.1.2 are coded with their side pair as back.
            want = {0x70F: 0x13F, 0x560F: 0x503F}.get(mask, mask)
            assert mask_of(out) == want, (channels, hex(mask_of(out)))
            rc, err = encode(faac, out, out + '.m4a')
            assert rc == 0 and WARNING not in err, err

        if sys.argv[4] == 'true':
            for channels, mask in ((3, 0x7), (4, 0x107), (5, 0x37), (6, 0x3F), (7, 0x13F), (7, 0x70F),
                                   (8, 0x63F), (4, 0x33), (6, 0x137), (6, 0x707), (7, 0x637)):
                if channels > max_channels:
                    continue
                src = os.path.join(d, 'rt-%d-%x.wav' % (channels, mask))
                for profile in ('usac', 'xhe-aac'):
                    rc, err = encode(faac, src, src + '.usac.m4a', '--profile', profile)
                    assert rc != 0 and 'mono or stereo only' in err, (hex(mask), err)

        # A speaker list codes the same stream as the same audio stored in
        # WAVE order with a mask.
        for mask, names in ((0x3F, 'FC,FL,FR,BL,BR,LFE'), (0x33, 'BL,BR,FL,FR'),
                            (0x707, 'FC,FL,FR,SL,SR,BC'), (0x70F, 'FC,FL,FR,SL,SR,BC,LFE'),
                            (0x637, 'FC,FL,FR,SL,SR,BL,BR'),
                            (0x560F, 'FC,FL,FR,SL,SR,TFL,TFR,LFE')):
            speakers = names.split(',')
            if len(speakers) > max_channels:
                continue
            order = sorted(speakers, key=['FL', 'FR', 'FC', 'LFE', 'BL', 'BR', 'BC', 'SL', 'SR',
                                                  'TFL', 'TFR'].index)
            src = os.path.join(d, 'wave-%x.wav' % mask)
            write_wav(src, len(speakers), mask)
            moved = os.path.join(d, 'moved-%x.wav' % mask)
            write_wav(moved, len(speakers), 0, take=[order.index(s) for s in speakers])
            streams = []
            for path, extra in ((src, []), (moved, ['--channels', names])):
                # Raw frames carry any layout, 5.1.2 included.
                rc, err = encode(faac, path, path + '.raw', '-r', *extra)
                assert rc == 0, (names, err)
                streams.append(open(path + '.raw', 'rb').read())
            assert streams[0] == streams[1], names

        if max_channels >= 2:
            src = os.path.join(d, 'bad.wav')
            write_wav(src, 2, 0)
            for bad in ('5.1', 'FL', 'FL,FL', 'FL,XX', 'FL,FR,', 'FL,BC', ''):
                rc, err = encode(faac, src, src + '.m4a', '--channels', bad)
                assert rc != 0 and 'supported layout' in err, (bad, err)
            rc, err = encode(faac, src, src + '.m4a', '-I', '3,4')
            assert rc != 0 and '--channels' in err, err

        if max_channels >= 7:
            src = os.path.join(d, 'seven.wav')
            write_wav(src, 7, 0)
            rc, err = encode(faac, src, src + '.m4a')
            assert rc != 0 and '7 channels' in err, err
    print('ok')


if __name__ == '__main__':
    main()

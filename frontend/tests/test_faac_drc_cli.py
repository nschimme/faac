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

"""The loudness that faac --drc states: measured, given, or refused.

Usage: test_faac_drc_cli.py <faac> <faad> [aac] [xhe-aac]: the types both were built with DRC for
"""

import array
import json
import math
import os
import subprocess
import sys
import tempfile
import wave

import harness

sys.dont_write_bytecode = True
sys.path.insert(0, os.path.abspath(os.path.join(os.path.dirname(__file__), "../../tests")))
from audio_fixtures import make_wav


def test_xhe(faad, encode, stated, out):
    """xHE-AAC states the loudness only with --drc too, over a wider range."""
    def pcm(path, *options):
        subprocess.run([faad, "-q", "--overwrite", *options, "-o", out, path], check=True, capture_output=True)
        with wave.open(out) as w:
            samples = array.array("h", w.readframes(w.getnframes()))
        if sys.byteorder == "big":
            samples.byteswap()
        return samples

    def level(path, *options):
        samples = pcm(path, *options)
        middle = samples[len(samples) // 4:len(samples) * 3 // 4]
        return 10 * math.log10(sum(v * v for v in middle) / len(middle))

    # At a set bitrate the gains take their bits from the audio.
    xhe = ("--profile", "xhe-aac", "-q", "100")
    loudness, log = stated(*xhe)
    assert loudness is None and b"Loudness" not in log, (loudness, log)
    loudness, log = stated(*xhe, "--drc", "music")
    assert abs(loudness + 15.9) <= 0.4 and b"Loudness: " in log, (loudness, log)
    for value in (-57.75, 6):
        assert stated(*xhe, "--drc", "music", "--drc-ref-level", str(value))[0] == value

    # Far above its stated level the tone gets a cut, and only on request.
    plain, drc = (encode(*xhe, *o, name=n)[2] for o, n in (((), "plain.m4a"),
                  (("--drc", "speech", "--drc-ref-level", "-31"), "drc.m4a")))
    assert pcm(drc) == pcm(plain)
    full = pcm(drc, "--drc-cut", "100", "--drc-boost", "100")
    assert full != pcm(drc)
    assert pcm(drc, "--drc-effect", "night") == full
    assert pcm(drc, "--drc-effect", "night", "--drc-cut", "0") == pcm(drc)
    shift = level(drc, "--drc-target-level", "-30") - level(drc)
    assert abs(shift - 1) <= 0.1, shift


def main():
    faac, faad, *types = sys.argv[1:]
    with tempfile.TemporaryDirectory() as d:
        src = os.path.join(d, "in.wav")
        make_wav(src, 1, secs=1)
        wav = open(src, "rb").read()

        def encode(*options, pipe=False, source=src, name="out.m4a"):
            out = os.path.join(d, name)
            r = subprocess.run([faac, "--overwrite", *options, "-o", out, "-" if pipe else source],
                               input=wav if pipe else None, capture_output=True)
            return r.returncode, r.stderr, out

        def stated(*options, **kwargs):
            code, log, out = encode(*options, **kwargs)
            assert code == 0, log
            shown = subprocess.run([faad, "--json", out], check=True, capture_output=True).stdout
            return json.loads(shown)["audio"].get("drc_ref_level_dbfs"), log

        if "xhe-aac" in types:
            test_xhe(faad, encode, stated, os.path.join(d, "out.wav"))
        if "aac" not in types:
            return

        level, log = stated()
        assert level is None and b"Loudness" not in log, (level, log)

        # A 440 Hz tone at 8000 of 32768: -15.3 dB, and the filter takes 0.6 dB off.
        level, log = stated("--drc", "music")
        assert abs(level + 15.9) <= 0.4 and b"Loudness: " in log, (level, log)
        assert stated("--drc", "music", "-a", name="out.aac")[0] == level

        # Measuring goes back to the start: the same frames as with the level given.
        given = ("--drc", "music", "--drc-ref-level", str(level), "-a")
        frames = [open(encode(*o, name="same.aac")[2], "rb").read() for o in (given, ("--drc", "music", "-a"))]
        assert frames[0] == frames[1]

        assert stated("--drc", "music", "--drc-ref-level", "-23", pipe=True)[0] == -23
        code, log, _ = encode("--drc", "music", pipe=True)
        assert code == 1 and b"--drc-ref-level" in log, log
        code, log, _ = encode("--drc-ref-level", "-23")
        assert code == 1 and b"requires --drc" in log, log
        for value in ("x", "", "-32", "1", "nan"):
            code, log, _ = encode("--drc", "music", "--drc-ref-level", value)
            assert code == 1 and b"Invalid --drc-ref-level" in log, (value, log)

        # Too short to measure, so there is nothing to center the gains on.
        short = os.path.join(d, "short.wav")
        with wave.open(src) as r, wave.open(short, "wb") as w:
            w.setparams(r.getparams())
            w.writeframes(r.readframes(r.getframerate() // 5))
        level, log = stated("--drc", "music", source=short)
        assert level is None and b"too short" in log, (level, log)


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""Regression test for the faam CLI: mux correctness, strict values, overwrite
protection, metadata at mux time and in tag, chapters, gapless length.

Usage: faam_cli_test.py <faac> <faam> <faad>

Needs a faam built with -Dmuxer=true; the video checks run when the build also
has -Dmuxer-video=true and are skipped otherwise.
"""

import math
import os
import random
import re
import struct
import subprocess
import sys
import tempfile
import wave

failures = []
checks = 0


def check(cond, what):
    global checks
    checks += 1
    if not cond:
        failures.append(what)
        print("FAIL:", what)


def make_wav(path, rate=48000, secs=5):
    rnd = random.Random(1)
    with wave.open(path, "wb") as w:
        w.setnchannels(2)
        w.setsampwidth(2)
        w.setframerate(rate)
        frames = bytearray()
        for i in range(rate * secs):
            t = i / rate
            left = 8000 * math.sin(2 * math.pi * 440 * t) + 3000 * math.sin(2 * math.pi * 1234 * t) + rnd.randint(-800, 800)
            right = 8000 * math.sin(2 * math.pi * 660 * t) + 3000 * math.sin(2 * math.pi * 2345 * t) + rnd.randint(-800, 800)
            frames += struct.pack("<hh", int(left), int(right))
        w.writeframes(bytes(frames))


class Tools:
    def __init__(self, faac, faam, faad):
        self.faac, self.faam, self.faad = faac, faam, faad

    def run(self, exe, args, cwd, env=None):
        e = dict(os.environ)
        e.pop("SOURCE_DATE_EPOCH", None)
        if env:
            e.update(env)
        r = subprocess.run([exe] + list(args), cwd=cwd, env=e, capture_output=True)
        # a sanitizer build reports through stderr; an expected-failure exit code would hide it
        if re.search(rb"AddressSanitizer|runtime error:|LeakSanitizer", r.stderr):
            check(False, f"sanitizer report from {os.path.basename(exe)} {' '.join(args)}")
        return r

    def faam_run(self, args, cwd, env=None):
        return self.run(self.faam, args, cwd, env)


def boxes(buf, start=0, end=None):
    end = len(buf) if end is None else end
    pos = start
    while pos + 8 <= end:
        size, kind = struct.unpack_from(">I4s", buf, pos)
        hdr = 8
        if size == 1:
            size = struct.unpack_from(">Q", buf, pos + 8)[0]
            hdr = 16
        if size < hdr or pos + size > end:
            return
        yield kind, pos + hdr, pos + size
        pos += size


def find(buf, path, start=0, end=None):
    """Payload range of the box at path, e.g. ("moov", "trak", "mdia", "mdhd")."""
    for kind, a, b in boxes(buf, start, end):
        if kind.decode("latin1") == path[0]:
            if len(path) == 1:
                return a, b
            if path[0] == "meta":
                a += 4
            sub = find(buf, path[1:], a, b)
            if sub:
                return sub
    return None


def elst(buf):
    r = find(buf, ("moov", "trak", "edts", "elst"))
    if not r:
        return None
    return struct.unpack_from(">II", buf, r[0] + 8)  # seg_dur, media_time of entry 1


def smpb(buf):
    m = re.search(rb" 0{8} ([0-9A-F]{8}) ([0-9A-F]{8}) ([0-9A-F]{16})", buf)
    return tuple(int(x, 16) for x in m.groups()) if m else None


def mdhd_lang(buf):
    r = find(buf, ("moov", "trak", "mdia", "mdhd"))
    return struct.unpack_from(">H", buf, r[0] + 20)[0]


def mvhd_ctime(buf):
    r = find(buf, ("moov", "mvhd"))
    return struct.unpack_from(">I", buf, r[0] + 4)[0]


def stts(buf):
    r = find(buf, ("moov", "trak", "mdia", "minf", "stbl", "stts"))
    n = struct.unpack_from(">I", buf, r[0] + 4)[0]
    return [struct.unpack_from(">II", buf, r[0] + 8 + 8 * i) for i in range(n)]


def read(path):
    with open(path, "rb") as f:
        return f.read()


def wav_data_len(path):
    d = read(path)
    return len(d) - (d.index(b"data") + 8)


def info_tags(out):
    """The Metadata Tags block of `faam info`."""
    text = out.decode()
    if "Metadata Tags:" not in text:
        return ""
    part = text.split("Metadata Tags:")[1]
    return part.split("\n\n")[0]


def main():
    tools = Tools(*[os.path.abspath(p) for p in sys.argv[1:4]])
    with tempfile.TemporaryDirectory() as d:
        run_all(tools, d)
    print(f"{checks - len(failures)}/{checks} checks passed")
    if failures:
        sys.exit(1)


def no_output(d, name):
    return not os.path.exists(os.path.join(d, name))


def run_all(t, d):
    wav = os.path.join(d, "s.wav")
    make_wav(wav)
    # tiny GIF/PNG/JPEG stand-ins; only the magic bytes and size matter to the CLI
    open(os.path.join(d, "c.gif"), "wb").write(b"GIF89a" + b"\x01\x00\x01\x00\x00\x00\x00;" + b"\x00" * 8)
    open(os.path.join(d, "c.png"), "wb").write(b"\x89PNG\r\n\x1a\n" + b"\x00" * 24)
    open(os.path.join(d, "c.jpg"), "wb").write(b"\xff\xd8\xff\xe0" + b"\x00" * 24)
    open(os.path.join(d, "c.bmp"), "wb").write(b"BM" + b"\x00" * 30)

    # ADTS and faac's own .m4a for the same audio: LC and HE-AAC v1
    for name, extra in (("lc", ["-q", "100", "--object-type", "lc"]), ("he", ["-b", "48", "--object-type", "he-aac-v1"])):
        for ext, flag in (("aac", ["-a"]), ("m4a", [])):
            r = t.run(t.faac, ["-v0"] + extra + flag + ["-o", f"{name}.{ext}", "s.wav"], d)
            check(r.returncode == 0, f"faac {name}.{ext}")

    # 1. mux correctness: gapless values from faac's own file reproduce it, and a full decode matches
    for name, sbr in (("lc", []), ("he", ["--sbr-signaling", "compatible"])):
        ref = read(os.path.join(d, f"{name}.m4a"))
        sm = smpb(ref)
        check(sm is not None, f"{name}: faac iTunSMPB present")
        delay, padding, total = sm
        out = f"{name}_faam.m4a"
        r = t.faam_run(["-i", f"{name}.aac", "-o", out, "--encoder-delay", str(delay), "--padding-delay", str(padding)] + sbr, d)
        check(r.returncode == 0 and b"Successfully muxed" in r.stdout, f"{name}: mux ok")
        mine = read(os.path.join(d, out))
        check(smpb(mine) == sm, f"{name}: iTunSMPB matches faac ({smpb(mine)} vs {sm})")
        check(elst(mine) == elst(ref), f"{name}: elst matches faac ({elst(mine)} vs {elst(ref)})")
        for tag, f in (("faac", f"{name}.m4a"), ("faam", out)):
            r = t.run(t.faad, ["-q", "--overwrite", "-o", f"{name}_{tag}.wav", f], d)
            check(r.returncode == 0, f"{name}: faad decodes the {tag} file")
        check(wav_data_len(os.path.join(d, f"{name}_faac.wav")) == wav_data_len(os.path.join(d, f"{name}_faam.wav")) > 0,
              f"{name}: faad decoded length of faam file equals faac file")
        if subprocess.run(["which", "ffmpeg"], capture_output=True).returncode == 0:
            pcm = subprocess.run(["ffmpeg", "-v", "error", "-i", os.path.join(d, out), "-f", "s16le", "-"], capture_output=True)
            check(pcm.returncode == 0 and len(pcm.stdout) == total * (2 if name == "he" else 1) * 4, f"{name}: ffmpeg decodes the full length (got {len(pcm.stdout) // 4} samples)")

    # without the gapless options nothing is derived or invented
    r = t.faam_run(["-i", "lc.aac", "-o", "plain.m4a"], d)
    check(r.returncode == 0 and smpb(read(os.path.join(d, "plain.m4a"))) is None, "no delay/padding: no iTunSMPB")

    # 2. strict values: exit 1, a message on stderr, nothing left behind
    open(os.path.join(d, "garbage.aac"), "wb").write(bytes(range(256)) * 12)
    open(os.path.join(d, "empty.aac"), "wb").close()
    open(os.path.join(d, "text.aac"), "wb").write(b"not audio at all " * 50)
    # a valid first header whose frame never completes: zero frames
    open(os.path.join(d, "nofull.aac"), "wb").write(bytes((0xFF, 0xF1, 0x4C, 0x80, 0x0C, 0x00, 0xFC)) + b"\x00" * 10)
    # reserved sample-rate index 13
    open(os.path.join(d, "badsr.aac"), "wb").write(bytes((0xFF, 0xF1, 0x74, 0x80, 0x0C, 0x1F, 0xFC)) + b"\x00" * 90)
    bad_runs = {
        "garbage input": ["-i", "garbage.aac"],
        "empty input": ["-i", "empty.aac"],
        "text input": ["-i", "text.aac"],
        "no complete frame": ["-i", "nofull.aac"],
        "reserved sample rate": ["-i", "badsr.aac"],
        "missing input": ["-i", "nope.aac"],
        "unknown brand": ["-i", "lc.aac", "--brand", "mp3"],
        "bad sbr-signaling": ["-i", "lc.aac", "--sbr-signaling", "bogus"],
        "bad language": ["-i", "lc.aac", "--language", "english"],
        "short language": ["-i", "lc.aac", "--language", "en"],
        "numeric language": ["-i", "lc.aac", "--language", "e1g"],
        "negative delay": ["-i", "lc.aac", "--encoder-delay", "-1"],
        "text padding": ["-i", "lc.aac", "--padding-delay", "x"],
        "unknown codec": ["-i", "lc.aac", "--codec:0", "mp3"],
        "codec without input": ["-i", "lc.aac", "--codec:2", "aac"],
        "video without size": ["-i", "v.264"],
        "video without height": ["-i", "v.264", "--width", "320"],
        "zero width": ["-i", "v.264", "--width", "0", "--height", "240"],
        "bad fps": ["-i", "lc.aac", "--fps", "x"],
        "bad tag": ["-i", "lc.aac", "--tag", "novalue"],
        "bad track": ["-i", "lc.aac", "--track", "x"],
        "bad disc": ["-i", "lc.aac", "--disc", "x"],
        "bad genre": ["-i", "lc.aac", "--genre", "999"],
        "bad cover file": ["-i", "lc.aac", "--cover-art", "nope.png"],
        "unsupported cover": ["-i", "lc.aac", "--cover-art", "c.bmp"],
        "unknown option": ["-i", "lc.aac", "--bogus"],
    }
    sc = b"\x00\x00\x00\x01"
    open(os.path.join(d, "v.264"), "wb").write(
        sc + b"\x67\x42\x00\x1e\xda\x05\x07\xe8\x40" + sc + b"\x68\xce\x3c\x80" + sc + b"\x65\x88\x84\x00\x10" +
        b"".join(sc + b"\x41\x9a\x24\x6c\x42" for _ in range(4)))
    for what, args in bad_runs.items():
        out = "bad.m4a"
        r = t.faam_run(args + ["-o", out], d)
        check(r.returncode == 1 and r.stderr and no_output(d, out), f"{what}: exit 1, stderr, no output (rc={r.returncode})")

    # no mux success text on stdout when it failed
    r = t.faam_run(["-i", "garbage.aac", "-o", "bad.m4a"], d)
    check(b"Successfully" not in r.stdout, "failure does not print success")

    # accepted spellings
    for what, args in {"brand m4a": ["--brand", "m4a"], "brand M4B": ["--brand", "M4B"],
                       "language ENG": ["--language", "ENG"], "lang alias": ["--lang", "deu"],
                       "sbr explicit": ["--sbr-signaling", "explicit"]}.items():
        r = t.faam_run(["-i", "lc.aac", "-o", "ok.m4a", "--overwrite"] + args, d)
        check(r.returncode == 0, f"{what} accepted")
    r = t.faam_run(["-i", "lc.aac", "-o", "m4b.m4b", "--brand", "m4b"], d)
    check(r.returncode == 0 and b"M4B " in read(os.path.join(d, "m4b.m4b"))[:40], "brand m4b writes an M4B ftyp")

    # ID3v2-prefixed ADTS is accepted
    adts = read(os.path.join(d, "lc.aac"))
    open(os.path.join(d, "id3.aac"), "wb").write(b"ID3\x04\x00\x00\x00\x00\x00\x10" + b"\x00" * 16 + adts)
    r = t.faam_run(["-i", "id3.aac", "-o", "id3.m4a"], d)
    check(r.returncode == 0, "ID3v2 prefix skipped")
    check(t.faam_run(["info", "id3.m4a"], d).stdout.count(b"Total Frames: 236") == 1, "ID3v2 input muxes every frame")

    # language and creation time land in the file
    t.faam_run(["-i", "lc.aac", "-o", "lang.m4a", "--language", "DEU", "--creation-time", "1700000000"], d)
    lang = read(os.path.join(d, "lang.m4a"))
    t.run(t.faac, ["-v0", "-q", "100", "--lang", "deu", "--creation-time", "1700000000", "-o", "lang_faac.m4a", "s.wav"], d)
    check(mdhd_lang(lang) == mdhd_lang(read(os.path.join(d, "lang_faac.m4a"))), "language packs like faac")
    check(mvhd_ctime(lang) == 1700000000 + 2082844800, "creation time stored")
    r = t.faam_run(["-i", "lc.aac", "-o", "sde.m4a"], d, {"SOURCE_DATE_EPOCH": "1600000000"})
    check(mvhd_ctime(read(os.path.join(d, "sde.m4a"))) == 1600000000 + 2082844800, "SOURCE_DATE_EPOCH used when no option")
    r = t.faam_run(["-i", "lc.aac", "-o", "auto.m4a", "--creation-time", "auto"], d)
    os.utime(os.path.join(d, "lc.aac"), (1500000000, 1500000000))
    r = t.faam_run(["-i", "lc.aac", "-o", "auto.m4a", "--creation-time", "auto", "--overwrite"], d)
    check(mvhd_ctime(read(os.path.join(d, "auto.m4a"))) == 1500000000 + 2082844800, "creation-time auto is the input mtime")
    r = t.faam_run(["-i", "lc.aac", "-o", "badct.m4a", "--creation-time", "soon"], d)
    check(r.returncode == 0 and b"invalid creation time" in r.stderr and mvhd_ctime(read(os.path.join(d, "badct.m4a"))) == 0,
          "invalid creation time warns and stores 0 like faac")

    # 3. overwrite protection
    r1 = t.faam_run(["-i", "lc.aac", "-o", "ow.m4a"], d)
    before = read(os.path.join(d, "ow.m4a"))
    r2 = t.faam_run(["-i", "he.aac", "-o", "ow.m4a"], d)
    check(r1.returncode == 0 and r2.returncode == 1 and b"already exists (use --overwrite)" in r2.stderr and
          read(os.path.join(d, "ow.m4a")) == before, "mux -o refuses to overwrite and leaves the file alone")
    r3 = t.faam_run(["-i", "he.aac", "-o", "ow.m4a", "--overwrite"], d)
    check(r3.returncode == 0 and read(os.path.join(d, "ow.m4a")) != before, "mux --overwrite replaces")

    work = os.path.join(d, "dm")
    os.makedirs(work)
    r = t.faam_run(["demux", "../lc.m4a", "-o", "out.aac"], work)
    check(r.returncode == 0, "demux -o")
    r = t.faam_run(["demux", "../lc.m4a", "-o", "out.aac"], work)
    check(r.returncode == 1 and b"already exists (use --overwrite)" in r.stderr, "demux -o refuses to overwrite")
    r = t.faam_run(["demux", "../lc.m4a", "-o", "out.aac", "--overwrite"], work)
    check(r.returncode == 0, "demux --overwrite")
    r = t.faam_run(["demux", "../lc.m4a"], work)
    check(r.returncode == 0 and os.path.exists(os.path.join(work, "output.raw")), "demux default output.raw")
    r = t.faam_run(["demux", "../lc.m4a"], work)
    check(r.returncode == 1 and b"output.raw already exists" in r.stderr, "demux default output.raw is protected")
    r = t.faam_run(["demux", "../lc.m4a", "--export-asc", "asc.bin", "-o", "o2.aac"], work)
    check(r.returncode == 0 and read(os.path.join(work, "asc.bin")) == bytes.fromhex("1190"), "demux --export-asc (48 kHz LC stereo ASC)")
    r = t.faam_run(["demux", "../lc.m4a", "--export-asc", "asc.bin", "-o", "o3.aac"], work)
    check(r.returncode == 1 and b"asc.bin already exists" in r.stderr and no_output(work, "o3.aac"),
          "--export-asc is protected and nothing else is written")
    r = t.faam_run(["demux", "../lc.m4a", "--export-asc", "asc.bin", "-o", "o4.aac", "--overwrite"], work)
    check(r.returncode == 0, "demux --export-asc --overwrite")
    for args in (["-t", "99"], ["-t", "abc"], ["-t", "0"]):
        r = t.faam_run(["demux", "../lc.m4a", "-o", "o5.aac"] + args, work)
        check(r.returncode == 1 and no_output(work, "o5.aac"), f"demux {args} rejected")
    # the demuxed stream decodes to the same audio as the original ADTS
    a = t.run(t.faad, ["-q", "--overwrite", "-o", "a.wav", "../lc.aac"], work)
    b = t.run(t.faad, ["-q", "--overwrite", "-o", "b.wav", "out.aac"], work)
    check(a.returncode == 0 and b.returncode == 0 and read(os.path.join(work, "a.wav")) == read(os.path.join(work, "b.wav")),
          "demux round trip decodes identically")

    # 4. metadata at mux time equals the same options through tag
    opts = ["--title", " 'The Title' ", "--titlesort", "Title, The", "--artist", "Art", "--album", "Alb",
            "--albumartist", "AA", "--composer", "Comp", "--artistsort", "As", "--albumsort", "Als",
            "--albumartistsort", "AAs", "--composersort", "Cs", "--year", "2026", "--comment", "a comment",
            "--genre", "Rock", "--compilation", "--track", "3/12", "--disc", "1/2", "--cover-art", "c.gif",
            "--tag", "my key=my value", "--tag", "other,second"]
    r = t.faam_run(["-i", "lc.aac", "-o", "mt.m4a"] + opts, d)
    check(r.returncode == 0, "mux with every tag option")
    r = t.faam_run(["-i", "lc.aac", "-o", "bare.m4a"], d)
    r = t.faam_run(["tag", "bare.m4a"] + opts, d)
    check(r.returncode == 0, "tag with every tag option")
    mux_tags = info_tags(t.faam_run(["info", "mt.m4a"], d).stdout)
    tag_tags = info_tags(t.faam_run(["info", "bare.m4a"], d).stdout)
    check(mux_tags == tag_tags and "Title: The Title" in mux_tags and "Title Sort: Title, The" in mux_tags and
          "Genre: Rock" in mux_tags and "Track: 3/12" in mux_tags and "Disc: 1/2" in mux_tags and
          "Cover Art: present" in mux_tags and "my key = my value" in mux_tags and "other = second" in mux_tags and
          "Compilation: Yes" in mux_tags, "mux-time tags equal tag-command tags and show in info:\n" + mux_tags)
    check(read(os.path.join(d, "mt.m4a")).count(b"GIF89a") == 1, "GIF cover stored as given")
    for cover in ("c.png", "c.jpg"):
        r = t.faam_run(["-i", "lc.aac", "-o", "cv.m4a", "--cover-art", cover, "--overwrite"], d)
        check(r.returncode == 0, f"cover {cover}")
    # same cover atom bytes as faac
    t.run(t.faac, ["-v0", "-q", "100", "--cover-art", "c.gif", "--creation-time", "0", "-o", "cv_faac.m4a", "s.wav"], d)
    cov = lambda b: b[b.index(b"covr") - 4:][: struct.unpack_from(">I", b, b.index(b"covr") - 4)[0]]
    check(cov(read(os.path.join(d, "cv_faac.m4a"))) == cov(read(os.path.join(d, "mt.m4a"))), "GIF covr atom equals faac's")
    # separators and trimming like faac
    r = t.faam_run(["-i", "lc.aac", "-o", "sep.m4a", "--tag", " 'k1' = ' v1 ' ", "--tag", "k2,v=2", "--tag", "k3=v,3"], d)
    st = t.faam_run(["info", "sep.m4a"], d).stdout.decode()
    check("k1 = v1" in st and "k2 = v=2" in st and "k3 = v,3" in st, "--tag splits on the first of = or , and trims quotes:\n" + st)
    for args in (["--tag", "=x"], ["--tag", "k="]):
        r = t.faam_run(["-i", "lc.aac", "-o", "badtag.m4a"] + args, d)
        check(r.returncode == 1 and no_output(d, "badtag.m4a"), f"{args} rejected")
    # no cap on custom tags: 20 survive a mux and a later tag edit, from faam or from faac
    many = sum((["--tag", f"k{i}=v{i}"] for i in range(20)), [])
    r = t.faam_run(["-i", "lc.aac", "-o", "many.m4a"] + many, d)
    check(r.returncode == 0 and t.faam_run(["info", "many.m4a"], d).stdout.count(b" = ") == 20, "20 custom tags at mux time")
    t.faam_run(["tag", "many.m4a", "--title", "x"], d)
    check(t.faam_run(["info", "many.m4a"], d).stdout.count(b" = ") == 20, "tag keeps all 20 custom tags")
    t.run(t.faac, ["-v0", "-q", "100", "-o", "many_faac.m4a"] + many + ["s.wav"], d)
    t.faam_run(["tag", "many_faac.m4a", "--title", "x"], d)
    check(t.faam_run(["info", "many_faac.m4a"], d).stdout.count(b" = ") == 20, "tag keeps the 20 custom tags of a faac file")
    # genre as number, free text
    for g, want in (("17", "Genre: Rock"), ("Jazz", "Genre: Jazz"), ("NotAGenre", "Genre: NotAGenre")):
        t.faam_run(["-i", "lc.aac", "-o", "g.m4a", "--genre", g, "--overwrite"], d)
        gi = t.faam_run(["info", "g.m4a"], d).stdout.decode()
        check(want in gi, f"genre {g} -> {want}")
    r = t.faam_run(["tag", "g.m4a", "--genre", "256"], d)
    check(r.returncode == 1, "tag --genre out of range")
    # shared option table: faac and faam agree on the validation they share
    for args in (["--track", "x"], ["--disc", "z"], ["--cover-art", "nope.png"], ["--cover-art", "c.bmp"], ["--tag", "novalue"]):
        rf = t.run(t.faac, ["-v0", "-o", "e.m4a", "--overwrite"] + args + ["s.wav"], d)
        rm = t.faam_run(["-i", "lc.aac", "-o", "e2.m4a", "--overwrite"] + args, d)
        check(rf.returncode == 1 and rm.returncode == 1 and rf.stderr.strip() == rm.stderr.strip(),
              f"{args}: faac and faam give the same error ({rf.stderr!r} vs {rm.stderr!r})")

    # 5/6. tag edits in place, then info; --lang is gone from tag; --remove is strict
    shutil_copy(os.path.join(d, "lc.m4a"), os.path.join(d, "t.m4a"))
    r = t.faam_run(["tag", "t.m4a", "--lang", "eng"], d)
    check(r.returncode == 1, "tag --lang rejected")
    r = t.faam_run(["tag", "t.m4a", "--remove", "bogus"], d)
    check(r.returncode == 1 and b"bogus" in r.stderr, "tag --remove unknown field is an error")
    before = read(os.path.join(d, "t.m4a"))
    r = t.faam_run(["tag", "t.m4a", "--title", "One", "--tag", "a=b"], d)
    r = t.faam_run(["tag", "t.m4a", "--album", "Two", "--titlesort", "TS"], d)
    ti = info_tags(t.faam_run(["info", "t.m4a"], d).stdout)
    check("Title: One" in ti and "Album: Two" in ti and "Title Sort: TS" in ti and "a = b" in ti, "tag updates accumulate:\n" + ti)
    r = t.faam_run(["tag", "t.m4a", "--remove", "title", "--remove", "titlesort", "--remove", "custom"], d)
    ti = info_tags(t.faam_run(["info", "t.m4a"], d).stdout)
    check("Title:" not in ti and "Title Sort" not in ti and "a = b" not in ti and "Album: Two" in ti, "tag --remove:\n" + ti)
    r = t.faam_run(["tag", "t.m4a", "--clear", "--artist", "Only"], d)
    ti = info_tags(t.faam_run(["info", "t.m4a"], d).stdout)
    check("Artist: Only" in ti and "Album" not in ti, "tag --clear:\n" + ti)
    # tag -h lists tag options only
    h = t.faam_run(["tag", "-h"], d).stdout.decode()
    check("--titlesort" in h and "--width" not in h and "--fps" not in h, "faam tag -h shows tag options only")
    mh = t.faam_run(["--help-mux"], d).stdout.decode()
    check("--overwrite" in mh and "--fps" in mh and "--language" in mh and "--creation-time" in mh, "mux help lists the new options")

    # udta-less file: patch the udta atom's type to free
    m = bytearray(read(os.path.join(d, "plain.m4a")))
    udta = find(m, ("moov", "udta"))
    check(udta is not None, "plain.m4a has a udta to patch")
    pos = udta[0] - 4
    m[pos:pos + 4] = b"free"
    open(os.path.join(d, "noudta.m4a"), "wb").write(m)
    check(find(m, ("moov", "udta")) is None, "patched file has no udta")
    r = t.faam_run(["tag", "noudta.m4a", "--title", "Created", "--artist", "A"], d)
    ti = info_tags(t.faam_run(["info", "noudta.m4a"], d).stdout)
    check(r.returncode == 0 and "Title: Created" in ti, "tag creates a missing udta:\n" + ti)
    r = t.run(t.faad, ["-q", "--overwrite", "-o", "noudta.wav", "noudta.m4a"], d)
    check(r.returncode == 0, "udta-less file decodes after tagging")
    open(os.path.join(d, "noudta2.m4a"), "wb").write(m)
    open(os.path.join(d, "c1.txt"), "w").write("00:00:00.000\tIntro\n00:00:02.500\tNext\n")
    r = t.faam_run(["chapter", "import", "noudta2.m4a", "--chapters", "c1.txt"], d)
    check(r.returncode == 0 and b"Chapter #2: start=2500 ms, title=\"Next\"" in t.faam_run(["info", "noudta2.m4a"], d).stdout,
          "chapter import creates a missing udta")

    # chapters: up to 255, an error above, info lists them all, export round trips
    for n in (64, 65, 100, 255):
        with open(os.path.join(d, f"ch{n}.txt"), "w") as f:
            for i in range(n):
                f.write("%02d:%02d:%02d.%03d\tChapter %d\n" % (i // 3600, (i // 60) % 60, i % 60, (i * 7) % 1000, i))
        shutil_copy(os.path.join(d, "lc_faam.m4a"), os.path.join(d, f"cc{n}.m4a"))
        r = t.faam_run(["chapter", "import", f"cc{n}.m4a", "--chapters", f"ch{n}.txt"], d)
        check(r.returncode == 0, f"import {n} chapters")
        inf = t.faam_run(["info", f"cc{n}.m4a"], d).stdout.decode()
        check(inf.count("Chapter #") == n and f"({n} entries)" in inf, f"info lists all {n} chapters")
        r = t.faam_run(["chapter", "export", f"cc{n}.m4a", "-o", f"exp{n}.txt"], d)
        check(r.returncode == 0 and read(os.path.join(d, f"exp{n}.txt")) == read(os.path.join(d, f"ch{n}.txt")), f"export {n} chapters round trips")
        check(t.run(t.faad, ["-q", "--overwrite", "-o", f"cc{n}.wav", f"cc{n}.m4a"], d).returncode == 0, f"{n}-chapter file decodes")
    with open(os.path.join(d, "ch256.txt"), "w") as f:
        for i in range(256):
            f.write("00:%02d:%02d.000\tChapter %d\n" % ((i // 60) % 60, i % 60, i))
    shutil_copy(os.path.join(d, "lc_faam.m4a"), os.path.join(d, "cc256.m4a"))
    r = t.faam_run(["chapter", "import", "cc256.m4a", "--chapters", "ch256.txt"], d)
    check(r.returncode == 1 and b"max 255" in r.stderr, "256 chapters rejected")
    # chapter export: overwrite protection and no chapters
    r = t.faam_run(["chapter", "export", "cc64.m4a", "-o", "exp64.txt"], d)
    check(r.returncode == 1 and b"already exists (use --overwrite)" in r.stderr, "chapter export refuses to overwrite")
    r = t.faam_run(["chapter", "export", "cc64.m4a", "-o", "exp64.txt", "--overwrite"], d)
    check(r.returncode == 0, "chapter export --overwrite")
    r = t.faam_run(["chapter", "export", "lc_faam.m4a", "-o", "nochap.txt"], d)
    check(r.returncode == 1 and b"No chapters" in r.stderr and no_output(d, "nochap.txt"), "chapter export of a file without chapters is an error")
    # tag and chapter import edit in place without --overwrite
    r = t.faam_run(["chapter", "import", "cc64.m4a", "--chapters", "c1.txt"], d)
    check(r.returncode == 0, "chapter import in place needs no --overwrite")

    # failed mux leaves no partial output when the sink fails (Linux only: /dev/full)
    if os.path.exists("/dev/full"):
        r = t.faam_run(["-i", "lc.aac", "-o", "/dev/full", "--overwrite"], d)
        check(r.returncode == 1 and b"Successfully" not in r.stdout and os.path.exists("/dev/full"),
              "write failure: exit 1, no success text, device kept")

    # video: needs a -Dmuxer-video build
    r = t.faam_run(["-i", "v.264", "-o", "vid.mp4", "--width", "320", "--height", "240", "--fps", "25"], d)
    if r.returncode == 0:
        check({x[1] for x in stts(read(os.path.join(d, "vid.mp4")))} == {3600}, "video --fps 25 gives 3600 ticks per frame")
        r = t.faam_run(["-i", "v.264", "-o", "vid2.mp4", "--width", "320", "--height", "240"], d)
        check(r.returncode == 0 and {x[1] for x in stts(read(os.path.join(d, "vid2.mp4")))} == {3000}, "video default 30 fps gives 3000 ticks")
        r = t.faam_run(["-i", "v.264", "-o", "vid3.mp4", "--width", "320", "--height", "240", "--fps", "30000/1001"], d)
        check(r.returncode == 0 and {x[1] for x in stts(read(os.path.join(d, "vid3.mp4")))} <= {3003}, "video 30000/1001 gives 3003 ticks")
        # an access unit far above 64 KB must demux and re-mux unchanged
        big = (sc + b"\x67\x42\x00\x1e\xda\x05\x07\xe8\x40" + sc + b"\x68\xce\x3c\x80" + sc + b"\x65\x88" + b"\x55" * 300000 +
               sc + b"\x41\x9a" + b"\x55" * 5000)
        open(os.path.join(d, "big.264"), "wb").write(big)
        o = ["--width", "1920", "--height", "1080", "--fps", "25"]
        r1 = t.faam_run(["-i", "big.264", "-o", "big1.mp4"] + o, d)
        r2 = t.faam_run(["demux", "big1.mp4", "-o", "bigd.264"], d)
        r3 = t.faam_run(["-i", "bigd.264", "-o", "big2.mp4"] + o, d)
        check(r1.returncode == r2.returncode == r3.returncode == 0 and read(os.path.join(d, "big1.mp4")) == read(os.path.join(d, "big2.mp4")),
              "video access unit over 64 KB demuxes and re-muxes identically")
        check(b"\x55" * 300000 in read(os.path.join(d, "bigd.264")), "demuxed video carries the whole large frame")
        open(os.path.join(d, "empty.264"), "wb").close()
        r = t.faam_run(["-i", "empty.264", "-o", "vid4.mp4", "--width", "320", "--height", "240"], d)
        check(r.returncode == 1 and no_output(d, "vid4.mp4"), "empty video input is an error")
    else:
        print("note: video checks skipped (faam built without muxer-video)")


def shutil_copy(a, b):
    with open(a, "rb") as f, open(b, "wb") as g:
        g.write(f.read())


if __name__ == "__main__":
    main()

# FAAM - MP4 Muxer and Demuxer Library

## Contents

- [Scope](#scope)
- [Interface description](#interface-description)
- [Building and linking](#building-and-linking)
- [Build options](#build-options)
- [API (faam.h)](#api-faamh)
  - [Stream I/O](#stream-io)
  - [Error handling](#error-handling)
  - [Function reference](#function-reference)
  - [Demuxer lifecycle](#demuxer-lifecycle)
  - [Muxer lifecycle](#muxer-lifecycle)
  - [Allocation and ownership](#allocation-and-ownership)
  - [Gapless playback, metadata and chapters](#gapless-playback-metadata-and-chapters)
  - [Editing finished files](#editing-finished-files)
  - [Codec data and language](#codec-data-and-language)
  - [Video tracks](#video-tracks)
  - [Fragmented recording](#fragmented-recording)
  - [Thread safety](#thread-safety)
  - [Complete examples](#complete-examples)
- [ABI compatibility](#abi-compatibility)

## Scope

FAAM reads and writes ISO BMFF files: MP4, M4A and M4B. Tracks carry AAC audio
and, in builds with the `muxer-video` option, H.264 or H.265 video. The
library does no encoding or decoding: the application supplies encoded access
units (and, for AAC, the AudioSpecificConfig) to the muxer and receives them
from the demuxer. All file access goes through caller-supplied callbacks, so
the library has no dependency on a file system.

The `faam` command-line tool in `frontend/` is an example of using the API.
It is documented in `faam(1)`.

## Interface description

Include `<faam.h>` and link against `libfaam`. Installed builds provide the
`faam` pkg-config module.

`libfaam` is built as a static library only. `faam.h` is installed with it,
and `libfaam` is built whether or not the `faam` command-line tool is enabled.

## Building and linking

From the source directory, build and install the library with Meson. The
encoder or decoder must stay enabled; the frontends can be turned off:

```sh
meson setup build-faam -Dfrontend=false
meson compile -C build-faam
meson install -C build-faam
```

Add `-Dmuxer=true` to build the `faam` tool, and the options below to enable
video or fragmented files. For an installed library, compile an example from
this guide with:

```sh
cc -std=c11 -Wall -Wextra inspect.c -o inspect $(pkg-config --cflags --libs faam)
```

For a custom installation prefix, add its pkg-config directory to
`PKG_CONFIG_PATH`. Within the source tree, link `libfaam.a` from the build
directory and add `include/` to the include path.

## Build options

Two features are compiled in only when requested. A library built without
them is smaller and returns `FAAM_ERR_UNSUPPORTED` where noted. There is no
runtime query for them; probe by calling and checking the status, or fix the
build configuration.

| Feature | Meson option (default: false) | Without it |
|---|---|---|
| H.264/H.265 video tracks, Annex-B conversion, B-frame `cts_offset` | `muxer-video` | `faam_muxer_config_add_track()` returns `FAAM_ERR_UNSUPPORTED` for video tracks and `write_frame` for a non-zero `cts_offset`. The demuxer reports `avc1`/`hvc1` entries as `FAAM_CODEC_GENERIC` and ignores the sync-sample (`stss`) and `ctts` tables. |
| Fragmented MP4 recording and demuxing | `muxer-fragmented` | `fragment_ms > 0` returns `FAAM_ERR_UNSUPPORTED` from `faam_muxer_get_state_size()`; opening a fragmented file returns `FAAM_ERR_UNSUPPORTED` |

## API (faam.h)

Every fallible call returns a `faam_status`; counts and results come back
through out-parameters. Structures that grow carry a `struct_size` that the
caller sets (see [ABI compatibility](#abi-compatibility)).

### Stream I/O

All access is through a `faam_io`:

```c
typedef struct faam_io {
    void    *user_data;
    int32_t (*read)(void *user_data, void *buf, uint32_t bytes_to_read);
    int32_t (*write)(void *user_data, const void *buf, uint32_t bytes_to_write);
    bool    (*seek)(void *user_data, uint64_t offset);   /* absolute, from the start */
    uint64_t(*tell)(void *user_data);
    bool    (*flush)(void *user_data);                   /* optional */
} faam_io;
```

The library copies the struct, so it may be a local variable; `user_data` must
stay valid until the handle is closed. `seek` takes an absolute offset from the
start of the stream and `tell` returns the current one.

Reading:

- `read` may return fewer bytes than asked. The library calls it again until
  the count is met or it returns 0 or less, for frame reads and for the
  in-place tag and chapter updates alike. 0 means end of data.
- A negative return, or one larger than the request, is a failure and gives
  `FAAM_ERR_IO_READ` (while opening, in `faam_demuxer_read_frame()` and in the
  `faam_update_*_stream` calls).
- A 0 in the middle of a structure while the demuxer opens is a truncated file,
  not an error: the demuxer opens with whatever it parsed, possibly no tracks.
  A `seek` that returns `false` is treated the same way.

Writing:

- `write` must return exactly the requested count, from one call; the muxer
  does not retry. A short count, a negative value or a larger value is
  `FAAM_ERR_IO_WRITE`.
- `seek` returning `false` and `flush` returning `false` are also
  `FAAM_ERR_IO_WRITE` in the muxer.
- Muxer I/O errors are sticky: every later call that writes returns the same
  status, and `faam_muxer_finalize()` reports it.

`flush` is optional. The muxer calls it at the end of `finalize` and, when
fragmented, also at the end of `init` and after every completed fragment.

| Operation | Callbacks required |
|---|---|
| `faam_demuxer_init()`, `faam_demuxer_open()` | `read`, `seek` |
| `faam_muxer_init()`, `faam_muxer_open()`, progressive and fragmented | `write`, `seek`, `tell` |
| `faam_update_tags_stream()`, `faam_update_chapters_stream()` | `read`, `write`, `seek`, `tell` |

A required callback that is NULL returns `FAAM_ERR_UNSUPPORTED`, before any byte
is read or written. The demuxer never uses `write` or `tell`, and the muxer
never uses `read`.

The examples share this adapter for `FILE *`, saved as `stdio_io.h`:

```c
/* stdio_io.h */
#include <faam.h>
#include <stdio.h>

static int32_t io_read(void *u, void *buf, uint32_t n) { return (int32_t)fread(buf, 1, n, (FILE *)u); }
static int32_t io_write(void *u, const void *buf, uint32_t n) { return (int32_t)fwrite(buf, 1, n, (FILE *)u); }
static bool io_seek(void *u, uint64_t off) { return fseek((FILE *)u, (long)off, SEEK_SET) == 0; }
static uint64_t io_tell(void *u) { return (uint64_t)ftell((FILE *)u); }
static bool io_flush(void *u) { return fflush((FILE *)u) == 0; }

static faam_io stdio_io(FILE *f)
{
    faam_io io = { f, io_read, io_write, io_seek, io_tell, io_flush };
    return io;
}
```

`fseek` and `ftell` take a `long`; on platforms where it is 32 bits wide use
`fseeko`/`ftello` or an equivalent for files over 2 GiB.

### Error handling

`FAAM_OK` is 0 and every error code is negative. `faam_strerror()` maps a
status to a static string and never returns NULL.

| Status | Meaning |
|---|---|
| `FAAM_ERR_INVALID_ARG` | A NULL pointer, NULL `io` or NULL out parameter; an inconsistent argument; a wrong call order such as writing or calling a `set_*` function after `finalize`; a track configuration that fails validation (see [Muxer lifecycle](#muxer-lifecycle)); a chapter with a NULL title or more than 255 chapters |
| `FAAM_ERR_BAD_CONTAINER` | Invalid atom structure, or a file edited in place that has no `moov` |
| `FAAM_ERR_IO_READ` | A read callback returned a negative value or more than requested, or ended short of data that was needed |
| `FAAM_ERR_IO_WRITE` | A write callback returned anything but the requested count, or `seek` or `flush` returned `false` in the muxer |
| `FAAM_ERR_INSUFFICIENT_MEM` | The caller's arena is smaller than the reported state size, an allocation failed, or a `moov` over 256 MiB cannot be loaded |
| `FAAM_ERR_NO_TRACK` | No track with the given ID |
| `FAAM_ERR_UNSUPPORTED` | A required callback is NULL, the feature is compiled out, the call is not allowed on a fragmented muxer, or an in-place edit meets a 64-bit box header |
| `FAAM_ERR_OUTPUT_TOO_SMALL` | The caller's buffer is smaller than the data |
| `FAAM_END_OF_STREAM` | The demuxer has no more frames |

The same rules apply to every function:

- NULL pointers and invalid arguments return `FAAM_ERR_INVALID_ARG`.
- A required callback that the `io` leaves NULL, or a compiled-out feature,
  returns `FAAM_ERR_UNSUPPORTED`. Which callbacks each operation needs is
  listed under [Stream I/O](#stream-io).
- An arena smaller than the size reported by `faam_demuxer_get_state_size()`
  or `faam_muxer_get_state_size()`, or a failed allocation, returns
  `FAAM_ERR_INSUFFICIENT_MEM`. The arena is checked before the callbacks.
- `init` and `open` set the output handle to NULL first, so it is safe to pass
  to `close` after a failure.

Muxer I/O and allocation failures are sticky: once one occurs, later calls
that write return the same status, and `faam_muxer_finalize()` reports it.
Check at least the status of `finalize`. A file whose muxer failed is not
valid. Argument errors (a NULL chapter title, say) are not sticky.

### Function reference

```c
faam_status faam_get_library_info(faam_library_info *out);   /* set out->struct_size first */
const char *faam_strerror(faam_status status);

/* Demuxer */
faam_status faam_demuxer_get_state_size(uint32_t *state_bytes);
faam_status faam_demuxer_init(void *mem_buf, uint32_t mem_bytes,
                              const faam_io *io, faam_demuxer **out_demuxer);
faam_status faam_demuxer_open(const faam_io *io, faam_demuxer **out_demuxer);
void        faam_demuxer_close(faam_demuxer **d);              /* sets *d = NULL */
faam_status faam_demuxer_get_num_tracks(faam_demuxer *d, uint32_t *out_num_tracks);
faam_status faam_demuxer_get_track_info(faam_demuxer *d, uint32_t track_index,
                                        faam_track_info *out_info);
faam_status faam_demuxer_get_codec_data(faam_demuxer *d, uint32_t track_id,
                                        uint8_t *out_buf, uint32_t buf_cap, uint32_t *out_len);
faam_status faam_demuxer_get_major_brand(faam_demuxer *d, char out_brand[5]);
faam_status faam_demuxer_get_gapless(faam_demuxer *d, faam_gapless_info *out_gapless);
faam_status faam_demuxer_get_track_gapless(faam_demuxer *d, uint32_t track_id, faam_gapless_info *out_gapless);
faam_status faam_demuxer_get_metadata(faam_demuxer *d, faam_metadata *out_meta);
faam_status faam_demuxer_get_chapters(faam_demuxer *d, faam_chapter *out_chapters,
                                      uint32_t cap, uint32_t *out_count);
faam_status faam_demuxer_next_frame_loc(faam_demuxer *d, faam_frame_loc *out_loc);
faam_status faam_demuxer_read_frame(faam_demuxer *d, uint8_t *out_frame,
                                    uint32_t frame_cap, uint32_t *frame_bytes);

/* Muxer */
faam_status faam_muxer_config_init(faam_muxer_config *cfg, uint32_t caller_size);
faam_status faam_muxer_config_add_track(faam_muxer_config *cfg,
                                        const faam_track_config *track, uint32_t *out_track_id);
faam_status faam_muxer_get_state_size(const faam_muxer_config *cfg, uint32_t *state_bytes);
faam_status faam_muxer_init(void *mem_buf, uint32_t mem_bytes, const faam_muxer_config *cfg,
                            const faam_io *io, faam_muxer **out_muxer);
faam_status faam_muxer_open(const faam_muxer_config *cfg, const faam_io *io,
                            faam_muxer **out_muxer);
faam_status faam_muxer_set_creation_time(faam_muxer *m, uint32_t unix_time);
faam_status faam_muxer_set_gapless(faam_muxer *m, const faam_gapless_info *gapless);
faam_status faam_muxer_set_codec_data(faam_muxer *m, uint32_t track_id,
                                      const uint8_t *data, uint32_t len);
faam_status faam_muxer_set_language(faam_muxer *m, uint32_t track_id, const char *language);
faam_status faam_muxer_set_audio_sample_size(faam_muxer *m, uint32_t track_id, uint16_t bits);
faam_status faam_muxer_write_frame(faam_muxer *m, uint32_t track_id,
                                   const uint8_t *frame_buf, uint32_t frame_bytes,
                                   uint32_t duration_ticks, int32_t cts_offset, bool is_keyframe);
faam_status faam_muxer_finalize(faam_muxer *m);
faam_status faam_muxer_get_info(const faam_muxer *m, uint32_t track_id, faam_muxer_info *out_info);
void        faam_muxer_close(faam_muxer **m);                  /* sets *m = NULL */

/* Editing finished files in place */
#define FAAM_TAG_UPDATE_CLEAR 0x1 /* Drop all existing ilst atoms, including unmodeled ones */

faam_status faam_update_tags_stream(const faam_io *io, const faam_metadata *meta);
faam_status faam_update_tags_stream_ext(const faam_io *io, const faam_metadata *meta,
                                        uint32_t flags);
faam_status faam_update_chapters_stream(const faam_io *io, const faam_chapter *chapters,
                                        uint32_t count);
```

### Demuxer lifecycle

1. Call `faam_demuxer_open()` (heap) or `faam_demuxer_init()` (caller-owned
   state, see [Allocation and ownership](#allocation-and-ownership)). Opening
   walks the top-level boxes and keeps only `moov` in memory; the sample data
   stays in the file and is read on demand. A stream that has no `moov`
   opens with zero tracks rather than failing, so check
   `faam_demuxer_get_num_tracks()`. At most 8 tracks are read; a `moov` over
   256 MiB is refused with `FAAM_ERR_INSUFFICIENT_MEM`.
2. Query what the file holds: `faam_demuxer_get_num_tracks()`, then
   `faam_demuxer_get_track_info()` for each index (set `struct_size` to
   `sizeof(faam_track_info)` first). Track IDs, not indexes, name tracks in
   the other calls. `faam_demuxer_get_codec_data()` copies the decoder
   configuration (AudioSpecificConfig, avcC or hvcC payload) into your buffer;
   a buffer that is too small returns `FAAM_ERR_OUTPUT_TOO_SMALL` with the
   required length in `*out_len`, and a NULL buffer with capacity 0 queries
   the length. `faam_demuxer_get_major_brand()` returns the `ftyp` major brand
   with its padding spaces (`"M4A "`), or an empty string without an `ftyp`.
   `_get_gapless()`, `_get_metadata()` and `_get_chapters()` fill the rest.
3. Iterate frames in file order with `faam_demuxer_next_frame_loc()`, which
   reports the track, byte offset, size, duration, `cts_offset` and keyframe
   flag of the next frame without reading it, and
   `faam_demuxer_read_frame()`, which reads that frame into your buffer and
   advances. Passing a NULL `out_frame` to `read_frame` skips the frame.
   A buffer smaller than the frame returns `FAAM_ERR_OUTPUT_TOO_SMALL`, sets
   `*frame_bytes` to the required size and does not advance. The end is
   reported as `FAAM_END_OF_STREAM`. Frames of all tracks interleave in the
   order they appear in the file; filter on `loc.track_id` for one track.
4. Call `faam_demuxer_close(&d)`. It sets the handle to NULL.

`track_info.total_frames` and `total_duration` (the sum of the sample
durations, in the track timescale) describe progressive files. For fragmented
files `total_frames` is 0 and `total_duration` comes from the `mehd` box, which
is 0 if the writer never finalized. `max_frame_bytes` is the largest sample of
the track in a progressive file; in a fragmented file it is the largest seen so
far, 0 until the first fragment is loaded. A fragmented file is read one `moof`
at a time, and a fragment whose data was cut short is ignored.

`track_info.language` is the `mdhd` language, three lowercase letters (`und`
when unset).

A sample entry other than AAC (or, with `muxer-video`, H.264 and H.265), such
as ALAC, is reported as `FAAM_CODEC_GENERIC` with empty codec data. Its frames
can still be read, with the sizes and durations from the sample tables. The
muxer rejects `FAAM_CODEC_GENERIC`.

`faam_demuxer_get_gapless()` is described under
[Gapless playback](#gapless-playback-metadata-and-chapters).

### Muxer lifecycle

1. Fill a `faam_muxer_config`: `faam_muxer_config_init(&cfg, sizeof(cfg))`,
   then optional fields (`creation_time`, `is_m4b`, `constant_rate`,
   `gapless`, `metadata`, `chapters`/`num_chapters`, `fragment_ms`), and one
   `faam_muxer_config_add_track()` per track, at most 8. A track ID of 0
   assigns the next free ID; the assigned ID is returned and is what
   `write_frame` takes. Tracks are validated at this call and again at init.
   `add_track` returns `FAAM_ERR_INVALID_ARG` for a ninth track, a duplicate
   ID, an audio track whose codec is not `FAAM_CODEC_AAC` (this includes
   `FAAM_CODEC_GENERIC`) or that sets `flags`, a video track without `width`,
   `height` and `codec_data`, more than 256 bytes of `codec_data`, or a codec
   that does not match the `track_type`.
2. Call `faam_muxer_open()` or, for caller-owned state,
   `faam_muxer_get_state_size()` followed by `faam_muxer_init()`.
   A progressive muxer writes `ftyp` and an `mdat` header immediately. The
   brand is `isom` when any track is video, `M4B ` when `is_m4b` is set, and
   `M4A ` otherwise. A fragmented file always carries the `isom` brand
   (compatible brands `isom`, `iso5`, `iso6`, `mp41`), whatever `is_m4b` says.
3. Call `faam_muxer_write_frame()` for each access unit, in decode order per
   track. `duration_ticks` is the DTS delta to the next frame in the track's
   timescale. `frame_bytes` must be non-zero. Frames of different tracks may
   interleave freely. Progressive frame data is written to the stream as it
   arrives; the sample tables are kept in memory until `finalize`. A track ID
   that does not exist returns `FAAM_ERR_NO_TRACK`.
4. Call `faam_muxer_finalize()`. It patches the `mdat` size, writes `moov`
   (including metadata, chapters and gapless information) and flushes. It
   needs working `seek` and `tell`. Calling it again after success returns
   `FAAM_OK`; writing after it returns `FAAM_ERR_INVALID_ARG`.
5. Optionally call `faam_muxer_get_info()` for frame count, duration, file
   size and bitrates of a track (set `struct_size` first). Call
   `faam_muxer_close(&m)` on every path, including after a failed
   `finalize`. It sets the handle to NULL and does not close the stream.

Everything the muxer needs from the configuration is copied at init except the
`metadata` and `chapters` pointers (and what they point at), which are
borrowed until `finalize` returns.

Closing without `finalize` abandons the file. A progressive file then has no
`moov` and an `mdat` header with size 0, and cannot be recovered. A fragmented
file keeps every completed fragment playable and loses only the open one; its
`mehd` duration stays 0.

For AAC, set `timescale` and `sample_rate` to the sample rate, `channels` to
the channel count, and `duration_ticks` to the frame length in samples (1024
for AAC-LC). For HE-AAC that is the AAC core rate and still 1024 ticks per
frame; see [Gapless playback](#gapless-playback-metadata-and-chapters). The
`FAAM_CODEC_*` value must match the `track_type`.
`faam_muxer_set_audio_sample_size()` sets the informational PCM sample size
field of an audio track (default 16); it does not change the audio.

`creation_time` and `faam_muxer_set_creation_time()` take Unix seconds; 0 means
unset and is stored as 0. The file stores the 1904 epoch, and the 64-bit time
fields of `mvhd`, `tkhd` and `mdhd` are used automatically for times past 2040
(and for durations that do not fit 32 bits).

The `faam_muxer_set_*` functions and `faam_muxer_set_audio_sample_size()`
return `FAAM_ERR_INVALID_ARG` after `finalize` and `FAAM_ERR_UNSUPPORTED` on a
fragmented muxer, whose `moov` is already written. Those that take a track ID
return `FAAM_ERR_NO_TRACK` for an unknown one.

### Allocation and ownership

Each side can run with library-allocated or caller-allocated state:

| Call | State |
|---|---|
| `faam_demuxer_open()`, `faam_muxer_open()` | Library allocates the handle with `malloc` and `close` frees it |
| `faam_demuxer_get_state_size()` + `faam_demuxer_init()` | You provide at least that many bytes; `close` does not free them |
| `faam_muxer_get_state_size()` + `faam_muxer_init()` | Same, sized for the given configuration |

Caller-owned state covers the handle, not every allocation. A progressive
muxer still grows its sample tables on the heap, and the demuxer keeps its
sample index and decoded strings on the heap while open; `close` releases
those in either case. A fragmented muxer is the exception: its sample index is
carved from the caller's arena, `faam_muxer_get_state_size()` is exact, and
nothing is allocated while muxing.

The state memory must be suitably aligned for a structure (`malloc` and
`max_align_t` storage are). `init` fails with `FAAM_ERR_INSUFFICIENT_MEM` if
the buffer is smaller than the reported size, and the size depends on the
configuration, so query it after the last `add_track` and do not change
`num_tracks` or `fragment_ms` afterwards.

Pointers that the library hands back are borrowed. After `faam_demuxer_get_metadata()`
or `_get_chapters()`, every string, the cover art and the custom-tag array
stay valid until `faam_demuxer_close()`; copy what must outlive it. In the
other direction, strings, cover art and tag arrays you pass in a
`faam_metadata` or `faam_chapter` are only read, and must stay valid until
`finalize` (muxer) or until the update call returns (`faam_update_*_stream`).
Library strings (`faam_get_library_info()`, `faam_strerror()`) are static.

### Gapless playback, metadata and chapters

`faam_gapless_info` carries `encoder_delay` (leading priming samples),
`end_padding` and `total_samples` (the unpadded sample count). Set it in the
configuration, or later with `faam_muxer_set_gapless()` when the encoder only
reports its delay after the first frame. The muxer writes an `iTunSMPB` atom
when any of the three is non-zero, and an edit list that skips the priming when
`encoder_delay` is non-zero.

Units. All three values are in samples at the audio track's timescale. For
HE-AAC that is the AAC core rate, half the output rate, and a frame is still
1024 ticks, so the values are not at the rate the decoder outputs. The library
cannot know the delay; the encoder reports it.

With libfaac, `faac_encoder_info.encoder_delay` is at the encoder's output rate
(1024 for AAC-LC, 2080 for HE-AAC v1). faac's own MP4 writer
(`frontend/encode_engine.c`) passes these values to `faam_muxer_set_gapless()`
after the last frame:

- `encoder_delay`: `encoder_delay` from the encoder info, divided by 2 and
  rounded for HE-AAC v1, as is for AAC-LC: 1024 or 1040.
- `end_padding`: frames written times `frame_samples`, minus the delay and the
  number of input samples (0 if negative), converted the same way.
- `total_samples`: the input samples per channel, converted the same way.

The muxer's behavior:

- Progressive files: when `total_samples` is 0 and a delay or padding is set,
  `finalize` derives it as the first audio track's total sample duration minus
  the delay and the padding. Only what you give is subtracted: with a delay and
  no `end_padding`, the derived total still contains the padding, and
  `iTunSMPB` records a padding of 0. If the programme is not longer than the
  delay and padding, `total_samples` stays 0 and the edit list gets a segment
  of length 0, the same empty edit faac's writer produces.
- Fragmented files write the edit list only when `total_samples` is given up
  front and `encoder_delay` is non-zero. The `iTunSMPB` atom is written at init
  with the values as given.
- With a delay of 0 and a padding or total, only `iTunSMPB` is written, no edit
  list.
- Each audio track receives its own edit list, with the segment duration scaled to the movie timescale and the media time in that track's timescale units. The movie timescale is the highest audio track timescale, so every track's edit length converts back to its exact sample count.
- Per-track gapless info can be provided via `faam_track_config.gapless`.

The demuxer reports `iTunSMPB` when present (second field the delay, third the
padding, fourth the total) for the first audio track, which is the track it
counts in. Every other track, and a first track without `iTunSMPB`, is computed
by `faam_demuxer_get_track_gapless()` from that track's own edit list (media time as delay,
segment duration converted to track timescale as total, and `mdhd` media duration beyond
media time plus segment as padding). `faam_demuxer_get_gapless()` queries the first audio track.

On macOS, `afinfo` and `afconvert` did not apply the gapless information of
the `isom` files tested (a progressive file with a video track, and fragmented
files): they reported the generic AAC decoder delay, 2112 priming and no
remainder samples, although `encoder_delay` and `end_padding` were set. The
same information in an M4A file is applied. The values are still written.

`faam_metadata` holds the iTunes tags: title, artist, album, album artist,
composer and their sort forms, genre, year, comment, encoder, compilation flag,
track and disc numbers with totals, cover art and any number of custom
`name`/`value` tags. A genre is written as two atoms, `genre_code` (the ID3v1
number plus one, as iTunes stores it; 0 for none) and the text `genre_str`;
players read whichever they know. Custom tags are written under the `faac`
namespace. Point `faam_muxer_config.metadata` at it before init; it is written
by `finalize` (or by init when fragmented). Only iTunes-style `ilst` atoms are
read and written.

Chapters are `faam_chapter` entries (`start_ms` and a non-NULL `title`), at
most 255 per file, written as a Nero `chpl` atom. A title is truncated at 255
bytes. Strings must be UTF-8. The demuxer returns up to 255 chapters.
`faam_demuxer_get_chapters()` copies at most `cap` of them and always sets
`*out_count` to the number the file holds, even when that is larger than `cap`;
with `cap` 0 or a NULL buffer it only reports the count.

Apple players do not read `chpl` chapters. They use QuickTime chapter tracks,
which libfaam neither writes nor reads, so chapters written by libfaam show up
in players that support the Nero format and are not visible in Apple's.

### Editing finished files

`faam_update_tags_stream()` replaces the whole tag list of an existing
progressive file with the given `faam_metadata`, and `faam_update_chapters_stream()`
replaces the chapter list. Both work in place on a stream opened for reading
and writing. Their behavior:

- Missing `udta`, `meta`, `ilst` or `chpl` atoms are created, so files from
  other muxers can be edited. `FAAM_ERR_BAD_CONTAINER` means the file has no
  `moov`.
- A `moov` (or a box being edited) with a 64-bit size header returns
  `FAAM_ERR_UNSUPPORTED` and the file is left as it was.
- Growing the `moov` shifts the bytes behind it and, when `moov` precedes
  `mdat`, fixes the `stco` and `co64` chunk offsets. Shrinking it leaves a
  `free` atom, so the file keeps its size.
- The edit is not crash-safe: there is no journal, and an interrupted write can
  leave a damaged file. Work on a copy when the file matters.
- A tag update keeps the chapters and the `iTunSMPB` atom; a chapter update
  keeps the tags.
- Modeled fields in `faam_metadata` are replaced or cleared as requested, while
  atoms libfaam does not model (such as grouping `©grp`, description `desc`,
  or unknown 4cc atoms) and extra cover art images beyond the 1st modeled cover
  are preserved byte-for-byte in their original relative order. Freeform
  (`----`) tags retain their original `mean` (`namespace`) atom as read into
  `faam_custom_tag.mean` and written back unchanged (or "faac" if NULL).
- Files whose `meta` uses the `mdta` handler (QuickTime keys metadata) return
  `FAAM_ERR_UNSUPPORTED` without modifying the file.
- Calling `faam_update_tags_stream_ext(io, meta, FAAM_TAG_UPDATE_CLEAR)` (or
  `faam tag --clear`) intentionally drops all existing tags and unmodeled atoms.
- A chapter update with a count of 0 writes an empty `chpl` atom. More than
  255 chapters, or a NULL title, is `FAAM_ERR_INVALID_ARG`.

### Codec data and language

A track's decoder configuration is its `codec_data` (at most 256 bytes, copied
at init): the AudioSpecificConfig for AAC, the avcC payload for H.264 and the
hvcC payload for H.265. Audio tracks may be added without it when the encoder
learns its configuration after the first frame; call
`faam_muxer_set_codec_data()` before `finalize`.

The language of a track is set in `faam_track_config.language` or with
`faam_muxer_set_language()`. Only the first three characters count, and any
three letters are stored lowercase. `NULL`, a code shorter than three
characters and a code with a non-letter in its first three are stored as
`und`. The code is not checked against the ISO 639-2 table. Both calls fail
with `FAAM_ERR_UNSUPPORTED` on a fragmented muxer, whose `moov` is already
written, and `FAAM_ERR_INVALID_ARG` after `finalize`.

### Video tracks

Video needs the `muxer-video` build option. A video `faam_track_config` takes
`codec_id` `FAAM_CODEC_H264` or `FAAM_CODEC_H265`, `width` and `height`, a
timescale (90000 is conventional) and `codec_data`. Each `write_frame` call is
one access unit; `is_keyframe` marks sync samples. For B-frame video pass
`cts_offset` (PTS minus DTS in ticks, negative allowed); with 0 no `ctts` box
is written. Audio tracks reject a non-zero offset.

Set `FAAM_TRACK_ANNEXB` in `flags` to supply Annex-B access units (00 00 01 or
00 00 00 01 start codes). The muxer stores them as 4-byte length-prefixed NAL
units without modifying your buffer or allocating. For H.264 the track may
then pass `codec_data` as `NULL, 0`: the avcC is built from the first SPS and
the first PPS after it, so the first access unit must contain them, and
`finalize` fails with `FAAM_ERR_INVALID_ARG` otherwise. H.265 needs a
caller-supplied hvcC. The width and height are never parsed from the stream.
When the first frame has a non-zero `cts_offset`, an edit list shifts the
track start so presentation starts at time 0.

### Fragmented recording

Fragmented files suit crash-safe capture to removable storage and need the
`muxer-fragmented` build option. Set `fragment_ms` to a non-zero fragment
length. `ftyp` and a `moov` with empty sample tables are written at init;
`[moof][mdat]` fragments follow. A fragment closes at the first video keyframe
once `fragment_ms` of video (audio-only files: of audio) has accumulated, or
sooner when its sample index fills (about 128 samples per second of
`fragment_ms`, at least 64) or reaches 1 GiB. The `moof` is written when the
fragment closes, so a crash loses at most the open fragment, and `flush` runs
after each completed fragment.

In this mode:

- `seek` and `tell` are used for every fragment, which is patched in place
  after its data is written.
- Video tracks need `codec_data` at init, since the `moov` precedes any frame.
- Metadata, chapters and gapless information come from the configuration and
  are written at init. The `set_*` calls, including
  `faam_muxer_set_audio_sample_size()`, return `FAAM_ERR_UNSUPPORTED`.
- The brand is always `isom`, whatever `is_m4b` says.
- Closing without `finalize` loses only the open fragment; the `mehd` duration
  stays 0.
- The state size is exact and nothing is allocated while muxing.
- `finalize` closes the last fragment and records the total duration in `mehd`.
- B-frame offsets travel in the `trun` boxes. No edit list moves the first
  frame to time 0, so such video starts at its first `cts_offset`.

The demuxer reads fragmented files with the same calls, one `moof` at a time.

### Thread safety

The library has no global mutable state. One demuxer or muxer handle must not
be used from two threads at once; separate handles are independent. The
callbacks run on the calling thread.

### Complete examples

Each example uses `stdio_io.h` from [Stream I/O](#stream-io). They print their
errors to stderr and return non-zero on failure.

`inspect.c` opens a file with caller-owned state, prints tracks, tags and
chapters, and counts frames per track:

```c
/* inspect.c */
#include "stdio_io.h"
#include <stdlib.h>

int main(int argc, char **argv)
{
    if (argc != 2) { fprintf(stderr, "Usage: %s file.m4a\n", argv[0]); return 1; }
    FILE *f = fopen(argv[1], "rb");
    if (!f) { perror(argv[1]); return 1; }

    faam_io io = stdio_io(f);
    uint32_t size = 0;
    faam_demuxer_get_state_size(&size);
    void *mem = malloc(size);
    faam_demuxer *d = NULL;
    faam_status st = mem ? faam_demuxer_init(mem, size, &io, &d) : FAAM_ERR_INSUFFICIENT_MEM;
    if (st != FAAM_OK) {
        fprintf(stderr, "%s: %s\n", argv[1], faam_strerror(st));
        free(mem);
        fclose(f);
        return 1;
    }

    uint32_t tracks = 0, frames[8] = {0};
    faam_demuxer_get_num_tracks(d, &tracks);
    if (tracks > 8) tracks = 8;
    uint32_t ids[8];
    for (uint32_t t = 0; t < tracks; t++) {
        faam_track_info ti = { .struct_size = sizeof(ti) };
        faam_demuxer_get_track_info(d, t, &ti);
        ids[t] = ti.track_id;
        printf("track %u: %s, timescale %u, %u frames\n", ti.track_id,
               ti.track_type == FAAM_TRACK_VIDEO ? "video" : "audio", ti.timescale, ti.total_frames);
    }

    faam_metadata meta = {0};
    if (faam_demuxer_get_metadata(d, &meta) == FAAM_OK && meta.title)
        printf("title: %s\n", meta.title);  /* valid until faam_demuxer_close() */

    faam_chapter chapters[64];
    uint32_t n = 0;
    faam_demuxer_get_chapters(d, chapters, 64, &n);
    for (uint32_t i = 0; i < n && i < 64; i++)
        printf("chapter %u: %llu ms %s\n", i + 1, (unsigned long long)chapters[i].start_ms, chapters[i].title);

    faam_frame_loc loc;
    while (faam_demuxer_next_frame_loc(d, &loc) == FAAM_OK) {
        for (uint32_t t = 0; t < tracks; t++)
            if (ids[t] == loc.track_id) frames[t]++;
        uint32_t skipped;
        if (faam_demuxer_read_frame(d, NULL, 0, &skipped) != FAAM_OK) break;  /* skip the payload */
    }
    for (uint32_t t = 0; t < tracks; t++) printf("track %u: %u frames read\n", ids[t], frames[t]);

    faam_demuxer_close(&d);
    free(mem);
    fclose(f);
    return 0;
}
```

`mux_adts.c` writes an ADTS AAC file to an M4A with gapless information, tags
and chapters. The delay comes from your encoder (1024 for libfaac AAC-LC; for
HE-AAC the core-rate value, 1040 from libfaac, see
[Gapless playback](#gapless-playback-metadata-and-chapters)); the program
leaves `end_padding` at 0 and so does not trim the end. The loop assumes one
raw data block of 1024 samples per ADTS frame:

```c
/* mux_adts.c */
#include "stdio_io.h"
#include <stdlib.h>
#include <string.h>

static const uint32_t rates[] = { 96000, 88200, 64000, 48000, 44100, 32000, 24000,
                                  22050, 16000, 12000, 11025, 8000, 7350 };

int main(int argc, char **argv)
{
    if (argc != 3) { fprintf(stderr, "Usage: %s in.aac out.m4a\n", argv[0]); return 1; }
    FILE *in = fopen(argv[1], "rb");
    if (!in) { perror(argv[1]); return 1; }
    fseek(in, 0, SEEK_END);
    long len = ftell(in);
    fseek(in, 0, SEEK_SET);
    uint8_t *adts = len > 7 ? malloc((size_t)len) : NULL;
    if (!adts || fread(adts, 1, (size_t)len, in) != (size_t)len) {
        fprintf(stderr, "%s: cannot read\n", argv[1]);
        free(adts);
        fclose(in);
        return 1;
    }
    fclose(in);

    unsigned aot = (adts[2] >> 6) + 1, sr = (adts[2] >> 2) & 15;
    unsigned ch = ((adts[2] & 1) << 2) | (adts[3] >> 6);
    if (adts[0] != 0xFF || (adts[1] & 0xF0) != 0xF0 || sr > 12 || !ch) {
        fprintf(stderr, "%s: not ADTS\n", argv[1]);
        free(adts);
        return 1;
    }
    /* The AudioSpecificConfig is the ADTS header's profile, rate and channels, repacked. */
    uint8_t asc[2] = { (uint8_t)((aot << 3) | (sr >> 1)), (uint8_t)(((sr & 1) << 7) | (ch << 3)) };

    FILE *out = fopen(argv[2], "wb");
    if (!out) { perror(argv[2]); free(adts); return 1; }
    faam_io io = stdio_io(out);

    faam_metadata meta = { .title = "Title", .artist = "Artist", .track_num = 1, .track_total = 10 };
    faam_chapter chapters[] = { { 0, "Intro" }, { 30000, "Main part" } };

    faam_muxer_config cfg;
    faam_muxer_config_init(&cfg, sizeof(cfg));
    cfg.gapless.encoder_delay = 1024;  /* the encoder's priming (libfaac AAC-LC) */
    cfg.metadata = &meta;
    cfg.chapters = chapters;
    cfg.num_chapters = 2;

    faam_track_config track = {
        .struct_size = sizeof(track),
        .track_type = FAAM_TRACK_AUDIO,
        .codec_id = FAAM_CODEC_AAC,
        .timescale = rates[sr],
        .sample_rate = rates[sr],
        .channels = ch,
        .language = "und",
        .codec_data = asc,
        .codec_data_len = 2,
    };
    uint32_t id = 0;
    faam_muxer *m = NULL;
    faam_status st = faam_muxer_config_add_track(&cfg, &track, &id);
    if (st == FAAM_OK) st = faam_muxer_open(&cfg, &io, &m);
    if (st != FAAM_OK) {
        fprintf(stderr, "mux setup: %s\n", faam_strerror(st));
        fclose(out);
        free(adts);
        return 1;
    }

    for (long pos = 0; st == FAAM_OK && pos + 7 <= len; ) {
        unsigned hdr = (adts[pos + 1] & 1) ? 7 : 9;  /* no CRC: 7 bytes */
        unsigned flen = ((adts[pos + 3] & 3) << 11) | (adts[pos + 4] << 3) | (adts[pos + 5] >> 5);
        if (flen <= hdr || pos + flen > len) break;
        st = faam_muxer_write_frame(m, id, adts + pos + hdr, flen - hdr, 1024, 0, true);
        pos += flen;
    }
    if (st == FAAM_OK) st = faam_muxer_finalize(m);
    if (st != FAAM_OK) fprintf(stderr, "mux: %s\n", faam_strerror(st));

    faam_muxer_close(&m);
    fclose(out);
    free(adts);
    return st == FAAM_OK ? 0 : 1;
}
```

`record.c` writes a fragmented, crash-safe file from caller-owned memory. It
needs the `muxer-fragmented` option and a synthetic AAC-LC stereo 44.1 kHz
payload stands in for an encoder:

```c
/* record.c */
#include "stdio_io.h"
#include <stdlib.h>

int main(int argc, char **argv)
{
    if (argc != 2) { fprintf(stderr, "Usage: %s out.m4a\n", argv[0]); return 1; }
    FILE *out = fopen(argv[1], "wb");
    if (!out) { perror(argv[1]); return 1; }
    faam_io io = stdio_io(out);

    static const uint8_t asc[2] = { 0x12, 0x10 };  /* AAC-LC, 44.1 kHz, stereo */
    faam_muxer_config cfg;
    faam_muxer_config_init(&cfg, sizeof(cfg));
    cfg.fragment_ms = 2000;
    faam_track_config track = {
        .struct_size = sizeof(track), .track_type = FAAM_TRACK_AUDIO, .codec_id = FAAM_CODEC_AAC,
        .timescale = 44100, .sample_rate = 44100, .channels = 2, .codec_data = asc, .codec_data_len = 2,
    };
    uint32_t id = 0, size = 0;
    faam_status st = faam_muxer_config_add_track(&cfg, &track, &id);
    if (st == FAAM_OK) st = faam_muxer_get_state_size(&cfg, &size);  /* exact; sized after add_track */

    void *mem = malloc(size ? size : 1);
    faam_muxer *m = NULL;
    if (st == FAAM_OK && mem) st = faam_muxer_init(mem, size, &cfg, &io, &m);
    if (st != FAAM_OK || !m) {
        fprintf(stderr, "init: %s\n", faam_strerror(st));
        free(mem);
        fclose(out);
        return 1;
    }

    uint8_t frame[128] = { 0x21 };  /* stands in for one encoded access unit */
    for (int i = 0; i < 500 && st == FAAM_OK; i++)
        st = faam_muxer_write_frame(m, id, frame, sizeof(frame), 1024, 0, true);
    if (st == FAAM_OK) st = faam_muxer_finalize(m);
    if (st != FAAM_OK) fprintf(stderr, "record: %s\n", faam_strerror(st));

    faam_muxer_close(&m);
    free(mem);  /* caller-owned state outlives close */
    fclose(out);
    return st == FAAM_OK ? 0 : 1;
}
```

`tag.c` changes one tag of an existing file and keeps the others, as
`faam tag` does. The demuxer stays open until the update returns because the
existing strings are borrowed from it:

```c
/* tag.c */
#include "stdio_io.h"

int main(int argc, char **argv)
{
    if (argc != 3) { fprintf(stderr, "Usage: %s file.m4a title\n", argv[0]); return 1; }
    FILE *f = fopen(argv[1], "r+b");
    if (!f) { perror(argv[1]); return 1; }
    faam_io io = stdio_io(f);

    faam_demuxer *d = NULL;
    faam_metadata meta = {0};
    faam_status st = faam_demuxer_open(&io, &d);
    if (st == FAAM_OK) st = faam_demuxer_get_metadata(d, &meta);
    if (st == FAAM_OK) {
        meta.title = argv[2];
        st = faam_update_tags_stream(&io, &meta);
    }
    faam_demuxer_close(&d);
    fclose(f);
    if (st != FAAM_OK) fprintf(stderr, "%s: %s\n", argv[1], faam_strerror(st));
    return st == FAAM_OK ? 0 : 1;
}
```

## ABI compatibility

Initialize `faam_muxer_config` with `faam_muxer_config_init(&cfg, sizeof cfg)`
and set `struct_size` to `sizeof` of `faam_track_config`, `faam_track_info`,
`faam_library_info` and `faam_muxer_info` before using them, as the examples
do. Structure layouts follow the target platform ABI and are not a wire format.
`faam.h` carries `FAAM_VERSION_MAJOR`, `FAAM_VERSION_MINOR`,
`FAAM_VERSION_PATCH` and `FAAM_VERSION_STRING` for compile-time checks;
`faam_get_library_info()` reports the version of the linked library.

The library ships as version 1.0.0. `libfaam` is a static library, so an
application rebuilds against a new release rather than relying on a SONAME.

FAAM is free software, licensed under the GNU Lesser General Public License
(LGPL), version 2.1 or later.

Copyright © 2026, Nils Schimmelmann

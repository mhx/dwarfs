# cdimage categorizer

## Goals

- G1: Smaller DwarFS images for cue/bin disc dumps.

- G2: Byte-exact reconstruction.

- G3: Reuse DwarFS compressors where possible.

## Design

- A1: The cue sheet is the source of truth for the files it names. A file is
  a disc image if a `.cue` (any case) names it, whatever the file is called
  (`.bin`, `.img`, none). Only cue sheets in the image's directory or an
  ancestor directory up to the input root are searched. A cue sheet in a
  sibling or other unrelated directory cannot describe the image.
  - Categorizers see one file at a time, in no particular order. Cue sheets
    in the eligible directories are indexed on demand, independently of
    the order in which the scanner encounters files.
  - Names are relative to the cue's directory, and may contain
    subdirectories, `./` and `../`; `\` and `/` both separate directories (cue
    sheets are mostly written on Windows).
  - Names may differ in case from the file, and unquoted names may contain
    spaces.
  - Absolute names (`/...`, `\...`, `C:...`, `\\server\...`) are not
    supported: they refer to where the disc was once ripped. A name that leads
    outside of the input is not supported either.
  - Unusable cue sheets, absolute names and names that leave the archive are
    each reported once; the rest of a cue sheet is still used.
  - If two cue sheets name a file, the first in path order is used.
  - Only `BINARY` files are handled; other types are skipped quietly.

- A1a: Without a cue sheet (or if the cue does not fit the file, which is
  reported) the content decides, whatever the file is called. After CHDStudio:
  - a raw image has whole 2352-byte sectors and starts with a Mode 1 or Mode 2
    sector (sync pattern, mode byte); it is split into runs of sectors with a
    sync pattern (data) and without one (audio);
  - an ISO has an ISO 9660 volume descriptor in sector 16, 17 or 18; it is
    `cdimage/raw`, there is nothing to strip;
  - only a few bytes are read to turn a file down; audio alone cannot be
    recognized without a cue sheet.

- A2: The file is split into fragments by track type and content:
  - `cdimage/redbook`: audio tracks.
  - `cdimage/data`: 2352-byte data tracks with at least one sector that can be
    regenerated (see A4).
  - `cdimage/raw`: everything else, stored as is (no such sector, 2048/2336/2448
    byte sectors).

- A3: Like `fits/image` with `ricepp` and `pcmaudio/waveform` with FLAC, each
  category has an algorithm of its own. The preset defaults are:

  | | fast (1-4) | medium (5-7) | slow (8-9) |
  |---|---|---|---|
  | `cdimage/redbook` compression | `flac:level=5` | `flac:level=8` | `flac:level=8` |
  | `cdimage/redbook` window / lookback | 9 / 18 | 9 / 9 | 9 / 3 |
  | `cdimage/data` compression | `cd-ecc-coder:level=16` | `level=22` | `level=22` |
  | `cdimage/data` window / lookback | 8 / 4 | 8 / 2 | 8 / 1 |

  `cdimage/raw` uses the general defaults. Level 0 has no category defaults.

- A4: `cd-ecc-coder:level=N` drops what can be regenerated exactly, then
  compresses with zstd. Each block holds one flag byte per sector (kind, and
  whether the address is predicted), then the sectors, then any partial sector.
  - Mode 1: sync, mode, EDC, zero field and ECC are dropped.
  - Mode 2 Form 1: sync, mode, EDC and ECC are dropped.
  - Mode 2 Form 2: sync, mode and EDC (valid or all zero) are dropped.
  - The 3-byte address is dropped if it follows the previous sector's.
  - Any other sector is kept unchanged.

  Each kind is accepted only if regenerating it gives the original bytes, so the
  result is always byte-exact. The code is in `src/compression/cdimage_ecc.cpp`.
  It is the default for `cdimage/data` and cannot be used for any other category
  (it needs a `sector_size` of 2352); another compressor can be chosen for
  `cdimage/data` with `-C`, but then nothing is dropped.

- A5: `cd-ecc-coder` is compression type 9 (8 became ZXC upstream while this was
  developed). Readers without it cannot read these images, and upstream could
  assign 9 to something else.

## Steps

- S1 (done): cue parser and track layout.

- S2 (done): categorizer and mkdwarfs defaults.

- S3: (done) measure real dumps against stock mkdwarfs and chdman.

- S4 (done): sector strip/restore functions, based on MAME `cdrom.cpp` (BSD-3-Clause),
  tested against MAME output.

- S5 (done): `cd-ecc-coder` algorithm (A4).

- S6: (done) dwarfs tool tests.

## Limits

- L0: `cd-ecc-coder` always uses zstd; the lz4 and lzma presets do not apply to
  data tracks.

- L1: Only `BINARY` files are handled, regardless of filename extension.
  `MOTOROLA` and `WAVE` are not handled.

- L2: Cue sheets are read directly from disk, not through DwarFS `os_access`.
  The search checks only the image's directory and its ancestors up to the
  input root (symbolic links are not followed). Cue sheets excluded by
  `--filter` are still used.

- L2b: A literal backslash in a file name cannot be referenced, and two files
  that differ only in case both match a cue naming either of them.

- L3: Identical `.bin` files are deduplicated before categorizing, so the cue
  next to one copy decides for all.

- L4: Sectors are stripped after segmenting, so equal payloads at different
  addresses still do not deduplicate.

- L5: DVD images use 2048-byte sectors with no ECC to strip.

- L6: 2352-byte bins hold no subchannel data; only `CDG` (2448) does.

## Build and test

    cmake -S . -B ../build -GNinja -DWITH_TESTS=ON
    ninja -C ../build mkdwarfs dwarfsextract dwarfs_utility_unit_tests
    ../build/dwarfs_utility_unit_tests
    ../build/mkdwarfs -i DISC_DIR -o disc.dwarfs --categorize

## Tests

- `test/cdimage/` holds small sample discs, made by `test/cdimage/generate.py`
  (deterministic, own EDC/ECC code, no dependencies). Cases: ECC 100%, 75%,
  50%, 25% and 0% valid, Mode 2 Form 1 and Form 2, 2048-byte tracks, audio only,
  mixed mode, multiple bins, pregap, upper case names, and several unusable cue
  sheets.

- `test/cdimage_categorizer_test.cpp` checks the categories and sizes for each
  sample, the ECC counts, and the `cd-ecc-coder` algorithm.

- The samples were also checked with MAME's `ecc_verify`, `chdman` (create,
  verify, extract) and `bchunk`.

- Identical bins are categorized once (see L3), so categorize samples one at a
  time, as the tests do.
- The `content_*` samples have no cue sheet.

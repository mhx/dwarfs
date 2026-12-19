#!/usr/bin/env python3
"""Generates the small bin/cue samples used by the cdimage tests.

The output is deterministic. Sector building (EDC/ECC) is implemented
independently of the C++ code under test, following the ECM tools' algorithm.

Usage: generate.py [output directory]   (default: this script's directory)
"""

import math
import random
import struct
import sys
from pathlib import Path

SECTOR = 2352
DATA_SECTORS = 32  # divisible by 4, so 25/50/75% are exact
AUDIO_SECTORS = 16
SYNC = b"\x00" + b"\xff" * 10 + b"\x00"

ECC_F = [((i << 1) ^ (0x11D if i & 0x80 else 0)) & 0xFF for i in range(256)]
ECC_B = [0] * 256
for _i in range(256):
    ECC_B[_i ^ ECC_F[_i]] = _i


def _edc_table() -> list[int]:
    table = []
    for i in range(256):
        edc = i
        for _ in range(8):
            edc = (edc >> 1) ^ (0xD8018001 if edc & 1 else 0)
        table.append(edc)
    return table


EDC_TABLE = _edc_table()


def edc(data: bytes) -> bytes:
    value = 0
    for b in data:
        value = (value >> 8) ^ EDC_TABLE[(value ^ b) & 0xFF]
    return struct.pack("<I", value)


def _ecc(src: bytes, majors: int, minors: int, mult: int, inc: int) -> bytes:
    size = majors * minors
    out = bytearray(2 * majors)
    for major in range(majors):
        index = (major >> 1) * mult + (major & 1)
        a = b = 0
        for _ in range(minors):
            t = src[index]
            index += inc
            if index >= size:
                index -= size
            a ^= t
            b ^= t
            a = ECC_F[a]
        a = ECC_B[ECC_F[a] ^ b]
        out[major] = a
        out[major + majors] = a ^ b
    return bytes(out)


def add_ecc(sector: bytearray, zero_address: bool) -> None:
    src = bytearray(sector[12:2076])
    if zero_address:
        src[0:4] = bytes(4)
    p = _ecc(src, 86, 24, 2, 86)
    sector[2076:2248] = p[:172]
    # Q covers the data plus the P parity just computed
    q = _ecc(bytes(src) + p[:172], 52, 43, 86, 88)
    sector[2248:2352] = q[:104]


def header(lba: int, mode: int) -> bytes:
    f = lba + 150
    bcd = lambda v: ((v // 10) << 4) | (v % 10)
    return bytes([bcd(f // 4500), bcd(f // 75 % 60), bcd(f % 75), mode])


def payload(lba: int, size: int, seed: int) -> bytes:
    rng = random.Random(seed * 1_000_003 + lba)
    text = f"sector {lba} of disc {seed}\n".encode()
    body = (text * (size // len(text) + 1))[: size // 2]
    return body + rng.randbytes(size - len(body))


def mode1(lba: int, seed: int = 1) -> bytes:
    s = bytearray(SYNC + header(lba, 1) + payload(lba, 2048, seed))
    s += edc(bytes(s)) + bytes(8) + bytes(276)
    add_ecc(s, zero_address=False)
    return bytes(s)


SUBHEADER_F1 = bytes([0, 0, 0x08, 0]) * 2
SUBHEADER_F2 = bytes([0, 0, 0x20, 0]) * 2


def mode2_form1(lba: int, seed: int = 1) -> bytes:
    s = bytearray(SYNC + header(lba, 2) + SUBHEADER_F1 + payload(lba, 2048, seed))
    s += edc(bytes(s[16:])) + bytes(276)
    add_ecc(s, zero_address=True)
    return bytes(s)


def mode2_form2(lba: int, seed: int = 1) -> bytes:
    s = bytearray(SYNC + header(lba, 2) + SUBHEADER_F2 + payload(lba, 2324, seed))
    return bytes(s + edc(bytes(s[16:])))


def cooked(lba: int, seed: int = 1) -> bytes:
    return payload(lba, 2048, seed)


def break_ecc(sector: bytes) -> bytes:
    s = bytearray(sector)
    s[2200] ^= 0xFF
    return bytes(s)


def data_track(builder, count: int = DATA_SECTORS, good: float = 1.0, start: int = 0) -> bytes:
    sectors = []
    for i in range(count):
        s = builder(start + i)
        # the first int(count * good) sectors stay valid
        sectors.append(s if i < int(count * good) else break_ecc(s))
    return b"".join(sectors)


def cooked_iso(sectors: int = 24, boot_record: bool = False) -> bytes:
    """2048-byte sectors with ISO 9660 volume descriptors from sector 16"""
    rng = random.Random(5)
    out = bytearray(rng.randbytes(sectors * 2048))

    def descriptor(sector: int, kind: int) -> None:
        out[sector * 2048 : sector * 2048 + 8] = bytes([kind]) + b"CD001" + bytes([1, 0])

    first = 16
    if boot_record:
        descriptor(first, 0)  # boot record, the primary descriptor follows
        first += 1
    descriptor(first, 1)
    descriptor(first + 1, 255)  # terminator
    return bytes(out)


def audio_track(sectors: int = AUDIO_SECTORS, seed: int = 7) -> bytes:
    rng = random.Random(seed)
    out = bytearray()
    for i in range(sectors * SECTOR // 4):
        v = int(9000 * math.sin(i / 17) + 3000 * math.sin(i / 5.3)) + rng.randint(-6, 6)
        out += struct.pack("<hh", v, -v // 2)
    return bytes(out)


def msf(frame: int) -> str:
    return f"{frame // 4500:02}:{frame // 75 % 60:02}:{frame % 75:02}"


def cue(*files: tuple[str, list[tuple[int, str, list[tuple[int, int]]]]]) -> str:
    """files: (name, [(track number, mode, [(index number, frame)])])"""
    lines = []
    for name, tracks in files:
        lines.append(f'FILE "{name}" BINARY')
        for number, mode, indexes in tracks:
            lines.append(f"  TRACK {number:02} {mode}")
            lines += [f"    INDEX {n:02} {msf(f)}" for n, f in indexes]
    return "\n".join(lines) + "\n"


def write(root: Path, case: str, files: dict[str, bytes | str]) -> None:
    d = root / case
    d.mkdir(parents=True, exist_ok=True)
    for name, content in files.items():
        p = d / name
        p.parent.mkdir(parents=True, exist_ok=True)
        if isinstance(content, bytes):
            p.write_bytes(content)
        else:
            p.write_text(content, newline="")


def generate(root: Path) -> None:
    n, a = DATA_SECTORS, AUDIO_SECTORS
    one_data = lambda mode: cue(("game.bin", [(1, mode, [(1, 0)])]))
    data_audio = cue(("game.bin", [(1, "MODE1/2352", [(1, 0)]), (2, "AUDIO", [(1, n)])]))

    # single data track, varying ECC quality
    for name, good in (("good", 1.0), ("bad", 0.0), ("good75", 0.75),
                       ("good50", 0.5), ("good25", 0.25)):
        write(root, f"mode1_{name}", {
            "game.bin": data_track(mode1, good=good),
            "game.cue": one_data("MODE1/2352"),
        })

    # other sector formats
    write(root, "mode2_form1", {
        "game.bin": data_track(mode2_form1), "game.cue": one_data("MODE2/2352")})
    write(root, "mode2_form2", {
        "game.bin": data_track(mode2_form2), "game.cue": one_data("MODE2/2352")})
    write(root, "cooked_2048", {
        "game.bin": data_track(cooked) + audio_track(),
        "game.cue": cue(("game.bin", [(1, "MODE1/2048", [(1, 0)]), (2, "AUDIO", [(1, n)])]))})

    # audio only, and mixed mode in one bin
    write(root, "audio_single", {
        "game.bin": audio_track(a),
        "game.cue": cue(("game.bin", [(1, "AUDIO", [(1, 0)])]))})
    write(root, "mixed_single_bin", {
        "game.bin": data_track(mode1) + audio_track(a) + audio_track(a, seed=8),
        "game.cue": cue(("game.bin", [
            (1, "MODE1/2352", [(1, 0)]),
            (2, "AUDIO", [(1, n)]),
            (3, "AUDIO", [(1, n + a)])]))})
    write(root, "mixed_bad_ecc", {
        "game.bin": data_track(mode1, good=0.0) + audio_track(a),
        "game.cue": data_audio})

    # a pregap that is stored in the file, and spaces in the file name
    write(root, "pregap_spaces", {
        "my game.bin": data_track(mode1) + audio_track(a),
        "my game.cue": cue(("my game.bin", [
            (1, "MODE1/2352", [(1, 0)]),
            (2, "AUDIO", [(0, n), (1, n + 4)])]))})

    # one file per track
    write(root, "multi_bin", {
        "Track 01.bin": data_track(mode1),
        "Track 02.bin": audio_track(a),
        "Track 03.bin": audio_track(a, seed=8),
        "game.cue": cue(
            ("Track 01.bin", [(1, "MODE1/2352", [(1, 0)])]),
            ("Track 02.bin", [(2, "AUDIO", [(0, 0), (1, 4)])]),
            ("Track 03.bin", [(3, "AUDIO", [(1, 0)])]))})

    # upper case names
    write(root, "uppercase", {
        "GAME.BIN": data_track(mode1) + audio_track(a), "GAME.CUE": data_audio.replace("game.bin", "GAME.BIN")})

    # how a cue sheet may name its file
    disc = data_track(mode1) + audio_track(a)
    named = lambda name: data_audio.replace('FILE "game.bin"', f"FILE {name}")
    write(root, "path_subdir", {
        "game.cue": named('"bin/game.bin"'), "bin/game.bin": disc})
    write(root, "path_backslash", {
        "game.cue": named('"tracks\\Track 01.bin"'), "tracks/Track 01.bin": disc})
    write(root, "path_dot_slash", {"game.cue": named('"./game.bin"'), "game.bin": disc})
    write(root, "path_case_differs", {"game.cue": named('"GAME.BIN"'), "game.bin": disc})
    write(root, "path_unquoted_spaces", {
        "game.cue": named("my game.bin"), "my game.bin": disc})

    # inputs that must not be categorized
    # the cue sheet decides which files are disc images, not their names
    write(root, "ext_img", {"game.cue": named('"game.img"'), "game.img": disc})
    write(root, "ext_none", {"game.cue": named('"game"'), "game": disc})
    write(root, "ext_upper_iso", {
        "DISC.CUE": named('"DISC.ISO"'), "DISC.ISO": disc})
    write(root, "unreferenced", {
        "game.cue": named('"game.img"'),
        "game.img": disc,
        "other.bin": disc[:-100] + b"\x01" * 100,  # a disc image, but not named
        "notes.dat": disc[::-1],
        "readme.txt": "not a disc\n"})

    # no cue sheet at all: the content tells that a file is a CD image
    write(root, "content_raw_wrong_extension", {"disc.iso": disc})
    write(root, "content_raw_no_extension", {"disc": disc})
    write(root, "content_mode2_form1", {"disc.img": data_track(mode2_form1)})
    write(root, "content_bad_ecc", {
        "disc.bin": data_track(mode1, good=0.0) + audio_track(a)})
    write(root, "content_interleaved", {
        "disc.bin": data_track(mode1, count=8) + audio_track(4)
        + data_track(mode1, count=8, start=8) + audio_track(4, seed=8)})
    write(root, "content_iso", {"disc.bin": cooked_iso(), "other.img": cooked_iso(30)})
    write(root, "content_iso_boot_record", {"disc.dat": cooked_iso(boot_record=True)})
    rng = random.Random(9)
    write(root, "content_not_a_disc", {
        "random.bin": rng.randbytes(SECTOR * 8),       # whole sectors, no sync
        "audio.bin": audio_track(a),                   # audio alone: no way to tell
        "short.iso": rng.randbytes(20000),             # too short for a descriptor
        "text.txt": "not a disc\n"})

    # the cue sheet may be anywhere in the archive
    write(root, "cue_in_subdir", {
        "sub/game.cue": named('"../game.bin"'), "game.bin": disc})
    write(root, "sibling_dirs", {
        "cues/game.cue": named('"../bins/game.img"'), "bins/game.img": disc})

    # other kinds of files named by a cue sheet are left alone
    write(root, "not_binary", {
        "game.cue": named('"game.img"').replace("BINARY", "MOTOROLA"),
        "game.img": disc})

    # absolute names are not supported, even if they name the file
    write(root, "path_absolute_posix", {
        "game.cue": named('"/home/user/discs/game.bin"'), "game.bin": disc})
    write(root, "path_absolute_windows", {
        "game.cue": named('"C:\\Games\\Disc\\game.bin"'), "game.bin": disc})
    write(root, "path_absolute_unc", {
        "game.cue": named('"\\\\nas\\share\\game.bin"'), "game.bin": disc})
    good = data_track(mode1) + audio_track(a)
    write(root, "no_cue", {"game.bin": good})
    write(root, "cue_other_file", {
        "game.bin": good, "game.cue": data_audio.replace("game.bin", "other.bin")})
    write(root, "cue_garbage", {"game.bin": good, "game.cue": "this is not a cue sheet\n"})
    write(root, "cue_missing_index", {
        "game.bin": good, "game.cue": 'FILE "game.bin" BINARY\n  TRACK 01 MODE1/2352\n'})
    write(root, "cue_unknown_mode", {
        "game.bin": good, "game.cue": data_audio.replace("MODE1/2352", "MODE9/2352")})
    write(root, "cue_motorola", {
        "game.bin": good, "game.cue": data_audio.replace("BINARY", "MOTOROLA")})
    write(root, "size_mismatch", {"game.bin": good + b"\x00" * 100, "game.cue": data_audio})
    write(root, "track_beyond_file", {
        "game.bin": good,
        "game.cue": cue(("game.bin", [(1, "MODE1/2352", [(1, 0)]), (2, "AUDIO", [(1, 10 * n)])]))})


if __name__ == "__main__":
    generate(Path(sys.argv[1]) if len(sys.argv) > 1 else Path(__file__).parent)

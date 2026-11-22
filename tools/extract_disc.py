#!/usr/bin/env python3
"""Extract a GameCube disc image (.iso/.gcm) into Dolphin's folder layout.

    python tools/extract_disc.py "Disc 1.iso" assets/discs/GGSPA4/disc1

Output:
    sys/boot.bin  sys/bi2.bin  sys/apploader.img  sys/main.dol  sys/fst.bin
    files/...     (every file of the FST, with its original path)

Only plain images are read. Convert .rvz/.nkit/.wbfs first, for example with
`DolphinTool convert -f iso`, or extract them directly with
`DolphinTool extract`, which produces the same layout.
"""
import argparse
import struct
import sys
from pathlib import Path

CHUNK = 4 << 20


def be32(data: bytes, off: int) -> int:
    return struct.unpack_from(">I", data, off)[0]


def read_at(f, off: int, size: int) -> bytes:
    f.seek(off)
    data = f.read(size)
    if len(data) != size:
        sys.exit(f"image truncated at 0x{off:X}")
    return data


def copy_range(f, off: int, size: int, dest: Path) -> None:
    dest.parent.mkdir(parents=True, exist_ok=True)
    f.seek(off)
    with open(dest, "wb") as out:
        left = size
        while left:
            block = f.read(min(CHUNK, left))
            if not block:
                sys.exit(f"image truncated while writing {dest}")
            out.write(block)
            left -= len(block)


def dol_size(header: bytes) -> int:
    end = 0x100
    for i in range(18):
        off = be32(header, 0x00 + i * 4)
        size = be32(header, 0x90 + i * 4)
        if off and size:
            end = max(end, off + size)
    return end


def extract(image: Path, out: Path) -> None:
    with open(image, "rb") as f:
        boot = read_at(f, 0, 0x440)
        if be32(boot, 0x1C) != 0xC2339F3D:
            sys.exit(f"{image} is not a plain GameCube image (magic missing)")
        game_id = boot[:6].decode("ascii", "replace")
        disc = boot[6] + 1
        dol_off, fst_off, fst_size = be32(boot, 0x420), be32(boot, 0x424), be32(boot, 0x428)
        app_hdr = read_at(f, 0x2440, 0x20)
        app_size = 0x20 + be32(app_hdr, 0x14) + be32(app_hdr, 0x18)
        dol_len = dol_size(read_at(f, dol_off, 0x100))

        sys_dir = out / "sys"
        copy_range(f, 0, 0x440, sys_dir / "boot.bin")
        copy_range(f, 0x440, 0x2000, sys_dir / "bi2.bin")
        copy_range(f, 0x2440, app_size, sys_dir / "apploader.img")
        copy_range(f, dol_off, dol_len, sys_dir / "main.dol")
        copy_range(f, fst_off, fst_size, sys_dir / "fst.bin")

        fst = read_at(f, fst_off, fst_size)
        count = be32(fst, 8)
        names = count * 12

        def name_at(i: int) -> str:
            start = names + (be32(fst, i * 12) & 0xFFFFFF)
            return fst[start:fst.index(b"\0", start)].decode("shift_jis", "replace")

        files = 0
        # Each directory entry stores the index one past its last child.
        stack = [(count, out / "files")]
        (out / "files").mkdir(parents=True, exist_ok=True)
        for i in range(1, count):
            while stack and i >= stack[-1][0]:
                stack.pop()
            parent = stack[-1][1]
            word0 = be32(fst, i * 12)
            path = parent / name_at(i)
            if word0 >> 24:
                path.mkdir(parents=True, exist_ok=True)
                stack.append((be32(fst, i * 12 + 8), path))
            else:
                copy_range(f, be32(fst, i * 12 + 4), be32(fst, i * 12 + 8), path)
                files += 1
    print(f"{image.name}: {game_id} disc {disc}, {files} files -> {out}")


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("image", type=Path)
    ap.add_argument("output", type=Path)
    args = ap.parse_args()
    extract(args.image, args.output)


if __name__ == "__main__":
    main()

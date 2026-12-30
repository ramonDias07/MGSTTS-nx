#!/usr/bin/env python3
"""Make the US (GGSEA4) copy of the port in out/us: every game address moved from the PAL build to the US one.

    python tools/make_us_port.py

Uses tools/us/addresses.txt (PAL address -> US address), so no disc is needed for this step.
"""
import os
import re
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
OUT = ROOT / "out" / "us"
EXT = (".c", ".h", ".cpp", ".hpp", ".inc", ".txt", ".py", ".in", ".vert", ".frag", ".glsl")
SKIP = {"__pycache__", ".git", "tests", "linux-release", "windows-release", "probes", "ghidra-scripts"}
STRINGS = [
    ("GGSPA4", "GGSEA4"),
    ("mgso_pal.rel", "mgso.rel"),
    ("124bca49886033df5053d3be1f8748a218ddf60f", "4864afb5eacc8dd11ad98dbf14f79053767d7a6d"),
    ("99910b99144cf1c1cf7f8a2183b6ca5e595f65d4", "239b8426c412b7c58490ccc6e4b7c0c6d78a0340"),
    ('"saves/slot_a.raw"', '"saves/slot_a_usa.raw"'),
    ("of the European release", "of the US release"),
    ("switch/MGSTTS", "switch/MGSTTS-USA"),
    ("MGSTTS.nacp", "MGSTTS-USA.nacp"),
    ('"Metal Gear Solid: The Twin Snakes"', '"Metal Gear Solid: The Twin Snakes (US)"'),
]
ADDR = re.compile(r"(0[xX]|func_|fn_|WRAP\(|MGS_[A-Z0-9_]+\()([78][0-9A-Fa-f]{7})(?![0-9A-Fa-f])")
BARE = re.compile(r"(?<![0-9A-Za-z_])([78][0-9A-F]{7})(?![0-9A-Za-z_])")   # the CMake wrap lists
US = ROOT / "tools" / "us"
TABLE = dict(l.split() for l in (US / "addresses.txt").read_text().splitlines() if l and l[0] != "#")
OFFSETS = [tuple(l.split(" => ")) for l in (US / "offsets.txt").read_text().splitlines() if l]


def conv(h):
    r = TABLE.get(h.upper(), "-")
    if r == "-":
        return h
    return r if h.isupper() or h.isdigit() else r.lower()


def convert(src: Path, dst: Path) -> None:
    for folder, dirs, files in os.walk(src):
        dirs[:] = [d for d in dirs if d not in SKIP]
        for name in files:
            a = Path(folder) / name
            b = dst / a.relative_to(src)
            b.parent.mkdir(parents=True, exist_ok=True)
            data = a.read_bytes()
            if name.endswith(EXT):
                t = data.decode("utf-8", "surrogateescape")
                for x, y in STRINGS + OFFSETS:
                    t = t.replace(x, y)
                t = ADDR.sub(lambda m: m.group(1) + conv(m.group(2)), t)
                if name == "CMakeLists.txt":
                    t = BARE.sub(lambda m: conv(m.group(1)), t)
                data = t.encode("utf-8", "surrogateescape")
            if not b.exists() or b.read_bytes() != data:
                b.write_bytes(data)


if __name__ == "__main__":
    convert(ROOT / "extern" / "msg-twinsnakes-recomp", OUT / "port")
    convert(ROOT / "app" / "switch", OUT / "switch")
    print("ready:", OUT)

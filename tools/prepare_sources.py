#!/usr/bin/env python3
"""Fetch the pinned upstream trees into extern/ and apply this port's patches.

    python tools/prepare_sources.py [--extern extern] [--force]

Creates:
    extern/msg-twinsnakes-recomp  alphanu1/msg-twinsnakes-recomp + patches/msg-twinsnakes-recomp-nx.patch
    extern/DolRecomp-c            ExpansionPak/DolRecomp + upstream rel-bss patch (C backend)
    extern/DolRecomp-llvm         ExpansionPak/DolRecomp + all eight upstream patches + patches/DolRecomp-llvm-nx.patch
    extern/RecompCore             aharonahdoot/RecompCore (GXRuntime and StaticRecomp only)
    extern/ModernGekko            ExpansionPak/ModernGekko (CPU ABI headers only)
    extern/lm-nx                  StevensND/lm-nx (LMNX-Deko3D only) + patches/lmnx-deko3d-nx.patch

Nothing from the game is downloaded; extern/ is ignored by git.
"""
import argparse
import os
import stat
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
PATCHES = ROOT / "patches"

SOURCES = {
    "msg-twinsnakes-recomp": ("https://github.com/alphanu1/msg-twinsnakes-recomp",
                              "d1fbfec2281042d2eaef43dbb20afedb0ae1d364", None),
    "DolRecomp": ("https://github.com/ExpansionPak/DolRecomp",
                  "71ce7f97419b1bb1ba9a9596c41507f6629e0fb0", None),
    "RecompCore": ("https://github.com/aharonahdoot/RecompCore",
                   "10f7ac4fe48f74485fbc161ebf4d67242e11e671",
                   ["GXRuntime", "Source/Core/Core/PowerPC/StaticRecomp", "LICENSES"]),
    "ModernGekko": ("https://github.com/ExpansionPak/ModernGekko",
                    "edd460adad0e82b56909af1d793642c83b6d31c8", ["include"]),
    "lm-nx": ("https://github.com/StevensND/lm-nx",
              "fa0fa482f94e1fee1c2f9bfa1d631dd9e7b5e222", ["LMNX-Deko3D"]),
}

# DolRecomp patches published by msg-twinsnakes-recomp (tools/patches/).
DOLRECOMP_C_PATCHES = ["DolRecomp-rel-bss.patch"]


def remove_tree(path):
    """shutil.rmtree that also removes git's read-only pack files (Windows)."""
    def retry(func, name, _):
        os.chmod(name, stat.S_IWRITE)
        func(name)
    shutil.rmtree(path, onerror=retry)


def git(*args, cwd=None):
    subprocess.run(["git", "-c", "core.autocrlf=false", "-c", "advice.detachedHead=false", *args],
                   cwd=cwd, check=True)


def fetch(dest: Path, url: str, commit: str, sparse) -> None:
    dest.mkdir(parents=True)
    git("init", "-q", cwd=dest)
    git("config", "core.autocrlf", "false", cwd=dest)
    git("remote", "add", "origin", url, cwd=dest)
    if sparse:
        git("sparse-checkout", "init", "--cone", cwd=dest)
        git("sparse-checkout", "set", *sparse, cwd=dest)
        git("fetch", "-q", "--depth", "1", "--filter=blob:none", "origin", commit, cwd=dest)
    else:
        git("fetch", "-q", "--depth", "1", "origin", commit, cwd=dest)
    git("checkout", "-q", "FETCH_HEAD", cwd=dest)


def apply(dest: Path, patch: Path) -> None:
    print(f"  apply {patch.name}")
    git("apply", "--whitespace=nowarn", str(patch), cwd=dest)


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--extern", type=Path, default=ROOT / "extern")
    ap.add_argument("--force", action="store_true", help="delete and fetch again")
    args = ap.parse_args()
    ext = args.extern.resolve()
    ext.mkdir(parents=True, exist_ok=True)

    targets = ["msg-twinsnakes-recomp", "DolRecomp-c", "DolRecomp-llvm",
               "RecompCore", "ModernGekko", "lm-nx"]
    for name in targets:
        if (ext / name).exists():
            if not args.force:
                sys.exit(f"{ext / name} already exists (use --force)")
            remove_tree(ext / name)

    for name in ["msg-twinsnakes-recomp", "RecompCore", "ModernGekko", "lm-nx"]:
        url, commit, sparse = SOURCES[name]
        print(f"{name} @ {commit[:10]}")
        fetch(ext / name, url, commit, sparse)

    apply(ext / "msg-twinsnakes-recomp", PATCHES / "msg-twinsnakes-recomp-nx.patch")
    apply(ext / "lm-nx", PATCHES / "lmnx-deko3d-nx.patch")

    upstream_patches = ext / "msg-twinsnakes-recomp" / "tools" / "patches"
    url, commit, _ = SOURCES["DolRecomp"]
    for variant, patches in (("DolRecomp-c", DOLRECOMP_C_PATCHES),
                             ("DolRecomp-llvm", None)):
        print(f"{variant} @ {commit[:10]}")
        fetch(ext / variant, url, commit, None)
        names = patches or sorted(p.name for p in upstream_patches.glob("DolRecomp-*.patch"))
        for patch in names:
            apply(ext / variant, upstream_patches / patch)
        if variant == "DolRecomp-llvm":
            apply(ext / variant, PATCHES / "DolRecomp-llvm-nx.patch")

    print(f"ready: {ext}")


if __name__ == "__main__":
    main()

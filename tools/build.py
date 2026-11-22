#!/usr/bin/env python3
"""Generate the game code from your own discs and build MGSTTS.nro.

    python tools/build.py --discs assets/discs/GGSPA4 --dolrecomp PATH \
        --devkitpro /opt/devkitpro [--backend c|llvm] [--jobs N]

Steps:
  1. check the SHA-1 of main.dol and mgso_pal.rel on both discs (PAL GGSPA4);
  2. run DolRecomp on main.dol and mgso_pal.rel into out/gen-<backend>/;
  3. configure and build app/switch into out/build-<backend>/;
  4. lay out out/sd/switch/MGSTTS/ (NRO + symbol maps).

Everything produced here comes from your disc and stays on your computer.
Run tools/prepare_sources.py first.
"""
import argparse
import hashlib
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
EXTERN = ROOT / "extern"
PORT = EXTERN / "msg-twinsnakes-recomp"

# SHA-1 values from msg-twinsnakes-recomp config/GGSPA4.toml (PAL release).
EXPECTED = {
    "sys/main.dol": "124bca49886033df5053d3be1f8748a218ddf60f",
    "files/shared/mgso_pal.rel": "99910b99144cf1c1cf7f8a2183b6ca5e595f65d4",
}
REL_BASE = "0x7F008000"
REL_BSS = "0x8054A180"


def sha1(path: Path) -> str:
    h = hashlib.sha1()
    with open(path, "rb") as f:
        for block in iter(lambda: f.read(1 << 20), b""):
            h.update(block)
    return h.hexdigest()


def run(cmd, env=None, cwd=None):
    print("+", " ".join(str(c) for c in cmd), flush=True)
    subprocess.run([str(c) for c in cmd], check=True, env=env, cwd=cwd)


def check_discs(discs: Path) -> Path:
    for number in (1, 2):
        disc = discs / f"disc{number}"
        for rel, want in EXPECTED.items():
            path = disc / rel
            if not path.is_file():
                sys.exit(f"missing {path} (extract the disc with tools/extract_disc.py)")
            got = sha1(path)
            if got != want:
                sys.exit(f"{path}: SHA-1 {got}, expected {want} (only PAL GGSPA4 is supported)")
        print(f"disc{number}: ok")
    return discs / "disc1"


def generate(args, disc1: Path, gen: Path) -> None:
    dol = disc1 / "sys" / "main.dol"
    rel = disc1 / "files" / "shared" / "mgso_pal.rel"
    jobs = f"-j{args.jobs}"
    if gen.exists():
        shutil.rmtree(gen)
    gen.mkdir(parents=True)
    if args.backend == "c":
        common = [args.dolrecomp, "--backend", "c", "--cpu", "gekko", "--gamecube",
                  "--game-id", "GGSPA4", jobs]
        run(common + [dol, gen / "dol"])
        run(common + ["--rel-base", REL_BASE, "--rel-bss", REL_BSS, rel, gen / "rel"])
        return

    # LLVM route, as documented upstream in docs/decompilation-process.md,
    # with the Switch CPU as target.
    py = sys.executable
    run([py, "-I", PORT / "tools" / "rel-dol-entries.py", rel, "-o", gen / "rel-dol-entries.txt"])
    table = (PORT / "runtime" / "os" / "patch_table.c").read_text(encoding="utf-8")
    entries = [m.group(1) for m in re.finditer(r"\{(0x[0-9A-Fa-f]+)u", table)]
    (gen / "guarded-entries.txt").write_text("\n".join(entries) + "\n", encoding="ascii")
    env = dict(os.environ,
               DOLRECOMP_ENTER_DATA_REFS="1",
               DOLRECOMP_EXTRA_ENTRIES=str(gen / "rel-dol-entries.txt"),
               DOLRECOMP_GUARDED_ENTRIES=str(gen / "guarded-entries.txt"),
               DOLRECOMP_MEM2_BASE="0x3E000000",
               DOLRECOMP_EE_EXIT_WHEN_PENDING="1",
               DOLRECOMP_FP_NATIVE="1",
               DOLRECOMP_PURE_EXTERNAL="1",
               DOLRECOMP_LLVM_OPT_LEVEL="2",
               DOLRECOMP_NO_THINLTO="1")
    common = [args.dolrecomp, "--gamecube", "--cpu", "gekko", "--backend", "llvm",
              "--native-abi", "off", "--targets", "aarch64-a57", jobs]
    run(common + [dol, gen / "dol"], env=env)
    ranges = subprocess.run([py, "-I", str(PORT / "tools" / "dol-ranges.py"),
                             str(gen / "dol" / "generated" / "generated.h")],
                            check=True, capture_output=True, text=True).stdout
    (gen / "dol-ranges.txt").write_text(ranges, encoding="ascii")
    env["DOLRECOMP_EXTERNAL_RANGES"] = str(gen / "dol-ranges.txt")
    run(common + ["--rel-base", REL_BASE, "--rel-bss", REL_BSS, rel, gen / "rel"], env=env)


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--discs", type=Path, default=ROOT / "assets" / "discs" / "GGSPA4",
                    help="folder with disc1/ and disc2/ (Dolphin layout)")
    ap.add_argument("--dolrecomp", type=Path, help="dolrecomp executable (C or LLVM build)")
    ap.add_argument("--devkitpro", type=Path, default=os.environ.get("DEVKITPRO"))
    ap.add_argument("--backend", choices=["c", "llvm"], default="c")
    ap.add_argument("--jobs", type=int, default=os.cpu_count() or 4)
    ap.add_argument("--cmake", default="cmake")
    ap.add_argument("--skip-generate", action="store_true",
                    help="reuse out/gen-<backend> from a previous run")
    args = ap.parse_args()
    if not PORT.is_dir():
        sys.exit("extern/ is missing: run tools/prepare_sources.py first")
    if not args.devkitpro:
        sys.exit("pass --devkitpro or set DEVKITPRO")

    disc1 = check_discs(args.discs.resolve())
    gen = ROOT / "out" / f"gen-{args.backend}"
    if not args.skip_generate:
        if not args.dolrecomp:
            sys.exit("pass --dolrecomp")
        generate(args, disc1, gen)

    sd = ROOT / "out" / "sd" / "switch" / "MGSTTS"
    nro = sd / ("MGSTTS.nro" if args.backend == "c" else "MGSTTS-llvm.nro")
    build = ROOT / "out" / f"build-{args.backend}"
    run([args.cmake, "-S", ROOT / "app" / "switch", "-B", build, "-G", "Ninja",
         f"-DDEVKITPRO={args.devkitpro}", f"-DPython3_EXECUTABLE={sys.executable}",
         f"-DMGS_GEN_DIR={gen}", f"-DMGS_DISC={disc1}", f"-DMGS_NRO_OUT={nro}"])
    run([args.cmake, "--build", build, "--target", "MGSTTS_nro", "-j", str(args.jobs)])

    symbols = sd / "config" / "symbols"
    symbols.mkdir(parents=True, exist_ok=True)
    for src in (PORT / "config" / "symbols").glob("*.txt"):
        shutil.copy2(src, symbols / src.name)
    print(f"\nSD folder: {sd}")
    print("Copy your extracted discs to discs/GGSPA4/disc1 and disc2 inside it.")


if __name__ == "__main__":
    main()

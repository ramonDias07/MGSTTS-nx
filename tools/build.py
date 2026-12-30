#!/usr/bin/env python3
"""Generate the game code from your own discs and build MGSTTS.nro (or MGSTTS-USA.nro with --region us).

    python tools/build.py --discs assets/discs/GGSPA4 --dolrecomp PATH \
        --devkitpro /opt/devkitpro [--region pal|us] [--jobs N]

Steps:
  1. check the SHA-1 of main.dol and the overlay (.rel) on both discs (PAL GGSPA4 or US GGSEA4);
  2. run DolRecomp on both into out/gen-<region>/ (LLVM backend);
  3. configure and build app/switch into out/build-<region>/ (the US sources are
     first converted by tools/make_us_port.py);
  4. lay out out/sd/switch/MGSTTS/ or MGSTTS-USA/ (NRO, settings, symbol maps).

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

REGIONS = {
    "pal": dict(id="GGSPA4", rel="mgso_pal.rel", bss="0x8054A180", folder="MGSTTS", nro="MGSTTS.nro",
                dol_sha="124bca49886033df5053d3be1f8748a218ddf60f", rel_sha="99910b99144cf1c1cf7f8a2183b6ca5e595f65d4"),
    "us": dict(id="GGSEA4", rel="mgso.rel", bss="0x8054A194", folder="MGSTTS-USA", nro="MGSTTS-USA.nro",
               dol_sha="4864afb5eacc8dd11ad98dbf14f79053767d7a6d", rel_sha="239b8426c412b7c58490ccc6e4b7c0c6d78a0340"),
}
REL_BASE = "0x7F008000"


def sha1(path: Path) -> str:
    h = hashlib.sha1()
    with open(path, "rb") as f:
        for block in iter(lambda: f.read(1 << 20), b""):
            h.update(block)
    return h.hexdigest()


def run(cmd, env=None, cwd=None):
    print("+", " ".join(str(c) for c in cmd), flush=True)
    subprocess.run([str(c) for c in cmd], check=True, env=env, cwd=cwd)


def check_discs(discs: Path, reg: dict) -> Path:
    expected = {"sys/main.dol": reg["dol_sha"], f"files/shared/{reg['rel']}": reg["rel_sha"]}
    for number in (1, 2):
        disc = discs / f"disc{number}"
        for rel, want in expected.items():
            path = disc / rel
            if not path.is_file():
                sys.exit(f"missing {path} (extract the disc with tools/extract_disc.py)")
            got = sha1(path)
            if got != want:
                sys.exit(f"{path}: SHA-1 {got}, expected {want} ({reg['id']})")
        print(f"disc{number}: ok")
    return discs / "disc1"


def generate(args, reg: dict, port: Path, disc1: Path, gen: Path) -> None:
    dol = disc1 / "sys" / "main.dol"
    rel = disc1 / "files" / "shared" / reg["rel"]
    jobs = f"-j{args.jobs}"
    if gen.exists():
        shutil.rmtree(gen)
    gen.mkdir(parents=True)

    # LLVM route, as documented upstream in docs/decompilation-process.md,
    # with the Switch CPU as target.
    py = sys.executable
    run([py, "-I", port / "tools" / "rel-dol-entries.py", rel, "-o", gen / "rel-dol-entries.txt"])
    table = (port / "runtime" / "os" / "patch_table.c").read_text(encoding="utf-8")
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
               DOLRECOMP_NO_THINLTO="1",
               DOLRECOMP_LLVM_CACHE="off",
               DOLRECOMP_FASTMEM="1", DOLRECOMP_NO_RESERVATION="1",
               DOLRECOMP_NATIVE_INDIRECT="1", DOLRECOMP_EXIT_REASONS="1",
               DOLRECOMP_NATIVE_RET="1", DOLRECOMP_PATCH_INLINE="1",
               DOLRECOMP_NATIVE_RFI="1", DOLRECOMP_SLICE_GLOBAL="1",
               DOLRECOMP_FP_NATIVE2="1")
    common = [args.dolrecomp, "--gamecube", "--cpu", "gekko", "--backend", "llvm",
              "--native-abi", "off", "--targets", "aarch64-a57", jobs]
    if args.profile_use:
        common += ["--profile-use", str(args.profile_use.resolve())]
    run(common + [dol, gen / "dol"], env=env)
    ranges = subprocess.run([py, "-I", str(port / "tools" / "dol-ranges.py"),
                             str(gen / "dol" / "generated" / "generated.h")],
                            check=True, capture_output=True, text=True).stdout
    (gen / "dol-ranges.txt").write_text(ranges, encoding="ascii")
    env["DOLRECOMP_EXTERNAL_RANGES"] = str(gen / "dol-ranges.txt")
    run(common + ["--rel-base", REL_BASE, "--rel-bss", reg["bss"], rel, gen / "rel"], env=env)


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--region", choices=["pal", "us"], default="pal")
    ap.add_argument("--discs", type=Path,
                    help="folder with disc1/ and disc2/ (Dolphin layout); default assets/discs/<game id>")
    ap.add_argument("--dolrecomp", type=Path, help="dolrecomp executable built from extern/DolRecomp-llvm")
    ap.add_argument("--devkitpro", type=Path, default=os.environ.get("DEVKITPRO"))
    ap.add_argument("--profile-use", type=Path, help="PGO: your own merged .profdata (optional)")
    ap.add_argument("--jobs", type=int, default=os.cpu_count() or 4)
    ap.add_argument("--cmake", default="cmake")
    ap.add_argument("--gen", type=Path, help="folder of the generated code; default out/gen-<region>")
    ap.add_argument("--skip-generate", action="store_true", help="reuse the generated code of a previous run")
    args = ap.parse_args()
    if not PORT.is_dir():
        sys.exit("extern/ is missing: run tools/prepare_sources.py first")
    if not args.devkitpro:
        sys.exit("pass --devkitpro or set DEVKITPRO")

    reg = REGIONS[args.region]
    disc1 = check_discs((args.discs or ROOT / "assets" / "discs" / reg["id"]).resolve(), reg)
    port, app = PORT, ROOT / "app" / "switch"
    if args.region == "us":
        run([sys.executable, ROOT / "tools" / "make_us_port.py"])
        port, app = ROOT / "out" / "us" / "port", ROOT / "out" / "us" / "switch"
    gen = (args.gen or ROOT / "out" / f"gen-{args.region}").resolve()
    if not args.skip_generate:
        if not args.dolrecomp:
            sys.exit("pass --dolrecomp")
        generate(args, reg, port, disc1, gen)

    sd = ROOT / "out" / "sd" / "switch" / reg["folder"]
    build = ROOT / "out" / f"build-{args.region}"
    run([args.cmake, "-S", app, "-B", build, "-G", "Ninja", f"-DMGS_ROOT={ROOT.as_posix()}", f"-DPORT={port.as_posix()}",
         f"-DDEVKITPRO={args.devkitpro}", f"-DPython3_EXECUTABLE={sys.executable}",
         f"-DMGS_GEN_DIR={gen.as_posix()}", f"-DMGS_DISC={disc1.as_posix()}", f"-DMGS_NRO_OUT={(sd / reg['nro']).as_posix()}"])
    run([args.cmake, "--build", build, "--target", "MGSTTS_nro", "-j", str(args.jobs)])

    (sd / "config").mkdir(parents=True, exist_ok=True)
    for src in (ROOT / "app" / "sd" / "config").glob("*"):
        shutil.copy2(src, sd / "config" / src.name)
    (sd / "config" / "no_log").touch()   # the log starts off; the port menu turns it on
    symbols = sd / "config" / "symbols"
    symbols.mkdir(parents=True, exist_ok=True)
    for src in (port / "config" / "symbols").glob("*.txt"):
        shutil.copy2(src, symbols / src.name)
    print(f"\nSD folder: {sd}")
    print("Game data and shaders: run the PC installer (installer/) with your own disc images.")


if __name__ == "__main__":
    main()

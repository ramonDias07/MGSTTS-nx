#!/usr/bin/env python3
"""Build local copies of three devkitA64 archives with pointer tables in RELRO.

The NRO is a PIE. hbloader write-protects .rodata before the program runs, so
constant tables that hold pointers must live in .data.rel.ro instead:

  sysbase  libsysbase.a: move .rodata.dotab_stdnull (iosupport.o).
  libc     libc.a:       move .rodata._C_time_locale (timelocal.o).
  stdcxx   libstdc++.a:  move every .rodata._ZTI* / .rodata._ZTV* section
                         (RTTI and vtables).

The archive in devkitPro is only read; the patched copy is written to --output.
"""
import argparse
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path


def tool(devkitpro: Path, name: str) -> str:
    exe = ".exe" if os.name == "nt" else ""
    return str(devkitpro / "devkitA64" / "bin" / f"aarch64-none-elf-{name}{exe}")


def run(*args, cwd=None, capture=False) -> str:
    result = subprocess.run(args, cwd=cwd, check=True, text=True,
                            stdout=subprocess.PIPE if capture else None)
    return result.stdout if capture else ""


def one_member(devkitpro: Path, output: Path, archive: str, member: str, section: str) -> None:
    source = devkitpro / "devkitA64" / "aarch64-none-elf" / "lib" / archive
    with tempfile.TemporaryDirectory(dir=output.parent) as work:
        run(tool(devkitpro, "ar"), "x", str(source), member, cwd=work)
        obj = Path(work) / member
        patched = Path(work) / "relro.o"
        run(tool(devkitpro, "objcopy"), "--rename-section",
            f".rodata.{section}=.data.rel.ro.{section}", str(obj), str(patched))
        shutil.copyfile(patched, obj)
        shutil.copyfile(source, output)
        run(tool(devkitpro, "ar"), "r", str(output), member, cwd=work)
        run(tool(devkitpro, "ranlib"), str(output))


def sysbase(devkitpro: Path, output: Path) -> None:
    one_member(devkitpro, output, "libsysbase.a", "libsysbase_libsysbase_a-iosupport.o", "dotab_stdnull")


def libc(devkitpro: Path, output: Path) -> None:
    one_member(devkitpro, output, "libc.a", "libc_a-timelocal.o", "_C_time_locale")


SECTION = re.compile(r"\[\s*\d+\]\s+(\.rodata\._ZT[IV]\S*)\s")


def stdcxx(devkitpro: Path, output: Path) -> None:
    source = devkitpro / "devkitA64" / "aarch64-none-elf" / "lib" / "libstdc++.a"
    staged = output.with_name(output.name + ".new")
    with tempfile.TemporaryDirectory(dir=output.parent) as work:
        run(tool(devkitpro, "ar"), "x", str(source), cwd=work)
        objects = sorted(p for p in Path(work).iterdir() if p.suffix == ".o")
        count = 0
        for obj in objects:
            listing = run(tool(devkitpro, "readelf"), "-SW", str(obj), capture=True)
            for line in listing.splitlines():
                m = SECTION.search(line)
                if not m:
                    continue
                old = m.group(1)
                new = ".data.rel.ro." + old[len(".rodata."):]
                run(tool(devkitpro, "objcopy"), "--rename-section", f"{old}={new}", str(obj))
                count += 1
        if count == 0:
            sys.exit("no RTTI/vtable section was moved to RELRO")
        shutil.copyfile(source, staged)
        run(tool(devkitpro, "ar"), "r", str(staged), *[o.name for o in objects], cwd=work)
        run(tool(devkitpro, "ranlib"), str(staged))
        os.replace(staged, output)
    print(f"RTTI/vtable sections moved to RELRO: {count}")


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("archive", choices=["sysbase", "libc", "stdcxx"])
    ap.add_argument("--devkitpro", required=True, type=Path)
    ap.add_argument("--output", required=True, type=Path)
    args = ap.parse_args()
    args.output = args.output.resolve()
    args.output.parent.mkdir(parents=True, exist_ok=True)
    {"sysbase": sysbase, "libc": libc, "stdcxx": stdcxx}[args.archive](args.devkitpro.resolve(), args.output)


if __name__ == "__main__":
    main()

# Build guide

You need your own two discs, European (`GGSPA4`) or US (`GGSEA4`). The script checks the SHA-1 of `sys/main.dol` and of the overlay (`files/shared/mgso_pal.rel` or `mgso.rel`) on both discs, generates the game code with DolRecomp and builds the NRO. Everything that comes from the discs stays on your machine, in `assets/` and `out/`, outside Git.

To play, you don't need any of this: use the release and its installer.

## 1. Tools

- Git, CMake 3.20 or newer, Ninja and Python 3.11 or newer.
- A C/C++ compiler for the PC (Clang or GCC; LLVM-MinGW on Windows).
- LLVM 19 or 20 with its CMake files (`LLVM_DIR`), for DolRecomp's LLVM backend.
- devkitPro with devkitA64, libnx, deko3d and the Switch tools.

```sh
python tools/prepare_sources.py          # downloads the pinned sources into extern/ and applies patches/
cmake -S extern/DolRecomp-llvm -B out/dolrecomp-llvm -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DDOLRECOMP_ENABLE_LLVM=ON -DLLVM_DIR=/path/to/llvm-20/lib/cmake/llvm
cmake --build out/dolrecomp-llvm
```

## 2. Extract the discs

```sh
python tools/extract_disc.py "/path/Disc 1.iso" assets/discs/GGSPA4/disc1
python tools/extract_disc.py "/path/Disc 2.iso" assets/discs/GGSPA4/disc2
```

Use `GGSEA4` for the US discs. The installer can also extract them, including RVZ, NKit and CISO images.

## 3. Generate the code and build

```sh
python tools/build.py --region pal --dolrecomp out/dolrecomp-llvm/dolrecomp --devkitpro /opt/devkitpro
python tools/build.py --region us  --dolrecomp out/dolrecomp-llvm/dolrecomp --devkitpro /opt/devkitpro
```

The generated code takes about 2 GB per version. Use `--skip-generate` to rebuild without generating it again. For the US version, `tools/make_us_port.py` first makes a copy of the port with every game address moved to the US build (`tools/us/addresses.txt`).

The release was also optimized with a profile recorded while playing (PGO). That profile is not published. With your own `.profdata`, pass `--profile-use`; without it the game works, but slower.

The result is in `out/sd/switch/`. Copy it to the SD card and add the game data made by the installer.

## 4. Installer (Windows)

```sh
cmake -S installer -B out/build-installer -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build out/build-installer
```

It compiles the shaders with the same generator and the same compiler (uam) as the NRO. `installer/res/keys-mgs7.bin` is only the list of GPU states seen while playing; the shaders themselves are made on your PC.

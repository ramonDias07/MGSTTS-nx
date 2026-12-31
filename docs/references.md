# References

## Projects used

`tools/prepare_sources.py` downloads every dependency at the versions below. This repository only has the changes made to them.

| Project | Pinned version | Use |
| --- | --- | --- |
| [msg-twinsnakes-recomp](https://github.com/alphanu1/msg-twinsnakes-recomp), Ben Templeman (alphanu1) | `d1fbfec2281042d2eaef43dbb20afedb0ae1d364` | Base of the port: symbols, GameCube SDK runtime (OS, DVD, GX, AX, PAD, CARD, VI) and host. Patched by `msg-twinsnakes-recomp-nx.patch`. |
| [DolRecomp](https://github.com/ExpansionPak/DolRecomp), ExpansionPak and contributors | `71ce7f97419b1bb1ba9a9596c41507f6629e0fb0` | PowerPC static recompiler. Gets the upstream patches of msg-twinsnakes-recomp and `DolRecomp-llvm-nx.patch`. |
| [RecompCore](https://github.com/aharonahdoot/RecompCore), aharonahdoot, derived from [Dolphin](https://github.com/dolphin-emu/dolphin) | `10f7ac4fe48f74485fbc161ebf4d67242e11e671` | GXRuntime (CPU, exceptions, fallback interpreter). `app/gxruntime/cpu.c` is a changed copy of one of its files. |
| [ModernGekko](https://github.com/ExpansionPak/ModernGekko), ExpansionPak and contributors | `edd460adad0e82b56909af1d793642c83b6d31c8` | CPU ABI headers, unchanged. |
| [lm-nx](https://github.com/StevensND/lm-nx), StevensND and contributors | `fa0fa482f94e1fee1c2f9bfa1d631dd9e7b5e222` | Only `LMNX-Deko3D`: Deko3D backend with plume, uam and the shader cache. Patched by `lmnx-deko3d-nx.patch`. |
| [zstd](https://github.com/facebook/zstd), Meta | copy in `installer/third_party/zstd` | Reads RVZ images in the installer. |
| [devkitPro](https://devkitpro.org) | your installation | devkitA64, libnx, deko3d, `nacptool`, `elf2nro`. |

`app/switch/mgs_saltynx.cpp` follows the formats of masagrator's SaltyNX, Status Monitor Overlay and ReverseNX-RT. The port menu, the clock module and the output upscalers come from the author's other ports (Budokai3-nx, XMOW-nx, ds1-nx).

## Licenses

- This repository: GPL-3.0 ([`LICENSE`](../LICENSE)).
- DolRecomp and ModernGekko: GPL-3.0.
- RecompCore/GXRuntime: GPL-3.0 in `GXRuntime/LICENSE`; the rest of RecompCore follows Dolphin (GPL-2.0-or-later) and the files in its `LICENSES/`.
- nlohmann/json 3.11.3 (`app/switch/nlohmann/json.hpp`, used by the auto update): MIT.
- LM-NX: MIT ([`licenses/lm-nx-MIT.txt`](../licenses/lm-nx-MIT.txt)). Inside LMNX-Deko3D: plume (MIT), uam (zlib), parts of Mesa (MIT), xxHash (BSD-2-Clause) and files derived from SwitchWakerHD (MPL-2.0, per file), as stated in LM-NX's `THIRD_PARTY_NOTICES.md`.
- zstd: BSD-3-Clause ([license](../installer/third_party/zstd/LICENSE)).
- **msg-twinsnakes-recomp:** its `THIRD_PARTY.md` says the port is GPL-3.0 (decision of 2026-09-18), but the repository has no `LICENSE` file. This project publishes only a patch over it and downloads the original from GitHub. If its author states another license, the patch will be adjusted or removed.

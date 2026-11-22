# Referências e proveniência

## Projetos usados

Todas as dependências são baixadas por `tools/prepare_sources.py` nas versões abaixo. Nada delas é copiado para este repositório além dos patches.

| Projeto | Versão fixada | Uso |
| --- | --- | --- |
| [msg-twinsnakes-recomp](https://github.com/alphanu1/msg-twinsnakes-recomp), Ben Templeman (alphanu1) | `d1fbfec2281042d2eaef43dbb20afedb0ae1d364` | Base do port: mapas de símbolos, runtime que reimplementa o SDK do GameCube (OS, DVD, GX, AX, PAD, CARD), host, ferramentas e os patches do DolRecomp. Recebe `patches/msg-twinsnakes-recomp-nx.patch`. |
| [DolRecomp](https://github.com/ExpansionPak/DolRecomp), ExpansionPak e colaboradores | `71ce7f97419b1bb1ba9a9596c41507f6629e0fb0` | Recompilador estático PowerPC → C/LLVM. A cópia C recebe só o patch `rel-bss`; a cópia LLVM recebe os oito patches publicados em `tools/patches/` do msg-twinsnakes-recomp. Roda no PC; não entra no NRO. |
| [RecompCore](https://github.com/aharonahdoot/RecompCore), aharonahdoot, derivado do [Dolphin](https://github.com/dolphin-emu/dolphin) | `10f7ac4fe48f74485fbc161ebf4d67242e11e671` | GXRuntime (CPU, exceções e interpretador de fallback) e a ABI `StaticRecomp`. Usado sem alterações. |
| [ModernGekko](https://github.com/ExpansionPak/ModernGekko), ExpansionPak e colaboradores | `edd460adad0e82b56909af1d793642c83b6d31c8` | Cabeçalhos da ABI da CPU (`moderngekko/`). Usado sem alterações. |
| [lm-nx](https://github.com/StevensND/lm-nx), StevensND e colaboradores | `fa0fa482f94e1fee1c2f9bfa1d631dd9e7b5e222` | Só a pasta `LMNX-Deko3D`: backend Deko3D com plume, uam e cache de shaders. Recebe `patches/lmnx-deko3d-nx.patch`. |
| [devkitPro](https://devkitpro.org) | instalação de quem compila | devkitA64, libnx, deko3d, `nacptool` e `elf2nro`. |

## O que os patches mudam

**`msg-twinsnakes-recomp-nx.patch`**

- `host/`: entrada no Switch, log persistente em `sdmc:/switch/MGSTTS/log/` com anel em memória e gravação por thread própria, heartbeat do jogo, amostras de diagnóstico de `sd_stream_pump`, módulo embutido (`builtin:static`), cap inicial de 50 Hz pela região do disco, GX na thread do jogo no Switch, limite do mixer pelo relógio real, prioridades e núcleos das threads, perfil `[prof]` (`host/mgs_prof.h`).
- `runtime/`: leitura de disco, FIFO de GX, shims PowerPC, MMIO, jobs e perfil ajustados ao Horizon; shaders GLSL de GX e TEV para Deko3D (`runtime/gfx/shaders/gx_deko.vert`, `gxtev_deko.frag`); bit de analógico válido na resposta de poll do SI ([PR #13](https://github.com/alphanu1/msg-twinsnakes-recomp/pull/13)).
- `config/sdk-guarded-intrachunk.txt` e `game/module/CMakeLists.txt`: guarda de `DVDReadAbsAsyncPrio` aplicada ao código C gerado (chamadas diretas dentro do mesmo chunk).
- `tests/`: teste dos shims PowerPC.

**`lmnx-deko3d-nx.patch`**

- `CMakeLists.txt`: aceita o toolchain Horizon genérico deste projeto (`MGS_ALLOW_GENERIC_HORIZON`), usa os cabeçalhos e bibliotecas do libnx do devkitPro e fixa o ID da build de shaders.
- `src/native_gfx.cpp` e `include/lmnx/native_gfx.hpp`: `Contexto(bool usarVentana)`, modo off-screen que deixa a janela para o apresentador libnx do port; a swapchain e o VI só são criados com janela (a criação repetida causava User Break em `dkSwapchainCreate`).
- `third_party/plume/plume_deko3d.cpp`: limita as linhas `[memoria]` do log a 8 por tipo.
- `third_party/uam/mesa-imported/codegen/nv50_ir_target_nvc0.cpp`: estado do limite de GPRs estático em vez de `thread_local` (o worker do uam rodava com `TPIDR_EL0` nulo).

## Código deste repositório

- `app/switch/`: adaptadores do Horizon (`video_nx.c`, `input_nx.c`, `audio_nx.c`, `gpu_deko.cpp`, `module_nx.c`, `sdl_compat_nx.c`) e o CMake do NRO. O `gpu_deko.cpp` implementa a interface `mgs_gpu` do runtime sobre o LMNX-Deko3D; o LM-NX foi usado como referência de GX em Deko3D.
- `tools/relro_archive.py`: gera as cópias locais de `libsysbase.a` e `libstdc++.a` com as seções de ponteiros em `.data.rel.ro`.
- `tools/extract_disc.py`: extrai imagens `.iso`/`.gcm` no formato de pastas do Dolphin.
- `tools/build.py`: confere os hashes, roda o DolRecomp (C ou LLVM, seguindo a receita do msg-twinsnakes-recomp) e compila o NRO.

## Licenças

- Este repositório: GPL-3.0 ([`LICENSE`](../LICENSE)).
- DolRecomp e ModernGekko: GPL-3.0.
- RecompCore/GXRuntime: GPL-3.0 no `GXRuntime/LICENSE`; o restante do RecompCore segue o Dolphin (GPL-2.0-or-later) e as licenças em `LICENSES/`.
- LM-NX: MIT ([`licenses/lm-nx-MIT.txt`](../licenses/lm-nx-MIT.txt)). Dentro do LMNX-Deko3D: plume (MIT), uam (zlib), partes do Mesa (MIT), xxHash (BSD-2-Clause) e arquivos derivados do SwitchWakerHD (MPL-2.0 por arquivo), conforme o `THIRD_PARTY_NOTICES.md` do LM-NX.
- **msg-twinsnakes-recomp:** o `THIRD_PARTY.md` do projeto registra que o port é GPL-3.0 (decisão de 2026-09-18), mas o repositório não publica um arquivo `LICENSE`. Este projeto distribui apenas um patch sobre ele e baixa o original do GitHub. Se o autor indicar outra licença, o patch será ajustado ou retirado.

## Como projetos semelhantes pedem o jogo

| Projeto | Entrada e instalação |
| --- | --- |
| [msg-twinsnakes-recomp](https://github.com/alphanu1/msg-twinsnakes-recomp) | Dois discos PAL próprios (`.iso`, `.gcm`, `.rvz` ou pasta extraída). O build confere os hashes e gera o código localmente. |
| [lm-nx](https://github.com/StevensND/lm-nx) | Disco próprio de Luigi's Mansion (USA ou PAL). A página do instalador confere os discos e monta o pacote no navegador; os arquivos do jogo não saem do computador. |
| MGSTTS-nx | Dois discos PAL extraídos. O build confere SHA-1 de `main.dol` e `mgso_pal.rel`, gera C ou LLVM localmente e monta a pasta do SD; os discos vão para `discs/GGSPA4/`. |

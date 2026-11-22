# Compilar e instalar

O build parte dos **dois discos PAL** (`GGSPA4`) de *Metal Gear Solid: The Twin Snakes*. O script confere o SHA-1 de `sys/main.dol` e `files/shared/mgso_pal.rel` nos dois discos, gera o código do jogo com o DolRecomp e compila o NRO. Tudo o que vem do disco fica na sua máquina, em `assets/` e `out/`, fora do Git.

> O port ainda não é jogável. Compile para testar ou ajudar no diagnóstico.

## 1. Preparar as ferramentas

- Git, CMake 3.20 ou superior, Ninja e Python 3.11 ou superior.
- Um compilador C/C++ para o PC (Clang ou GCC; no Windows, LLVM-MinGW) para compilar o DolRecomp.
- Para o backend LLVM: LLVM 19 ou 20 com os arquivos CMake (`LLVM_DIR`). O DolRecomp recusa versões mais novas.
- devkitPro com devkitA64, libnx, deko3d e as ferramentas Switch (`nacptool`, `elf2nro`). [devkitPro](https://devkitpro.org/wiki/Getting_Started)

Na raiz do repositório, baixe as dependências nas versões fixadas e aplique os patches. Isso cria `extern/`.

```sh
python tools/prepare_sources.py
```

Compile o DolRecomp. Para o backend C, use `extern/DolRecomp-c`:

```sh
cmake -S extern/DolRecomp-c -B out/dolrecomp-c -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build out/dolrecomp-c
```

Para o backend LLVM, use `extern/DolRecomp-llvm`:

```sh
cmake -S extern/DolRecomp-llvm -B out/dolrecomp-llvm -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DDOLRECOMP_ENABLE_LLVM=ON -DLLVM_DIR=/caminho/do/llvm-20/lib/cmake/llvm
cmake --build out/dolrecomp-llvm
```

## 2. Extrair os discos

Os dois discos ficam no formato de pastas do Dolphin (`sys/` e `files/`). Para imagens `.iso` ou `.gcm`:

```sh
python tools/extract_disc.py "/caminho/Disc 1.iso" assets/discs/GGSPA4/disc1
python tools/extract_disc.py "/caminho/Disc 2.iso" assets/discs/GGSPA4/disc2
```

Imagens `.rvz`, `.nkit.iso` ou `.wbfs` precisam ser convertidas antes, por exemplo com `DolphinTool convert -f iso -i disco.rvz -o disco.iso`. O `DolphinTool extract` também gera a mesma estrutura.

## 3. Gerar o código e compilar

`--dolrecomp` aponta para o executável da etapa 1. No Windows use os nomes com `.exe`. `--devkitpro` aponta para a pasta que contém `devkitA64`, `libnx` e `tools`.

```sh
python tools/build.py --discs assets/discs/GGSPA4 \
  --dolrecomp out/dolrecomp-c/dolrecomp --devkitpro /opt/devkitpro
```

Para a variante LLVM, acrescente `--backend llvm` e use o `dolrecomp` de `out/dolrecomp-llvm`. Ela gera `MGSTTS-llvm.nro` e grava o log em `MGSTTS-llvm.log`, então as duas variantes podem ficar na mesma pasta do SD.

O script gera o código em `out/gen-c/` ou `out/gen-llvm/` (cerca de 300 MB em C; perto de 2 GB em LLVM), compila em `out/build-<backend>/` e monta `out/sd/switch/MGSTTS/`. Para recompilar sem gerar de novo, use `--skip-generate`.

## 4. Copiar para o Switch

Copie `out/sd/switch/MGSTTS/` para `/switch/` no cartão e acrescente os dois discos extraídos:

```text
/switch/MGSTTS/
  MGSTTS.nro                  (ou MGSTTS-llvm.nro)
  config/symbols/...          mapas de símbolos do msg-twinsnakes-recomp, usados no log
  discs/GGSPA4/disc1/sys/...  e disc1/files/...
  discs/GGSPA4/disc2/sys/...  e disc2/files/...
  log/MGSTTS.log              criado na execução
```

Abra o Homebrew Menu em modo aplicativo, segurando `R` ao iniciar um jogo, ou use um forwarder, e selecione o NRO. O log é sobrescrito a cada execução; copie-o antes de testar de novo.

`assets/`, `extern/` e `out/` são resultados locais e ficam fora do Git.

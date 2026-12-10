# MGSTTS-nx — Metal Gear Solid: The Twin Snakes para Nintendo Switch

Port homebrew não oficial, **em desenvolvimento**, de **Metal Gear Solid: The Twin Snakes** (GameCube) para Nintendo Switch. O DolRecomp recompila o código PowerPC do jogo para ARM64, o runtime do msg-twinsnakes-recomp reimplementa o SDK do GameCube e o port desenha com Deko3D.

> **Ainda não é jogável.** No teste de 22/11/2026 a build LLVM chegou ao gameplay no Switch físico, com controle funcionando, mas faltam texturas e efeitos (a água não aparece) e o jogo roda a cerca de 42% da velocidade. Não há release: quem quiser acompanhar ou ajudar compila a partir da branch `main`. As correções feitas depois desse teste (GX na GPU, iluminação, menu do port, desempenho) ainda estão sendo testadas e serão trazidas para o repositório.

[Como compilar](docs/build.md) · [Capturas](#capturas-no-switch) · [Estado e diagnóstico](docs/estado.md) · [Referências](docs/referencias.md) · [English overview](#english-overview)

## Créditos e referências

**Como eu trabalho:** na verdade sou mais um Dr. Frankenstein. Pego técnicas e partes de vários ports, encaixo e crio o que ainda falta para cada jogo rodar. Os maiores ganhos vêm de quem cria do zero: **ChanseyIsTheBest** (a base renut_nx, por trás de quase todos os ports novos de 360) e **StevensND** (NFSMW-NX, LM-NX, Gears-NX e anos de mods e patches de 60 fps para Switch). Sem eles, quase nada aqui rodaria tão bem, nem chegaria aqui tão rápido. Obrigado! Este port parte da recompilação do Twin Snakes do alphanu1 e roda sobre o backend LMNX-Deko3D do LM-NX do StevensND.

> **How I work:** honestly, I'm more of a Dr. Frankenstein. I take techniques and pieces from many ports, fit them together, and create whatever is still missing for each game to run. The biggest gains come from people who build things from scratch: **ChanseyIsTheBest** (the renut_nx base behind almost all the new 360 ports) and **StevensND** (NFSMW-NX, LM-NX, Gears-NX, and years of Switch mods and 60 fps patches). Without them, almost nothing here would run as well as it does, or get here so fast. Thank you! This port starts from alphanu1's Twin Snakes recomp and runs on the LMNX-Deko3D backend from StevensND's LM-NX.

### Jogo original

- **Metal Gear Solid: The Twin Snakes** (GameCube, 2004) foi desenvolvido pela **Silicon Knights** com a **Konami Computer Entertainment Japan** e publicado pela **Konami**. É o remake de *Metal Gear Solid* (1998).
- **Metal Gear** foi criado por **Hideo Kojima**. A série pertence à **Konami Digital Entertainment**.

O jogo, os personagens, a arte, a música, as vozes e o design pertencem a essas empresas e às equipes que os criaram. Se você gosta deste port, apoie as versões oficiais.

### Port e ferramentas

- **Ben Templeman (alphanu1)** pela recompilação nativa de The Twin Snakes: recuperação de símbolos, runtime que reimplementa o SDK do GameCube, host e patches do DolRecomp. Este port parte dela. [msg-twinsnakes-recomp](https://github.com/alphanu1/msg-twinsnakes-recomp)
- **ExpansionPak** e colaboradores pelo recompilador estático e pelos cabeçalhos da ABI da CPU. [DolRecomp](https://github.com/ExpansionPak/DolRecomp) · [ModernGekko](https://github.com/ExpansionPak/ModernGekko)
- **aharonahdoot** e o **Dolphin Emulator Project** pelo RecompCore, de onde vêm o GXRuntime e a ABI de recompilação estática. [RecompCore](https://github.com/aharonahdoot/RecompCore) · [Dolphin](https://github.com/dolphin-emu/dolphin)
- **StevensND** e colaboradores pelo LM-NX e pelo backend LMNX-Deko3D, que adapta o plume do banjo-nx e o uam. [lm-nx](https://github.com/StevensND/lm-nx)
- **renderbag / hedge-dev** pelo plume, **fincs / devkitPro** pelo uam, **colaboradores do Mesa**, **SwitchWaker/SwitchWakerHD** e **Yann Collet** (xxHash), incluídos no LMNX-Deko3D.
- **devkitPro** pelo devkitA64, libnx e deko3d. [devkitPro](https://devkitpro.org)

Veja de onde veio cada parte e o que foi alterado em [Referências](docs/referencias.md).

## Estado do port

| Área | Estado |
| --- | --- |
| Switch físico | Testado em várias builds de diagnóstico até 05/11/2026. O NRO monta `disc1` e `disc2`, carrega `main.dol` e o módulo `mgso_pal.rel` embutido, inicia Deko3D e o áudio, e conta quadros até cerca de 1.145. Depois disso o jogo fica preso num laço da leitura de stream (`sd_stream_pump`), os quadros param, o mixer só envia silêncio e o jogo não consulta mais o controle. A imagem que aparece é quase toda escura. |
| Builds atuais | Duas variantes aguardam teste no console: **C** (`MGSTTS.nro`, gerado pelo backend C do DolRecomp, com log em anel e threads redistribuídas entre os núcleos) e **LLVM** (`MGSTTS-llvm.nro`, código nativo AArch64 gerado pelo backend LLVM). Nenhuma das duas foi validada. |
| Emuladores | O Eden não serviu de referência: fechou ao carregar o NRO ou ficou em quadro preto. Só o console conta. |
| Próximos passos | Corrigir o laço de `sd_stream_pump` e a simulação AX do áudio; depois validar cenas, controles, saves, som e a troca de disco. |

O histórico das tentativas e o que cada log mostrou está em [Estado e diagnóstico](docs/estado.md).

## O que você precisa

- Os **dois discos PAL** (`GGSPA4`) de um exemplar seu. Discos de GameCube não são lidos por drive de PC; o dump é feito num Wii com CleanRip.
- Os executáveis precisam bater com estes hashes (iguais nos dois discos):

| Arquivo | SHA-1 | SHA-256 |
| --- | --- | --- |
| `sys/main.dol` | `124bca49886033df5053d3be1f8748a218ddf60f` | `41dc43d78ff045ddc9f1f9c22394ff8ebb9bfc403c7b7a5c47251ef0fe72d0db` |
| `files/shared/mgso_pal.rel` | `99910b99144cf1c1cf7f8a2183b6ca5e595f65d4` | `1fef55de3a3a522b258055a54a20abca4dd214f4a46bb57fe30d3c813ccc9b1f` |

- Nintendo Switch com acesso ao Homebrew Menu em modo aplicativo e um cartão SD com cerca de 3 GB livres.
- Python 3, Git, CMake, Ninja, devkitPro e o DolRecomp compilado, conforme o [guia de build](docs/build.md).

As versões USA (`GGSEA4`) e japonesa (`GGSJA4`) ainda não funcionam: todos os endereços do projeto pertencem à build PAL.

## O que há no código

| Pasta | Conteúdo |
| --- | --- |
| `app/switch/` | Projeto CMake do NRO e os adaptadores do Horizon: vídeo e controle com libnx, áudio com audren, GPU Deko3D para a interface `mgs_gpu`, módulo DOL+REL ligado estaticamente e compatibilidade de threads. |
| `patches/` | Alterações sobre versões fixas do msg-twinsnakes-recomp (runtime, host, log, perfil, shaders GX para Deko3D) e do LMNX-Deko3D (modo off-screen, correções de TLS e de swapchain). |
| `tools/` | Busca e preparo das dependências, extração do disco, geração do código com o DolRecomp, preparo de bibliotecas RELRO e montagem da pasta do SD. |
| `docs/` | Guia de compilação, estado do port e referências. |

## No Switch

O port ainda não tem menu próprio. O controle segue o mapeamento do GameCube:

| Switch | GameCube |
| --- | --- |
| `A` `B` `X` `Y` | `A` `B` `X` `Y` |
| `+` | `Start` |
| `−` | `Z` |
| Analógico esquerdo e direito | Analógico e C-stick |
| `L` / `R` | Gatilhos pressionados até o fim (com clique) |
| `ZL` / `ZR` | Gatilhos pela metade |
| Direcional | Direcional |

Cada execução grava o log em `/switch/MGSTTS/log/MGSTTS.log` (ou `MGSTTS-llvm.log`). Se for testar, mande esse arquivo junto.

## Capturas no Switch

Capturas feitas no Switch físico em 22/11/2026, com a build LLVM de diagnóstico. O jogo já chega ao gameplay e responde ao controle, mas ainda faltam texturas e efeitos.

![Snake na doca, gameplay no Switch](docs/screenshots/gameplay-doca.jpg)

![Snake na passarela durante os créditos de abertura](docs/screenshots/gameplay-passarela.jpg)

## Contribuições

Ajuda é bem-vinda, principalmente em diagnóstico no console. Ao testar, informe qual NRO usou (C ou LLVM, hash ou data da build), até onde o jogo chegou e anexe o log. Para propor uma correção, explique o que o log mostrava antes e depois. [Issues](https://github.com/ramonDias07/MGSTTS-nx/issues) · [Contribuidores](CONTRIBUTORS.md)

Se o projeto interessa a você, deixe uma estrela no GitHub para acompanhar o repositório.

## English overview

**MGSTTS-nx** is an unofficial, **work-in-progress** Nintendo Switch homebrew port of **Metal Gear Solid: The Twin Snakes** (GameCube, PAL `GGSPA4`). DolRecomp statically recompiles the game's PowerPC code to ARM64, the msg-twinsnakes-recomp runtime reimplements the GameCube SDK, and rendering goes through Deko3D.

**It is not playable yet.** In the 22/11/2026 test on a physical Switch, the LLVM build reached gameplay with working controls, but textures and effects are missing (no water yet) and it runs at about 42% speed ([screenshots](#capturas-no-switch)). Fixes made after that test (GX on the GPU, lighting, port menu, performance) are still being tested and will be brought to the repository. There is no release: build from `main` with your own two PAL discs. Console test reports with the log file (`/switch/MGSTTS/log/`) are welcome, in English or Portuguese. [Build guide in Portuguese](docs/build.md) · [Status](docs/estado.md) · [Issues](https://github.com/ramonDias07/MGSTTS-nx/issues)

**Original game and legal notice.** *Metal Gear Solid: The Twin Snakes* was developed by **Silicon Knights** with **Konami Computer Entertainment Japan** and published by **Konami**. *Metal Gear* was created by **Hideo Kojima** and belongs to **Konami Digital Entertainment**. This is a non-commercial fan project. It is **not affiliated with or endorsed by** Konami, Silicon Knights or Nintendo. This repository contains no game code or assets, and nothing here derives from leaked source code. You must own the original discs and make your own dump. Rights holders with a concern can open an issue, and the material will be reviewed or removed promptly.

## Apoio / Support

Se você curte o projeto e quiser apoiar / If you enjoy my work and want to support me:

[![ko-fi](https://ko-fi.com/img/githubbutton_sm.svg)](https://ko-fi.com/houndbrramon)

## Aviso legal

Este é um projeto de fãs, não oficial e sem fins lucrativos. **Não tem afiliação, patrocínio nem aprovação** da Konami, Silicon Knights ou Nintendo.

- *Metal Gear*, *Metal Gear Solid* e *The Twin Snakes* são marcas e obras protegidas da Konami Digital Entertainment. *Nintendo*, *GameCube* e *Nintendo Switch* são marcas da Nintendo. Os nomes aparecem aqui só para indicar compatibilidade.
- Este repositório **não distribui** o jogo, seus executáveis (`main.dol`, `.rel`), arquivos de dados, áudio, vídeo, texturas, código recompilado nem chaves. Para compilar, é preciso um disco original adquirido legalmente e um dump feito pela própria pessoa. Não peça nem compartilhe ISOs ou NROs que contenham código do jogo.
- Como no projeto de origem, **nada aqui vem de código-fonte vazado**. O trabalho parte da análise do binário de GameCube e de bibliotecas públicas.
- Titulares de direitos com alguma objeção podem abrir uma [issue](https://github.com/ramonDias07/MGSTTS-nx/issues). O material será revisto ou removido prontamente.

## Licenças

O código deste port segue a GPL-3.0. As dependências mantêm suas licenças: DolRecomp e ModernGekko (GPL-3.0), RecompCore/Dolphin (GPL-2.0-or-later e outras, por arquivo), LM-NX (MIT, cópia em [`licenses/`](licenses/)), plume (MIT), uam (zlib), Mesa (MIT) e xxHash (BSD-2-Clause). O msg-twinsnakes-recomp declara a GPL-3.0 no seu `THIRD_PARTY.md`, mas não publica arquivo de licença; veja a observação em [Referências](docs/referencias.md#licenças). A GPL-3.0 vale apenas para o código deste repositório e não cobre o jogo original nem os dados extraídos dele. O dump, os executáveis do jogo, o código gerado, os NROs e os saves ficam no computador de quem compila.

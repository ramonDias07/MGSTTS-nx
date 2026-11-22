# Estado e diagnóstico

Resumo do que já foi testado no Switch físico. Nenhuma build é jogável até agora.

## O que funciona

- Geração dos 25 chunks do `main.dol` e dos 278 do `mgso_pal.rel` com o backend C do DolRecomp (2.287 e 21.594 objetos no backend LLVM, sem erros).
- Compilação ARM64, link estrito e empacotamento `elf2nro`. As tabelas de ponteiros de `libsysbase` e as RTTI/vtables de `libstdc++` vão para `.data.rel.ro` numa cópia local, porque o hbloader protege `.rodata` antes de entrar no NRO.
- No console: log em `/switch/MGSTTS/log/`, montagem dos dois discos, carga do DOL e do módulo REL embutido no NRO, inicialização do Deko3D, do controle e do áudio.

## O que já foi corrigido

| Sintoma no console | Causa e correção |
| --- | --- |
| Data Abort em `0x10` ao iniciar | O compilador de shaders (uam) gravava estado em `thread_local` com `TPIDR_EL0` nulo. O estado virou estático no LMNX-Deko3D. |
| User Break em `dkSwapchainCreate` | A swapchain era criada de novo fora do bloco da janela, inclusive no modo off-screen. A chamada repetida foi retirada. |
| `No module found and none given` | O host não selecionava o módulo já embutido. Agora usa `builtin:static`. |
| `audrvMixAdd=-1`, sem som | Os dois mix buffers estavam reservados para a saída. O áudio passou a usar direto a mixagem final estéreo, com dois canais. |
| Quadro 0 parado com GX em thread | A thread de GX não consumia os comandos. No Switch o GX volta a rodar na thread do jogo. |

## Onde está parado

O teste de 05/11/2026 com a build GX na thread do jogo chegou ao quadro 1.145. A partir daí o jogo fica repetidamente em `0x80054A24`, dentro de `sd_stream_pump`, a rotina que alimenta os streams de áudio e vídeo a partir do disco. Os quadros param, o mixer só envia silêncio e o SI deixa de receber consultas do jogo, embora o HID detecte os botões. A falha está no fluxo de mídia antes da leitura do controle, e não em arquivos incompletos no SD. A imagem até ali é quase toda escura.

Os logs também mostram que o jogo nunca habilita o poll automático do SI (`SIPOLL EN0`), o que ainda não foi tratado.

## Builds aguardando teste

- **C, fase 1 de desempenho (21/11/2026).** Log em anel de 256 KB gravado por uma thread de baixa prioridade, heartbeat do jogo a cada 50 milhões de passos, traces de disco e de passos só por variável de ambiente, threads distribuídas entre os núcleos (jogo no 1, mixer e apresentação no 0, jobs no 2), apresentação por variável de condição e linha `[prof]` a cada 5 s com o tempo de cada etapa. A resposta de poll do SI marca o bit de analógico válido, como no PR #13 do msg-twinsnakes-recomp.
- **LLVM (21/11/2026).** Mesmo runtime, com o código gerado pelo backend LLVM para Cortex-A57, conforme a receita de `docs/decompilation-process.md` do msg-twinsnakes-recomp. O NRO tem cerca de 229 MB.

## Emuladores

Os testes no Eden não mostraram imagem do jogo: ele fechou ao carregar o NRO, terminou durante a criação de pipelines Vulkan ou ficou em quadro preto (suas chamadas NVDRV estão marcadas como stub). Os testes que contam são no console.

## Como relatar um teste

Inclua a variante (C ou LLVM), a data da build ou o hash do NRO, por quanto tempo rodou, o que apareceu na tela e o arquivo `log/MGSTTS.log` (ou `MGSTTS-llvm.log`). Se houver crash do Atmosphère, anexe também o relatório de `/atmosphere/crash_reports/`.

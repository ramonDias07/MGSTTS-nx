cmake_minimum_required(VERSION 3.20)
set(CMAKE_SYSTEM_NAME Generic)
set(CMAKE_SYSTEM_PROCESSOR aarch64)
set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
# devkitPro root (contains devkitA64, libnx and tools). Pass -DDEVKITPRO=...
# or set the DEVKITPRO environment variable.
if(NOT DEVKITPRO)
  set(DEVKITPRO "$ENV{DEVKITPRO}")
endif()
if(NOT DEVKITPRO)
  message(FATAL_ERROR "Set DEVKITPRO to the devkitPro root")
endif()
file(TO_CMAKE_PATH "${DEVKITPRO}" DEVKITPRO)
set(DEVKITPRO "${DEVKITPRO}" CACHE PATH "devkitPro root" FORCE)
set(ENV{DEVKITPRO} "${DEVKITPRO}")
if(CMAKE_HOST_WIN32)
  set(MGS_EXE ".exe")
else()
  set(MGS_EXE "")
endif()
set(CMAKE_C_COMPILER "${DEVKITPRO}/devkitA64/bin/aarch64-none-elf-gcc${MGS_EXE}")
set(CMAKE_CXX_COMPILER "${DEVKITPRO}/devkitA64/bin/aarch64-none-elf-g++${MGS_EXE}")
set(CMAKE_AR "${DEVKITPRO}/devkitA64/bin/aarch64-none-elf-ar${MGS_EXE}")
set(CMAKE_RANLIB "${DEVKITPRO}/devkitA64/bin/aarch64-none-elf-ranlib${MGS_EXE}")
project(mgstts_switch C CXX)
set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
string(TIMESTAMP MGS_BUILD_TIMESTAMP "%Y-%m-%dT%H:%M:%SZ" UTC)
# Pinned upstream trees, fetched and patched by tools/prepare_sources.py.
if(NOT MGS_ROOT)
  set(MGS_ROOT "${CMAKE_CURRENT_LIST_DIR}/../..")
endif()
set(MGS_EXTERN_DIR "${MGS_ROOT}/extern" CACHE PATH "Folder prepared by tools/prepare_sources.py")
set(PORT "${MGS_EXTERN_DIR}/msg-twinsnakes-recomp" CACHE PATH "Port sources (the US build points it to its converted copy)")
set(GX "${MGS_EXTERN_DIR}/RecompCore/GXRuntime")
set(ABI "${MGS_EXTERN_DIR}/ModernGekko/include")
set(RECOMP "${MGS_EXTERN_DIR}/RecompCore/Source/Core/Core/PowerPC/StaticRecomp")
set(MGS_LMNX_DIR "${MGS_EXTERN_DIR}/lm-nx/LMNX-Deko3D")
set(GLUE "${PORT}/game/module")
# Generated code: C chunks (DolRecomp --backend c) or native LLVM objects for
# aarch64 (--backend llvm --targets aarch64-a57). Produced locally from your
# own disc by tools/build.py; never committed.
set(MGS_GEN_DIR "${MGS_ROOT}/out/gen-c" CACHE PATH "DolRecomp output root (dol/ and rel/)")
set(MGS_DISC "${MGS_ROOT}/assets/discs/GGSPA4/disc1" CACHE PATH "Extracted disc 1 (sys/ and files/)")
set(MGS_NRO_OUT "${MGS_ROOT}/out/sd/switch/MGSTTS/MGSTTS.nro" CACHE FILEPATH "NRO output path")
find_package(Python3 REQUIRED COMPONENTS Interpreter)
file(GLOB MGS_DOL_C_CHUNKS "${MGS_GEN_DIR}/dol/generated/chunks/*.c")
if(MGS_DOL_C_CHUNKS)
  set(MGS_NATIVE OFF)
else()
  set(MGS_NATIVE ON)
endif()
message(STATUS "MGS generated code: ${MGS_GEN_DIR} native=${MGS_NATIVE}")

# The game's translated main.dol contains same-chunk calls that bypass the
# normal module dispatcher. Keep only the DVD entry demonstrated by the
# current boot trace; a broad guard list overflowed the host stack.
set(MGS_PROJECT_PYTHON "${Python3_EXECUTABLE}")
add_custom_target(mgs_patch_guards
  COMMAND "${MGS_PROJECT_PYTHON}"
          "${PORT}/tools/inject-patch-guards.py"
          --chunks "${MGS_GEN_DIR}/dol/generated/chunks"
          --symbols "${PORT}/config/symbols/main.dol.symbols.txt"
          --implemented "${PORT}/config/sdk-guarded-intrachunk.txt"
  DEPENDS "${PORT}/tools/inject-patch-guards.py"
          "${PORT}/config/sdk-guarded-intrachunk.txt"
          "${PORT}/config/symbols/main.dol.symbols.txt"
  COMMENT "Applying evidence-driven guards to generated DOL code"
  VERBATIM)

# Local, game-owned Deko3D renderer snapshot copied from the LM-NX reference.
# It is compiled into the game for the MgsGpu Deko3D adapter.
set(MGS_ALLOW_GENERIC_HORIZON ON)
add_subdirectory("${MGS_LMNX_DIR}"
                 "${CMAKE_CURRENT_BINARY_DIR}/LMNX-Deko3D")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
  "${PORT}/runtime/gfx/shaders/gx_deko.vert"
  "${PORT}/runtime/gfx/shaders/gx_deko_attr.vert"
  "${PORT}/runtime/gfx/shaders/gxtev_deko.frag")
file(READ "${PORT}/runtime/gfx/shaders/gx_deko.vert" MGS_GPU_DEKO_VERTEX_GLSL)
# Fase 20: the vertex-attribute variant of the same shader (the default; config/vtx_pull selects the other).
file(READ "${PORT}/runtime/gfx/shaders/gx_deko_attr.vert" MGS_GPU_DEKO_VERTEX_ATTR_GLSL)
file(READ "${PORT}/runtime/gfx/shaders/gxtev_deko.frag" MGS_GPU_DEKO_FRAGMENT_GLSL)
configure_file(gpu_shaders.hpp.in "${CMAKE_CURRENT_BINARY_DIR}/gpu_shaders.hpp" @ONLY)
set(MGS_PYTHON "${Python3_EXECUTABLE}")
foreach(part dol rel)
  set(GEN "${MGS_GEN_DIR}/${part}/generated")
  if(MGS_NATIVE)
    file(GLOB CHUNKS CONFIGURE_DEPENDS "${GEN}/chunks/*.o")
    set(IDX "${CMAKE_CURRENT_BINARY_DIR}/${part}_native_index.inc")
    add_custom_command(OUTPUT "${IDX}"
      COMMAND "${MGS_PYTHON}" -I "${GLUE}/gen_native_index.py" "${GEN}" MGS_IDX "${IDX}"
      DEPENDS "${GLUE}/gen_native_index.py" "${GEN}/generated.h"
      COMMENT "Indexing ${part} native functions")
    add_library(mgs_${part}_arm64 STATIC ${CHUNKS} "${GLUE}/${part}_bridge.c" "${IDX}")
    target_compile_definitions(mgs_${part}_arm64 PRIVATE MGS_NATIVE_INDEX="${IDX}")
  else()
    file(GLOB CHUNKS CONFIGURE_DEPENDS "${GEN}/chunks/*.c")
    add_library(mgs_${part}_arm64 STATIC ${CHUNKS} "${GLUE}/${part}_bridge.c")
    if(part STREQUAL "dol")
      add_dependencies(mgs_${part}_arm64 mgs_patch_guards)
    endif()
  endif()
  target_include_directories(mgs_${part}_arm64 PRIVATE "${GX}/include" "${GLUE}")
  target_compile_definitions(mgs_${part}_arm64 PRIVATE DOLRECOMP_ENABLE_REPLACEMENTS=1 DOLRECOMP_CPU_HEADER="mgs_cpu.h" MGS_GENERATED_HEADER="${GEN}/generated.h")
  target_compile_options(mgs_${part}_arm64 PRIVATE -O2 -fno-fast-math -ffp-contract=off -march=armv8-a+crc+crypto -mtune=cortex-a57 -ffunction-sections -fdata-sections)
endforeach()
add_library(mgs_cpu_arm64 STATIC "${GLUE}/dispatch.c" "${MGS_ROOT}/app/gxruntime/cpu.c" "${GX}/src/core/cpu_exception.c" "${GX}/src/core/cpu_interpreter.c" "${GX}/src/core/cpu_interpreter_table.c" "${GX}/src/core/cpu_interpreter_float.c" "${GX}/src/core/cpu_interpreter_integer.c")
target_include_directories(mgs_cpu_arm64 PRIVATE "${GX}/include" "${GLUE}")
target_compile_options(mgs_cpu_arm64 PRIVATE -O2 -fno-fast-math -ffp-contract=off -march=armv8-a+crc+crypto -mtune=cortex-a57)

# The game-facing GX/DVD/OS implementation is platform-neutral; compile it
# separately from the SDL desktop front end and attach the native Horizon
# framebuffer/controller adapters below.
add_library(mgs_runtime_switch STATIC
  ${PORT}/runtime/memory/guest.c
  ${PORT}/runtime/os/os_report.c ${PORT}/runtime/os/card_shims.c
  ${PORT}/runtime/os/mem_shims.c ${PORT}/runtime/os/os_time.c
  ${PORT}/runtime/os/boot_info.c ${PORT}/runtime/dsp/aram.c
  ${PORT}/runtime/gx/efb.c ${PORT}/runtime/gx/fifo.c
  ${PORT}/runtime/gx/vertex.c ${PORT}/runtime/gx/raster.c
  ${PORT}/runtime/gx/bp.c ${PORT}/runtime/gx/texture.c
  ${PORT}/runtime/gx/tev.c
  ${CMAKE_CURRENT_LIST_DIR}/gpu_deko.cpp
  ${CMAKE_CURRENT_LIST_DIR}/tev_shadergen.cpp   # Fase 6: specialised TEV fragment shaders
  ${PORT}/runtime/os/os_thread.c ${PORT}/runtime/os/cpu_seam.c
  ${PORT}/runtime/os/ppc_shims.c ${PORT}/runtime/os/patch_table.c
  ${PORT}/runtime/platform/jobs.c ${PORT}/runtime/platform/mmio.c
  ${PORT}/runtime/platform/exi_card.c ${PORT}/runtime/platform/exi_ipl.c
  ${PORT}/runtime/platform/profile.c ${PORT}/runtime/dvd/fst.c
  ${PORT}/runtime/dvd/disc.c ${PORT}/runtime/dvd/disc_locate.c
  ${PORT}/runtime/dvd/dvd.c ${PORT}/runtime/dvd/dol.c
  ${PORT}/runtime/dvd/dvd_shims.c ${PORT}/runtime/dvd/disc_swap.c
  ${PORT}/runtime/pad/pad.c
  ${CMAKE_CURRENT_LIST_DIR}/video_nx.c
  ${CMAKE_CURRENT_LIST_DIR}/input_nx.c
  ${CMAKE_CURRENT_LIST_DIR}/clock_nx.cpp   # Fase 43: on-demand CPU clock boost (copy of XMOW's); 15/12: CPU + GPU UP TO + official GPU boost (ds1_clock.cpp)
  ${CMAKE_CURRENT_LIST_DIR}/apm_nx.cpp     # 15/12: official GPU boost (apm 460.8) + clkrst helpers, from the SDK's switch_apm.cpp
  ${CMAKE_CURRENT_LIST_DIR}/mgs_painel.cpp   # Fase 117: CPU-drawn menu panel (LP3 look), console font via pl + stb_truetype
  ${CMAKE_CURRENT_LIST_DIR}/mgs_saltynx.cpp   # Fase 122: SaltyNX block for Status Monitor (FPS/RES), from the Wolverine port
  ${CMAKE_CURRENT_LIST_DIR}/mgs_update.cpp   # Fase 198: auto updater at start (from the LP2-nx one)
  ${CMAKE_CURRENT_LIST_DIR}/menu_nx.cpp)   # PORT MENU (22/11/2026), see menu_nx.h
# Fase 198: mgs_build_stamp.h (MGS_BUILD_UNIX) is rewritten at every build.
add_custom_target(mgs_build_stamp ALL
  COMMAND ${CMAKE_COMMAND} "-DOUT=${CMAKE_CURRENT_BINARY_DIR}/mgs_build_stamp.h" -P "${CMAKE_CURRENT_LIST_DIR}/build_stamp.cmake"
  BYPRODUCTS "${CMAKE_CURRENT_BINARY_DIR}/mgs_build_stamp.h")
add_dependencies(mgs_runtime_switch mgs_build_stamp)
target_include_directories(mgs_runtime_switch PRIVATE "${DEVKITPRO}/portlibs/switch/include")
target_include_directories(mgs_runtime_switch PUBLIC ${PORT}/runtime ${PORT}/runtime/os "${DEVKITPRO}/libnx/include")
target_include_directories(mgs_runtime_switch PRIVATE
  "${CMAKE_CURRENT_BINARY_DIR}"
  "${MGS_LMNX_DIR}/include"
  "${MGS_LMNX_DIR}/third_party/plume")
target_compile_definitions(mgs_runtime_switch PRIVATE __SWITCH__)
target_compile_options(mgs_runtime_switch PRIVATE -O2 -fno-fast-math -Wall -Wextra -march=armv8-a+crc+crypto -mtune=cortex-a57)
target_link_libraries(mgs_runtime_switch PUBLIC lmnx_deko3d)
# Fase 5b: host-side GX/graphics sources only. -O3 plus no errno-setting math
# and FMA contraction; NOT -ffast-math (NaN/inf semantics are kept). Per-source
# options come after the target-wide -O2 on the command line, so they win.
# Guest/generated code, hle_native.c and the recompiler runtime are untouched.
set_source_files_properties(
  ${PORT}/runtime/gx/efb.c ${PORT}/runtime/gx/fifo.c ${PORT}/runtime/gx/vertex.c
  ${PORT}/runtime/gx/raster.c ${PORT}/runtime/gx/bp.c ${PORT}/runtime/gx/texture.c
  ${PORT}/runtime/gx/tev.c ${CMAKE_CURRENT_LIST_DIR}/gpu_deko.cpp
  ${CMAKE_CURRENT_LIST_DIR}/tev_shadergen.cpp
  PROPERTIES COMPILE_OPTIONS "-O3;-fno-math-errno;-ffp-contract=fast")

# Static resolver and dispatch for the DOL+REL images. The source-generated
# tables are derived from your own disc at build time and never committed.
if(MGS_NATIVE)
  set(MGS_TABLES "${CMAKE_CURRENT_BINARY_DIR}/tables/module_tables.inc")
  add_custom_command(OUTPUT "${MGS_TABLES}"
    COMMAND "${MGS_PYTHON}" -I "${GLUE}/gen_combined_tables.py"
            --dol-generated "${MGS_GEN_DIR}/dol/generated" --dol "${MGS_DISC}/sys/main.dol"
            --rel-generated "${MGS_GEN_DIR}/rel/generated" --rel "${MGS_DISC}/files/shared/mgso_pal.rel"
            --rel-base 0x7F008000 --out "${MGS_TABLES}"
    DEPENDS "${GLUE}/gen_combined_tables.py" "${MGS_GEN_DIR}/dol/generated/generated.h"
            "${MGS_GEN_DIR}/rel/generated/generated.h"
    COMMENT "Generating module tables for the native build")
  add_custom_target(mgs_tables DEPENDS "${MGS_TABLES}")
endif()
add_library(mgs_module_switch OBJECT
  ${PORT}/game/module/module_export.c
  ${PORT}/game/module/dispatch.c
  module_nx.c)
if(MGS_NATIVE)
  add_dependencies(mgs_module_switch mgs_tables)
  target_include_directories(mgs_module_switch BEFORE PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/tables")
endif()
target_include_directories(mgs_module_switch PRIVATE
  "${PORT}/game/module" "${ABI}" "${RECOMP}" "${GX}/include"
  "${MGS_GEN_DIR}/dol/generated"
  "${CMAKE_CURRENT_LIST_DIR}")
target_compile_definitions(mgs_module_switch PRIVATE __SWITCH__ MODULE_GAME_ID="GGSPA4"
  DOLRECOMP_ENABLE_REPLACEMENTS=1 MGS_GENERATED_HEADER="${MGS_GEN_DIR}/dol/generated/generated.h"
  DOLRECOMP_CPU_HEADER="mgs_cpu.h")
target_compile_options(mgs_module_switch PRIVATE -O2 -fno-fast-math -ffp-contract=off
  -march=armv8-a+crc+crypto -mtune=cortex-a57)

# One linkable game layer for the eventual Horizon entry point. Keep every
# generated chunk: calls are reached through address tables, so ordinary
# archive dead-stripping would silently remove the game's code.
add_library(mgs_game_switch INTERFACE)
target_link_libraries(mgs_game_switch INTERFACE
  -Wl,--whole-archive mgs_dol_arm64 mgs_rel_arm64 -Wl,--no-whole-archive
  mgs_cpu_arm64 mgs_runtime_switch
  "${DEVKITPRO}/portlibs/switch/lib/libcurl.a" "${DEVKITPRO}/portlibs/switch/lib/libz.a"   # Fase 198: auto updater (TLS is libnx's)
  "${DEVKITPRO}/libnx/lib/libnx.a" m)

# Desktop host orchestration reuses the same translated modules. Its small
# SDL-shaped thread surface is implemented with libnx primitives above; video
# and pad I/O come from video_nx.c/input_nx.c.
add_library(mgs_host_switch OBJECT
  ${PORT}/host/main.c ${PORT}/host/module.c ${PORT}/host/spr.c
  ${PORT}/host/interrupt.c ${PORT}/host/dvd_pump.c ${PORT}/host/threads.c
  ${PORT}/host/display.c ${PORT}/host/heaps.c ${PORT}/host/symbols.c
  ${PORT}/host/hot_prof.c ${PORT}/host/core_meter.c ${PORT}/host/ax_dsp.c ${PORT}/host/sha1.c ${PORT}/host/launcher_core.c
  ${PORT}/host/replay.c   # Fase 21: frame recorder / replayer
  sdl_compat_nx.c audio_nx.c crash_nx.c)   # crash_nx.c: Fase 6b exception handler (object lib so the strong symbols override libnx weak ones)
target_include_directories(mgs_host_switch PRIVATE
  "${CMAKE_CURRENT_LIST_DIR}" "${PORT}" "${PORT}/host" "${PORT}/runtime" "${PORT}/runtime/os"
  "${ABI}" "${RECOMP}" "${GX}/include" "${DEVKITPRO}/libnx/include")
target_compile_definitions(mgs_host_switch PRIVATE __SWITCH__ $<$<BOOL:${MGS_NATIVE}>:MGS_LOG_FILE_NAME="MGSTTS-llvm.log">
  MGS_BUILD_TIMESTAMP=\"${MGS_BUILD_TIMESTAMP}\"
  MGS_GENERATED_HEADER="${MGS_GEN_DIR}/dol/generated/generated.h"
  DOLRECOMP_CPU_HEADER="mgs_cpu.h")
set_source_files_properties(${PORT}/host/display.c PROPERTIES COMPILE_OPTIONS "-O3;-fno-math-errno;-ffp-contract=fast")   # Fase 5b
target_compile_options(mgs_host_switch PRIVATE -O2 -fno-fast-math -ffp-contract=off
  -march=armv8-a+crc+crypto -mtune=cortex-a57)
# Fase 4a (22/11/2026): native hot leaves for the LLVM objects (PSMTX/PSVEC,
# the engine's mesh math, the AXFX reverb). The generated callers reference
# func_X_budget as undefined symbols, so the link wraps them; see
# port/host/hle_native.c. Only the native build has these bodies.
set(MGS_HLE_WRAP 800246A8 800246DC 800247F8 80024F68 80025088 800250CC 800251D0
  80025624 80025648 8002566C 80025688 800256CC 800256E4 80025728 80025748
  80025784 800257AC 80025800 80025824 80025848 7F0F83DC 7F1161A8 7F133804 7F11739C 80034CA0 7F107B58 7F10AFF0 7F10B430
  80035340 80025234 7F135598 7F135538 7F1351D8 7F135F38 7F11F024 7F11A5FC 7F11F234 7F131824 7F1315F0 7F130DB4 7F132698
  8005BF50 8005BEC4 8005C324
  7F1217C0 7F2540F4 7F252C48 7F01B918 7F1086D0 7F108C60 7F108A7C 7F12C9CC 7F01C5B8 7F03B344 7F3FC018 7F2EADFC 7F1173E0 7F1163D8 7F116488 7F11654C 80042EF8 7F07E368 7F133830 7F1335A4)   # Fase 127: floor debris limit removed (it deleted items) # Fase 125: render channels (mini video window) + NPC cost split   # Fase 108: audio transform complex multiplies   # 80035340: Fase 40, AX aux callback (hle_reverb.c); 80025234: Fase 103, 4x4 inverse
set(MGS_HLE_LINK "")
if(MGS_NATIVE)
  target_sources(mgs_host_switch PRIVATE ${PORT}/host/hle_native.c ${PORT}/host/hle_reverb.c)   # hle_reverb.c: Fase 40
  # Fase 9: idle parking (wraps OSYieldThread, 0x80023580); LLVM build only
  target_sources(mgs_host_switch PRIVATE ${PORT}/host/idle_park.c)
  # Fase 51: per-actor cost + logic2x (GV_ExecActorSystem 0x7F0FBA38, after-act hook 0x8004E74C)
  target_sources(mgs_host_switch PRIVATE ${PORT}/host/logic2x.c)
  list(APPEND MGS_HLE_LINK "-Wl,--wrap=func_7F0FBA38_budget" "-Wl,--wrap=func_8004E74C_budget")
  list(APPEND MGS_HLE_LINK "-Wl,--wrap=func_80023580_budget" "-Wl,--wrap=func_80054CE4_budget" "-Wl,--wrap=func_80056800_budget" "-Wl,--wrap=func_80056810_budget")
  # Fase 33: VIWaitForRetrace caller log (pass-through wrapper in hle_native.c)
  list(APPEND MGS_HLE_LINK "-Wl,--wrap=func_8002AC98_budget")
  # Fase 34: [pace] game counters (0x7F12804C frame rule, 0x8004C508 ring check) and config/pace_submit_flush (0x8004CD60)
  list(APPEND MGS_HLE_LINK "-Wl,--wrap=func_7F12804C_budget" "-Wl,--wrap=func_8004C508_budget"
       "-Wl,--wrap=func_8004CD60_budget")
  # Fase 151: actors are called through the address table (func_X, not func_X_budget), so that symbol is the one to wrap
  list(APPEND MGS_HLE_LINK "-Wl,--wrap=func_7F13B440")
    foreach(_f 7F137CA4 7F13829C 7F13686C 7F13289C 7F11BB70 7F136344 7F11CFF4 7F11D06C 7F11D0F8 7F11D170 7F27C7B8 7F018390 7F16738C 7F2C8218 7F130068 7F254264 7F2445A0 7F24468C 7F24B764 7F1341D8 7F12ACE4 8004EB8C)   # FASE 152/153: passes of REFLECTIONS LOW (func_X = run loop, _budget = native bcctrl)
        list(APPEND MGS_HLE_LINK "-Wl,--wrap=func_${_f}" "-Wl,--wrap=func_${_f}_budget")
    endforeach()
  foreach(a ${MGS_HLE_WRAP})
    list(APPEND MGS_HLE_LINK "-Wl,--wrap=func_${a}_budget")
  endforeach()
endif()
# Fase 76: PGO training build. MGS_GEN_DIR must hold chunks made with
# gerar-fastmem.py --profile-generate; the compiler-rt profile runtime (23.1.5,
# same LLVM as DolRecomp) is built in its official baremetal mode and
# port/host/pgo_nx.c dumps the raw profile to the SD card.
set(MGS_PGO_GEN OFF CACHE BOOL "PGO training build")
set(MGS_PGO_EXTRA)
if(MGS_PGO_GEN)
  set(MGS_PGO_RT "${MGS_EXTERN_DIR}/compiler-rt-profile")
  set(MGS_PGO_RT_SRC)
  foreach(f InstrProfiling InstrProfilingInternal InstrProfilingBuffer InstrProfilingMerge
            InstrProfilingMergeFile InstrProfilingNameVar InstrProfilingVersionVar
            InstrProfilingWriter InstrProfilingPlatformLinux)
    list(APPEND MGS_PGO_RT_SRC "${MGS_PGO_RT}/lib/${f}.c")
  endforeach()
  add_library(mgs_pgo_rt OBJECT ${MGS_PGO_RT_SRC} ${PORT}/host/pgo_nx.c)
  target_include_directories(mgs_pgo_rt PRIVATE "${MGS_PGO_RT}/include" "${MGS_PGO_RT}/lib"
    "${DEVKITPRO}/libnx/include")
  target_compile_definitions(mgs_pgo_rt PRIVATE __SWITCH__ COMPILER_RT_PROFILE_BAREMETAL=1)
  target_compile_options(mgs_pgo_rt PRIVATE -O2 -march=armv8-a+crc+crypto -mtune=cortex-a57)
  target_compile_definitions(mgs_host_switch PRIVATE MGS_PGO_GEN=1)
  set(MGS_PGO_EXTRA $<TARGET_OBJECTS:mgs_pgo_rt>)
endif()
add_executable(twin_snakes_switch $<TARGET_OBJECTS:mgs_host_switch>
  $<TARGET_OBJECTS:mgs_module_switch> ${MGS_PGO_EXTRA})
target_link_libraries(twin_snakes_switch PRIVATE mgs_game_switch)

# libsysbase's dotab_stdnull is a constant table containing pointers, so PIE
# linking emits relative relocations into .rodata. hbloader protects that
# segment before entering the NRO. Build a local libsysbase copy in the build
# folder with just that input section placed in the writable RELRO segment;
# the devkitPro archive itself is never modified.
set(MGS_RELRO_TOOL "${MGS_ROOT}/tools/relro_archive.py")
set(MGS_LOCAL_LIB_DIR "${CMAKE_CURRENT_BINARY_DIR}/local-libs")
set(MGS_LOCAL_SYSBASE "${MGS_LOCAL_LIB_DIR}/libsysbase.a")
add_custom_command(OUTPUT "${MGS_LOCAL_SYSBASE}"
  COMMAND "${Python3_EXECUTABLE}" "${MGS_RELRO_TOOL}" sysbase
          --devkitpro "${DEVKITPRO}" --output "${MGS_LOCAL_SYSBASE}"
  DEPENDS "${MGS_RELRO_TOOL}"
          "${DEVKITPRO}/devkitA64/aarch64-none-elf/lib/libsysbase.a"
  COMMENT "Preparing a game-local libsysbase with relocatable devoptab data")
add_custom_target(mgs_local_sysbase DEPENDS "${MGS_LOCAL_SYSBASE}")
add_dependencies(twin_snakes_switch mgs_local_sysbase)

# Newlib's prebuilt libstdc++ has RTTI/vtable pointers in .rodata. This
# executable is a PIE, so these sections must be RELRO during relocation.
# Prepare a local archive copy; the devkitPro archive is never modified.
set(MGS_LOCAL_STDCXX "${MGS_LOCAL_LIB_DIR}/libstdc++.a")
add_custom_command(OUTPUT "${MGS_LOCAL_STDCXX}"
  COMMAND "${Python3_EXECUTABLE}" "${MGS_RELRO_TOOL}" stdcxx
          --devkitpro "${DEVKITPRO}" --output "${MGS_LOCAL_STDCXX}"
  DEPENDS "${MGS_RELRO_TOOL}"
          "${DEVKITPRO}/devkitA64/aarch64-none-elf/lib/libstdc++.a"
  COMMENT "Preparing game-local libstdc++ RTTI and vtables for RELRO")
add_custom_target(mgs_local_stdcpp DEPENDS "${MGS_LOCAL_STDCXX}")
add_dependencies(twin_snakes_switch mgs_local_stdcpp)
# The same for newlib's _C_time_locale (strftime).
set(MGS_LOCAL_LIBC "${MGS_LOCAL_LIB_DIR}/libc.a")
add_custom_command(OUTPUT "${MGS_LOCAL_LIBC}"
  COMMAND "${Python3_EXECUTABLE}" "${MGS_RELRO_TOOL}" libc --devkitpro "${DEVKITPRO}" --output "${MGS_LOCAL_LIBC}"
  DEPENDS "${MGS_RELRO_TOOL}" "${DEVKITPRO}/devkitA64/aarch64-none-elf/lib/libc.a"
  COMMENT "Preparing a local libc with the time locale table in RELRO")
add_custom_target(mgs_local_libc DEPENDS "${MGS_LOCAL_LIBC}")
add_dependencies(twin_snakes_switch mgs_local_libc)
target_link_options(twin_snakes_switch PRIVATE
  "-specs=${DEVKITPRO}/libnx/switch.specs"
  "-L${MGS_LOCAL_LIB_DIR}"
  -Wl,--wrap=ppc_fp_available -Wl,--wrap=ppc_fp_raise_unavailable
  # PORT MENU: display.c's GPU frames go through menu_nx.cpp (box / FPS counter over them)
  -Wl,--wrap=mgs_gpu_present_xfb
  ${MGS_HLE_LINK}
  "-Wl,-Map=${CMAKE_CURRENT_BINARY_DIR}/twin_snakes_switch.map")
set_target_properties(twin_snakes_switch PROPERTIES SUFFIX ".elf")

# The NRO goes straight into the SD folder layout (out/sd/switch/...).
set(MGS_NRO "${MGS_NRO_OUT}")
# 13/12: the PGO training NRO gets its own title and icon (own forwarder; the user keeps adding training over time)
if(MGS_PGO_GEN)
  set(MGS_NRO_TITLE_DEFAULT "MGS Twin Snakes - PGO training")
  set(MGS_NRO_ICON_DEFAULT "${MGS_ROOT}/app/icon.jpg")
else()
  set(MGS_NRO_TITLE_DEFAULT "Metal Gear Solid: The Twin Snakes")
  set(MGS_NRO_ICON_DEFAULT "${MGS_ROOT}/app/icon.jpg")
endif()
set(MGS_NRO_TITLE "${MGS_NRO_TITLE_DEFAULT}" CACHE STRING "NRO title")
set(MGS_NRO_ICON "${MGS_NRO_ICON_DEFAULT}" CACHE FILEPATH "NRO icon (256x256 jpg)")
set(MGS_NACP "${CMAKE_CURRENT_BINARY_DIR}/MGSTTS.nacp")
add_custom_command(OUTPUT "${MGS_NACP}"
  COMMAND "${DEVKITPRO}/tools/bin/nacptool${MGS_EXE}" --create
          "${MGS_NRO_TITLE}" "Author: Houndbr - Base by alphanu1 - msg-twinsnakes-recomp" "1.0.0"
          "${MGS_NACP}" --titleid=0100000000001000
  COMMENT "Creating the Switch home-menu metadata")
add_custom_command(OUTPUT "${MGS_NRO}"
  COMMAND "${DEVKITPRO}/tools/bin/elf2nro${MGS_EXE}"
          "$<TARGET_FILE:twin_snakes_switch>" "${MGS_NRO}" --nacp="${MGS_NACP}" --icon="${MGS_NRO_ICON}"
  DEPENDS twin_snakes_switch "${MGS_NACP}" "${MGS_NRO_ICON}"
  COMMENT "Packaging the current Switch test NRO")
# file names in assert messages without the build machine's folders
get_filename_component(MGS_SRC_ROOT "${MGS_ROOT}" ABSOLUTE)
target_compile_options(lmnx_deko3d PRIVATE "-fmacro-prefix-map=${MGS_SRC_ROOT}/=")
target_compile_options(mgs_runtime_switch PRIVATE "-fmacro-prefix-map=${MGS_SRC_ROOT}/=")
add_custom_target(MGSTTS_nro DEPENDS "${MGS_NRO}")

# app/switch includes headers of the port as "host/..." and "runtime/...".
target_include_directories(mgs_runtime_switch PRIVATE "${PORT}")
target_include_directories(twin_snakes_switch PRIVATE "${PORT}")

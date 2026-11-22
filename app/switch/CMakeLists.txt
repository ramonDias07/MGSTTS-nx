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
set(MGS_ROOT "${CMAKE_CURRENT_LIST_DIR}/../..")
set(MGS_EXTERN_DIR "${MGS_ROOT}/extern" CACHE PATH "Folder prepared by tools/prepare_sources.py")
set(PORT "${MGS_EXTERN_DIR}/msg-twinsnakes-recomp")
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
  "${PORT}/runtime/gfx/shaders/gxtev_deko.frag")
file(READ "${PORT}/runtime/gfx/shaders/gx_deko.vert" MGS_GPU_DEKO_VERTEX_GLSL)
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
add_library(mgs_cpu_arm64 STATIC "${GLUE}/dispatch.c" "${GX}/src/core/cpu.c" "${GX}/src/core/cpu_exception.c" "${GX}/src/core/cpu_interpreter.c" "${GX}/src/core/cpu_interpreter_table.c" "${GX}/src/core/cpu_interpreter_float.c" "${GX}/src/core/cpu_interpreter_integer.c")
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
  ${CMAKE_CURRENT_LIST_DIR}/input_nx.c)
target_include_directories(mgs_runtime_switch PUBLIC ${PORT}/runtime ${PORT}/runtime/os "${DEVKITPRO}/libnx/include")
target_include_directories(mgs_runtime_switch PRIVATE
  "${CMAKE_CURRENT_BINARY_DIR}" "${PORT}"
  "${MGS_LMNX_DIR}/include"
  "${MGS_LMNX_DIR}/third_party/plume")
target_compile_definitions(mgs_runtime_switch PRIVATE __SWITCH__)
target_compile_options(mgs_runtime_switch PRIVATE -O2 -fno-fast-math -Wall -Wextra -march=armv8-a+crc+crypto -mtune=cortex-a57)
target_link_libraries(mgs_runtime_switch PUBLIC lmnx_deko3d)

# Static resolver and dispatch for the DOL+REL images. The tables are derived
# from your own disc at build time (both backends) and never committed.
if(TRUE)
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
add_dependencies(mgs_module_switch mgs_tables)
target_include_directories(mgs_module_switch BEFORE PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/tables")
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
  "${DEVKITPRO}/libnx/lib/libnx.a" m)

# Desktop host orchestration reuses the same translated modules. Its small
# SDL-shaped thread surface is implemented with libnx primitives above; video
# and pad I/O come from video_nx.c/input_nx.c.
add_library(mgs_host_switch OBJECT
  ${PORT}/host/main.c ${PORT}/host/module.c ${PORT}/host/spr.c
  ${PORT}/host/interrupt.c ${PORT}/host/dvd_pump.c ${PORT}/host/threads.c
  ${PORT}/host/display.c ${PORT}/host/heaps.c ${PORT}/host/symbols.c
  ${PORT}/host/ax_dsp.c ${PORT}/host/sha1.c ${PORT}/host/launcher_core.c
  sdl_compat_nx.c audio_nx.c)
target_include_directories(mgs_host_switch PRIVATE
  "${CMAKE_CURRENT_LIST_DIR}" "${PORT}" "${PORT}/host" "${PORT}/runtime" "${PORT}/runtime/os"
  "${ABI}" "${RECOMP}" "${GX}/include" "${DEVKITPRO}/libnx/include")
target_compile_definitions(mgs_host_switch PRIVATE __SWITCH__ $<$<BOOL:${MGS_NATIVE}>:MGS_LOG_FILE_NAME="MGSTTS-llvm.log">
  MGS_BUILD_TIMESTAMP=\"${MGS_BUILD_TIMESTAMP}\"
  MGS_GENERATED_HEADER="${MGS_GEN_DIR}/dol/generated/generated.h"
  DOLRECOMP_CPU_HEADER="mgs_cpu.h")
target_compile_options(mgs_host_switch PRIVATE -O2 -fno-fast-math -ffp-contract=off
  -march=armv8-a+crc+crypto -mtune=cortex-a57)
add_executable(twin_snakes_switch $<TARGET_OBJECTS:mgs_host_switch>
  $<TARGET_OBJECTS:mgs_module_switch>)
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
target_link_options(twin_snakes_switch PRIVATE
  "-specs=${DEVKITPRO}/libnx/switch.specs"
  "-L${MGS_LOCAL_LIB_DIR}"
  -Wl,--wrap=ppc_fp_available -Wl,--wrap=ppc_fp_raise_unavailable
  "-Wl,-Map=${CMAKE_CURRENT_BINARY_DIR}/twin_snakes_switch.map")
set_target_properties(twin_snakes_switch PROPERTIES SUFFIX ".elf")

# The NRO goes straight into the SD folder layout (out/sd/switch/MGSTTS/).
set(MGS_NRO "${MGS_NRO_OUT}")
set(MGS_NACP "${CMAKE_CURRENT_BINARY_DIR}/MGSTTS.nacp")
add_custom_command(OUTPUT "${MGS_NACP}"
  COMMAND "${DEVKITPRO}/tools/bin/nacptool${MGS_EXE}" --create
          "Metal Gear Solid: Twin Snakes" "Native Switch port" "0.1.0"
          "${MGS_NACP}" --titleid=0100000000001000
  COMMENT "Creating the Switch home-menu metadata")
add_custom_command(OUTPUT "${MGS_NRO}"
  COMMAND "${DEVKITPRO}/tools/bin/elf2nro${MGS_EXE}"
          "$<TARGET_FILE:twin_snakes_switch>" "${MGS_NRO}" --nacp="${MGS_NACP}"
  DEPENDS twin_snakes_switch "${MGS_NACP}"
  COMMENT "Packaging the current Switch test NRO")
add_custom_target(MGSTTS_nro DEPENDS "${MGS_NRO}")

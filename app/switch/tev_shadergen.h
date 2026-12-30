/* Fase 6: specialised TEV fragment shaders.
 *
 * gxtev_deko.frag is an ubershader that interprets the combiner from a uniform
 * block. This generator emits a fragment shader for ONE combiner
 * configuration instead: stages unrolled, selectors / ops / swaps / indirect
 * commands folded into the source, no dynamically indexed locals and no
 * `discard` unless the alpha test (or the GPU near-clip path) needs one.
 *
 * The generated shader declares the SAME inputs, outputs, sampler array and
 * the SAME uniform block (binding 3) as the ubershader, so the vertex shader
 * and the per-draw UBO upload serve both. Values that stay data (TEV
 * registers, konst colours, alpha-test refs, indirect matrix values, fog
 * parameters and colour) are still read from the UBO at run time.
 *
 * Semantics are those of gxtev_deko.frag line for line, which mirrors
 * runtime/gx/tev.c; every expression below names the ubershader line it
 * replaces. */
#ifndef MGS_TEV_SHADERGEN_H
#define MGS_TEV_SHADERGEN_H

#include <cstdint>
#include <string>

extern "C" {
#include "gfx/gpu.h"
}

/* Only the fields that drive control flow. Canonical: fields the shader cannot
 * observe are zero, so equal configurations compare and hash equal. All
 * members are 32-bit, so there is no padding and memcmp is exact. */
struct TevSpecKey {
    int32_t  ctl[4];        /* stages, configured(0/1), has_texture (only when
                             * not configured), swap_set(0/1)                */
    uint32_t env[16][2];    /* colour / alpha environment words (24 bits)    */
    int32_t  unit[16][4];   /* [0] sampler index 0..3, [1] ras channel
                             * (0, 1, 5, 6 or 7 = zero), [2] texture enabled,
                             * [3] Fase 25: 0, or 1 + the slot of the stage's
                             * own texcoord (gpu.h unit[s][3]; the map size
                             * stays in the UBO), only when indctl > 0       */
    int32_t  swap[4][4];    /* only when ctl[3] != 0                         */
    int32_t  atest[4];      /* logic, enabled, op0, op1 (the refs stay UBO)  */
    int32_t  indctl;        /* indirect stage count 0..4                     */
    int32_t  ind[4][4];     /* unit, S shift, T shift, present               */
    uint32_t indcmd[16];    /* IND_CMD per stage, when indctl > 0            */
    int32_t  fog[2];        /* fsel (0 = off, 2..7), projection              */
    int32_t  reserved;      /* keeps the size a multiple of 8 (hashed as u64) */
};

/* Fill `key` from the UBO block the draw uploads. */
void TevSpecKeyFromBlock(const MgsGpuTev& block, TevSpecKey& key);
uint64_t TevSpecHash(const TevSpecKey& key);
bool TevSpecEqual(const TevSpecKey& a, const TevSpecKey& b);

/* GLSL 460 source. `nearDiscard` mirrors gpu_deko.cpp's fragment_source():
 * when the GPU near-clip path is on, the define is prepended and the
 * #ifdef block kept, exactly as for the ubershader. */
std::string GenerateTevShader(const TevSpecKey& key, bool nearDiscard);

#endif

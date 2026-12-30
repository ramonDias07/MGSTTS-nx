#pragma once
static constexpr char MGS_GPU_DEKO_VERTEX_GLSL[] = R"MGS_VS(#version 460

struct MgsGpuVertex {
    vec4 pos;
    vec4 colour;
    vec4 colour1;
    vec2 uv0;
    vec2 uv1;
    vec2 uv2;
    vec2 uv3;
    /* Fase 4b: x = distance to GX's near plane (z + w in GX clip space),
     * >= 0 inside; 1.0 for triangles the CPU already clipped. */
    vec4 extra;
};

layout(std430, binding = 0) readonly buffer VertexData {
    MgsGpuVertex vertices[];
};

out gl_PerVertex {
    vec4 gl_Position;
    float gl_ClipDistance[1];
};

layout(location = 0) out vec4 v_colour;
layout(location = 1) out vec4 v_colour1;
layout(location = 2) out vec2 v_uv[4];
/* Fase 4c: clip-space z, w, near distance (z + w), perspective-correct; the
 * fragment shader computes z/w per pixel (fog) and clips at the near plane
 * itself, independent of the hardware honouring gl_ClipDistance. */
layout(location = 6) out vec3 v_zw;
layout(location = 8) out vec4 v_q;   /* Fase 99: q per texcoord, 1 = already divided */
layout(location = 9) out vec3 v_qx;  /* Fase 114: q of the extra slots, 1 = already divided */
/* Fase 25: an extra texcoord pair (extra.yz) for a texture-off TEV stage
 * whose indirect command reads its own coordinate (gpu.h, unit[s][3]). */
layout(location = 7) out vec2 v_uvx;

void main()
{
    /* uam consumes desktop GLSL, where the built-in is gl_VertexID.
     * gl_VertexIndex is Vulkan GLSL and is undeclared in uam's Mesa frontend. */
    MgsGpuVertex v = vertices[gl_VertexID];
    gl_Position = v.pos;
    /* Fase 4b: a triangle crossing the near plane is clipped here, by the
     * GPU, instead of being split on the CPU; the rasterizer clamps depth
     * as GX does. */
    gl_ClipDistance[0] = v.extra.x;
    v_colour = v.colour;
    v_colour1 = v.colour1;
    v_uv[0] = v.uv0;
    v_uv[1] = v.uv1;
    v_uv[2] = v.uv2;
    v_uv[3] = v.uv3;
    v_zw = vec3(v.pos.z, v.pos.w, v.extra.x);
    v_q = vec4(1.0);
    v_qx = vec3(1.0);
    v_uvx = v.extra.yz;   /* Fase 25 */
}
)MGS_VS";
/* Fase 20: the same vertex shader fed by real vertex attributes (gx_deko_attr.vert). */
static constexpr char MGS_GPU_DEKO_VERTEX_ATTR_GLSL[] = R"MGS_VS(#version 460

/* Fase 20 (26/11/2026): the same vertex as gx_deko.vert, but fetched by the
 * hardware from a vertex buffer (six vec4 attributes, stride 96, the layout
 * of MgsGpuVertex in gpu.h) instead of being pulled from a storage buffer
 * with gl_VertexID. The outputs are identical, so the fragment shaders do
 * not change. Selected at start-up; config/vtx_pull goes back to
 * gx_deko.vert. */
layout(location = 0) in vec4 a_pos;
layout(location = 1) in vec4 a_colour;
layout(location = 2) in vec4 a_colour1;
layout(location = 3) in vec4 a_uv01;   /* uv0.xy, uv1.xy */
layout(location = 4) in vec4 a_uv23;   /* uv2.xy, uv3.xy */
layout(location = 5) in vec4 a_extra;  /* x = distance to GX's near plane */

out gl_PerVertex {
    vec4 gl_Position;
    float gl_ClipDistance[1];
};

layout(location = 0) out vec4 v_colour;
layout(location = 1) out vec4 v_colour1;
layout(location = 2) out vec2 v_uv[4];
layout(location = 6) out vec3 v_zw;
layout(location = 8) out vec4 v_q;   /* Fase 99: q per texcoord, 1 = already divided */
layout(location = 9) out vec3 v_qx;  /* Fase 114: q of the extra slots, 1 = already divided */
/* Fase 25: an extra texcoord pair (a_extra.yz) for a texture-off TEV stage
 * whose indirect command reads its own coordinate (gpu.h, unit[s][3]). */
layout(location = 7) out vec2 v_uvx;

void main()
{
    gl_Position = a_pos;
    gl_ClipDistance[0] = a_extra.x;
    v_colour = a_colour;
    v_colour1 = a_colour1;
    v_uv[0] = a_uv01.xy;
    v_uv[1] = a_uv01.zw;
    v_uv[2] = a_uv23.xy;
    v_uv[3] = a_uv23.zw;
    v_zw = vec3(a_pos.z, a_pos.w, a_extra.x);
    v_q = vec4(1.0);
    v_qx = vec3(1.0);
    v_uvx = a_extra.yz;   /* Fase 25 */
}
)MGS_VS";
static constexpr char MGS_GPU_DEKO_FRAGMENT_GLSL[] = R"MGS_FS(#version 460

layout(location = 0) in vec4 v_colour;
layout(location = 1) in vec4 v_colour1;
layout(location = 2) in vec2 v_uv[4];
layout(location = 6) in vec3 v_zw;   /* z, w, near distance (z + w) */
layout(location = 7) in vec2 v_uvx;  /* Fase 25: extra texcoord pair    */
/* Fase 99: the q of each texcoord, interpolated; s/q and t/q per PIXEL as GX does (a projected
 * shadow on a big wall triangle came out mirrored with the per-vertex divide). 1.0 = not projected. */
layout(location = 8) in vec4 v_q;
layout(location = 9) in vec3 v_qx;   /* Fase 114: q of v_uvx, v_colour1.xy, v_colour1.zw */
vec2 g_uv[4];

layout(location = 0) out vec4 out_colour;

/* FOUR SAMPLERS, because a stage names its own map. Indexing them by
 * `T.unit[s].x` is dynamic but UNIFORM - it comes from the uniform block,
 * so it is the same for every fragment in the draw, which is what GLSL 4.50
 * requires of a sampler array index without an extension. */
layout(binding = 0) uniform sampler2D u_tex[4];

layout(std140, binding = 3) uniform TevState {
    ivec4 reg[4];     /* the four TEV registers as the draw starts, r,g,b,a */
    uvec4 env[16];    /* x = colour environment, y = alpha environment      */
    ivec4 konst[16];  /* xyz = the stage's konst colour, w = its konst alpha*/
    ivec4 swap[4];    /* the four swap tables, as source channel indices    */
    ivec4 unit[16];   /* x = which texture unit this stage samples          */
    ivec4 ctl;        /* x stages, y configured, z has_texture, w swap_set  */
    ivec4 atest;      /* x ref0, y ref1, z op0, w op1                       */
    ivec4 atest2;     /* x logic, y enabled, z Fase 16 flags (1 last-dest out, 2 8-bit inputs) */
    /* Phase 3b, see MgsGpuTev in runtime/gfx/gpu.h. */
    ivec4 ind[4];     /* x unit, y S scale, z T scale, w present            */
    uvec4 indcmd[4];  /* IND_CMD of stage s at [s/4][s%4]                   */
    ivec4 indmtx[6];  /* [2m] ma,mc,me,scale  [2m+1] mb,md,mf,scale         */
    ivec4 indctl;     /* x indirect stage count                             */
    ivec4 fog;        /* x fsel, y proj, z b_shift, w b_magnitude           */
    ivec4 fogf;       /* x A, y C (float bits)                              */
    ivec4 fogc;       /* fog colour                                         */
} T;

/* The registers the stages chain through. A global because GLSL's array
 * parameters would copy them at every call, four times a stage. */
ivec4 reg[4];

int clamp255(int v) { return clamp(v, 0, 255); }

/* Line for line runtime/gx/tev.c's `combine`, including the divisions.
 * Signed integer division truncates toward zero in GLSL as it does in C, so
 * writing them as shifts would round differently for negative values - and
 * TEV registers are signed 11-bit, so negative values happen. */
int combine(int a, int b, int c, int d,
            uint op, uint bias, uint scale, uint clamp_out)
{
    int bias_v = (bias == 1u) ? 128 : ((bias == 2u) ? -128 : 0);
    int cc = c + (c >> 7);     /* 0-255 read as 0-256 so 255 is a full one */
    int v;

    v = d * 256 + a * (256 - cc) + b * cc;
    v = v / 256;

    if (op == 1u) v = d - (v - d);
    v += bias_v;

    if (scale == 1u)      v *= 2;
    else if (scale == 2u) v *= 4;
    else if (scale == 3u) v /= 2;

    return (clamp_out != 0u) ? clamp255(v) : v;
}

/* FASE 26: TEV COMPARE MODE (bias 3), as runtime/gx/tev.c and Dolphin's
 * PixelShaderGen: d + (a OP b ? c : 0) with a, b, c 8-bit, no bias, no scale.
 * OP is GT (bit 18 = 0) or EQ; the scale field picks R8, GR16 (g * 256 + r),
 * BGR24 or per channel (RGB8 / A8). The alpha forms R8/GR16/BGR24 compare the
 * COLOUR inputs a and b. T.atest2.z bit 2 (config/dbg_tev_compare_off) keeps
 * the old arithmetic. */
bool tev_cmp_packed(ivec3 a, ivec3 b, uint mode, uint eq)
{
    int x = a.r, y = b.r;
    if (mode >= 1u) { x += a.g * 256; y += b.g * 256; }
    if (mode >= 2u) { x += a.b * 65536; y += b.b * 65536; }
    return (eq != 0u) ? (x == y) : (x > y);
}
ivec3 tev_cmp3(ivec3 a, ivec3 b, ivec3 c, uint mode, uint eq)
{
    if (mode == 3u) {
        bvec3 m = (eq != 0u) ? equal(a, b) : greaterThan(a, b);
        return ivec3(m) * c;
    }
    return tev_cmp_packed(a, b, mode, eq) ? c : ivec3(0);
}
int tev_cmp1(ivec3 a, ivec3 b, int aa, int ab, int ac, uint mode, uint eq)
{
    if (mode == 3u) return ((eq != 0u) ? (aa == ab) : (aa > ab)) ? ac : 0;
    return tev_cmp_packed(a, b, mode, eq) ? ac : 0;
}

ivec3 color_input(uint sel, ivec4 tx, ivec4 ra, ivec3 kc)
{
    switch (sel) {
        case 0u:  return reg[0].rgb;         /* cprev */
        case 1u:  return ivec3(reg[0].a);    /* aprev */
        case 2u:  return reg[1].rgb;         /* c0    */
        case 3u:  return ivec3(reg[1].a);    /* a0    */
        case 4u:  return reg[2].rgb;         /* c1    */
        case 5u:  return ivec3(reg[2].a);    /* a1    */
        case 6u:  return reg[3].rgb;         /* c2    */
        case 7u:  return ivec3(reg[3].a);    /* a2    */
        case 8u:  return tx.rgb;             /* texc  */
        case 9u:  return ivec3(tx.a);        /* texa  */
        case 10u: return ra.rgb;             /* rasc  */
        case 11u: return ivec3(ra.a);        /* rasa  */
        case 12u: return ivec3(255);         /* one   */
        case 13u: return ivec3(128);         /* half  */
        case 14u: return kc;                 /* konst */
        default:  return ivec3(0);           /* zero  */
    }
}

int alpha_input(uint sel, ivec4 tx, ivec4 ra, int ka)
{
    switch (sel) {
        case 0u: return reg[0].a;
        case 1u: return reg[1].a;
        case 2u: return reg[2].a;
        case 3u: return reg[3].a;
        case 4u: return tx.a;
        case 5u: return ra.a;
        case 6u: return ka;
        default: return 0;
    }
}

/* Reorder one colour through a swap table. The table holds source channel
 * indices in r,g,b,a order, which is libogc's layout - see tev.c, where
 * following Dolphin's comment instead emptied the green channel. */
ivec4 swap_of(ivec4 c, ivec4 t)
{
    int ch[4] = int[4](c.r, c.g, c.b, c.a);
    return ivec4(ch[t.x], ch[t.y], ch[t.z], ch[t.w]);
}

/* FASE 25: A TEXTURE-OFF STAGE'S OWN COORDINATE (T.unit[s].w, gpu.h).
 * Dolphin's PixelShaderGen WriteStage: the indirect command (wrap, dynamic
 * S/T matrix, add-previous) works on the stage's TREF texcoord in texels of
 * its TREF map, whether the stage's texture is enabled or not. A stage with
 * its texture off has no unit of its own, so raster.c names a slot that
 * carries its texcoord and passes the map's size from the BP registers. */
vec2 f25_uv(int cs)
{
    if (cs < 4) return g_uv[cs];
    /* Fase 114: per pixel divide of the extra slots too (1 = already divided) */
    vec2 r; float q;
    if (cs == 4) { r = v_uvx; q = v_qx.x; }
    else if (cs == 5) { r = v_colour1.xy; q = v_qx.y; }
    else { r = v_colour1.zw; q = v_qx.z; }
    return (q == 1.0 || q == 0.0) ? r : r / q;
}
vec2 f25_size(int own)
{
    return vec2(float(((own >> 4) & 2047) + 1), float(((own >> 15) & 2047) + 1));
}

bool atest_one(int a, int op, int ref)
{
    switch (op) {
        case 0: return false;
        case 1: return a <  ref;
        case 2: return a == ref;
        case 3: return a <= ref;
        case 4: return a >  ref;
        case 5: return a != ref;
        case 6: return a >= ref;
        default: return true;
    }
}

void main()
{
    for (int i = 0; i < 4; ++i)
        g_uv[i] = (v_q[i] == 1.0 || v_q[i] == 0.0) ? v_uv[i] : v_uv[i] / v_q[i];
#ifdef MGS_NEAR_DISCARD
    /* Fase 4c near clip for the GPU clip path only (gpu_clip / gpu_clip_safe);
     * gpu_deko.cpp injects the define. A discard in the shader disables early
     * depth on every draw (Fase 5a), so the default build leaves it out. */
    if (v_zw.z < 0.0) discard;
#endif
    vec4  t = texture(u_tex[0], g_uv[0]);
    ivec4 rasc0 = ivec4(round(v_colour * 255.0));
    ivec4 rasc1 = ivec4(round(v_colour1 * 255.0));
    ivec4 rasc = rasc0;
    int s;

    /* GEN_MODE never written: the hardware's power-on default, which the SDK
     * describes as "modulate". Same fallback as the CPU path. */
    if (T.ctl.y == 0) {
        out_colour = (T.ctl.z != 0) ? v_colour * t : v_colour;
        return;
    }

    reg[0] = T.reg[0]; reg[1] = T.reg[1];
    reg[2] = T.reg[2]; reg[3] = T.reg[3];

    /* PHASE 3b: THE INDIRECT LOOKUPS, once per indirect stage (Dolphin's
     * PixelShaderGen). The coordinate is the stage's texcoord divided by
     * 2^scale (RAS1_SS); in normalised units that is the same division. The
     * components are read as (A, B, G) for (S, T, U). */
    ivec3 indtex[4];
    for (int i = 0; i < 4; ++i) {
        indtex[i] = ivec3(0);
        if (i < T.indctl.x && T.ind[i].w != 0) {
            int iu = clamp(T.ind[i].x, 0, 3);
            vec2 isc = vec2(float(1 << clamp(T.ind[i].y, 0, 15)),
                            float(1 << clamp(T.ind[i].z, 0, 15)));
            ivec4 it = ivec4(round(texture(u_tex[iu], g_uv[iu] / isc) * 255.0));
            indtex[i] = ivec3(it.a, it.b, it.g);
        }
    }
    vec2 tc_prev = vec2(0.0);   /* the previous stage's coordinate, texels */

    for (s = 0; s < T.ctl.x; ++s) {
        uint  ce = T.env[s].x, ae = T.env[s].y;
        /* THIS STAGE'S OWN TEXEL. Feeding every stage stage zero's is what
         * made the movie green-and-magenta striped on the software path
         * (tev.c) and too bright on this one: its video frame is a
         * luminance plane and two chroma planes in three stages, and with
         * one texel for all three, two of them read luma. */
        /* Clamped although the C side cannot produce anything else: an
         * out-of-range index into a sampler array is undefined on the
         * GPU, and "undefined" here would mean a driver-dependent
         * picture that reproduces on one machine and not another. */
        int   un = clamp(T.unit[s].x, 0, 3);
        /* TEV_ORDER per stage (Phase 3a): a stage whose texture is not
         * enabled reads texc = 255 (Dolphin), and each stage reads the
         * rasterised channel it names - COLOR1 for the specular stages that
         * were adding COLOR0 and washing models out, zero for COLOR_NULL.
         * The alpha-bump channels need indirect texturing (phase 3b) and
         * read zero, which is what they hold with no indirect stage. */
        /* PHASE 3b: THE STAGE'S INDIRECT COMMAND (IND_CMD). Worked in
         * texels of the stage's own map, as the hardware's s17.7 texel
         * coordinate is: bt 0-1, fmt 2-3, bias 4-6, bump alpha 7-8,
         * matrix 9-12, wrap S 13-15, wrap T 16-18, add-previous 20. */
        int   own = T.unit[s].w;   /* Fase 25: 0 = the unit's coordinate and size */
        vec2  uvn = (own != 0) ? f25_uv(own & 7) : g_uv[un];
        int   abump = 0;
        if (T.indctl.x > 0) {
            uint ic  = T.indcmd[s >> 2][s & 3];
            int  bt  = int(ic & 3u);
            int  fmt = int((ic >> 2) & 3u);
            uint bia = (ic >> 4) & 7u;
            int  bs  = int((ic >> 7) & 3u);
            int  mid = int((ic >> 9) & 15u);
            int  sw  = int((ic >> 13) & 7u);
            int  tw  = int((ic >> 16) & 7u);
            bool fb  = ((ic >> 20) & 1u) != 0u;
            if (bs != 0 || mid != 0 || sw != 0 || tw != 0 || fb) {
                vec2 tsz = (own != 0) ? f25_size(own) : vec2(textureSize(u_tex[un], 0));
                vec2 uvt = uvn * tsz;              /* texels */
                vec2 off = vec2(0.0);
                if (bt < T.indctl.x && T.ind[bt].w != 0) {
                    ivec3 crd = indtex[bt];
                    int fmask = (fmt == 0) ? 255 : ((fmt == 1) ? 31 : ((fmt == 2) ? 15 : 7));
                    int amask = (fmt == 1) ? 224 : ((fmt == 2) ? 240 : 248);
                    if (bs == 1) abump = crd.x & amask;
                    else if (bs == 2) abump = crd.y & amask;
                    else if (bs == 3) abump = crd.z & amask;
                    crd = crd & ivec3(fmask);
                    {
                        int badd = (fmt == 0) ? -128 : 1;
                        if ((bia & 1u) != 0u) crd.x += badd;
                        if ((bia & 2u) != 0u) crd.y += badd;
                        if ((bia & 4u) != 0u) crd.z += badd;
                    }
                    if ((mid & 3) != 0) {
                        int  m  = (mid & 3) - 1;
                        float sc = exp2(float(T.indmtx[2 * m].w - 17));
                        if (mid <= 3) {
                            /* Static matrix, s.10 elements. */
                            ivec3 r0 = T.indmtx[2 * m].xyz, r1 = T.indmtx[2 * m + 1].xyz;
                            off = vec2(float(r0.x * crd.x + r0.y * crd.y + r0.z * crd.z),
                                       float(r1.x * crd.x + r1.y * crd.y + r1.z * crd.z))
                                  * (sc / 1024.0);
                        } else if (mid <= 7) {
                            /* Dynamic S: the coordinate times S / 256. */
                            off = uvt * (float(crd.x) / 256.0) * sc;
                        } else {
                            off = uvt * (float(crd.y) / 256.0) * sc;
                        }
                    }
                }
                {   /* Wrap the regular coordinate: 0 off, 1-5 at 256..16
                     * texels, 6 to zero. */
                    vec2 wr = uvt;
                    if (sw == 6) wr.x = 0.0;
                    else if (sw >= 1 && sw <= 5) {
                        float W = float(512 >> sw);
                        wr.x = wr.x - W * floor(wr.x / W);
                    }
                    if (tw == 6) wr.y = 0.0;
                    else if (tw >= 1 && tw <= 5) {
                        float W = float(512 >> tw);
                        wr.y = wr.y - W * floor(wr.y / W);
                    }
                    vec2 tcx = wr + off;
                    if (fb) tcx += tc_prev;
                    tc_prev = tcx;
                    uvn = tcx / max(tsz, vec2(1.0));
                }
            } else {
                tc_prev = uvn * ((own != 0) ? f25_size(own) : vec2(textureSize(u_tex[un], 0)));
            }
        }
        ivec4 texc = (T.unit[s].z != 0)
            ? ivec4(round(texture(u_tex[un], uvn) * 255.0))
            : ivec4(255);
        int   rsel = T.unit[s].y;
        /* 5: bump alpha; 6: bump alpha normalised (top bits copied down). */
        rasc = (rsel == 0) ? rasc0 : ((rsel == 1) ? rasc1 :
               ((rsel == 5) ? ivec4(abump) :
               ((rsel == 6) ? ivec4(abump | (abump >> 5)) : ivec4(0))));
        ivec4 tc = texc, rc = rasc;
        ivec3 kc = T.konst[s].rgb;
        int   ka = T.konst[s].w;
        int   dst_c = int((ce >> 22) & 3u), dst_a = int((ae >> 22) & 3u);
        ivec3 a, b, c, d, oc;
        uint  op, bias, sc, cl;
        int   oa;

        if (T.ctl.w != 0) {
            tc = swap_of(texc, T.swap[(ae >> 2) & 3u]);
            rc = swap_of(rasc, T.swap[ae & 3u]);
        }


        a = color_input((ce >> 12) & 0xFu, tc, rc, kc);
        b = color_input((ce >>  8) & 0xFu, tc, rc, kc);
        c = color_input((ce >>  4) & 0xFu, tc, rc, kc);
        d = color_input((ce      ) & 0xFu, tc, rc, kc);
        /* FASE 16 (T.atest2.z bit 1, config/tev_in_mask8): A, B and C are
         * 8-bit inputs on the hardware (Dolphin: tevin_a/b/c & 255), D is the
         * signed 11-bit register; unclamped results stay in -1024..1023. */
        bool mask8 = (T.atest2.z & 2) != 0;
        if (mask8) { a &= ivec3(255); b &= ivec3(255); c &= ivec3(255); }

        op = (ce >> 18) & 1u; bias = (ce >> 16) & 3u;
        sc = (ce >> 20) & 3u; cl   = (ce >> 19) & 1u;
        oc.x = combine(a.x, b.x, c.x, d.x, op, bias, sc, cl);
        oc.y = combine(a.y, b.y, c.y, d.y, op, bias, sc, cl);
        oc.z = combine(a.z, b.z, c.z, d.z, op, bias, sc, cl);
        /* Fase 26: compare mode (bias 3) unless config/dbg_tev_compare_off. */
        bool cmp_on = (T.atest2.z & 4) == 0;
        if (bias == 3u && cmp_on)
            oc = clamp(d + tev_cmp3(a & ivec3(255), b & ivec3(255), c & ivec3(255), sc, op),
                       ivec3(cl != 0u ? 0 : -1024), ivec3(cl != 0u ? 255 : 1023));

        {
            int aa = alpha_input((ae >> 13) & 7u, tc, rc, ka);
            int ab = alpha_input((ae >> 10) & 7u, tc, rc, ka);
            int ac = alpha_input((ae >>  7) & 7u, tc, rc, ka);
            int ad = alpha_input((ae >>  4) & 7u, tc, rc, ka);
            if (mask8) { aa &= 255; ab &= 255; ac &= 255; }
            oa = combine(aa, ab, ac, ad,
                         (ae >> 18) & 1u, (ae >> 16) & 3u,
                         (ae >> 20) & 3u, (ae >> 19) & 1u);
            if (((ae >> 16) & 3u) == 3u && cmp_on) {   /* Fase 26: compare mode */
                bool acl = ((ae >> 19) & 1u) != 0u;
                oa = clamp(ad + tev_cmp1(a & ivec3(255), b & ivec3(255), aa & 255, ab & 255, ac & 255,
                                         (ae >> 20) & 3u, (ae >> 18) & 1u),
                           acl ? 0 : -1024, acl ? 255 : 1023);
            }
        }
        if (mask8) {
            oc = clamp(oc, ivec3(-1024), ivec3(1023));
            oa = clamp(oa, -1024, 1023);
        }

        reg[dst_c].rgb = oc;
        reg[dst_a].a   = oa;
    }

    /* FASE 16 (T.atest2.z bit 0, config/tev_out_last_dest): the hardware
     * outputs the LAST stage's destination register, whichever it is
     * (Dolphin PixelShaderGen: "the results of the last texenv stage are put
     * onto the screen, regardless of the used destination register"). This
     * shader always output PREV (reg[0]). */
    if ((T.atest2.z & 1) != 0 && T.ctl.x > 0) {
        int ls = clamp(T.ctl.x - 1, 0, 15);
        int lc = int((T.env[ls].x >> 22) & 3u), la = int((T.env[ls].y >> 22) & 3u);
        reg[0].rgb = reg[lc].rgb;
        reg[0].a   = reg[la].a;
    }

    {
        ivec4 fin = ivec4(clamp255(reg[0].r), clamp255(reg[0].g),
                          clamp255(reg[0].b), clamp255(reg[0].a));
        if (T.atest2.y != 0) {
            bool r0 = atest_one(fin.a, T.atest.z, T.atest.x);
            bool r1 = atest_one(fin.a, T.atest.w, T.atest.y);
            bool pass;
            switch (T.atest2.x) {
                case 0:  pass = r0 && r1; break;
                case 1:  pass = r0 || r1; break;
                case 2:  pass = r0 != r1; break;
                default: pass = r0 == r1; break;
            }
            if (!pass) discard;
        }
        /* PHASE 3b: FOG (Dolphin's PixelShaderGen), on colour only and
         * after the alpha test. zCoord is GX's 24-bit screen depth. */
        if (T.fog.x >= 2) {
            float A = intBitsToFloat(T.fogf.x), C = intBitsToFloat(T.fogf.y);
            int   zc = int(clamp((v_zw.y != 0.0) ? v_zw.x / v_zw.y : v_zw.x, 0.0, 1.0) * 16777215.0);
            float ze;
            if (T.fog.y == 0) {
                float den = float(T.fog.w - (zc >> clamp(T.fog.z, 0, 31)));
                ze = (den != 0.0) ? (A * 16777216.0) / den : 0.0;
            } else {
                ze = A * float(zc) / 16777216.0;
            }
            float f = clamp(ze - C, 0.0, 1.0);
            if (T.fog.x == 4)      f = 1.0 - exp2(-8.0 * f);
            else if (T.fog.x == 5) f = 1.0 - exp2(-8.0 * f * f);
            else if (T.fog.x == 6) f = exp2(-8.0 * (1.0 - f));
            else if (T.fog.x == 7) { f = 1.0 - f; f = exp2(-8.0 * f * f); }
            int ifog = int(round(f * 256.0));
            fin.rgb = (fin.rgb * (256 - ifog) + T.fogc.rgb * ifog) >> 8;
        }
        out_colour = vec4(fin) / 255.0;
    }
}


)MGS_FS";

#include "tev_shadergen.h"

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <map>

namespace {

std::string fmt(const char* f, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, f);
    std::vsnprintf(buf, sizeof buf, f, ap);
    va_end(ap);
    return buf;
}

int clampi(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }

/* ---- the alpha test as a three-valued expression ----------------------------
 * c: 0 / 1 = a constant outcome, -1 = a run-time expression in `e`. The
 * ubershader's atest_one() + switch(logic), with the operators folded. */
struct Bool3 { int c; std::string e; };

Bool3 atest_one(int op, const char* ref)
{
    switch (op) {
        case 0: return {0, ""};
        case 1: return {-1, fmt("(fin.a <  %s)", ref)};
        case 2: return {-1, fmt("(fin.a == %s)", ref)};
        case 3: return {-1, fmt("(fin.a <= %s)", ref)};
        case 4: return {-1, fmt("(fin.a >  %s)", ref)};
        case 5: return {-1, fmt("(fin.a != %s)", ref)};
        case 6: return {-1, fmt("(fin.a >= %s)", ref)};
        default: return {1, ""};
    }
}

Bool3 b3_not(const Bool3& a)
{
    if (a.c >= 0) return {1 - a.c, ""};
    return {-1, "(!" + a.e + ")"};
}

Bool3 atest_combine(int logic, const Bool3& a, const Bool3& b)
{
    switch (logic & 3) {
        case 0:   /* r0 && r1 */
            if (a.c == 0 || b.c == 0) return {0, ""};
            if (a.c == 1) return b;
            if (b.c == 1) return a;
            return {-1, "(" + a.e + " && " + b.e + ")"};
        case 1:   /* r0 || r1 */
            if (a.c == 1 || b.c == 1) return {1, ""};
            if (a.c == 0) return b;
            if (b.c == 0) return a;
            return {-1, "(" + a.e + " || " + b.e + ")"};
        case 2:   /* r0 != r1 */
            if (a.c >= 0 && b.c >= 0) return {a.c != b.c ? 1 : 0, ""};
            if (a.c == 0) return b;
            if (b.c == 0) return a;
            if (a.c == 1) return b3_not(b);
            if (b.c == 1) return b3_not(a);
            return {-1, "(" + a.e + " != " + b.e + ")"};
        default:  /* r0 == r1 */
            if (a.c >= 0 && b.c >= 0) return {a.c == b.c ? 1 : 0, ""};
            if (a.c == 1) return b;
            if (b.c == 1) return a;
            if (a.c == 0) return b3_not(b);
            if (b.c == 0) return b3_not(a);
            return {-1, "(" + a.e + " == " + b.e + ")"};
    }
}

/* 1 = the test can never discard, 0 = it always discards, -1 = depends on
 * the pixel. Used by the key (canonicalisation) and the emitter alike. */
int atest_const(int logic, int op0, int op1)
{
    return atest_combine(logic, atest_one(op0, "r"), atest_one(op1, "r")).c;
}

/* ---- per-stage decode ------------------------------------------------------- */
struct Stage {
    uint32_t ce = 0, ae = 0;
    int un = 0, rsel = 7, texen = 0;
    int csel[4]{}, asel[4]{};
    /* IND_CMD fields (gxtev_deko.frag lines 190-198). */
    uint32_t ic = 0;
    int bt = 0, fmt = 0, bia = 0, bs = 0, mid = 0, sw = 0, tw = 0;
    bool fb = false, active = false, present = false;
    bool usesTex = false, usesRas = false, texFetch = false;
    bool needInd = false;     /* the indirect block is emitted for this stage */
    int own = 0;              /* Fase 25: 0, or 1 + the slot of the stage's own texcoord */
    bool absBump = false;
};

/* A switch, not a table of pointers: this is linked into a PIE, where a const
 * pointer array in .rodata needs dynamic relocations the loader rejects. */
const char* reg_name(uint32_t i)
{
    switch (i & 3u) { case 0: return "rg0"; case 1: return "rg1"; case 2: return "rg2"; default: return "rg3"; }
}

std::string color_expr(int sel, int s)
{
    switch (sel) {
        case 0:  return "rg0.rgb";
        case 1:  return "ivec3(rg0.a)";
        case 2:  return "rg1.rgb";
        case 3:  return "ivec3(rg1.a)";
        case 4:  return "rg2.rgb";
        case 5:  return "ivec3(rg2.a)";
        case 6:  return "rg3.rgb";
        case 7:  return "ivec3(rg3.a)";
        case 8:  return "tc.rgb";
        case 9:  return "ivec3(tc.a)";
        case 10: return "rc.rgb";
        case 11: return "ivec3(rc.a)";
        case 12: return "ivec3(255)";
        case 13: return "ivec3(128)";
        case 14: return fmt("T.konst[%d].rgb", s);
        default: return "ivec3(0)";
    }
}

std::string alpha_expr(int sel, int s)
{
    switch (sel) {
        case 0: return "rg0.a";
        case 1: return "rg1.a";
        case 2: return "rg2.a";
        case 3: return "rg3.a";
        case 4: return "tc.a";
        case 5: return "rc.a";
        case 6: return fmt("T.konst[%d].w", s);
        default: return "0";
    }
}

/* One combine() specialised on (op, bias, scale, clamp): the ubershader's
 * arithmetic, including the truncating `/ 256` and `/ 2`, with the constants
 * folded. `vec` selects the ivec3 flavour (component-wise identical). */
struct CombineSet {
    std::map<uint32_t, int> names;   /* param word -> index */
    std::string text;

    std::string get(bool vec, uint32_t op, uint32_t bias, uint32_t scale, uint32_t cl)
    {
        const uint32_t word = op | (bias << 1) | (scale << 3) | (cl << 5) | (vec ? 0x100u : 0u);
        auto it = names.find(word);
        int idx;
        if (it == names.end()) {
            idx = int(names.size());
            names[word] = idx;
            const char* T = vec ? "ivec3" : "int";
            const int biasv = (bias == 1u) ? 128 : ((bias == 2u) ? -128 : 0);
            text += fmt("%s cmb%s_%d(%s a, %s b, %s c, %s d)\n{\n", T, vec ? "3" : "1", idx, T, T, T, T);
            text += fmt("    %s cc = c + (c >> 7);\n", T);          /* 0-255 read as 0-256 */
            text += fmt("    %s v = d * 256 + a * (256 - cc) + b * cc;\n", T);
            text += "    v = v / 256;\n";
            if (op == 1u) text += "    v = d - (v - d);\n";
            if (biasv != 0) text += fmt("    v += %d;\n", biasv);
            if (scale == 1u) text += "    v *= 2;\n";
            else if (scale == 2u) text += "    v *= 4;\n";
            else if (scale == 3u) text += "    v /= 2;\n";
            text += cl ? "    return clamp(v, 0, 255);\n}\n\n" : "    return v;\n}\n\n";
        } else {
            idx = it->second;
        }
        return fmt("cmb%s_%d", vec ? "3" : "1", idx);
    }
};

char swz(int idx) { return "rgba"[idx & 3]; }

}   // namespace

/* ---- key -------------------------------------------------------------------- */

void TevSpecKeyFromBlock(const MgsGpuTev& t, TevSpecKey& k)
{
    std::memset(&k, 0, sizeof k);
    if (t.ctl[1] == 0) {
        /* The simple modulate path: only whether texture 0 is sampled. */
        k.ctl[2] = t.ctl[2] != 0 ? 1 : 0;
        return;
    }
    const int stages = clampi(t.ctl[0], 0, 16);
    k.ctl[0] = stages;
    k.ctl[1] = 1;
    /* Fase 16 flags (gpu.h atest2[2]): 1 = output the last stage's
     * destination register, 2 = 8-bit A/B/C inputs. Part of the key, so a
     * cached shader built without them is never reused with them. */
    /* Fase 26: 4 = TEV compare mode off (config/dbg_tev_compare_off). */
    k.reserved = t.atest2[2] & 7;
    k.ctl[3] = t.ctl[3] != 0 ? 1 : 0;
    for (int s = 0; s < stages; ++s) {
        k.env[s][0] = t.env[s][0] & 0xFFFFFFu;
        k.env[s][1] = t.env[s][1] & 0xFFFFFFu;
        k.unit[s][0] = clampi(t.unit[s][0], 0, 3);
        const int rs = t.unit[s][1];
        k.unit[s][1] = (rs == 0 || rs == 1 || rs == 5 || rs == 6) ? rs : 7;
        k.unit[s][2] = t.unit[s][2] != 0 ? 1 : 0;
        /* Fase 25: which slot carries a texture-off stage's own texcoord;
         * only observable through the indirect block. */
        if (t.indctl[0] > 0 && t.unit[s][3] != 0) k.unit[s][3] = 1 + (t.unit[s][3] & 7);
    }
    if (k.ctl[3])
        for (int i = 0; i < 4; ++i)
            for (int j = 0; j < 4; ++j) k.swap[i][j] = t.swap[i][j] & 3;
    if (t.atest2[1] != 0) {
        const int logic = t.atest2[0] & 3;
        const int op0 = (t.atest[2] < 0 || t.atest[2] > 7) ? 7 : t.atest[2];
        const int op1 = (t.atest[3] < 0 || t.atest[3] > 7) ? 7 : t.atest[3];
        if (atest_const(logic, op0, op1) != 1) {   /* a test that cannot discard is off */
            k.atest[0] = logic; k.atest[1] = 1; k.atest[2] = op0; k.atest[3] = op1;
        }
    }
    const int nind = clampi(t.indctl[0], 0, 4);
    if (nind > 0) {
        k.indctl = nind;
        for (int i = 0; i < nind; ++i) {
            if (t.ind[i][3] == 0) continue;
            k.ind[i][0] = clampi(t.ind[i][0], 0, 3);
            k.ind[i][1] = clampi(t.ind[i][1], 0, 15);
            k.ind[i][2] = clampi(t.ind[i][2], 0, 15);
            k.ind[i][3] = 1;
        }
        for (int s = 0; s < stages; ++s) {
            uint32_t ic = t.indcmd[s >> 2][s & 3] & 0x1EFFFFu;   /* bit 19 is unused */
            /* An inactive command (no bias, matrix, wrap or add-previous)
             * is the plain path whatever its other fields say. */
            const bool active = ((ic >> 7) & 3u) || ((ic >> 9) & 15u) || ((ic >> 13) & 7u) ||
                                ((ic >> 16) & 7u) || ((ic >> 20) & 1u);
            k.indcmd[s] = active ? ic : 0u;
        }
    }
    if (t.fog[0] >= 2) {
        k.fog[0] = t.fog[0] > 7 ? 2 : t.fog[0];
        k.fog[1] = t.fog[1] != 0 ? 1 : 0;
    }
}

uint64_t TevSpecHash(const TevSpecKey& key)
{
    /* FNV-1a over 64-bit words (the key is zero-padded to a multiple of 8).
     * Identity is never decided by this hash alone: lookups compare keys. */
    static_assert(sizeof(TevSpecKey) % 8 == 0, "TevSpecKey must hash as whole u64 words");
    const unsigned char* p = reinterpret_cast<const unsigned char*>(&key);
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < sizeof key; i += 8) {
        uint64_t w;
        std::memcpy(&w, p + i, 8);
        h ^= w; h *= 1099511628211ull;
        h ^= h >> 29;
    }
    return h;
}

bool TevSpecEqual(const TevSpecKey& a, const TevSpecKey& b)
{
    return std::memcmp(&a, &b, sizeof a) == 0;
}

/* ---- the generator ---------------------------------------------------------- */

static std::string GenerateTevShaderText(const TevSpecKey& k, bool nearDiscard)
{
    std::string out = "#version 460\n";
    if (nearDiscard) out += "#define MGS_NEAR_DISCARD 1\n";
    out +=
        "\n"
        "layout(location = 0) in vec4 v_colour;\n"
        "layout(location = 1) in vec4 v_colour1;\n"
        "layout(location = 2) in vec2 v_uv[4];\n"
        "layout(location = 6) in vec3 v_zw;\n"
        "\n"
        "layout(location = 0) out vec4 out_colour;\n"
        "\n"
        "layout(binding = 0) uniform sampler2D u_tex[4];\n"
        "\n"
        "layout(std140, binding = 3) uniform TevState {\n"
        "    ivec4 reg[4];\n"
        "    uvec4 env[16];\n"
        "    ivec4 konst[16];\n"
        "    ivec4 swap[4];\n"
        "    ivec4 unit[16];\n"
        "    ivec4 ctl;\n"
        "    ivec4 atest;\n"
        "    ivec4 atest2;\n"
        "    ivec4 ind[4];\n"
        "    uvec4 indcmd[4];\n"
        "    ivec4 indmtx[6];\n"
        "    ivec4 indctl;\n"
        "    ivec4 fog;\n"
        "    ivec4 fogf;\n"
        "    ivec4 fogc;\n"
        "} T;\n\n";

    const char* const nearBlock =
        "#ifdef MGS_NEAR_DISCARD\n"
        "    if (v_zw.z < 0.0) discard;\n"
        "#endif\n";

    /* GEN_MODE never written: modulate (ubershader lines 140-143). */
    if (k.ctl[1] == 0) {
        out += "void main()\n{\n";
        out += nearBlock;
        if (k.ctl[2] != 0) {
            out += "    vec4 t = texture(u_tex[0], v_uv[0]);\n";
            out += "    out_colour = v_colour * t;\n";
        } else {
            out += "    out_colour = v_colour;\n";
        }
        out += "}\n";
        return out;
    }

    const int stages = k.ctl[0];
    const int nind = k.indctl;
    const bool swapSet = k.ctl[3] != 0;

    /* ---- decode every stage first, so the needs of later ones are known ---- */
    Stage st[16];
    bool useRas0 = false, useRas1 = false;
    for (int s = 0; s < stages; ++s) {
        Stage& g = st[s];
        g.ce = k.env[s][0]; g.ae = k.env[s][1];
        g.un = k.unit[s][0]; g.rsel = k.unit[s][1]; g.texen = k.unit[s][2];
        g.csel[0] = int((g.ce >> 12) & 0xFu); g.csel[1] = int((g.ce >> 8) & 0xFu);
        g.csel[2] = int((g.ce >> 4) & 0xFu);  g.csel[3] = int(g.ce & 0xFu);
        g.asel[0] = int((g.ae >> 13) & 7u);   g.asel[1] = int((g.ae >> 10) & 7u);
        g.asel[2] = int((g.ae >> 7) & 7u);    g.asel[3] = int((g.ae >> 4) & 7u);
        for (int i = 0; i < 4; ++i) {
            if (g.csel[i] == 8 || g.csel[i] == 9) g.usesTex = true;
            if (g.csel[i] == 10 || g.csel[i] == 11) g.usesRas = true;
            if (g.asel[i] == 4) g.usesTex = true;
            if (g.asel[i] == 5) g.usesRas = true;
        }
        g.texFetch = g.usesTex && g.texen != 0;
        if (nind > 0) {
            g.ic = k.indcmd[s];
            g.bt  = int(g.ic & 3u);
            g.fmt = int((g.ic >> 2) & 3u);
            g.bia = int((g.ic >> 4) & 7u);
            g.bs  = int((g.ic >> 7) & 3u);
            g.mid = int((g.ic >> 9) & 15u);
            g.sw  = int((g.ic >> 13) & 7u);
            g.tw  = int((g.ic >> 16) & 7u);
            g.fb  = ((g.ic >> 20) & 1u) != 0u;
            g.active = g.bs != 0 || g.mid != 0 || g.sw != 0 || g.tw != 0 || g.fb;
            g.present = g.bt < nind && k.ind[g.bt][3] != 0;
            g.own = k.unit[s][3];   /* Fase 25 */
        }
    }
    /* Fase 25: the extra texcoord pair is declared only when a stage reads
     * it, so the text of every other generated shader (and its DKSH cache
     * entry) stays as it was. */
    {
        bool useUvx = false;
        for (int s = 0; s < stages; ++s) if (st[s].own == 5) useUvx = true;
        if (useUvx) out += "layout(location = 7) in vec2 v_uvx;\n\n";
    }
    bool anyFb = false;
    for (int s = 0; s < stages; ++s) if (st[s].fb) anyFb = true;
    bool laterFb[16] = {};
    {
        bool seen = false;
        for (int s = stages - 1; s >= 0; --s) { laterFb[s] = seen; if (st[s].fb) seen = true; }
    }
    bool usedInd[4] = {};
    for (int s = 0; s < stages; ++s) {
        Stage& g = st[s];
        if (nind <= 0) continue;
        const bool rasBump = g.usesRas && (g.rsel == 5 || g.rsel == 6);
        g.needInd = g.texFetch || rasBump || laterFb[s];
        if (g.needInd && g.active && g.present) usedInd[g.bt] = true;
        if (g.usesRas && g.rsel == 0) useRas0 = true;
        if (g.usesRas && g.rsel == 1) useRas1 = true;
    }
    if (nind <= 0)
        for (int s = 0; s < stages; ++s) {
            if (st[s].usesRas && st[s].rsel == 0) useRas0 = true;
            if (st[s].usesRas && st[s].rsel == 1) useRas1 = true;
        }

    CombineSet combines;
    std::string body;
    bool useCmp = false;   /* Fase 26: a stage uses TEV compare mode */

    body += "void main()\n{\n";
    body += nearBlock;
    if (useRas0) body += "    ivec4 rasc0 = ivec4(round(v_colour * 255.0));\n";
    if (useRas1) body += "    ivec4 rasc1 = ivec4(round(v_colour1 * 255.0));\n";
    body += "    ivec4 rg0 = T.reg[0], rg1 = T.reg[1], rg2 = T.reg[2], rg3 = T.reg[3];\n";

    /* PHASE 3b indirect lookups, once per indirect stage a stage uses
     * (ubershader lines 152-162). */
    for (int i = 0; i < 4; ++i) {
        if (!usedInd[i]) continue;
        body += fmt("    ivec3 indtex%d;\n", i);
        body += fmt("    {\n"
                    "        vec2 isc = vec2(%d.0, %d.0);\n"
                    "        ivec4 it = ivec4(round(texture(u_tex[%d], v_uv[%d] / isc) * 255.0));\n"
                    "        indtex%d = ivec3(it.a, it.b, it.g);\n"
                    "    }\n",
                    1 << k.ind[i][1], 1 << k.ind[i][2], k.ind[i][0], k.ind[i][0], i);
    }
    if (anyFb && nind > 0) body += "    vec2 tc_prev = vec2(0.0);\n";

    for (int s = 0; s < stages; ++s) {
        const Stage& g = st[s];
        body += fmt("    {   /* stage %d */\n", s);
        const bool needUvn = g.texFetch || (nind > 0 && g.needInd);
        bool haveAbump = false;
        /* Fase 25: a texture-off stage's own texcoord and its TREF map's size
         * (ubershader f25_uv / f25_size); the size stays in the UBO. */
        std::string ownSize;
        if (g.own != 0)
            ownSize = fmt("vec2(float(((T.unit[%d].w >> 4) & 2047) + 1), float(((T.unit[%d].w >> 15) & 2047) + 1))", s, s);
        if (needUvn) {
            if (g.own == 0) body += fmt("        vec2 uvn = v_uv[%d];\n", g.un);
            else if (g.own <= 4) body += fmt("        vec2 uvn = v_uv[%d];\n", g.own - 1);
            else if (g.own == 5) body += "        vec2 uvn = v_uvx;\n";
            else if (g.own == 6) body += "        vec2 uvn = v_colour1.xy;\n";
            else body += "        vec2 uvn = v_colour1.zw;\n";
        }
        if (nind > 0 && g.needInd) {
            body += "        int abump = 0;\n";
            haveAbump = true;
            if (g.active) {
                body += "        {\n";
                if (g.own != 0) body += "            vec2 tsz = " + ownSize + ";\n";
                else body += fmt("            vec2 tsz = vec2(textureSize(u_tex[%d], 0));\n", g.un);
                body += "            vec2 uvt = uvn * tsz;\n";
                body += "            vec2 off = vec2(0.0);\n";
                if (g.present) {
                    const int fmask = (g.fmt == 0) ? 255 : ((g.fmt == 1) ? 31 : ((g.fmt == 2) ? 15 : 7));
                    const int amask = (g.fmt == 1) ? 224 : ((g.fmt == 2) ? 240 : 248);
                    const int badd = (g.fmt == 0) ? -128 : 1;
                    body += "            {\n";
                    body += fmt("                ivec3 crd = indtex%d;\n", g.bt);
                    if (g.bs == 1) body += fmt("                abump = crd.x & %d;\n", amask);
                    else if (g.bs == 2) body += fmt("                abump = crd.y & %d;\n", amask);
                    else if (g.bs == 3) body += fmt("                abump = crd.z & %d;\n", amask);
                    body += fmt("                crd = crd & ivec3(%d);\n", fmask);
                    if (g.bia & 1) body += fmt("                crd.x += %d;\n", badd);
                    if (g.bia & 2) body += fmt("                crd.y += %d;\n", badd);
                    if (g.bia & 4) body += fmt("                crd.z += %d;\n", badd);
                    if ((g.mid & 3) != 0) {
                        const int m = (g.mid & 3) - 1;
                        body += fmt("                float sc = exp2(float(T.indmtx[%d].w - 17));\n", 2 * m);
                        if (g.mid <= 3) {
                            /* Static matrix, s.10 elements. */
                            body += fmt("                ivec3 m0 = T.indmtx[%d].xyz, m1 = T.indmtx[%d].xyz;\n",
                                        2 * m, 2 * m + 1);
                            body += "                off = vec2(float(m0.x * crd.x + m0.y * crd.y + m0.z * crd.z),\n"
                                    "                           float(m1.x * crd.x + m1.y * crd.y + m1.z * crd.z))\n"
                                    "                      * (sc / 1024.0);\n";
                        } else if (g.mid <= 7) {
                            body += "                off = uvt * (float(crd.x) / 256.0) * sc;\n";
                        } else {
                            body += "                off = uvt * (float(crd.y) / 256.0) * sc;\n";
                        }
                    }
                    body += "            }\n";
                }
                body += "            vec2 wr = uvt;\n";
                if (g.sw == 6) body += "            wr.x = 0.0;\n";
                else if (g.sw >= 1 && g.sw <= 5)
                    body += fmt("            wr.x = wr.x - %d.0 * floor(wr.x / %d.0);\n", 512 >> g.sw, 512 >> g.sw);
                if (g.tw == 6) body += "            wr.y = 0.0;\n";
                else if (g.tw >= 1 && g.tw <= 5)
                    body += fmt("            wr.y = wr.y - %d.0 * floor(wr.y / %d.0);\n", 512 >> g.tw, 512 >> g.tw);
                body += "            vec2 tcx = wr + off;\n";
                if (g.fb) body += "            tcx += tc_prev;\n";
                if (anyFb) body += "            tc_prev = tcx;\n";
                body += "            uvn = tcx / max(tsz, vec2(1.0));\n";
                body += "        }\n";
            } else if (anyFb) {
                if (g.own != 0) body += "        tc_prev = uvn * " + ownSize + ";\n";
                else body += fmt("        tc_prev = uvn * vec2(textureSize(u_tex[%d], 0));\n", g.un);
            }
        }

        /* This stage's own texel (ubershader lines 256-258). */
        if (g.usesTex) {
            if (g.texFetch)
                body += fmt("        ivec4 texc = ivec4(round(texture(u_tex[%d], %s) * 255.0));\n",
                            g.un, needUvn ? "uvn" : fmt("v_uv[%d]", g.un).c_str());
            else
                body += "        ivec4 texc = ivec4(255);\n";
        }
        /* TEV_ORDER's rasterised channel; 5/6 are the bump alpha. */
        if (g.usesRas) {
            std::string r;
            switch (g.rsel) {
                case 0: r = "rasc0"; break;
                case 1: r = "rasc1"; break;
                case 5: r = haveAbump ? "ivec4(abump)" : "ivec4(0)"; break;
                case 6: r = haveAbump ? "ivec4(abump | (abump >> 5))" : "ivec4(0)"; break;
                default: r = "ivec4(0)"; break;
            }
            body += "        ivec4 rasc = " + r + ";\n";
        }
        if (g.usesTex) {
            if (swapSet) {
                const int* t = k.swap[(g.ae >> 2) & 3u];
                body += fmt("        ivec4 tc = texc.%c%c%c%c;\n", swz(t[0]), swz(t[1]), swz(t[2]), swz(t[3]));
            } else {
                body += "        ivec4 tc = texc;\n";
            }
        }
        if (g.usesRas) {
            if (swapSet) {
                const int* t = k.swap[g.ae & 3u];
                body += fmt("        ivec4 rc = rasc.%c%c%c%c;\n", swz(t[0]), swz(t[1]), swz(t[2]), swz(t[3]));
            } else {
                body += "        ivec4 rc = rasc;\n";
            }
        }

        const std::string cf = combines.get(true, (g.ce >> 18) & 1u, (g.ce >> 16) & 3u,
                                            (g.ce >> 20) & 3u, (g.ce >> 19) & 1u);
        const std::string af = combines.get(false, (g.ae >> 18) & 1u, (g.ae >> 16) & 3u,
                                            (g.ae >> 20) & 3u, (g.ae >> 19) & 1u);
        if (k.reserved & 2) {
            /* Fase 16 (tev_in_mask8): A, B, C are 8-bit on the hardware
             * (Dolphin tevin_a/b/c & 255); unclamped results -1024..1023. */
            const bool cl = ((g.ce >> 19) & 1u) != 0u, al = ((g.ae >> 19) & 1u) != 0u;
            body += fmt("        ivec3 oc = %s((%s) & ivec3(255), (%s) & ivec3(255), (%s) & ivec3(255), %s);\n",
                        cf.c_str(),
                        color_expr(g.csel[0], s).c_str(), color_expr(g.csel[1], s).c_str(),
                        color_expr(g.csel[2], s).c_str(), color_expr(g.csel[3], s).c_str());
            body += fmt("        int oa = %s((%s) & 255, (%s) & 255, (%s) & 255, %s);\n", af.c_str(),
                        alpha_expr(g.asel[0], s).c_str(), alpha_expr(g.asel[1], s).c_str(),
                        alpha_expr(g.asel[2], s).c_str(), alpha_expr(g.asel[3], s).c_str());
            if (!cl) body += "        oc = clamp(oc, ivec3(-1024), ivec3(1023));\n";
            if (!al) body += "        oa = clamp(oa, -1024, 1023);\n";
        } else {
        body += fmt("        ivec3 oc = %s(%s, %s, %s, %s);\n", cf.c_str(),
                    color_expr(g.csel[0], s).c_str(), color_expr(g.csel[1], s).c_str(),
                    color_expr(g.csel[2], s).c_str(), color_expr(g.csel[3], s).c_str());
        body += fmt("        int oa = %s(%s, %s, %s, %s);\n", af.c_str(),
                    alpha_expr(g.asel[0], s).c_str(), alpha_expr(g.asel[1], s).c_str(),
                    alpha_expr(g.asel[2], s).c_str(), alpha_expr(g.asel[3], s).c_str());
        }
        /* Fase 26: compare mode (bias 3), as the ubershader; key bit 4
         * (config/dbg_tev_compare_off) keeps the old arithmetic. */
        if (!(k.reserved & 4) && (((g.ce >> 16) & 3u) == 3u || ((g.ae >> 16) & 3u) == 3u)) {
            useCmp = true;
            const std::string ca = "(" + color_expr(g.csel[0], s) + ") & ivec3(255)";
            const std::string cb = "(" + color_expr(g.csel[1], s) + ") & ivec3(255)";
            if (((g.ce >> 16) & 3u) == 3u) {
                const bool cl = ((g.ce >> 19) & 1u) != 0u;
                body += fmt("        oc = clamp(%s + tev_cmp3(%s, %s, (%s) & ivec3(255), %uu, %uu), ivec3(%d), ivec3(%d));\n",
                            color_expr(g.csel[3], s).c_str(), ca.c_str(), cb.c_str(),
                            color_expr(g.csel[2], s).c_str(), unsigned((g.ce >> 20) & 3u),
                            unsigned((g.ce >> 18) & 1u), cl ? 0 : -1024, cl ? 255 : 1023);
            }
            if (((g.ae >> 16) & 3u) == 3u) {
                const bool cl = ((g.ae >> 19) & 1u) != 0u;
                body += fmt("        oa = clamp(%s + tev_cmp1(%s, %s, (%s) & 255, (%s) & 255, (%s) & 255, %uu, %uu), %d, %d);\n",
                            alpha_expr(g.asel[3], s).c_str(), ca.c_str(), cb.c_str(),
                            alpha_expr(g.asel[0], s).c_str(), alpha_expr(g.asel[1], s).c_str(),
                            alpha_expr(g.asel[2], s).c_str(), unsigned((g.ae >> 20) & 3u),
                            unsigned((g.ae >> 18) & 1u), cl ? 0 : -1024, cl ? 255 : 1023);
            }
        }
        body += fmt("        %s.rgb = oc;\n", reg_name(g.ce >> 22));
        body += fmt("        %s.a = oa;\n", reg_name(g.ae >> 22));
        body += "    }\n";
    }

    /* Fase 16 (tev_out_last_dest): the hardware outputs the LAST stage's
     * destination register (Dolphin PixelShaderGen), not always PREV. */
    if ((k.reserved & 1) && stages > 0) {
        const unsigned lc = (st[stages - 1].ce >> 22) & 3u, la = (st[stages - 1].ae >> 22) & 3u;
        if (lc != 0u) body += fmt("    rg0.rgb = %s.rgb;\n", reg_name(lc));
        if (la != 0u) body += fmt("    rg0.a = %s.a;\n", reg_name(la));
    }

    body += "    ivec4 fin = clamp(rg0, 0, 255);\n";

    /* The alpha test: the only `discard` here, and only when it can fire. */
    if (k.atest[1] != 0) {
        const Bool3 pass = atest_combine(k.atest[0], atest_one(k.atest[2], "T.atest.x"),
                                         atest_one(k.atest[3], "T.atest.y"));
        if (pass.c == 0) body += "    discard;\n";
        else if (pass.c < 0) body += "    if (!" + pass.e + ") discard;\n";
    }

    /* PHASE 3b fog, on colour only, after the alpha test (lines 317-334). */
    if (k.fog[0] >= 2) {
        body += "    {\n"
                "        float A = intBitsToFloat(T.fogf.x), C = intBitsToFloat(T.fogf.y);\n"
                "        int   zc = int(clamp((v_zw.y != 0.0) ? v_zw.x / v_zw.y : v_zw.x, 0.0, 1.0) * 16777215.0);\n"
                "        float ze;\n";
        if (k.fog[1] == 0)
            body += "        float den = float(T.fog.w - (zc >> clamp(T.fog.z, 0, 31)));\n"
                    "        ze = (den != 0.0) ? (A * 16777216.0) / den : 0.0;\n";
        else
            body += "        ze = A * float(zc) / 16777216.0;\n";
        body += "        float f = clamp(ze - C, 0.0, 1.0);\n";
        switch (k.fog[0]) {
            case 4: body += "        f = 1.0 - exp2(-8.0 * f);\n"; break;
            case 5: body += "        f = 1.0 - exp2(-8.0 * f * f);\n"; break;
            case 6: body += "        f = exp2(-8.0 * (1.0 - f));\n"; break;
            case 7: body += "        f = 1.0 - f;\n        f = exp2(-8.0 * f * f);\n"; break;
            default: break;
        }
        body += "        int ifog = int(round(f * 256.0));\n"
                "        fin.rgb = (fin.rgb * (256 - ifog) + T.fogc.rgb * ifog) >> 8;\n"
                "    }\n";
    }
    body += "    out_colour = vec4(fin) / 255.0;\n}\n";

    out += combines.text;
    /* Fase 26: the compare-mode helpers (ubershader text), only when a stage
     * uses them, so every other generated shader keeps its text and its DKSH
     * cache entry. */
    if (useCmp)
        out +=
            "bool tev_cmp_packed(ivec3 a, ivec3 b, uint mode, uint eq)\n"
            "{\n"
            "    int x = a.r, y = b.r;\n"
            "    if (mode >= 1u) { x += a.g * 256; y += b.g * 256; }\n"
            "    if (mode >= 2u) { x += a.b * 65536; y += b.b * 65536; }\n"
            "    return (eq != 0u) ? (x == y) : (x > y);\n"
            "}\n"
            "ivec3 tev_cmp3(ivec3 a, ivec3 b, ivec3 c, uint mode, uint eq)\n"
            "{\n"
            "    if (mode == 3u) {\n"
            "        bvec3 m = (eq != 0u) ? equal(a, b) : greaterThan(a, b);\n"
            "        return ivec3(m) * c;\n"
            "    }\n"
            "    return tev_cmp_packed(a, b, mode, eq) ? c : ivec3(0);\n"
            "}\n"
            "int tev_cmp1(ivec3 a, ivec3 b, int aa, int ab, int ac, uint mode, uint eq)\n"
            "{\n"
            "    if (mode == 3u) return ((eq != 0u) ? (aa == ab) : (aa > ab)) ? ac : 0;\n"
            "    return tev_cmp_packed(a, b, mode, eq) ? ac : 0;\n"
            "}\n\n";
    out += body;
    return out;
}

/* Fase 113: projected texcoords divided per PIXEL in the specialised shaders too
 * (fase99 did it only in the ubershader, so these sampled (s,t) without /q and
 * the shadows were lost or upside down). The LIT/RAW vertex shaders write v_q = q
 * (1 when already divided); only the texcoords a shader reads get the divide.
 * Off (text as before) with config/no_tex_proj_pixel, same switch as the vertex side. */
extern "C" int mgs_gx_proj_pixel_on(void);
extern "C" int mgs_gx_proj_diag(void);   /* Fase 114 (gpu_deko.cpp) */

std::string GenerateTevShader(const TevSpecKey& k, bool nearDiscard)
{
    std::string out = GenerateTevShaderText(k, nearDiscard);
    if (!mgs_gx_proj_pixel_on()) return out;
    const int diag = mgs_gx_proj_diag();
    static const char kMain[] = "void main()\n{\n";
    const size_t m = out.find(kMain);
    if (m == std::string::npos) return out;
    std::string head = out.substr(0, m), rest = out.substr(m + sizeof kMain - 1);
    std::string pre;
    for (int i = 0; i < 4; ++i) {
        char from[16], to[16];
        std::snprintf(from, sizeof from, "v_uv[%d]", i);
        std::snprintf(to, sizeof to, "g_uv%d", i);
        bool used = false;
        for (size_t at = rest.find(from); at != std::string::npos; at = rest.find(from, at + std::strlen(to))) {
            rest.replace(at, std::strlen(from), to);
            used = true;
        }
        if (used) {
            pre += fmt("    vec2 g_uv%d = (v_q[%d] == 1.0 || v_q[%d] == 0.0) ? v_uv[%d] : v_uv[%d] / v_q[%d];\n",
                       i, i, i, i, i, i);
            if (diag & 1) pre += fmt("    if (v_q[%d] < 0.0) g_uv%d = vec2(-64.0);\n", i, i);
            if (diag & 2) pre += fmt("    if (v_q[%d] != 1.0) g_uv%d.y = 1.0 - g_uv%d.y;\n", i, i, i);
        }
    }
    /* Fase 114: the extra slots of a texture-off stage (own 5/6/7) divided per pixel too */
    static const char* const kX[3][3] = {
        {"        vec2 uvn = v_uvx;\n", "v_uvx", "v_qx.x"},
        {"        vec2 uvn = v_colour1.xy;\n", "v_colour1.xy", "v_qx.y"},
        {"        vec2 uvn = v_colour1.zw;\n", "v_colour1.zw", "v_qx.z"},
    };
    bool usedX = false;
    for (int x = 0; x < 3; ++x) {
        const char* src = kX[x][1];
        const char* q = kX[x][2];
        std::string to = fmt("        vec2 uvn = (%s == 1.0 || %s == 0.0) ? %s : %s / %s;\n", q, q, src, src, q);
        if (diag & 1) to += fmt("        if (%s < 0.0) uvn = vec2(-64.0);\n", q);
        if (diag & 2) to += fmt("        if (%s != 1.0) uvn.y = 1.0 - uvn.y;\n", q);
        const size_t flen = std::strlen(kX[x][0]);
        for (size_t at = rest.find(kX[x][0]); at != std::string::npos; at = rest.find(kX[x][0], at + to.size())) {
            rest.replace(at, flen, to);
            usedX = true;
        }
    }
    if (pre.empty() && !usedX) return out;
    const size_t decl = head.find("layout(location = 6) in vec3 v_zw;\n");
    if (decl == std::string::npos) return out;
    if (!pre.empty()) head.insert(decl, "layout(location = 8) in vec4 v_q;\n");
    if (usedX) head.insert(decl, "layout(location = 9) in vec3 v_qx;\n");
    return head + kMain + pre + rest;
}

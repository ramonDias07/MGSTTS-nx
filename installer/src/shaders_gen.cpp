// Writes the DKSH cache the NRO reads (cache/tev/dksh-f447-mgs6.lmp): the recorded states, every vertex format, and the
// neighbours of each recorded combiner (fog type / projection and alpha test values). usage: mgs_shaders_gen <keys.bin> <out.lmp> [list | part/parts]
#include "nro_sources.h"
#include "tev_shadergen.h"
#include <lmnx/cache_format.hpp>
#include <lmnx/shader_source.hpp>
#include <uam_api.h>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <set>
static std::vector<uint8_t> rd(const char* p) { std::vector<uint8_t> b; if (FILE* f = std::fopen(p, "rb")) { std::fseek(f, 0, SEEK_END); b.resize(size_t(std::ftell(f))); std::rewind(f); if (std::fread(b.data(), 1, b.size(), f) != b.size()) b.clear(); std::fclose(f); } return b; }
static uint32_t w32(const uint8_t* p) { uint32_t v; std::memcpy(&v, p, 4); return v; }
int main(int c, char** v)
{
    if (c < 3) return 2;
    const auto k = rd(v[1]); unsigned part = 0, parts = 1; const bool list = c > 3 && !std::strcmp(v[3], "list"); if (c > 3 && !list) std::sscanf(v[3], "%u/%u", &part, &parts); if (!parts) return 2;
    if (k.size() < 24 || std::memcmp(k.data(), "MGSKEY7", 8) || w32(&k[12]) != mgs::tev_size() || w32(&k[16]) != mgs::state_size()) { std::puts("bad key list"); return 3; }
    const size_t es = w32(&k[20]);
    std::set<std::pair<uint32_t, std::string>> seen; std::vector<mgs::Source> all;
    auto add = [&](std::vector<mgs::Source>& s) { for (auto& x : s) if (seen.emplace(x.stage, x.glsl).second) all.push_back(x); s.clear(); };
    std::vector<mgs::Source> s; std::vector<TevSpecKey> tev; MgsGpuState base{}; bool have = false;
    std::set<std::array<int32_t, 2>> fogs; std::set<std::array<int32_t, 4>> tests;
    for (size_t o = 24; o + es <= k.size(); o += es) {
        const uint32_t kind = w32(&k[o + 4]); if (kind > 1) continue;
        if (!have) { std::memcpy(&base, &k[o + 16], sizeof base); have = true; }
        TevSpecKey t{}; if (kind == 0) { std::memcpy(&t, &k[o + es - sizeof t], sizeof t); bool dup = false; for (auto& x : tev) dup |= !std::memcmp(&x, &t, sizeof t);
            if (!dup) { tev.push_back(t); fogs.insert({t.fog[0], t.fog[1]}); tests.insert({t.atest[0], t.atest[1], t.atest[2], t.atest[3]}); } }
        mgs::sources_for(&k[o + 16], kind == 0 ? &t : nullptr, s); add(s);
    }
    mgs::sources_fixed(s); add(s);
    const size_t recorded = all.size();
    unsigned bad = 0;
    for (unsigned f = 0; f < 256; ++f) { MgsGpuState st = base; st.gpuv = decltype(st.gpuv)(f); try { mgs::sources_for(&st, nullptr, s); add(s); } catch (...) { ++bad; s.clear(); } }
    const size_t vertex = all.size() - recorded;
    std::printf("combiners %zu, fog values seen:", tev.size()); for (auto& f : fogs) std::printf(" %d/%d", f[0], f[1]);
    std::printf(" | alpha tests seen:"); for (auto& a : tests) std::printf(" %d,%d,%d,%d", a[0], a[1], a[2], a[3]); std::puts("");
    for (auto& t : tev) for (auto& f : fogs) for (auto& a : tests) { TevSpecKey n = t; n.fog[0] = f[0]; n.fog[1] = f[1]; std::memcpy(n.atest, a.data(), sizeof n.atest); mgs::sources_tev(&n, s); add(s); }
    std::printf("texts: recorded %zu, vertex formats +%zu (formats refused %u), neighbours +%zu, total %zu\n", recorded, vertex, bad, all.size() - recorded - vertex, all.size());
    if (list) return 0;
    uam::setBanjoFlags(447); uam::init(true);
    FILE* out = std::fopen(v[2], "wb"); if (!out) return 4;
    unsigned fail = 0, done = 0; const auto t0 = std::chrono::steady_clock::now(); size_t bytes = 0;
    for (size_t i = 0; i < all.size(); ++i) {
        if (i % parts != part) continue;
        ++done;
        const auto r = uam::compile(uam::Stage(all[i].stage), all[i].glsl.c_str());
        const auto blob = r.ok ? lmnx::empaquetarCache(all[i].stage, all[i].glsl, r.dksh) : std::vector<uint8_t>{};
        if (blob.empty()) { if (fail++ < 5) std::printf("fail stage %u %.60s | %.160s\n", all[i].stage, all[i].glsl.c_str() + 13, r.log.c_str()); continue; }
        const uint64_t key = lmnx::hashFuente(all[i].glsl) ^ (uint64_t(all[i].stage) << 59); const uint32_t len = uint32_t(blob.size());
        std::fwrite("LMPK", 1, 4, out); std::fwrite(&key, 1, 8, out); std::fwrite(&len, 1, 4, out); std::fwrite(blob.data(), 1, blob.size(), out); bytes += 16 + blob.size();
        if (done % 8 == 0) { std::printf("@%u\n", done); std::fflush(stdout); }
    }
    const bool ok = !std::ferror(out) && !std::fclose(out);
    std::printf("written %zu, failed %u, %zu bytes, %.1f s\n", size_t(done - fail), fail, bytes, std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
    return ok && !fail ? 0 : 5;
}

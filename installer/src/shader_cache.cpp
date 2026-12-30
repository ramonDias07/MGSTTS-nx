// The DKSH cache of the NRO (cache/tev/dksh-f447-mgs6.lmp), compiled on the PC with the NRO's own uam and shader text.
#include "job.h"
#include "nro_sources.h"
#include "tev_shadergen.h"
#include <lmnx/cache_format.hpp>
#include <lmnx/shader_source.hpp>
#include <uam_api.h>
#include <array>
#include <cstdio>
#include <cstring>
#include <set>
namespace mgs {
static uint32_t w32(const uint8_t* p) { uint32_t v; std::memcpy(&v, p, 4); return v; }
static std::vector<Source> all_sources(const std::vector<uint8_t>& k)
{
    if (k.size() < 24 || std::memcmp(k.data(), "MGSKEY7", 8) || w32(&k[12]) != tev_size() || w32(&k[16]) != state_size())
        throw Failure{L"The shader list inside this installer is damaged. Please download the installer again."};
    const size_t es = w32(&k[20]);
    std::set<std::pair<uint32_t, std::string>> seen; std::vector<Source> all, s;
    auto add = [&] { for (auto& x : s) if (seen.emplace(x.stage, x.glsl).second) all.push_back(x); s.clear(); };
    std::vector<TevSpecKey> tev; MgsGpuState base{}; bool have = false;
    std::set<std::array<int32_t, 2>> fogs; std::set<std::array<int32_t, 4>> tests;
    for (size_t o = 24; o + es <= k.size(); o += es) {
        const uint32_t kind = w32(&k[o + 4]); if (kind > 1) continue;
        if (!have) { std::memcpy(&base, &k[o + 16], sizeof base); have = true; }
        TevSpecKey t{};
        if (kind == 0) {
            std::memcpy(&t, &k[o + es - sizeof t], sizeof t);
            bool dup = false; for (auto& x : tev) dup |= !std::memcmp(&x, &t, sizeof t);
            if (!dup) { tev.push_back(t); fogs.insert({t.fog[0], t.fog[1]}); tests.insert({t.atest[0], t.atest[1], t.atest[2], t.atest[3]}); }
        }
        sources_for(&k[o + 16], kind == 0 ? &t : nullptr, s); add();
    }
    sources_fixed(s); add();
    for (unsigned f = 0; f < 256; ++f) { MgsGpuState st = base; st.gpuv = decltype(st.gpuv)(f); sources_for(&st, nullptr, s); add(); }   // every vertex format
    for (auto& t : tev) for (auto& f : fogs) for (auto& a : tests) {   // the neighbours of each recorded combiner
        TevSpecKey n = t; n.fog[0] = f[0]; n.fog[1] = f[1]; std::memcpy(n.atest, a.data(), sizeof n.atest); sources_tev(&n, s); add();
    }
    return all;
}
unsigned write_shader_cache(const std::vector<uint8_t>& keys, const std::wstring& path, Progress& p)
{
    const auto all = all_sources(keys);
    p.done = 0; p.total = all.size();
    uam::setBanjoFlags(447); uam::init(true);
    const std::wstring tmp = path + L".part";
    FILE* out = _wfopen(tmp.c_str(), L"wb");
    if (!out) throw Failure{L"Could not write the shader file:\n" + path};
    unsigned n = 0; bool ok = true;
    for (auto& s : all) {
        if (p.cancel) { std::fclose(out); _wremove(tmp.c_str()); throw Failure{L"Cancelled."}; }
        const auto r = uam::compile(uam::Stage(s.stage), s.glsl.c_str());
        const auto blob = r.ok ? lmnx::empaquetarCache(s.stage, s.glsl, r.dksh) : std::vector<uint8_t>{};
        if (!blob.empty()) {   // one that fails is only left for the console to compile
            const uint64_t key = lmnx::hashFuente(s.glsl) ^ (uint64_t(s.stage) << 59); const uint32_t len = uint32_t(blob.size());
            ok = ok && std::fwrite("LMPK", 1, 4, out) == 4 && std::fwrite(&key, 1, 8, out) == 8 && std::fwrite(&len, 1, 4, out) == 4 &&
                 std::fwrite(blob.data(), 1, blob.size(), out) == blob.size();
            ++n;
        }
        ++p.done;
    }
    if (std::fclose(out) || !ok) { _wremove(tmp.c_str()); throw Failure{L"Could not finish the shader file. Is the drive full?"}; }
    _wremove(path.c_str());
    if (_wrename(tmp.c_str(), path.c_str())) throw Failure{L"Could not finish the shader file:\n" + path};
    return n;
}
}

// Builds the text of every recorded state (keys-mgs7.bin) and looks it up in a console cache. No compiling.
// usage: mgs_keys_check <keys.bin> <cache.lmp>
#include "nro_sources.h"
#include <cstdio>
#include <cstring>
#include <set>
static std::vector<uint8_t> rd(const char* p) { std::vector<uint8_t> b; if (FILE* f = std::fopen(p, "rb")) { std::fseek(f, 0, SEEK_END); b.resize(size_t(std::ftell(f))); std::rewind(f); if (std::fread(b.data(), 1, b.size(), f) != b.size()) b.clear(); std::fclose(f); } return b; }
static uint32_t w32(const uint8_t* p) { uint32_t v; std::memcpy(&v, p, 4); return v; }
int main(int c, char** v)
{
    if (c < 3) return 2;
    const auto k = rd(v[1]), d = rd(v[2]);
    std::printf("state %zu tev %zu | file: key %u state %u entry %u\n", mgs::state_size(), mgs::tev_size(), w32(&k[12]), w32(&k[16]), w32(&k[20]));
    const size_t es = w32(&k[20]), ss = mgs::state_size();
    if (w32(&k[12]) != mgs::tev_size() || w32(&k[16]) != ss) return 3;
    std::set<std::pair<uint32_t, std::string>> cache, need;
    for (size_t o = 0; o + 16 <= d.size();) { const uint8_t* r = &d[o + 16]; const uint32_t len = w32(&d[o + 12]); cache.emplace(w32(r + 8), std::string((const char*)r + 28, w32(r + 12))); o += 16 + size_t(len); }
    unsigned bad = 0;
    for (size_t o = 24; o + es <= k.size(); o += es) {
        const uint32_t kind = w32(&k[o + 4]); if (kind > 1) continue;
        std::vector<mgs::Source> s;
        try { mgs::sources_for(&k[o + 16], kind == 0 ? &k[o + es - mgs::tev_size()] : nullptr, s); } catch (...) { ++bad; continue; }
        for (auto& x : s) need.emplace(x.stage, x.glsl);
    }
    unsigned hit[5] = {}, miss[5] = {}, shown = 0;
    for (auto& n : need) {
        if (cache.count(n)) ++hit[n.first]; else { ++miss[n.first]; if (shown++ < 4) std::printf("not in the console cache: stage %u %.90s\n", n.first, n.second.c_str() + 13); }
    }
    std::printf("texts needed: vertex %u (in the cache %u), fragment %u (in the cache %u), errors %u; cache %zu\n", hit[0] + miss[0], hit[0], hit[4] + miss[4], hit[4], bad, cache.size());
}

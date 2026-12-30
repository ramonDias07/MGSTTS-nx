// Recompiles on the PC every GLSL kept in a console DKSH cache and compares the DKSH bytes with the ones the console made.
// usage: mgs_dksh_proof <cache.lmp>
#include <lmnx/cache_format.hpp>
#include <uam_api.h>
#include <cstdio>
#include <cstring>
#include <chrono>
#include <map>
static uint32_t w32(const uint8_t* p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; }
int main(int argc, char** argv)
{
    if (argc < 2) return 2;
    FILE* f = std::fopen(argv[1], "rb"); if (!f) { std::puts("cannot open"); return 2; }
    std::vector<uint8_t> b; std::fseek(f, 0, SEEK_END); b.resize(size_t(std::ftell(f))); std::rewind(f);
    if (std::fread(b.data(), 1, b.size(), f) != b.size()) return 2;
    std::fclose(f);
    uam::setBanjoFlags(447); uam::init(true);
    unsigned n = 0, same = 0, diff = 0, fail = 0; std::map<uint32_t, unsigned> st;
    const auto t0 = std::chrono::steady_clock::now();
    for (size_t o = 0; o + 16 <= b.size();) {
        if (std::memcmp(&b[o], "LMPK", 4)) { std::printf("bad record at %zu\n", o); return 3; }
        const uint32_t len = w32(&b[o + 12]); const uint8_t* r = &b[o + 16]; o += 16 + size_t(len);
        if (o > b.size() || len < 28 || w32(r) != 0x32434d4c) { std::printf("bad entry\n"); return 3; }
        const uint32_t stage = w32(r + 8), ns = w32(r + 12), nd = w32(r + 16);
        const std::string src(reinterpret_cast<const char*>(r + 28), ns);
        ++n; ++st[stage];
        const auto res = uam::compile(uam::Stage(stage), src.c_str());
        if (!res.ok) { ++fail; if (fail < 4) std::printf("fail stage %u: %.200s\n", stage, res.log.c_str()); continue; }
        if (res.dksh.size() == nd && !std::memcmp(res.dksh.data(), r + 28 + ns, nd)) ++same;
        else {
            ++diff;
            // same words in another order (instruction scheduling / register names) or other code? and does the PC repeat itself?
            size_t bytes = 0, first = 0; const uint8_t* con = r + 28 + ns;
            if (res.dksh.size() == nd) for (size_t i = 0; i < nd; ++i) if (res.dksh[i] != con[i]) { if (!bytes) first = i; ++bytes; }
            const auto again = uam::compile(uam::Stage(stage), src.c_str());
            std::printf("diff #%u key %08X%08X stage %u: pc %zu, console %u bytes, %zu bytes differ from %zu; pc repeats itself: %s; repeat = console: %s\n",
                        n, w32(r - 8), w32(r - 12), stage, res.dksh.size(), nd, bytes, first, again.dksh == res.dksh ? "yes" : "no",
                        again.dksh.size() == nd && !std::memcmp(again.dksh.data(), con, nd) ? "yes" : "no");
        }
    }
    std::printf("records=%u same=%u different=%u failed=%u in %.1f s | by stage:", n, same, diff, fail,
                std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
    for (auto& s : st) std::printf(" %u=%u", s.first, s.second);
    std::puts(""); return diff || fail;
}

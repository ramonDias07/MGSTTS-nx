#include "rvz.h"
#include <algorithm>
#include <cstring>
#include <zstd.h>
namespace mgs {
static uint32_t b4(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }
static uint64_t b8(const uint8_t* p) { return uint64_t(b4(p)) << 32 | b4(p + 4); }
// The disc's padding generator (lagged Fibonacci), stored in RVZ as a 68 byte seed.
struct Junk {
    uint32_t b[521]; size_t pos = 0;
    explicit Junk(const uint8_t* seed)
    {
        for (int i = 0; i < 17; ++i) b[i] = b4(seed + i * 4);
        for (int i = 17; i < 521; ++i) b[i] = (b[i - 17] << 23) ^ (b[i - 16] >> 9) ^ b[i - 1];
        for (auto& x : b) x = __builtin_bswap32((x & 0xFF00FFFFu) | ((x >> 2) & 0x00FF0000u));
        for (int i = 0; i < 4; ++i) step();
    }
    void step() { for (int i = 0; i < 32; ++i) b[i] ^= b[i + 521 - 32]; for (int i = 32; i < 521; ++i) b[i] ^= b[i - 32]; }
    void skip(size_t n) { pos += n; while (pos >= sizeof b) { step(); pos -= sizeof b; } }
    void fill(uint8_t* d, size_t n)
    {
        while (n) { const size_t k = std::min(n, sizeof b - pos); std::memcpy(d, reinterpret_cast<uint8_t*>(b) + pos, k); d += k; n -= k; skip(k); }
    }
};
std::vector<uint8_t> Rvz::inflate(const std::vector<uint8_t>& s, size_t max)
{
    if (method == 0) return s;
    std::vector<uint8_t> o(max); ZSTD_inBuffer in{s.data(), s.size(), 0}; ZSTD_outBuffer out{o.data(), max, 0};
    static thread_local ZSTD_DStream* z = ZSTD_createDStream(); ZSTD_initDStream(z);
    while (in.pos < in.size && out.pos < out.size) { const size_t r = ZSTD_decompressStream(z, &out, &in); if (ZSTD_isError(r)) throw "damaged"; if (!r) break; }
    o.resize(out.pos); return o;
}
Rvz::Rvz(Raw r) : raw(std::move(r))
{
    uint8_t h[0x124]; raw(0, h, sizeof h); const bool rvz = !std::memcmp(h, "RVZ\1", 4);
    if (b4(h + 0x48) != 1) throw "not a GameCube disc";
    method = b4(h + 0x4C); chunk = b4(h + 0x54); std::memcpy(head, h + 0x58, sizeof head);
    if (method != 0 && method != 5) throw "method";
    if (!chunk || chunk > (64u << 20)) throw "damaged";
    const uint32_t na = b4(h + 0xFC), as = b4(h + 0x108), ng = b4(h + 0x10C), gs = b4(h + 0x118); const uint32_t ge = rvz ? 12 : 8;
    if (na > 4096 || ng > (1u << 24) || as > (16u << 20) || gs > (256u << 20)) throw "damaged";
    auto table = [&](uint64_t off, uint32_t size, size_t want) { std::vector<uint8_t> s(size); raw(off, s.data(), size); s = inflate(s, want); if (s.size() < want) throw "damaged"; return s; };
    const auto a = table(b8(h + 0x100), as, size_t(na) * 0x18), g = table(b8(h + 0x110), gs, size_t(ng) * ge);
    for (uint32_t i = 0; i < na; ++i) {
        const uint8_t* p = &a[i * 0x18]; Area x{b8(p), b8(p + 8), b4(p + 16), b4(p + 20)}; const uint64_t s = x.off % 0x8000; x.off -= s; x.size += s;
        if (uint64_t(x.group) + x.count > ng) throw "damaged";
        areas.push_back(x);
    }
    for (uint32_t i = 0; i < ng; ++i) {
        const uint8_t* p = &g[size_t(i) * ge]; const uint32_t s = b4(p + 4);
        groups.push_back({uint64_t(b4(p)) << 2, rvz ? s & 0x7FFFFFFFu : s, rvz ? b4(p + 8) : 0, rvz ? (s >> 31) != 0 : method != 0});
    }
}
void Rvz::load(size_t ai, uint32_t gi)
{
    if (ai == c_area && gi == c_group) return;
    c_area = ~size_t(0);
    const Area& a = areas[ai]; const Group& g = groups[a.group + gi];
    const uint64_t base = uint64_t(gi) * chunk; const size_t want = size_t(std::min<uint64_t>(chunk, a.size - base));
    if (!g.size) cache.assign(want, 0);
    else {
        if (g.size > (128u << 20) || g.packed > (128u << 20)) throw "damaged";
        std::vector<uint8_t> s(g.size); raw(g.off, s.data(), s.size());
        if (g.zip) s = inflate(s, g.packed ? g.packed : want);
        if (g.packed) {
            std::vector<uint8_t> o(want); size_t w = 0;
            for (size_t p = 0; w < want;) {
                if (p + 4 > s.size()) throw "damaged";
                const uint32_t v = b4(&s[p]), n = v & 0x7FFFFFFFu; p += 4;
                if (n > want - w) throw "damaged";
                if (v >> 31) { if (p + 68 > s.size()) throw "damaged"; Junk j(&s[p]); p += 68; j.skip(size_t((a.off + base + w) % 0x8000)); j.fill(&o[w], n); }
                else { if (n > s.size() - p) throw "damaged"; std::memcpy(&o[w], &s[p], n); p += n; }
                w += n;
            }
            s = std::move(o);
        }
        if (s.size() < want) throw "damaged";
        cache = std::move(s);
    }
    c_area = ai; c_group = gi;
}
void Rvz::read(uint64_t off, void* d, size_t n)
{
    auto* o = static_cast<uint8_t*>(d);
    while (n) {
        size_t k = 0;
        if (off < sizeof head) { k = std::min<size_t>(n, sizeof head - size_t(off)); std::memcpy(o, head + off, k); }
        else for (size_t i = 0; i < areas.size(); ++i) {
            const Area& a = areas[i]; if (off < a.off || off - a.off >= a.size) continue;
            const uint64_t r = off - a.off; const uint32_t g = uint32_t(r / chunk); if (g >= a.count) throw "damaged";
            load(i, g); const size_t in = size_t(r % chunk); k = std::min(n, std::min<size_t>(cache.size(), size_t(std::min<uint64_t>(chunk, a.size - uint64_t(g) * chunk))) - in); std::memcpy(o, &cache[in], k); break;
        }
        if (!k) throw "damaged";
        o += k; off += k; n -= k;
    }
}
}

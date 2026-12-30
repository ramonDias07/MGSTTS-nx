// Content fingerprint of an extracted disc folder, for known_discs.inc (same order and mix as job.cpp). usage: fingerprint <folder>
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
static uint32_t be(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }
static uint64_t mix(uint64_t h, const uint8_t* p, size_t n)
{
    for (; n >= 8; p += 8, n -= 8) { uint64_t w; std::memcpy(&w, p, 8); h = (h ^ w) * 0x100000001b3ull; h ^= h >> 32; }
    for (; n; ++p, --n) h = (h ^ *p) * 0x100000001b3ull;
    return h;
}
static std::vector<uint8_t> buf(4u << 20);
static uint64_t file(uint64_t h, const std::string& p, uint32_t size)
{
    FILE* f = std::fopen(p.c_str(), "rb"); if (!f) { std::printf("missing %s\n", p.c_str()); std::exit(2); }
    uint64_t t = 0; for (size_t n; (n = std::fread(buf.data(), 1, buf.size(), f)) > 0; t += n) h = mix(h, buf.data(), n);
    std::fclose(f); if (size != ~0u && t != size) { std::printf("size %s\n", p.c_str()); std::exit(3); } return h;
}
int main(int, char** v)
{
    const std::string r = v[1]; std::vector<uint8_t> t(1u << 20), b(0x440);
    FILE* f = std::fopen((r + "/sys/fst.bin").c_str(), "rb"); t.resize(std::fread(t.data(), 1, t.size(), f)); std::fclose(f); t.push_back(0);
    f = std::fopen((r + "/sys/boot.bin").c_str(), "rb"); std::fread(b.data(), 1, b.size(), f); std::fclose(f);
    const uint64_t s = 0xcbf29ce484222325ull, dol = file(s, r + "/sys/main.dol", ~0u);
    uint64_t h = s; for (auto n : {"bi2.bin", "apploader.img", "main.dol"}) h = file(h, r + "/sys/" + n, ~0u);
    const uint32_t n = be(&t[8]); struct D { uint32_t end; std::string p; }; std::vector<D> st{{n, r + "/files"}};
    for (uint32_t i = 1; i < n; ++i) { while (st.size() > 1 && i >= st.back().end) st.pop_back(); const uint8_t* e = &t[i * 12];
        const std::string p = st.back().p + "/" + reinterpret_cast<char*>(&t[n * 12 + (be(e) & 0xFFFFFF)]); if (e[0]) st.push_back({be(e + 8), p}); else h = file(h, p, be(e + 8)); }
    std::printf("{\"%.6s\", %u, 0x%016llXull, 0x%016llXull},\n", b.data(), b[6] + 1, (unsigned long long)dol, (unsigned long long)h);
}

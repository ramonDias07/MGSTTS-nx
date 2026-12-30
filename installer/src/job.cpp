// Reads the two GameCube discs, checks them and writes discs/<id>/disc1|disc2/{sys,files} + the shader cache.
#include "job.h"
#include "rvz.h"
#include <windows.h>
#include <algorithm>
#include <cstring>
#include <filesystem>
#include <memory>
namespace fs = std::filesystem;
namespace mgs {
static uint32_t be(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }
static uint64_t mix(uint64_t h, const uint8_t* p, size_t n)   // content fingerprint, 8 bytes at a time
{
    for (; n >= 8; p += 8, n -= 8) { uint64_t w; std::memcpy(&w, p, 8); h = (h ^ w) * 0x100000001b3ull; h ^= h >> 32; }
    for (; n; ++p, --n) h = (h ^ *p) * 0x100000001b3ull;
    return h;
}
struct Known { const char* id; unsigned disc; uint64_t dol, all; };
static const Known kKnown[] = {
#include "known_discs.inc"
};
class Image {   // ISO/GCM (NKit too), CISO, RVZ
public:
    explicit Image(const std::wstring& p) : path(p)
    {
        h = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (h == INVALID_HANDLE_VALUE) throw Failure{L"Could not open this file:\n" + p};
        LARGE_INTEGER s{}; GetFileSizeEx(h, &s); size = uint64_t(s.QuadPart);
        uint8_t m[0x210] = {}; raw(0, m, std::min<uint64_t>(size, sizeof m));
        auto is = [&](const char* t, size_t n) { return !std::memcmp(m, t, n); };
        const std::wstring conv = L"\n\nIn Dolphin: right-click the game > Convert File > Format: ISO, then use the new file here.";
        if (is("\x01\xC0\x0B\xB1", 4)) throw Failure{L"This disc image is in the GCZ format, which is not supported:\n" + p + conv};
        if (is("RVZ\1", 4) || is("WIA\1", 4)) {
            try { rvz = std::make_unique<Rvz>([this](uint64_t o, void* d, size_t n) { raw(o, d, n); }); }
            catch (const char* why) { throw Failure{(!strcmp(why, "method") ? L"This RVZ/WIA file uses a compression that is not supported (only Zstandard, Dolphin's default):\n" : L"This RVZ/WIA file is damaged or is not a GameCube disc:\n") + p + conv}; }
            read(0, m, sizeof m);
        }
        if (is("PK\3\4", 4) || is("7z\xBC\xAF", 4) || is("Rar!", 4)) throw Failure{L"This is a compressed archive. Extract it first and choose the .iso file inside:\n" + p};
        if (is("CISO", 4)) {
            block = uint32_t(m[4]) | uint32_t(m[5]) << 8 | uint32_t(m[6]) << 16 | uint32_t(m[7]) << 24;
            std::vector<uint8_t> t(0x8000 - 8); raw(8, t.data(), t.size()); uint32_t n = 0;
            for (uint8_t b : t) map.push_back(b ? int64_t(n++) : -1);
            if (!block) throw Failure{L"This CISO file is damaged:\n" + p};
            read(0, m, sizeof m);
        }
        if (be(m + 0x1C) != 0xC2339F3Du) throw Failure{L"This is not a GameCube disc image:\n" + p};
        id.assign(reinterpret_cast<char*>(m), 6); number = m[6];
    }
    ~Image() { CloseHandle(h); }
    void read(uint64_t off, void* d, size_t n)
    {
        if (rvz) { try { rvz->read(off, d, n); } catch (const char*) { throw Failure{L"This RVZ/WIA file is damaged:\n" + path}; } return; }
        if (!block) { raw(off, d, n); return; }
        auto* o = static_cast<uint8_t*>(d);
        while (n) {
            const size_t b = size_t(off / block), in = size_t(off % block), k = std::min<size_t>(n, block - in);
            if (b < map.size() && map[b] >= 0) raw(0x8000 + uint64_t(map[b]) * block + in, o, k); else std::memset(o, 0, k);
            o += k; off += k; n -= k;
        }
    }
    std::wstring path; std::string id; unsigned number = 0;
private:
    void raw(uint64_t off, void* d, size_t n)
    {
        OVERLAPPED o{}; o.Offset = DWORD(off); o.OffsetHigh = DWORD(off >> 32); DWORD got = 0;
        if (off + n > size || !ReadFile(h, d, DWORD(n), &got, &o) || got != n)
            throw Failure{L"Could not read the disc image (is the file complete?):\n" + path};
    }
    HANDLE h; uint64_t size = 0; uint32_t block = 0; std::vector<int64_t> map; std::unique_ptr<Rvz> rvz;
};
struct Entry { fs::path rel; uint64_t off; uint32_t size; };
struct Layout { std::vector<Entry> sys, files; uint64_t bytes = 0; };
static Layout layout_of(Image& im)
{
    uint8_t h[0x440]; im.read(0, h, sizeof h);
    Layout l; const uint32_t dol = be(h + 0x420), fst = be(h + 0x424), fs_size = be(h + 0x428);
    uint8_t a[0x20]; im.read(0x2440, a, sizeof a); uint8_t d[0x100]; im.read(dol, d, sizeof d);
    uint32_t dsize = 0; for (int i = 0; i < 18; ++i) dsize = std::max(dsize, be(d + i * 4) + be(d + 0x90 + i * 4));
    const uint32_t asize = 0x20 + be(a + 0x14) + be(a + 0x18);
    const Failure bad{L"The file table of this disc image is damaged:\n" + im.path};
    if (fs_size < 12 || fs_size > (16u << 20) || dsize > (32u << 20) || asize > (8u << 20)) throw bad;
    l.sys = {{L"sys/boot.bin", 0, 0x440}, {L"sys/bi2.bin", 0x440, 0x2000}, {L"sys/apploader.img", 0x2440, asize}, {L"sys/main.dol", dol, dsize}, {L"sys/fst.bin", fst, fs_size}};
    std::vector<uint8_t> t(fs_size + 1); im.read(fst, t.data(), fs_size);
    const uint32_t n = be(&t[8]); if (!n || uint64_t(n) * 12 > fs_size) throw bad;
    struct Dir { uint32_t end; fs::path p; }; std::vector<Dir> st{{n, L"files"}};
    for (uint32_t i = 1; i < n; ++i) {
        while (st.size() > 1 && i >= st.back().end) st.pop_back();
        const uint8_t* e = &t[i * 12]; const uint32_t no = n * 12 + (be(e) & 0xFFFFFF); if (no >= fs_size) throw bad;
        const std::string name(reinterpret_cast<char*>(&t[no]));
        if (name.empty() || name == "." || name == ".." || name.find_first_of("/\\:") != std::string::npos) throw bad;   // never leave the folder
        const fs::path p = st.back().p / fs::path(std::wstring(name.begin(), name.end()));
        if (e[0]) st.push_back({be(e + 8), p}); else l.files.push_back({p, be(e + 4), be(e + 8)});
    }
    for (auto* v : {&l.sys, &l.files}) for (auto& e : *v) l.bytes += e.size;
    return l;
}
static uint64_t copy(Image& im, const Entry& e, const fs::path& root, Progress& p, uint64_t hash)
{
    static std::vector<uint8_t> buf(4u << 20);
    const fs::path dst = root / e.rel; std::error_code ec; fs::create_directories(dst.parent_path(), ec);
    HANDLE f = CreateFileW(dst.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) throw Failure{L"Could not create this file:\n" + dst.wstring()};
    struct Close { HANDLE f; ~Close() { CloseHandle(f); } } c{f};
    for (uint32_t o = 0; o < e.size;) {
        if (p.cancel) throw Failure{L"Cancelled."};
        const uint32_t n = std::min<uint32_t>(e.size - o, uint32_t(buf.size())); im.read(e.off + o, buf.data(), n);
        DWORD w = 0; if (!WriteFile(f, buf.data(), n, &w, nullptr) || w != n) throw Failure{L"Could not write to the output folder. Is the drive full?\n" + dst.wstring()};
        hash = mix(hash, buf.data(), n); o += n; p.done += n;
    }
    return hash;
}
Result run_job(Job job, Progress& p, const std::function<void(const std::wstring&)>& say)
{
    p.step = 1; p.done = 0; p.total = 1; say(L"Checking the discs...");
    auto a = std::make_unique<Image>(job.disc[0]), b = std::make_unique<Image>(job.disc[1]);
    for (auto* i : {a.get(), b.get()}) {
        if (i->id == "GGSJA4") throw Failure{L"This is the Japanese version. The port supports the European (PAL) and the US versions."};
        if (i->id != "GGSPA4" && i->id != "GGSEA4") throw Failure{L"This is not Metal Gear Solid: The Twin Snakes (disc ID " + std::wstring(i->id.begin(), i->id.end()) + L"):\n" + i->path};
    }
    if (a->id != b->id) throw Failure{L"One disc is European (PAL) and the other is US. Both must be from the same version."};
    if (a->number == b->number) throw Failure{a->number ? L"Both files are disc 2. Please choose disc 1 too." : L"Both files are disc 1. Please choose disc 2 too."};
    if (a->number) std::swap(a, b);   // chosen the other way round
    Result r; r.usa = a->id == "GGSEA4";
    const fs::path root = fs::path(job.out) / L"switch" / (r.usa ? L"MGSTTS-USA" : L"MGSTTS"); r.folder = root.wstring();
    Layout l[2] = {layout_of(*a), layout_of(*b)};
    const Known* known[2] = {};
    Image* im[2] = {a.get(), b.get()};
    for (int i = 0; i < 2; ++i) {
        std::vector<uint8_t> d(l[i].sys[3].size); im[i]->read(l[i].sys[3].off, d.data(), d.size()); const uint64_t h = mix(0xcbf29ce484222325ull, d.data(), d.size());
        for (auto& k : kKnown) if (im[i]->id == k.id && k.disc == unsigned(i + 1)) known[i] = &k;
        if (!known[i] || known[i]->dol != h) throw Failure{L"This disc has a different game program (another revision or a modified image). The port only works with the original discs:\n" + im[i]->path};
    }
    std::error_code ec; fs::create_directories(root, ec);
    if (!fs::is_directory(root)) throw Failure{L"Could not create the output folder:\n" + root.wstring()};
    const auto sp = fs::space(root, ec); const uint64_t need = l[0].bytes + l[1].bytes + (64u << 20);
    if (!ec && sp.available < need) throw Failure{L"Not enough free space in the output folder. About " + std::to_wstring(need / 1000000) + L" MB are needed."};
    p.done = 1;
    for (int i = 0; i < 2; ++i) {
        p.done = 0; p.total = l[i].bytes; p.step = 2 + i; say(i ? L"Copying the files of disc 2..." : L"Copying the files of disc 1...");
        const fs::path dst = root / L"discs" / fs::path(std::wstring(a->id.begin(), a->id.end())) / (i ? L"disc2" : L"disc1");
        uint64_t h = 0xcbf29ce484222325ull;
        for (auto* v : {&l[i].sys, &l[i].files}) for (auto& e : *v) {
            const bool table = v == &l[i].sys && (&e == &l[i].sys[0] || &e == &l[i].sys[4]);   // boot.bin and fst.bin change with the image format
            const uint64_t n = copy(*im[i], e, dst, p, h); if (!table) h = n;
        }
        if (h != known[i]->all) { wchar_t t[160]; swprintf(t, 160, L"Disc %d is not identical to the known good copy, so its image may be damaged (code %016llX). ", i + 1, static_cast<unsigned long long>(h)); r.warning += t; }
    }
    p.done = 0; p.total = 1; p.step = 4; say(L"Preparing the shaders...");
    const fs::path cache = root / L"cache" / L"tev"; fs::create_directories(cache, ec);
    const auto keys = embedded_keys();
    r.shaders = write_shader_cache(keys, (cache / L"dksh-f447-mgs6.lmp").wstring(), p);
    if (!fs::exists(cache / L"keys-mgs7.bin")) {   // the list the game loads at start; keep a longer one from the console
        FILE* f = _wfopen((cache / L"keys-mgs7.bin").c_str(), L"wb");
        const bool ok = f && std::fwrite(keys.data(), 1, keys.size(), f) == keys.size();
        if (f) std::fclose(f);
        if (!ok) throw Failure{L"Could not write the shader list."};
    }
    return r;
}
}

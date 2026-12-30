// MGSTTS-nx save converter: Metal Gear Solid: The Twin Snakes memory card images,
// European (GGSPA4) <-> US (GGSEA4). The input file is never changed.
//
// Save layout (3 blocks of 0x2000, from the game's own save code):
//   +0x0000 comment / icon
//   +0x2000 0x20-byte header, play time (frames) as u32 at +0x2008
//   +0x2020 buffer: A (game state, European 7016 / US 7012 bytes, encoded), 0xAA, 3 zero bytes, u32 version,
//           0x55, u32 seed, u32 crc(A)^crc(B) of the plain data, B (7168 bytes, encoded)
// Differences between the versions: the European game state has 4 extra bytes at A+0xE0, the play time counts
// 50 frames a second instead of 60, and the version word is different.
//
// Build: x86_64-w64-mingw32-clang++ -O2 -static -municode -mwindows saveconv.cpp -o MGSTTS-SaveConverter.exe
//        -lcomdlg32 -lshell32
#include <windows.h>
#include <commdlg.h>
#include <shellapi.h>
#include <shlobj.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <string>
#include <vector>

typedef std::vector<uint8_t> Bytes;

static const uint32_t BS = 0x2000u, BUF_OFF = 0x2020u, BLEN = 7168u, HDR_PT = 0x2008u, EXTRA_OFF = 0xE0u;
struct Layout { uint32_t alen, version, pt; const char* code; };
static const Layout kPal = {7016u, 0x402291D9u, 0x164u, "GGSPA4"};
static const Layout kUs = {7012u, 0x401C5CC3u, 0x160u, "GGSEA4"};
// The 4 European-only bytes, as every European save we have seen carries them.
static const uint8_t kPalExtra[4] = {0x00, 0x01, 0x00, 0x00};

static uint32_t be32(const uint8_t* p) { return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3]; }
static uint32_t be16(const uint8_t* p) { return (uint32_t(p[0]) << 8) | p[1]; }
static void put32(uint8_t* p, uint32_t v) { p[0] = uint8_t(v >> 24); p[1] = uint8_t(v >> 16); p[2] = uint8_t(v >> 8); p[3] = uint8_t(v); }
static void put16(uint8_t* p, uint32_t v) { p[0] = uint8_t(v >> 8); p[1] = uint8_t(v); }

static uint32_t lfsr(uint32_t s)
{
    const uint32_t fb = (s >> 31) ^ (s >> 25) ^ (s >> 22) ^ (s >> 21) ^ (s >> 15) ^ (s >> 11) ^ (s >> 10) ^ (s >> 9) ^
                        (s >> 7) ^ (s >> 6) ^ (s >> 4) ^ (s >> 3) ^ (s >> 1) ^ s;
    return (s << 1) | (fb & 1u);
}
static void encode(const uint8_t* in, uint8_t* out, uint32_t n, uint32_t& seed)
{
    uint32_t prev = 0;
    for (uint32_t i = 0; i < n; ++i) { seed = lfsr(seed); prev = (in[i] + seed + prev) & 0xFFu; out[i] = uint8_t(prev); }
}
static void decode(const uint8_t* in, uint8_t* out, uint32_t n, uint32_t& seed)
{
    uint32_t prev = 0;
    for (uint32_t i = 0; i < n; ++i) { seed = lfsr(seed); out[i] = uint8_t(in[i] - (seed + prev)); prev = in[i]; }
}
static uint32_t crc(const uint8_t* p, uint32_t n)   // the game feeds sign-extended bytes
{
    uint32_t c = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < n; ++i) {
        c ^= uint32_t(int32_t(int8_t(p[i])));
        for (int k = 0; k < 8; ++k) c = (c & 1u) ? (c >> 1) ^ 0xEDB88320u : c >> 1;
    }
    return ~c;
}

// buf = save file from +0x2020. true = markers, version and checksum are right.
static bool unpack(const uint8_t* buf, const Layout& L, Bytes& A, Bytes& B, uint32_t& seed)
{
    const uint8_t* m = buf + L.alen;
    seed = be32(m + 9);
    A.resize(L.alen); B.resize(BLEN);
    uint32_t s = seed;
    decode(buf, A.data(), L.alen, s);
    decode(m + 17, B.data(), BLEN, s);
    return m[0] == 0xAA && m[1] == 0 && m[2] == 0 && m[3] == 0 && be32(m + 4) == L.version && m[8] == 0x55 &&
           (crc(A.data(), L.alen) ^ crc(B.data(), BLEN)) == be32(m + 13);
}
static Bytes pack(const Bytes& A, const Bytes& B, const Layout& L, uint32_t seed)
{
    Bytes o(L.alen + 17u + BLEN);
    uint32_t s = seed;
    encode(A.data(), o.data(), L.alen, s);
    uint8_t* m = o.data() + L.alen;
    m[0] = 0xAA; m[1] = m[2] = m[3] = 0; put32(m + 4, L.version); m[8] = 0x55; put32(m + 9, seed);
    put32(m + 13, crc(A.data(), L.alen) ^ crc(B.data(), BLEN));
    encode(B.data(), m + 17, BLEN, s);
    return o;
}

static void csum(const uint8_t* b, uint32_t& c1, uint32_t& c2)
{
    c1 = c2 = 0;
    for (uint32_t i = 0; i < 0x1FFCu; i += 2u) {
        const uint32_t w = be16(b + i);
        c1 = (c1 + w) & 0xFFFFu; c2 = (c2 + (w ^ 0xFFFFu)) & 0xFFFFu;
    }
    if (c1 == 0xFFFFu) c1 = 0;
    if (c2 == 0xFFFFu) c2 = 0;
}
static bool dir_ok(const uint8_t* b)
{
    uint32_t c1, c2; csum(b, c1, c2);
    return be16(b + 0x1FFC) == c1 && be16(b + 0x1FFE) == c2;
}

struct Entry { std::vector<uint32_t> blocks; bool pal; std::string name; };

// The Twin Snakes saves of the card (both versions). false = not a memory card image.
static bool list_saves(const Bytes& d, std::vector<Entry>& out)
{
    const uint32_t nblk = uint32_t(d.size() / BS);
    if (d.size() < 6u * BS || d.size() % BS) return false;
    if (!dir_ok(&d[1u * BS]) || !dir_ok(&d[2u * BS])) return false;
    const uint32_t db = be16(&d[1u * BS + 0x1FFA]) >= be16(&d[2u * BS + 0x1FFA]) ? 1u : 2u;
    const uint32_t bat = be16(&d[3u * BS + 4]) >= be16(&d[4u * BS + 4]) ? 3u : 4u;
    for (uint32_t i = 0; i < 127u; ++i) {
        const uint8_t* e = &d[db * BS + i * 64u];
        const bool pal = !std::memcmp(e, kPal.code, 6), us = !std::memcmp(e, kUs.code, 6);
        if (!pal && !us) continue;
        Entry en; en.pal = pal;
        for (uint32_t k = 8; k < 40u && e[k]; ++k) en.name.push_back(char(e[k]));
        uint32_t cur = be16(e + 0x36);
        const uint32_t n = be16(e + 0x38);
        if (n < 3u || n > nblk) return false;
        for (uint32_t k = 0; k < n; ++k) {
            if (cur < 5u || cur >= nblk) return false;
            en.blocks.push_back(cur);
            cur = be16(&d[bat * BS + 0x0A + (cur - 5u) * 2u]);
        }
        out.push_back(en);
    }
    return true;
}
static Bytes read_save(const Bytes& d, const Entry& e)
{
    Bytes f;
    for (uint32_t b : e.blocks) f.insert(f.end(), d.begin() + size_t(b) * BS, d.begin() + size_t(b + 1u) * BS);
    return f;
}

// Converts every save of the card in place (d is a copy of the input). Returns "" or the error text.
static std::wstring convert(Bytes& d, bool& to_us, unsigned& count)
{
    std::vector<Entry> saves;
    if (!list_saves(d, saves)) return L"This file is not a memory card image of the port (or it is damaged).";
    unsigned npal = 0, nus = 0;
    for (const Entry& e : saves) (e.pal ? npal : nus)++;
    if (!npal && !nus) return L"There are no Twin Snakes saves in this file.";
    if (npal && nus) return L"This file has saves of both versions. Nothing was converted.";
    to_us = npal != 0;
    const Layout& S = to_us ? kPal : kUs;
    const Layout& T = to_us ? kUs : kPal;
    for (const Entry& e : saves) {
        Bytes f = read_save(d, e), A, B;
        uint32_t seed;
        const std::wstring nm(e.name.begin(), e.name.end());
        if (!unpack(&f[BUF_OFF], S, A, B, seed)) return L"The save \"" + nm + L"\" is damaged. Nothing was converted.";
        const uint32_t pt = be32(&A[S.pt]);
        if (pt != be32(&f[HDR_PT])) return L"The save \"" + nm + L"\" has an unexpected play time. Nothing was converted.";
        // 50 <-> 60 frames a second; rounded so that converting back gives the same number
        const uint32_t npt = to_us ? uint32_t(uint64_t(pt) * 60u / 50u) : uint32_t((uint64_t(pt) * 50u + 59u) / 60u);
        Bytes N;
        if (to_us) { N.assign(A.begin(), A.begin() + EXTRA_OFF); N.insert(N.end(), A.begin() + EXTRA_OFF + 4u, A.end()); }
        else {
            N.assign(A.begin(), A.begin() + EXTRA_OFF); N.insert(N.end(), kPalExtra, kPalExtra + 4);
            N.insert(N.end(), A.begin() + EXTRA_OFF, A.end());
        }
        put32(&N[T.pt], npt);
        const Bytes buf = pack(N, B, T, seed);
        std::memset(&f[BUF_OFF], 0, kPal.alen + 17u + BLEN);   // the longer layout
        std::memcpy(&f[BUF_OFF], buf.data(), buf.size());
        put32(&f[HDR_PT], npt);
        for (size_t k = 0; k < e.blocks.size(); ++k) std::memcpy(&d[size_t(e.blocks[k]) * BS], &f[k * BS], BS);
    }
    for (uint32_t blk = 1; blk <= 2u; ++blk) {   // both copies of the directory
        uint8_t* b = &d[blk * BS];
        for (uint32_t k = 0; k < 127u; ++k)
            if (!std::memcmp(b + k * 64u, S.code, 6)) std::memcpy(b + k * 64u, T.code, 4);
        uint32_t c1, c2; csum(b, c1, c2);
        put16(b + 0x1FFC, c1); put16(b + 0x1FFE, c2);
    }
    // self-check: read the result back as the other version
    std::vector<Entry> again;
    if (!list_saves(d, again) || again.size() != saves.size()) return L"Internal check failed. Nothing was written.";
    for (const Entry& e : again) {
        Bytes f = read_save(d, e), A, B;
        uint32_t seed;
        if (e.pal == to_us || !unpack(&f[BUF_OFF], T, A, B, seed) || be32(&A[T.pt]) != be32(&f[HDR_PT]))
            return L"Internal check failed. Nothing was written.";
    }
    count = unsigned(saves.size());
    return L"";
}

static bool read_file(const std::wstring& p, Bytes& d)
{
    FILE* f = _wfopen(p.c_str(), L"rb");
    if (!f) return false;
    _fseeki64(f, 0, SEEK_END);
    const long long n = _ftelli64(f);
    _fseeki64(f, 0, SEEK_SET);
    bool ok = n > 0 && n <= (64ll << 20);
    if (ok) { d.resize(size_t(n)); ok = fread(d.data(), 1, d.size(), f) == d.size(); }
    fclose(f);
    return ok;
}
// Written under another name first, read back, then renamed.
static bool write_file(const std::wstring& p, const Bytes& d)
{
    const std::wstring tmp = p + L".tmp";
    FILE* f = _wfopen(tmp.c_str(), L"wb");
    if (!f) return false;
    bool ok = fwrite(d.data(), 1, d.size(), f) == d.size();
    ok = fclose(f) == 0 && ok;
    Bytes back;
    ok = ok && read_file(tmp, back) && back == d;
    ok = ok && MoveFileExW(tmp.c_str(), p.c_str(), MOVEFILE_REPLACE_EXISTING);
    if (!ok) DeleteFileW(tmp.c_str());
    return ok;
}
static bool exists(const std::wstring& p) { return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES; }
static std::wstring full_path(const std::wstring& p)
{
    wchar_t b[4096];
    const DWORD n = GetFullPathNameW(p.c_str(), 4096, b, nullptr);
    return n && n < 4096 ? std::wstring(b, n) : p;
}
static std::wstring dir_of(const std::wstring& p)
{
    const size_t i = p.find_last_of(L"\\/");
    return i == std::wstring::npos ? L"." : p.substr(0, i);
}
static bool ends_with_i(const std::wstring& s, const wchar_t* tail)
{
    const size_t n = wcslen(tail);
    return s.size() >= n && _wcsicmp(s.c_str() + s.size() - n, tail) == 0;
}

static const wchar_t* kTitle = L"MGSTTS-nx save converter";
static const wchar_t* kPalTail = L"\\switch\\MGSTTS\\saves\\slot_a.raw";
static const wchar_t* kUsTail = L"\\switch\\MGSTTS-USA\\saves\\slot_a_usa.raw";

static bool g_quiet;
static int fail(const std::wstring& m)
{
    if (g_quiet) fwprintf(stderr, L"ERROR: %ls\n", m.c_str());
    else MessageBoxW(nullptr, m.c_str(), kTitle, MB_OK | MB_ICONERROR);
    return 1;
}

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int)
{
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::wstring in, out;
    int direct = -1;   // -1 ask, 0 separate folder, 1 the other version's folder
    for (int i = 1; argv && i < argc; ++i) {
        const std::wstring a = argv[i];
        if (a == L"--quiet") g_quiet = true;
        else if (a == L"--direct") direct = 1;
        else if (a == L"--separate") direct = 0;
        else if (a == L"--out" && i + 1 < argc) out = argv[++i];
        else in = a;
    }
    if (in.empty()) {
        if (g_quiet) return fail(L"no input file");
        if (MessageBoxW(nullptr,
                        L"This tool converts your Twin Snakes saves between the European and the US version of MGSTTS-nx.\n\n"
                        L"In the next window, select the save file of the version you have been playing:\n\n"
                        L"European:  switch\\MGSTTS\\saves\\slot_a.raw\n"
                        L"US:  switch\\MGSTTS-USA\\saves\\slot_a_usa.raw\n\n"
                        L"The file you select is not changed.",
                        kTitle, MB_OKCANCEL | MB_ICONINFORMATION) != IDOK)
            return 0;
        wchar_t file[4096] = L"";
        OPENFILENAMEW o = {};
        o.lStructSize = sizeof o;
        o.lpstrFilter = L"Save file (*.raw)\0*.raw\0All files\0*.*\0";
        o.lpstrFile = file; o.nMaxFile = 4096;
        o.lpstrTitle = L"Select slot_a.raw (European) or slot_a_usa.raw (US)";
        o.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY;
        if (!GetOpenFileNameW(&o)) return 0;
        in = file;
    }
    in = full_path(in);
    Bytes d;
    if (!read_file(in, d)) return fail(L"Could not read the file:\n" + in);
    bool to_us = false;
    unsigned count = 0;
    const std::wstring err = convert(d, to_us, count);
    if (!err.empty()) return fail(err);

    const wchar_t* from = to_us ? L"European" : L"US";
    const wchar_t* to = to_us ? L"US" : L"European";
    const wchar_t* src_tail = to_us ? kPalTail : kUsTail;
    const wchar_t* dst_tail = to_us ? kUsTail : kPalTail;
    std::wstring backup;
    bool separate = false;
    if (out.empty()) {
        // the file sits in the port's own folder (SD card or a copy of it): offer the other version's folder
        if (ends_with_i(in, src_tail)) {
            const std::wstring target = in.substr(0, in.size() - wcslen(src_tail)) + dst_tail;
            if (direct < 0 && !g_quiet) {
                const std::wstring q = std::wstring(L"Found ") + std::to_wstring(count) + L" save(s) of the " + from +
                    L" version.\n\nPut the converted file directly in the " + to + L" version's folder?\n\n" + target +
                    L"\n\nYes: write it there. If there is already a save file there, it is kept as a backup copy.\n"
                    L"No: write it to a separate \"converted\" folder instead.";
                const int r = MessageBoxW(nullptr, q.c_str(), kTitle, MB_YESNOCANCEL | MB_ICONQUESTION);
                if (r == IDCANCEL) return 0;
                direct = r == IDYES ? 1 : 0;
            }
            if (direct == 1) out = target;
        }
        if (out.empty()) {
            wchar_t exe[4096] = L"";
            GetModuleFileNameW(nullptr, exe, 4096);
            out = dir_of(exe) + L"\\converted" + dst_tail;
            separate = true;
        }
    }
    out = full_path(out);
    if (_wcsicmp(out.c_str(), in.c_str()) == 0) return fail(L"The result would replace the file you selected. Nothing was written.");
    SHCreateDirectoryExW(nullptr, dir_of(out).c_str(), nullptr);
    if (!separate && exists(out)) {   // keep what is there
        SYSTEMTIME t; GetLocalTime(&t);
        wchar_t stamp[64];
        swprintf(stamp, 64, L".backup-%04u%02u%02u-%02u%02u%02u", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
        backup = out + stamp;
        if (!MoveFileW(out.c_str(), backup.c_str())) return fail(L"Could not make a backup of the existing file:\n" + out);
    }
    if (!write_file(out, d)) {
        if (!backup.empty()) MoveFileW(backup.c_str(), out.c_str());
        return fail(L"Could not write the file:\n" + out);
    }
    if (g_quiet) return 0;
    std::wstring m = std::wstring(L"Done! ") + std::to_wstring(count) + L" save(s) converted from the " + from + L" version to the " +
                     to + L" version.\n\nSaved to:\n" + out + L"\n\n";
    if (separate)
        m += std::wstring(L"Copy the \"switch\" folder that is inside \"converted\" to the root of your SD card.\n"
                          L"It replaces the save file of the ") + to +
             L" version on the card: back that file up first if it has saves you want to keep.";
    else if (!backup.empty()) m += L"The save file that was there before was kept as:\n" + backup;
    else m += L"If this is not your SD card, copy the \"switch\" folder to it.";
    MessageBoxW(nullptr, m.c_str(), kTitle, MB_OK | MB_ICONINFORMATION);
    if (separate) ShellExecuteW(nullptr, L"open", (dir_of(dir_of(dir_of(dir_of(out))))).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    return 0;
}

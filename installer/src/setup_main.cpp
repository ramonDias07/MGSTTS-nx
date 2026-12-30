// The window: choose the two discs, press Install, watch the bar. Test mode: --auto <disc1> <disc2> <out> [log]
#include "job.h"
#include <windows.h>
#include <commctrl.h>
#include <commdlg.h>
#include <shellapi.h>
#include <shlobj.h>
#include <mutex>
#include <thread>
using namespace mgs;
static HWND g_wnd, g_edit[3], g_btn[3], g_go, g_step, g_bar, g_info, g_done, g_open;
static HFONT g_font, g_big; static Progress g_p; static std::thread g_thread; static Result g_res;
static std::mutex g_mx; static std::wstring g_say, g_err; static bool g_busy = false, g_ok = false; static ULONGLONG g_t0; static int g_dpi = 96;
enum { WM_FINISHED = WM_APP + 1 };
static int S(int v) { return MulDiv(v, g_dpi, 96); }
std::vector<uint8_t> mgs::embedded_keys()
{
    HRSRC r = FindResourceW(nullptr, MAKEINTRESOURCEW(100), MAKEINTRESOURCEW(10)); if (!r) return {};
    const auto* p = static_cast<const uint8_t*>(LockResource(LoadResource(nullptr, r))); return {p, p + SizeofResource(nullptr, r)};
}
static std::wstring exe_dir() { wchar_t b[32768]; GetModuleFileNameW(nullptr, b, 32768); std::wstring s(b); return s.substr(0, s.find_last_of(L'\\')); }
static std::wstring text(HWND h) { std::wstring s(size_t(GetWindowTextLengthW(h)) + 1, 0); s.resize(size_t(GetWindowTextW(h, s.data(), int(s.size())))); return s; }
static void worker(Job j)
{
    std::wstring err;
    try { g_res = run_job(j, g_p, [](const std::wstring& t) { std::lock_guard l(g_mx); g_say = t; }); }
    catch (const Failure& f) { err = f.text; }
    catch (const std::exception& e) { std::string t = e.what(); err = L"Unexpected error: " + std::wstring(t.begin(), t.end()); }
    { std::lock_guard l(g_mx); g_err = err; }
    if (g_wnd) PostMessageW(g_wnd, WM_FINISHED, 0, 0);
}
// overall place of the bar: the copies are most of the time, the shaders the rest
static double overall() { static const double from[] = {0, 0, .01, .42, .85, 1}; const int s = g_p.step; if (s < 1) return 0;
    const double f = double(g_p.done) / double(std::max<uint64_t>(g_p.total, 1)); return from[s] + (from[s + 1] - from[s]) * std::min(f, 1.0); }
static void refresh()
{
    static const wchar_t spin[] = L"|/-\\"; static int n = 0; ++n;
    const int pct = int(overall() * 100); SendMessageW(g_bar, PBM_SETPOS, WPARAM(overall() * 1000), 0);
    std::wstring say; { std::lock_guard l(g_mx); say = g_say; }
    const auto sec = (GetTickCount64() - g_t0) / 1000; wchar_t t[400];
    swprintf(t, 400, L"Step %d of 4:  %ls", int(g_p.step), say.c_str()); SetWindowTextW(g_step, t);
    swprintf(t, 400, L"%d%%   %lc   running for %llu:%02llu.  Please keep this window open until it says DONE.", pct, spin[n & 3], static_cast<unsigned long long>(sec / 60), static_cast<unsigned long long>(sec % 60)); SetWindowTextW(g_info, t);
    swprintf(t, 400, L"%d%% - MGS The Twin Snakes setup", pct); SetWindowTextW(g_wnd, t);
}
static void busy(bool b) { g_busy = b; for (auto h : g_edit) EnableWindow(h, !b); for (auto h : g_btn) EnableWindow(h, !b); SetWindowTextW(g_go, b ? L"Cancel" : L"Install"); }
static void start()
{
    Job j; j.disc[0] = text(g_edit[0]); j.disc[1] = text(g_edit[1]); j.out = text(g_edit[2]);
    if (j.disc[0].empty() || j.disc[1].empty() || j.out.empty()) { MessageBoxW(g_wnd, L"Please choose disc 1, disc 2 and the output folder first.", L"MGS The Twin Snakes setup", MB_ICONINFORMATION); return; }
    if (g_thread.joinable()) g_thread.join();
    g_p.cancel = false; g_p.step = 1; g_p.done = 0; g_p.total = 1; g_ok = false; g_t0 = GetTickCount64();
    ShowWindow(g_done, SW_HIDE); ShowWindow(g_open, SW_HIDE); SendMessageW(g_bar, PBM_SETSTATE, PBST_NORMAL, 0);
    busy(true); refresh(); SetTimer(g_wnd, 1, 250, nullptr); g_thread = std::thread(worker, j);
}
static void finished()
{
    KillTimer(g_wnd, 1); g_thread.join(); busy(false); FlashWindow(g_wnd, TRUE);
    if (g_err.empty()) {
        g_ok = true; SendMessageW(g_bar, PBM_SETPOS, 1000, 0); SetWindowTextW(g_wnd, L"DONE - MGS The Twin Snakes setup");
        SetWindowTextW(g_step, (std::wstring(L"Version installed: ") + (g_res.usa ? L"US" : L"European (PAL)") + L".  " + std::to_wstring(g_res.shaders) + L" shaders ready.").c_str());
        SetWindowTextW(g_info, L"Copy the \"switch\" folder from the output folder to the root of your SD card.");
        SetWindowTextW(g_done, L"DONE!  You can close this window."); ShowWindow(g_done, SW_SHOW); ShowWindow(g_open, SW_SHOW);
        MessageBeep(MB_ICONINFORMATION);
        if (!g_res.warning.empty()) MessageBoxW(g_wnd, (g_res.warning + L"\n\nThe files were installed anyway. If the game stops or shows errors, dump the disc again.").c_str(), L"Warning", MB_ICONWARNING);
    } else {
        SendMessageW(g_bar, PBM_SETSTATE, PBST_ERROR, 0); SetWindowTextW(g_wnd, L"Stopped - MGS The Twin Snakes setup");
        SetWindowTextW(g_step, L"Not finished."); SetWindowTextW(g_info, L"Fix the problem and press Install again.");
        MessageBoxW(g_wnd, g_err.c_str(), L"The setup did not finish", MB_ICONERROR);
    }
}
static void browse(int i)
{
    if (i < 2) {
        wchar_t f[32768] = L""; OPENFILENAMEW o{}; o.lStructSize = sizeof o; o.hwndOwner = g_wnd; o.lpstrFile = f; o.nMaxFile = 32768;
        o.lpstrFilter = L"GameCube disc images (*.iso;*.rvz;*.gcm;*.ciso)\0*.iso;*.rvz;*.wia;*.gcm;*.ciso\0All files\0*.*\0"; o.lpstrTitle = i ? L"Choose disc 2" : L"Choose disc 1";
        o.Flags = OFN_FILEMUSTEXIST | OFN_HIDEREADONLY | OFN_NOCHANGEDIR; if (GetOpenFileNameW(&o)) SetWindowTextW(g_edit[i], f);
        return;
    }
    BROWSEINFOW b{}; b.hwndOwner = g_wnd; b.lpszTitle = L"Where should the \"switch\" folder be created?"; b.ulFlags = BIF_USENEWUI | BIF_RETURNONLYFSDIRS;
    if (auto* id = SHBrowseForFolderW(&b)) { wchar_t p[MAX_PATH]; if (SHGetPathFromIDListW(id, p)) SetWindowTextW(g_edit[2], p); CoTaskMemFree(id); }
}
static HWND make(const wchar_t* cls, const wchar_t* t, DWORD st, int x, int y, int w, int h, int id, HFONT f)
{
    HWND c = CreateWindowExW(!wcscmp(cls, L"EDIT") ? WS_EX_CLIENTEDGE : 0, cls, t, WS_CHILD | st, S(x), S(y), S(w), S(h), g_wnd, HMENU(INT_PTR(id)), GetModuleHandleW(nullptr), nullptr);
    SendMessageW(c, WM_SETFONT, WPARAM(f), TRUE); return c;
}
static LRESULT CALLBACK proc(HWND w, UINT m, WPARAM a, LPARAM b)
{
    switch (m) {
    case WM_COMMAND:
        if (LOWORD(a) >= 20 && LOWORD(a) < 23) browse(LOWORD(a) - 20);
        else if (LOWORD(a) == 30) { if (!g_busy) start(); else if (MessageBoxW(w, L"The setup is still working. Stop it?", L"Cancel", MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) == IDYES) g_p.cancel = true; }
        else if (LOWORD(a) == 31) ShellExecuteW(w, L"open", text(g_edit[2]).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        return 0;
    case WM_TIMER: refresh(); return 0;
    case WM_FINISHED: finished(); return 0;
    case WM_CTLCOLORSTATIC: SetBkMode(HDC(a), TRANSPARENT); if (HWND(b) == g_done) SetTextColor(HDC(a), RGB(0, 120, 40)); return LRESULT(GetSysColorBrush(COLOR_WINDOW));
    case WM_CLOSE:
        if (g_busy && MessageBoxW(w, L"It is NOT finished yet. If you close now, the game will not work.\n\nClose anyway?", L"Still working", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES) return 0;
        g_p.cancel = true; if (g_thread.joinable()) g_thread.join(); DestroyWindow(w); return 0;
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(w, m, a, b);
}
int WINAPI wWinMain(HINSTANCE in, HINSTANCE, PWSTR, int show)
{
    int n = 0; wchar_t** v = CommandLineToArgvW(GetCommandLineW(), &n);
    if (n >= 5 && !wcscmp(v[1], L"--auto")) {   // same work without the window, for tests
        worker({{v[2], v[3]}, v[4]});
        if (n > 5) if (FILE* f = _wfopen(v[5], L"wb")) {
            const std::wstring t = g_err.empty() ? L"OK " + g_res.folder + L" shaders=" + std::to_wstring(g_res.shaders) + L" warning=" + g_res.warning : L"ERROR " + g_err;
            std::string u(t.size() * 3 + 1, 0); u.resize(size_t(WideCharToMultiByte(CP_UTF8, 0, t.c_str(), int(t.size()), u.data(), int(u.size()), nullptr, nullptr))); std::fwrite(u.data(), 1, u.size(), f); std::fputc('\n', f); std::fclose(f);
        }
        return g_err.empty() ? 0 : 1;
    }
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED); INITCOMMONCONTROLSEX ic{sizeof ic, ICC_PROGRESS_CLASS | ICC_STANDARD_CLASSES}; InitCommonControlsEx(&ic);
    HDC dc = GetDC(nullptr); g_dpi = GetDeviceCaps(dc, LOGPIXELSX); ReleaseDC(nullptr, dc);
    g_font = CreateFontW(-S(15), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI"); g_big = CreateFontW(-S(26), 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    WNDCLASSW c{}; c.lpfnWndProc = proc; c.hInstance = in; c.lpszClassName = L"MgsSetup"; c.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512)); c.hbrBackground = GetSysColorBrush(COLOR_WINDOW); RegisterClassW(&c);
    RECT r{0, 0, S(640), S(400)}; const DWORD st = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX; AdjustWindowRect(&r, st, FALSE);
    g_wnd = CreateWindowW(L"MgsSetup", L"MGS The Twin Snakes setup", st, CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left, r.bottom - r.top, nullptr, nullptr, in, nullptr);
    make(L"STATIC", L"Prepares the game files for the Switch port, from your own discs. PAL and US.", WS_VISIBLE, 20, 14, 600, 22, 0, g_font);
    static const wchar_t* lab[] = {L"Disc 1", L"Disc 2", L"Output folder"};
    for (int i = 0; i < 3; ++i) {
        make(L"STATIC", lab[i], WS_VISIBLE, 20, 54 + i * 40, 100, 22, 0, g_font);
        g_edit[i] = make(L"EDIT", L"", WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL, 124, 50 + i * 40, 396, 28, 10 + i, g_font);
        g_btn[i] = make(L"BUTTON", L"Choose...", WS_VISIBLE | WS_TABSTOP, 530, 50 + i * 40, 90, 28, 20 + i, g_font);
    }
    SetWindowTextW(g_edit[2], (exe_dir() + L"\\MGSTTS-SD").c_str());
    g_go = make(L"BUTTON", L"Install", WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON, 240, 178, 160, 38, 30, g_font);
    g_step = make(L"STATIC", L"Choose your two discs (ISO, RVZ, NKit or CISO), then press Install.", WS_VISIBLE | SS_ENDELLIPSIS, 20, 234, 600, 22, 0, g_font);
    g_bar = make(PROGRESS_CLASSW, L"", WS_VISIBLE, 20, 262, 600, 26, 0, g_font); SendMessageW(g_bar, PBM_SETRANGE32, 0, 1000);
    g_info = make(L"STATIC", L"It takes a few minutes.", WS_VISIBLE | SS_ENDELLIPSIS, 20, 296, 600, 22, 0, g_font);
    g_done = make(L"STATIC", L"", 0, 20, 340, 450, 40, 0, g_big); g_open = make(L"BUTTON", L"Open folder", WS_TABSTOP, 490, 342, 130, 34, 31, g_font);
    ShowWindow(g_wnd, show); MSG m; while (GetMessageW(&m, nullptr, 0, 0) > 0) if (!IsDialogMessageW(g_wnd, &m)) { TranslateMessage(&m); DispatchMessageW(&m); }
    return g_ok ? 0 : 1;
}

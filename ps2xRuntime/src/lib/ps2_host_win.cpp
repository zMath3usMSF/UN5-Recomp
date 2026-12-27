// Windows part of the F1 window: system language, folder picker and restart of the program. Apart from the panel because
// windows.h and raylib.h do not fit in one file.
#include "ps2_ui_lang.h"
#include "ps2_video_settings.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <cstdlib>
#include <thread>
#include <string>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <shobjidl.h>
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "user32.lib")

static std::wstring widen(const char *s)
{
    const int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0);
    std::wstring w(n > 0 ? n - 1 : 0, L'\0');
    if (n > 1)
        MultiByteToWideChar(CP_UTF8, 0, s, -1, w.data(), n);
    return w;
}

bool ps2SystemLangIsPortuguese()
{
    return PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_PORTUGUESE;
}

std::string ps2PickFolder(const char *title)
{
    std::string out;
    const HRESULT init = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    IFileOpenDialog *dlg = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg))))
    {
        DWORD opt = 0;
        dlg->GetOptions(&opt);
        dlg->SetOptions(opt | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
        dlg->SetTitle(widen(title).c_str());
        IShellItem *item = nullptr;
        if (SUCCEEDED(dlg->Show(GetActiveWindow())) && SUCCEEDED(dlg->GetResult(&item)))
        {
            PWSTR path = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)))
            {
                const int n = WideCharToMultiByte(CP_UTF8, 0, path, -1, nullptr, 0, nullptr, nullptr);
                out.resize(n > 0 ? n - 1 : 0);
                if (n > 1)
                    WideCharToMultiByte(CP_UTF8, 0, path, -1, out.data(), n, nullptr, nullptr);
                CoTaskMemFree(path);
            }
            item->Release();
        }
        dlg->Release();
    }
    if (SUCCEEDED(init))
        CoUninitialize();
    return out;
}
#else
bool ps2SystemLangIsPortuguese()
{
    const char *l = std::getenv("LANG");
    return l && l[0] == 'p' && l[1] == 't';
}
std::string ps2PickFolder(const char *) { return {}; }
#endif

uint32_t ps2VBlankPeriodUs(); // EeScheduler.cpp
namespace
{
    std::mutex g_picMutex;
    std::condition_variable g_picCv;
    unsigned long long g_picSerial = 0;
    std::chrono::steady_clock::time_point g_picTime{};
    // When each picture should be seen. The game's vsyncs come at even times, but the picture of each is finished some
    // milliseconds later, now more, now fewer (the work of the frame), and showing it at once passes that on to the eye.
    // So it waits: vsync + a delay that nearly all the last pictures were finished in.
    constexpr unsigned kDue = 64;
    std::chrono::steady_clock::time_point g_picDue[kDue]{}; // of each picture that was asked for, in order
    unsigned long long g_dueSerial = 0;
    double g_late[kDue * 2] = {}, g_delayMs = 0.0; // how late the last ones were finished; the delay in use
    unsigned g_lateCount = 0;
    bool g_paceLog = std::getenv("PS2_PACELOG") != nullptr;
}
void Ps2PaceStat::note(double ms, double want)
{
    ++n;
    sum += ms;
    sum2 += ms * ms;
    max = ms > max ? ms : max;
    late += ms > want * 1.25 || ms < want * 0.75 ? 1 : 0;
}
void Ps2PaceStat::print(const char *name)
{
    const double m = n ? sum / n : 0.0, v = n ? sum2 / n - m * m : 0.0;
    std::fprintf(stderr, "[pace] %s: %d, mean %.2f ms, deviation %.2f, max %.1f, uneven %d\n", name, n, m, v > 0.0 ? std::sqrt(v) : 0.0, max, late);
    *this = Ps2PaceStat{};
}
void ps2PictureDue(std::chrono::steady_clock::time_point vsync) // EE thread, once for each picture asked for
{
    std::lock_guard<std::mutex> lock(g_picMutex);
    g_picDue[++g_dueSerial % kDue] = vsync;
}
double ps2PictureTime(unsigned long long pic) // ms until it should be seen; 0 or less: now
{
    std::lock_guard<std::mutex> lock(g_picMutex);
    if (g_dueSerial < pic || g_dueSerial - pic >= kDue || g_lateCount < 30u)
        return 0.0;
    const double left = std::chrono::duration<double, std::milli>(g_picDue[pic % kDue] - std::chrono::steady_clock::now()).count() + g_delayMs;
    return left < ps2VBlankPeriodUs() / 1000.0 ? left : 0.0;
}
void ps2WaitUntilMs(double ms) // precise: the system's own waits end up to a tick later
{
    const auto end = std::chrono::steady_clock::now() + std::chrono::duration<double, std::milli>(ms);
#if defined(_WIN32)
    static const HANDLE s_timer = CreateWaitableTimerExW(nullptr, nullptr, 0x2 /* CREATE_WAITABLE_TIMER_HIGH_RESOLUTION */, TIMER_ALL_ACCESS);
    if (s_timer && ms > 1.0)
    {
        LARGE_INTEGER t;
        t.QuadPart = -static_cast<LONGLONG>((ms - 0.7) * 1e4);
        if (SetWaitableTimer(s_timer, &t, 0, nullptr, nullptr, FALSE))
            WaitForSingleObject(s_timer, 50);
    }
#endif
    while (std::chrono::steady_clock::now() < end)
        std::this_thread::yield();
}
void ps2PictureDone()
{
    const auto now = std::chrono::steady_clock::now();
    {
        std::lock_guard<std::mutex> lock(g_picMutex);
        if (g_paceLog)
        {
            static Ps2PaceStat s_stat;
            const double want = ps2VBlankPeriodUs() / 1000.0;
            if (g_picSerial)
                s_stat.note(std::chrono::duration<double, std::milli>(now - g_picTime).count(), want);
            if (s_stat.sum >= 5000.0)
                s_stat.print("pictures finished");
        }
        ++g_picSerial;
        g_picTime = now;
        if (g_dueSerial >= g_picSerial && g_dueSerial - g_picSerial < kDue)
        {
            const double period = ps2VBlankPeriodUs() / 1000.0;
            constexpr unsigned kLate = kDue * 2;
            g_late[g_lateCount++ % kLate] = std::chrono::duration<double, std::milli>(now - g_picDue[g_picSerial % kDue]).count();
            if (g_lateCount >= 30u && g_lateCount % 8u == 0u)
            {
                double v[kLate];
                const unsigned n = g_lateCount < kLate ? g_lateCount : kLate;
                std::copy(g_late, g_late + n, v);
                std::nth_element(v, v + n * 96u / 100u, v + n);
                // (never so long that the next picture is ready before; it moves slowly, or that would be seen too)
                const double want = std::clamp(v[n * 96u / 100u] + 0.4, 0.0, period * 0.9), step = period * 0.02;
                g_delayMs = g_delayMs == 0.0 ? want : g_delayMs + std::clamp(want - g_delayMs, -step * 0.25, step);
            }
        }
    }
    g_picCv.notify_all();
}
unsigned long long ps2WaitPicture(unsigned long long last, double timeoutMs, double *ageMs)
{
    std::unique_lock<std::mutex> lock(g_picMutex);
    if (timeoutMs > 0.0)
        g_picCv.wait_for(lock, std::chrono::duration<double, std::milli>(timeoutMs), [&] { return g_picSerial != last; });
    if (ageMs)
        *ageMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - g_picTime).count();
    return g_picSerial;
}

#if defined(_WIN32)
int ps2MatchRefresh(void *hwnd, int gameHz, bool change)
{
    static std::wstring s_device; // the monitor whose mode was changed
    static int s_hz = 0, s_failed = 0;
    auto fits = [](int hz, int game) { return hz >= game - 1 && std::abs((hz + game / 2) / game * game - hz) <= 1; };
    if (!s_device.empty() && (!hwnd || !change || !fits(s_hz, gameHz)))
    {
        ChangeDisplaySettingsExW(s_device.c_str(), nullptr, nullptr, 0, nullptr);
        std::fprintf(stderr, "[window] the desktop's display mode is back\n");
        s_device.clear();
    }
    if (!hwnd)
        return 0;
    if (!s_device.empty())
        return s_hz;
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    DEVMODEW now{};
    now.dmSize = sizeof(now);
    if (!GetMonitorInfoW(MonitorFromWindow(static_cast<HWND>(hwnd), MONITOR_DEFAULTTONEAREST), &mi) ||
        !EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &now))
        return 0;
    const int cur = static_cast<int>(now.dmDisplayFrequency);
    if (!change || fits(cur, gameHz) || s_failed == gameHz)
        return cur;
    DEVMODEW best{}, m{};
    m.dmSize = sizeof(m);
    for (DWORD i = 0; EnumDisplaySettingsW(mi.szDevice, i, &m); ++i)
        if (m.dmPelsWidth == now.dmPelsWidth && m.dmPelsHeight == now.dmPelsHeight && m.dmBitsPerPel == now.dmBitsPerPel &&
            fits(static_cast<int>(m.dmDisplayFrequency), gameHz) && m.dmDisplayFrequency > best.dmDisplayFrequency)
            best = m;
    if (!best.dmSize || (best.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_BITSPERPEL | DM_DISPLAYFREQUENCY,
                         ChangeDisplaySettingsExW(mi.szDevice, &best, nullptr, CDS_FULLSCREEN, nullptr) != DISP_CHANGE_SUCCESSFUL))
    {
        std::fprintf(stderr, "[window] no display mode for %d fps on this monitor (%d Hz)\n", gameHz, cur);
        s_failed = gameHz;
        return cur;
    }
    s_device = mi.szDevice;
    s_hz = static_cast<int>(best.dmDisplayFrequency);
    s_failed = 0;
    std::fprintf(stderr, "[window] monitor from %d to %d Hz for %d fps\n", cur, s_hz, gameHz);
    return s_hz;
}
#else
int ps2MatchRefresh(void *, int, bool) { return 0; }
#endif

void ps2OpenConsoleIfAsked()
{
#if defined(_WIN32)
    // The game has no console window. PS2_CONSOLE=1 opens one with the log, for diagnosis.
    const char *e = std::getenv("PS2_CONSOLE");
    // PS2_LOG=<file>: the log goes there instead.
    if (const char *log = std::getenv("PS2_LOG"); log && *log)
    {
        FILE *f = nullptr;
        if (freopen_s(&f, log, "w", stderr) == 0)
            setvbuf(stderr, nullptr, _IOFBF, 1 << 16);
        return;
    }
    if (!e || *e != '1' || GetConsoleWindow() || !AllocConsole())
        return;
    FILE *f = nullptr;
    freopen_s(&f, "CONOUT$", "w", stdout);
    freopen_s(&f, "CONOUT$", "w", stderr);
#endif
}

static std::atomic<bool> g_restart{false};
void ps2AskRestart() { g_restart = true; }
bool ps2RestartAsked() { return g_restart; }

void ps2RestartIfAsked()
{
#if defined(_WIN32)
    if (!g_restart)
        return;
    std::wstring cmd = GetCommandLineW();
    wchar_t exe[MAX_PATH * 4] = {};
    GetModuleFileNameW(nullptr, exe, static_cast<DWORD>(std::size(exe)));
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(exe, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi))
    {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
    else
        std::fprintf(stderr, "[restart] could not start again (%lu)\n", GetLastError());
#endif
}

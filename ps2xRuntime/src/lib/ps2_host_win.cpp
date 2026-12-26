// Windows part of the F1 window: system language, folder picker and restart of the program. Apart from the panel because
// windows.h and raylib.h do not fit in one file.
#include "ps2_ui_lang.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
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

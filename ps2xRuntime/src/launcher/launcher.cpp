// UN5 launcher (Windows): asks for the game's ISO, validates it (executable CRC C071D4C1), extracts it to
// <launcher dir>\game and starts ps2EntryRunner.exe. No game data is bundled with the launcher.
#include <windows.h>
#include <commctrl.h>
#include <commdlg.h>
#include <shellapi.h>

#include <atomic>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>

#include "iso_install.h"

#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "comdlg32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(linker, "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

namespace fs = std::filesystem;

namespace
{
enum : int
{
    ID_INSTALL = 101,
    ID_PLAY = 102,
    ID_MODE = 103,
    ID_STATUS = 104,
    ID_PROGRESS = 105,
    ID_CANCEL = 106,
};
constexpr UINT WM_APP_PROGRESS = WM_APP + 1; // wParam = percent
constexpr UINT WM_APP_DONE = WM_APP + 2;     // wParam = 1 ok / 0 fail, lParam = new std::wstring* message

HWND g_wnd, g_status, g_progress, g_install, g_play, g_mode, g_cancel;
fs::path g_exeDir, g_gameDir, g_iniPath;
int g_phase = 0;
std::atomic<bool> g_busy{false}, g_cancelReq{false};
std::thread g_worker;
bool g_pt = false;

const wchar_t *T(const wchar_t *en, const wchar_t *pt) { return g_pt ? pt : en; }

std::wstring widen(const std::string &s)
{
    if (s.empty())
        return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(n, 0);
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

bool installed() { return fs::exists(g_gameDir / un5install::kElfName); }

fs::path runnerPath() { return g_exeDir / L"ps2EntryRunner.exe"; }

void refreshUi()
{
    const bool ok = installed() && fs::exists(runnerPath());
    EnableWindow(g_play, ok && !g_busy);
    EnableWindow(g_install, !g_busy);
    EnableWindow(g_mode, !g_busy);
    EnableWindow(g_cancel, g_busy);
    SetWindowTextW(g_install, installed() ? T(L"Reinstall from ISO...", L"Reinstalar da ISO...") : T(L"Install from ISO...", L"Instalar da ISO..."));
    if (!g_busy)
    {
        if (!fs::exists(runnerPath()))
            SetWindowTextW(g_status, T(L"ps2EntryRunner.exe was not found next to the launcher.", L"ps2EntryRunner.exe nao foi encontrado ao lado do launcher."));
        else if (installed())
            SetWindowTextW(g_status, T(L"Game installed. Press Play.", L"Jogo instalado. Aperte Jogar."));
        else
            SetWindowTextW(g_status, T(L"Select your own disc image (ISO) of Naruto Shippuden: Ultimate Ninja 5 (PAL, SLES-55605).",
                                       L"Selecione a imagem (ISO) do seu proprio disco de Naruto Shippuden: Ultimate Ninja 5 (PAL, SLES-55605)."));
    }
}

void setStatus(const std::wstring &s) { SetWindowTextW(g_status, s.c_str()); }

std::wstring loadMode()
{
    wchar_t b[32] = {};
    GetPrivateProfileStringW(L"video", L"mode", L"NTSC", b, 32, g_iniPath.c_str());
    return b;
}

void saveMode()
{
    const int sel = static_cast<int>(SendMessageW(g_mode, CB_GETCURSEL, 0, 0));
    WritePrivateProfileStringW(L"video", L"mode", sel == 1 ? L"PAL" : L"NTSC", g_iniPath.c_str());
}

void post(bool ok, const std::wstring &msg)
{
    PostMessageW(g_wnd, WM_APP_DONE, ok ? 1 : 0, reinterpret_cast<LPARAM>(new std::wstring(msg)));
}

void installWorker(fs::path iso)
{
    using namespace un5install;
    IsoImage img;
    std::vector<IsoEntry> files;
    PostMessageW(g_wnd, WM_APP_PROGRESS, 0, 0);
    VerifyResult v = verifyIso(img, iso, files);
    if (!v.ok)
    {
        wchar_t buf[256];
        if (v.crc)
            swprintf(buf, 256, g_pt ? L"Disco incorreto: o CRC do executavel e %08X (esperado %08X). Use a versao PAL europeia (SLES-55605)."
                                    : L"Wrong disc: the executable CRC is %08X (expected %08X). Use the European PAL version (SLES-55605).",
                     v.crc, kElfCrc);
        else
            swprintf(buf, 256, g_pt ? L"Nao foi possivel ler a ISO: %hs" : L"Cannot read the ISO: %hs", v.error.c_str());
        post(false, buf);
        return;
    }
    std::string err;
    PostMessageW(g_wnd, WM_APP_PROGRESS, 0, 1);
    if (!verifyAll(
            img, files,
            [](uint64_t d, uint64_t t) {
                PostMessageW(g_wnd, WM_APP_PROGRESS, static_cast<WPARAM>(t ? d * 100 / t : 100), 1);
                return !g_cancelReq.load();
            },
            err))
    {
        post(false, (g_pt ? L"A ISO nao esta integra: " : L"The ISO is not intact: ") + widen(err));
        return;
    }
    PostMessageW(g_wnd, WM_APP_PROGRESS, 0, 2);
    const bool ok = extractAll(
        img, files, g_gameDir,
        [](uint64_t d, uint64_t t) {
            PostMessageW(g_wnd, WM_APP_PROGRESS, static_cast<WPARAM>(t ? d * 100 / t : 100), 2);
            return !g_cancelReq.load();
        },
        err);
    if (!ok)
        post(false, (g_pt ? L"Falha na instalacao: " : L"Installation failed: ") + widen(err));
    else
        post(true, T(L"Installation complete. Press Play.", L"Instalacao concluida. Aperte Jogar."));
}

void onInstall()
{
    wchar_t file[MAX_PATH] = {};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = g_wnd;
    ofn.lpstrFilter = L"Disc images (*.iso;*.bin)\0*.iso;*.bin\0All files\0*.*\0";
    ofn.lpstrFile = file;
    ofn.nMaxFile = MAX_PATH;
    ofn.lpstrTitle = T(L"Select the game's ISO", L"Selecione a ISO do jogo");
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_EXPLORER;
    if (!GetOpenFileNameW(&ofn))
        return;
    if (g_worker.joinable())
        g_worker.join();
    g_busy = true;
    g_phase = 0;
    g_cancelReq = false;
    refreshUi();
    setStatus(T(L"Checking the disc and installing...", L"Verificando o disco e instalando..."));
    g_worker = std::thread(installWorker, fs::path(file));
}

void onPlay()
{
    saveMode();
    const bool pal = SendMessageW(g_mode, CB_GETCURSEL, 0, 0) == 1;
    SetEnvironmentVariableW(L"PS2_VIDEO_MODE", pal ? L"PAL" : L"NTSC");
    std::wstring cmd = L"\"" + runnerPath().wstring() + L"\" \"" + (g_gameDir / un5install::kElfName).wstring() + L"\"";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, g_gameDir.c_str(), &si, &pi))
    {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        PostMessageW(g_wnd, WM_CLOSE, 0, 0);
    }
    else
        MessageBoxW(g_wnd, T(L"Could not start ps2EntryRunner.exe.", L"Nao foi possivel iniciar ps2EntryRunner.exe."), L"UN5", MB_ICONERROR);
}

LRESULT CALLBACK wndProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    switch (m)
    {
    case WM_COMMAND:
        switch (LOWORD(w))
        {
        case ID_INSTALL: onInstall(); return 0;
        case ID_PLAY: onPlay(); return 0;
        case ID_CANCEL: g_cancelReq = true; return 0;
        }
        break;
    case WM_APP_PROGRESS:
        SendMessageW(g_progress, PBM_SETPOS, w, 0);
        if (g_busy && l && static_cast<int>(l) != g_phase)
        {
            g_phase = static_cast<int>(l);
            setStatus(g_phase == 1 ? T(L"Step 1/2: verifying every file of the disc...", L"Etapa 1/2: verificando todos os arquivos do disco...")
                                   : T(L"Step 2/2: installing...", L"Etapa 2/2: instalando..."));
        }
        return 0;
    case WM_APP_DONE:
    {
        std::unique_ptr<std::wstring> msg(reinterpret_cast<std::wstring *>(l));
        if (g_worker.joinable())
            g_worker.join();
        g_busy = false;
        SendMessageW(g_progress, PBM_SETPOS, w ? 100 : 0, 0);
        refreshUi();
        setStatus(*msg);
        if (!w)
            MessageBoxW(h, msg->c_str(), L"UN5", MB_ICONERROR);
        return 0;
    }
    case WM_CLOSE:
        if (g_busy)
        {
            g_cancelReq = true;
            if (g_worker.joinable())
                g_worker.join();
        }
        DestroyWindow(h);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

HWND mk(const wchar_t *cls, const wchar_t *text, DWORD style, int x, int y, int w, int h, int id)
{
    HWND c = CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style, x, y, w, h, g_wnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
                             GetModuleHandleW(nullptr), nullptr);
    SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(GetStockObject(DEFAULT_GUI_FONT)), TRUE);
    return c;
}
} // namespace

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int show)
{
    g_pt = PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_PORTUGUESE;
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    g_exeDir = fs::path(exe).parent_path();
    g_gameDir = g_exeDir / L"game";
    g_iniPath = g_exeDir / L"launcher.ini";

    INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_PROGRESS_CLASS};
    InitCommonControlsEx(&icc);

    WNDCLASSW wc{};
    wc.lpfnWndProc = wndProc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    wc.lpszClassName = L"UN5Launcher";
    RegisterClassW(&wc);

    RECT r{0, 0, 520, 230};
    AdjustWindowRect(&r, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU, FALSE);
    g_wnd = CreateWindowExW(0, wc.lpszClassName, L"Naruto Shippuden: Ultimate Ninja 5 - PC", WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU,
                            CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left, r.bottom - r.top, nullptr, nullptr, inst, nullptr);

    g_status = mk(L"STATIC", L"", 0, 20, 18, 480, 54, ID_STATUS);
    g_progress = mk(PROGRESS_CLASSW, L"", 0, 20, 82, 480, 18, ID_PROGRESS);
    SendMessageW(g_progress, PBM_SETRANGE, 0, MAKELPARAM(0, 100));
    g_install = mk(L"BUTTON", L"", BS_PUSHBUTTON | WS_TABSTOP, 20, 116, 190, 32, ID_INSTALL);
    g_cancel = mk(L"BUTTON", T(L"Cancel", L"Cancelar"), BS_PUSHBUTTON | WS_TABSTOP, 220, 116, 90, 32, ID_CANCEL);
    mk(L"STATIC", T(L"Video mode:", L"Modo de video:"), 0, 20, 168, 100, 20, 0);
    g_mode = mk(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP, 124, 164, 170, 120, ID_MODE);
    SendMessageW(g_mode, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"NTSC (30/60/120 fps)"));
    SendMessageW(g_mode, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"PAL (25 fps)"));
    SendMessageW(g_mode, CB_SETCURSEL, loadMode() == L"PAL" ? 1 : 0, 0);
    g_play = mk(L"BUTTON", T(L"Play", L"Jogar"), BS_DEFPUSHBUTTON | WS_TABSTOP, 380, 156, 120, 40, ID_PLAY);

    refreshUi();
    ShowWindow(g_wnd, show);
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0)
    {
        if (!IsDialogMessageW(g_wnd, &msg))
        {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    return 0;
}

// UN5 launcher (Windows, dark theme, GDI+ only -- no extra dependencies): asks for the game's ISO, verifies the
// whole disc (iso_install.h), extracts it to <launcher dir>\game and starts ps2EntryRunner.exe.
// No game data is bundled with the launcher.
#define NOMINMAX
#include <windows.h>
#include <commdlg.h>
#include <dwmapi.h>
#include <gdiplus.h>
#include <shellapi.h>
#include <windowsx.h>

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>

#include "hostfs_install.h"

#pragma comment(lib, "comdlg32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "gdiplus.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")

namespace fs = std::filesystem;
using namespace Gdiplus;

namespace
{
enum : int
{
    ID_INSTALL = 101,
    ID_PLAY = 102,
    ID_NTSC = 103,
    ID_PAL = 104,
    ID_CANCEL = 105,
    ID_FOLDER = 106,
};
constexpr UINT WM_APP_PROGRESS = WM_APP + 1; // wParam = percent, lParam = phase (1 verify, 2 install)
constexpr UINT WM_APP_DONE = WM_APP + 2;     // wParam = 1 ok / 0 fail, lParam = new std::wstring* message

// ---- palette -----------------------------------------------------------------------------------------------------
const Color kBg(255, 17, 18, 24), kPanel(255, 26, 28, 37), kPanelHi(255, 38, 41, 54), kBorder(255, 52, 56, 72);
const Color kText(255, 232, 234, 240), kMuted(255, 140, 146, 163), kAccent(255, 255, 122, 26), kAccentHi(255, 255, 150, 66);
const Color kAccentDown(255, 214, 96, 14), kOk(255, 80, 200, 120), kErr(255, 240, 84, 84), kDisabled(255, 60, 63, 78);

HWND g_wnd;
HWND g_bInstall, g_bPlay, g_bNtsc, g_bPal, g_bCancel, g_bFolder;
fs::path g_exeDir, g_gameDir, g_iniPath;
std::atomic<bool> g_busy{false}, g_cancelReq{false};
std::thread g_worker;
bool g_pt = false;
int g_phase = 0, g_percent = 0;
std::atomic<bool> g_hostfsInstall{true}; // a instalacao em curso extrai o DATA.CVM (usado so no calculo da barra)
bool g_pal = false, g_error = false;
std::wstring g_status;
float g_scale = 1.0f;

int S(int v) { return static_cast<int>(v * g_scale + 0.5f); }
float SF(int v) { return static_cast<float>(S(v)); }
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

// ---- drawing helpers ---------------------------------------------------------------------------------------------
std::unique_ptr<GraphicsPath> roundRect(const RectF &r, float rad)
{
    auto p = std::make_unique<GraphicsPath>();
    const float d = rad * 2;
    p->AddArc(r.X, r.Y, d, d, 180, 90);
    p->AddArc(r.GetRight() - d, r.Y, d, d, 270, 90);
    p->AddArc(r.GetRight() - d, r.GetBottom() - d, d, d, 0, 90);
    p->AddArc(r.X, r.GetBottom() - d, d, d, 90, 90);
    p->CloseFigure();
    return p;
}

void drawText(Graphics &g, const std::wstring &t, const RectF &r, float px, Color c, bool bold, StringAlignment h, StringAlignment v)
{
    FontFamily ff(L"Segoe UI");
    Font f(&ff, px, bold ? FontStyleBold : FontStyleRegular, UnitPixel);
    StringFormat sf;
    sf.SetAlignment(h);
    sf.SetLineAlignment(v);
    sf.SetTrimming(StringTrimmingEllipsisCharacter);
    SolidBrush b(c);
    g.DrawString(t.c_str(), -1, &f, r, &sf, &b);
}

// ---- custom button -----------------------------------------------------------------------------------------------
enum class Kind { Primary, Secondary, Toggle };
struct BtnState
{
    Kind kind = Kind::Secondary;
    bool hot = false, down = false, selected = false, track = false;
};

LRESULT CALLBACK btnProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    auto *st = reinterpret_cast<BtnState *>(GetWindowLongPtrW(h, GWLP_USERDATA));
    switch (m)
    {
    case WM_NCCREATE:
        SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(reinterpret_cast<CREATESTRUCTW *>(l)->lpCreateParams));
        return DefWindowProcW(h, m, w, l); // stores the window text
    case WM_NCDESTROY:
        delete st;
        SetWindowLongPtrW(h, GWLP_USERDATA, 0);
        return 0;
    case WM_ERASEBKGND:
        return 1;
    case WM_MOUSEMOVE:
        if (!st->track)
        {
            TRACKMOUSEEVENT t{sizeof(t), TME_LEAVE, h, 0};
            TrackMouseEvent(&t);
            st->track = true;
        }
        if (!st->hot)
        {
            st->hot = true;
            InvalidateRect(h, nullptr, FALSE);
        }
        return 0;
    case WM_MOUSELEAVE:
        st->hot = st->down = st->track = false;
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    case WM_LBUTTONDOWN:
        if (IsWindowEnabled(h))
        {
            st->down = true;
            SetCapture(h);
            InvalidateRect(h, nullptr, FALSE);
        }
        return 0;
    case WM_LBUTTONUP:
        if (st->down)
        {
            st->down = false;
            ReleaseCapture();
            InvalidateRect(h, nullptr, FALSE);
            RECT rc;
            GetClientRect(h, &rc);
            POINT p{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
            if (PtInRect(&rc, p))
                SendMessageW(GetParent(h), WM_COMMAND, MAKEWPARAM(GetDlgCtrlID(h), BN_CLICKED), reinterpret_cast<LPARAM>(h));
        }
        return 0;
    case WM_ENABLE:
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    case WM_SETCURSOR:
        SetCursor(LoadCursorW(nullptr, IsWindowEnabled(h) ? IDC_HAND : IDC_ARROW));
        return TRUE;
    case WM_PAINT:
    {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        RECT rc;
        GetClientRect(h, &rc);
        Bitmap bmp(rc.right, rc.bottom);
        {
            Graphics g(&bmp);
            g.SetSmoothingMode(SmoothingModeAntiAlias);
            g.SetTextRenderingHint(TextRenderingHintClearTypeGridFit);
            g.Clear(kBg);
            const bool en = IsWindowEnabled(h) != FALSE;
            Color fill = kPanel, border = kBorder, txt = kText;
            if (st->kind == Kind::Primary)
            {
                fill = !en ? kDisabled : st->down ? kAccentDown : st->hot ? kAccentHi : kAccent;
                border = fill;
                txt = en ? Color(255, 24, 14, 4) : kMuted;
            }
            else if (st->kind == Kind::Toggle)
            {
                if (st->selected)
                {
                    fill = Color(255, 54, 38, 24);
                    border = kAccent;
                    txt = kAccent;
                }
                else
                    fill = st->hot ? kPanelHi : kPanel;
                if (!en && !st->selected)
                    txt = kDisabled;
            }
            else
            {
                fill = !en ? kPanel : st->down ? kBorder : st->hot ? kPanelHi : kPanel;
                if (!en)
                    txt = kDisabled;
            }
            RectF r(0.5f, 0.5f, static_cast<float>(rc.right) - 1.5f, static_cast<float>(rc.bottom) - 1.5f);
            auto p = roundRect(r, SF(8));
            SolidBrush fb(fill);
            g.FillPath(&fb, p.get());
            Pen pen(border, 1.0f);
            g.DrawPath(&pen, p.get());
            wchar_t t[128];
            GetWindowTextW(h, t, 128);
            drawText(g, t, RectF(0, 0, static_cast<float>(rc.right), static_cast<float>(rc.bottom)), SF(st->kind == Kind::Primary ? 17 : 14), txt,
                     st->kind == Kind::Primary, StringAlignmentCenter, StringAlignmentCenter);
        }
        Graphics out(dc);
        out.DrawImage(&bmp, 0, 0);
        EndPaint(h, &ps);
        return 0;
    }
    }
    return DefWindowProcW(h, m, w, l);
}

HWND mkBtn(const wchar_t *text, Kind kind, int id, int x, int y, int w, int h)
{
    auto *st = new BtnState();
    st->kind = kind;
    return CreateWindowExW(0, L"UN5Btn", text, WS_CHILD | WS_VISIBLE, S(x), S(y), S(w), S(h), g_wnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
                           GetModuleHandleW(nullptr), st);
}

void setSelected(HWND b, bool sel)
{
    reinterpret_cast<BtnState *>(GetWindowLongPtrW(b, GWLP_USERDATA))->selected = sel;
    InvalidateRect(b, nullptr, FALSE);
}

// ---- state -------------------------------------------------------------------------------------------------------
void setStatus(const std::wstring &s, bool err = false)
{
    g_status = s;
    g_error = err;
    InvalidateRect(g_wnd, nullptr, FALSE);
}

void refreshUi()
{
    const bool ok = installed() && fs::exists(runnerPath());
    EnableWindow(g_bPlay, ok && !g_busy);
    EnableWindow(g_bInstall, !g_busy);
    EnableWindow(g_bNtsc, !g_busy);
    EnableWindow(g_bPal, !g_busy);
    EnableWindow(g_bCancel, g_busy);
    SetWindowTextW(g_bInstall, installed() ? T(L"Reinstall from ISO...", L"Reinstalar da ISO...") : T(L"Install from ISO...", L"Instalar da ISO..."));
    InvalidateRect(g_bInstall, nullptr, FALSE);
    if (!g_busy)
    {
        if (!fs::exists(runnerPath()))
            setStatus(T(L"ps2EntryRunner.exe was not found next to the launcher.", L"ps2EntryRunner.exe nao foi encontrado ao lado do launcher."), true);
        else if (installed())
            setStatus(T(L"Game installed and ready to play.", L"Jogo instalado e pronto para jogar."));
        else
            setStatus(T(L"Select your own disc image (ISO) of the European PAL release (SLES-55605) to install the game.",
                        L"Selecione a imagem (ISO) do seu proprio disco da versao europeia PAL (SLES-55605) para instalar o jogo."));
    }
    InvalidateRect(g_wnd, nullptr, FALSE);
}

std::wstring loadMode()
{
    wchar_t b[32] = {};
    GetPrivateProfileStringW(L"video", L"mode", L"NTSC", b, 32, g_iniPath.c_str());
    return b;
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
    PostMessageW(g_wnd, WM_APP_PROGRESS, 0, 1);
    VerifyResult v = verifyIso(img, iso, files);
    if (!v.ok)
    {
        wchar_t buf[320];
        if (v.crc)
            swprintf(buf, 320, g_pt ? L"Disco incorreto: o CRC do executavel e %08X (esperado %08X). Use a versao PAL europeia (SLES-55605)."
                                    : L"Wrong disc: the executable CRC is %08X (expected %08X). Use the European PAL version (SLES-55605).",
                     v.crc, kElfCrc);
        else
            swprintf(buf, 320, g_pt ? L"Nao foi possivel ler a ISO: %hs" : L"Cannot read the ISO: %hs", v.error.c_str());
        post(false, buf);
        return;
    }
    std::string err;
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
    InstallProgress prog;
    prog.cb = [](int phase, uint64_t d, uint64_t t) {
        PostMessageW(g_wnd, WM_APP_PROGRESS, static_cast<WPARAM>(t ? d * 100 / t : 100), phase + 1);
        return !g_cancelReq.load();
    };
    // HostFS (DATA.CVM extraido em DATA\ROFS) e o padrao (arquivos soltos, como no cheat de HostFS); [install] hostfs=0 instala o DATA.CVM como no disco.
    const bool hostfs = GetPrivateProfileIntW(L"install", L"hostfs", 1, g_iniPath.c_str()) != 0;
    g_hostfsInstall = hostfs;
    const bool ok = hostfs ? installHostFs(img, files, g_gameDir, prog, err)
                           : extractAll(img, files, g_gameDir, [&](uint64_t d, uint64_t t) { return prog.cb(2, d, t); }, err);
    if (!ok)
        post(false, (g_pt ? L"Falha na instalacao: " : L"Installation failed: ") + widen(err));
    else
        post(true, T(L"Installation complete. Press Play.", L"Instalacao concluida. Aperte Jogar."));
}

const wchar_t *phaseText(int phase)
{
    // etapa 1 = verificar o disco; as fases 2 (arquivos do disco) e 3 (DATA.CVM) formam uma etapa so: instalando
    if (phase == 1)
        return T(L"Step 1/2: verifying every file of the disc...", L"Etapa 1/2: verificando todos os arquivos do disco...");
    return T(L"Step 2/2: installing the game...", L"Etapa 2/2: instalando o jogo...");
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
    g_phase = 1;
    g_percent = 0;
    g_cancelReq = false;
    refreshUi();
    setStatus(phaseText(1));
    g_worker = std::thread(installWorker, fs::path(file));
}

void onPlay()
{
    WritePrivateProfileStringW(L"video", L"mode", g_pal ? L"PAL" : L"NTSC", g_iniPath.c_str());
    SetEnvironmentVariableW(L"PS2_VIDEO_MODE", g_pal ? L"PAL" : L"NTSC");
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
        setStatus(T(L"Could not start ps2EntryRunner.exe.", L"Nao foi possivel iniciar ps2EntryRunner.exe."), true);
}

// ---- main window -------------------------------------------------------------------------------------------------
constexpr int kW = 640, kH = 400;

void paint(HDC dc, RECT rc)
{
    Bitmap bmp(rc.right, rc.bottom);
    {
        Graphics g(&bmp);
        g.SetSmoothingMode(SmoothingModeAntiAlias);
        g.SetTextRenderingHint(TextRenderingHintClearTypeGridFit);
        g.Clear(kBg);
        const float W = static_cast<float>(rc.right);

        SolidBrush acc(kAccent);
        g.FillRectangle(&acc, 0.0f, 0.0f, SF(5), SF(112));
        drawText(g, L"NARUTO SHIPPUDEN", RectF(SF(28), SF(20), W, SF(24)), SF(15), kAccent, true, StringAlignmentNear, StringAlignmentNear);
        drawText(g, L"Ultimate Ninja 5", RectF(SF(28), SF(40), W, SF(46)), SF(34), kText, true, StringAlignmentNear, StringAlignmentNear);
        drawText(g, T(L"Native PC port (static recompilation)", L"Port nativo para PC (recompilacao estatica)"), RectF(SF(29), SF(86), W, SF(20)), SF(13), kMuted, false,
                 StringAlignmentNear, StringAlignmentNear);

        auto card = roundRect(RectF(SF(28), SF(128), W - SF(56), SF(112)), SF(10));
        SolidBrush cb(kPanel);
        g.FillPath(&cb, card.get());
        Pen cp(kBorder, 1.0f);
        g.DrawPath(&cp, card.get());
        drawText(g, g_status, RectF(SF(44), SF(138), W - SF(88), SF(52)), SF(14), g_error ? kErr : kText, false, StringAlignmentNear, StringAlignmentNear);

        const float bx = SF(44), by = SF(206), bw = W - SF(88), bh = SF(10);
        auto track = roundRect(RectF(bx, by, bw, bh), bh / 2);
        SolidBrush tb(kBg);
        g.FillPath(&tb, track.get());
        const int pct = g_busy ? g_percent : (installed() ? 100 : 0);
        if (pct > 0)
        {
            auto fillp = roundRect(RectF(bx, by, std::max(bh, bw * pct / 100.0f), bh), bh / 2);
            SolidBrush fb(g_busy ? kAccent : kOk);
            g.FillPath(&fb, fillp.get());
        }
        if (g_busy)
            drawText(g, std::to_wstring(pct) + L"%", RectF(bx, by + bh + SF(3), bw, SF(16)), SF(12), kMuted, false, StringAlignmentFar, StringAlignmentNear);

        drawText(g, T(L"VIDEO MODE", L"MODO DE VIDEO"), RectF(SF(28), SF(260), SF(200), SF(18)), SF(11), kMuted, true, StringAlignmentNear, StringAlignmentNear);
        drawText(g, L"> " + g_gameDir.wstring(), RectF(SF(28), SF(kH - 30), W - SF(180), SF(20)), SF(11), kMuted, false, StringAlignmentNear, StringAlignmentCenter);
    }
    Graphics out(dc);
    out.DrawImage(&bmp, 0, 0);
}

LRESULT CALLBACK wndProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    switch (m)
    {
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
    {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        RECT rc;
        GetClientRect(h, &rc);
        paint(dc, rc);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_COMMAND:
        switch (LOWORD(w))
        {
        case ID_INSTALL: onInstall(); return 0;
        case ID_PLAY: onPlay(); return 0;
        case ID_CANCEL: g_cancelReq = true; return 0;
        case ID_NTSC:
        case ID_PAL:
            g_pal = LOWORD(w) == ID_PAL;
            setSelected(g_bNtsc, !g_pal);
            setSelected(g_bPal, g_pal);
            return 0;
        case ID_FOLDER:
            ShellExecuteW(h, L"open", g_exeDir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            return 0;
        }
        break;
    case WM_APP_PROGRESS:
        {
            const int phase = static_cast<int>(l), pct = static_cast<int>(w);
            // Instalando: os arquivos do disco (~26% dos bytes) e o DATA.CVM (~74%) numa barra continua; sem HostFS so ha a fase 2.
            if (phase == 2)
                g_percent = g_hostfsInstall ? pct * 26 / 100 : pct;
            else if (phase == 3)
                g_percent = 26 + pct * 74 / 100;
            else
                g_percent = pct;
            const int step = phase == 1 ? 1 : 2;
            if (g_busy && l && step != g_phase)
            {
                g_phase = step;
                setStatus(phaseText(phase));
            }
        }
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    case WM_APP_DONE:
    {
        std::unique_ptr<std::wstring> msg(reinterpret_cast<std::wstring *>(l));
        if (g_worker.joinable())
            g_worker.join();
        g_busy = false;
        refreshUi();
        setStatus(*msg, w == 0);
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
} // namespace

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int show)
{
    SetProcessDPIAware();
    g_pt = PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_PORTUGUESE;
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    g_exeDir = fs::path(exe).parent_path();
    g_gameDir = g_exeDir / L"game";
    g_iniPath = g_exeDir / L"launcher.ini";
    g_pal = loadMode() == L"PAL";

    HDC sdc = GetDC(nullptr);
    g_scale = GetDeviceCaps(sdc, LOGPIXELSX) / 96.0f;
    ReleaseDC(nullptr, sdc);

    GdiplusStartupInput gsi;
    ULONG_PTR token;
    GdiplusStartup(&token, &gsi, nullptr);

    WNDCLASSW bc{};
    bc.lpfnWndProc = btnProc;
    bc.hInstance = inst;
    bc.hCursor = LoadCursorW(nullptr, IDC_HAND);
    bc.lpszClassName = L"UN5Btn";
    RegisterClassW(&bc);

    WNDCLASSW wc{};
    wc.lpfnWndProc = wndProc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = CreateSolidBrush(RGB(17, 18, 24));
    wc.lpszClassName = L"UN5Launcher";
    RegisterClassW(&wc);

    RECT r{0, 0, S(kW), S(kH)};
    const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    AdjustWindowRect(&r, style, FALSE);
    g_wnd = CreateWindowExW(0, wc.lpszClassName, L"Naruto Shippuden: Ultimate Ninja 5", style, CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left, r.bottom - r.top,
                            nullptr, nullptr, inst, nullptr);
    const BOOL dark = TRUE;
    DwmSetWindowAttribute(g_wnd, 20 /*DWMWA_USE_IMMERSIVE_DARK_MODE*/, &dark, sizeof(dark));

    g_bInstall = mkBtn(L"", Kind::Secondary, ID_INSTALL, 28, 316, 200, 44);
    g_bCancel = mkBtn(T(L"Cancel", L"Cancelar"), Kind::Secondary, ID_CANCEL, 238, 316, 100, 44);
    g_bNtsc = mkBtn(L"NTSC  30/60/120 fps", Kind::Toggle, ID_NTSC, 28, 282, 170, 28);
    g_bPal = mkBtn(L"PAL  25 fps", Kind::Toggle, ID_PAL, 206, 282, 120, 28);
    g_bPlay = mkBtn(T(L"PLAY", L"JOGAR"), Kind::Primary, ID_PLAY, 384, 282, 228, 78);
    g_bFolder = mkBtn(T(L"Open folder", L"Abrir pasta"), Kind::Secondary, ID_FOLDER, 502, 368, 110, 24);
    setSelected(g_bNtsc, !g_pal);
    setSelected(g_bPal, g_pal);

    refreshUi();
    ShowWindow(g_wnd, show);
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0)
    {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    GdiplusShutdown(token);
    return 0;
}

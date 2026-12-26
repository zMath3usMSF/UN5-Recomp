// UN5 launcher (Windows, GDI+ only -- no extra dependencies): asks for the game's ISO, verifies the whole disc
// (iso_install.h), extracts it to <launcher dir>\game and starts ps2EntryRunner.exe. English and Portuguese.
// No game data is bundled with the launcher.
#define NOMINMAX
#include <windows.h>
#include <commdlg.h>
#include <dwmapi.h>
#include <gdiplus.h>
#include <objbase.h>
#include <shellapi.h>
#include <shlobj.h>
#include <windowsx.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "hostfs_install.h"
#include "wide_patch.h"

#pragma comment(lib, "comdlg32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")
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
    ID_NONE = 0,
    ID_INSTALL,
    ID_PLAY,
    ID_CANCEL,
    ID_FOLDER,
    ID_SHORTCUT,
    ID_LANG_EN,
    ID_LANG_PT,
};
constexpr UINT WM_APP_PROGRESS = WM_APP + 1; // wParam = percent, lParam = phase (1 verify, 2 disc files, 3 DATA.CVM)
constexpr UINT WM_APP_DONE = WM_APP + 2;     // wParam = 1 ok / 0 fail, lParam = new std::wstring* message
constexpr UINT_PTR kTimer = 1;

// ---- palette of the logo: crimson and maroon, the rose and violet of the 5, parchment ---------------------------------------------------
const Color kNight(255, 20, 9, 14), kNight2(255, 44, 14, 24), kInk(255, 43, 24, 16), kInkSoft(255, 116, 82, 58);
const Color kCrimson(255, 206, 44, 58), kCrimsonHi(255, 236, 92, 104), kCrimsonDown(255, 164, 26, 42), kRed(255, 122, 16, 32);
const Color kPaper(255, 247, 233, 202), kPaperDark(255, 226, 202, 156), kWood(255, 84, 26, 34), kWoodHi(255, 146, 60, 64);
const Color kText(255, 250, 244, 234), kMuted(255, 190, 158, 164), kPanel(255, 54, 24, 34), kPanelHi(255, 80, 34, 48), kBorder(255, 112, 58, 72);
const Color kRose(255, 178, 60, 98), kViolet(255, 142, 112, 172); // the 5 of the logo

constexpr int kW = 900, kH = 560;

struct Button
{
    int id;
    RectF r;
    enum Kind { Primary, Secondary, Toggle } kind;
    std::wstring text;
    bool selected = false;
};

HWND g_wnd;
fs::path g_exeDir, g_gameDir, g_iniPath;
std::atomic<bool> g_busy{false}, g_cancelReq{false};
std::thread g_worker;
bool g_pt = false;
int g_phase = 0, g_percent = 0;
std::atomic<bool> g_hostfsInstall{true}; // this installation also extracts DATA.CVM (for the progress bar only)
bool g_error = false, g_wideOnly = false;
std::wstring g_status;
float g_scale = 1.0f;
std::vector<Button> g_buttons;
int g_hot = ID_NONE, g_down = ID_NONE;
double g_time = 0.0;
std::unique_ptr<Bitmap> g_hero, g_back;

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
fs::path settingsPath() { return g_gameDir / L"ps2recomp_settings.ini"; } // the game's own (F1 window)

// ---- drawing helpers (in units of a 900 x 560 window; the Graphics has the DPI scale) ----------------------------
void drawText(Graphics &g, const std::wstring &t, const RectF &r, float px, Color c, int style = FontStyleRegular, StringAlignment h = StringAlignmentNear,
              StringAlignment v = StringAlignmentNear, const wchar_t *face = L"Segoe UI")
{
    FontFamily ff(face);
    FontFamily fallback(L"Segoe UI");
    Font f(ff.IsAvailable() ? &ff : &fallback, px, style, UnitPixel);
    StringFormat sf;
    sf.SetAlignment(h);
    sf.SetLineAlignment(v);
    sf.SetTrimming(StringTrimmingEllipsisCharacter);
    SolidBrush b(c);
    g.DrawString(t.c_str(), -1, &f, r, &sf, &b);
}

// The Uzumaki spiral
void spiral(Graphics &g, float cx, float cy, float radius, float turns, float width, float angle, Color c)
{
    std::vector<PointF> p;
    const int n = static_cast<int>(turns * 40);
    for (int i = 0; i <= n; ++i)
    {
        const float t = static_cast<float>(i) / n, a = angle + t * turns * 6.2831853f, r = radius * t;
        p.push_back(PointF(cx + std::cos(a) * r, cy + std::sin(a) * r));
    }
    Pen pen(c, width);
    pen.SetStartCap(LineCapRound);
    pen.SetEndCap(LineCapRound);
    pen.SetLineJoin(LineJoinRound);
    g.DrawCurve(&pen, p.data(), static_cast<INT>(p.size()), 0.5f);
}

void shuriken(Graphics &g, float cx, float cy, float r, float angle, Color fill, Color hole)
{
    PointF p[8];
    for (int i = 0; i < 8; ++i)
    {
        const float a = angle + i * 0.78539816f, d = i % 2 ? r * 0.36f : r;
        p[i] = PointF(cx + std::cos(a) * d, cy + std::sin(a) * d);
    }
    SolidBrush b(fill), h(hole);
    g.FillPolygon(&b, p, 8);
    g.FillEllipse(&h, cx - r * 0.16f, cy - r * 0.16f, r * 0.32f, r * 0.32f);
}

void leaf(Graphics &g, float x, float y, float size, float angle, Color c)
{
    const GraphicsState st = g.Save();
    g.TranslateTransform(x, y);
    g.RotateTransform(angle);
    GraphicsPath p;
    p.AddBezier(-size, 0.0f, -size * 0.4f, -size * 0.62f, size * 0.4f, -size * 0.5f, size, 0.0f);
    p.AddBezier(size, 0.0f, size * 0.4f, size * 0.5f, -size * 0.4f, size * 0.62f, -size, 0.0f);
    SolidBrush b(c);
    g.FillPath(&b, &p);
    Pen vein(Color(70, 0, 0, 0), size * 0.08f);
    g.DrawLine(&vein, -size * 1.3f, 0.0f, size * 0.7f, 0.0f);
    g.Restore(st);
}

// A slanted plate, like the cut of a kunai
void platePath(GraphicsPath &p, const RectF &r, float cut)
{
    const PointF q[6] = {{r.X + cut, r.Y}, {r.GetRight(), r.Y}, {r.GetRight(), r.GetBottom() - cut}, {r.GetRight() - cut, r.GetBottom()}, {r.X, r.GetBottom()}, {r.X, r.Y + cut}};
    p.AddPolygon(q, 6);
}

void drawButton(Graphics &g, const Button &b)
{
    const bool hot = g_hot == b.id, down = hot && g_down == b.id;
    GraphicsPath p;
    platePath(p, b.r, b.kind == Button::Primary ? 16.0f : 8.0f);
    Color fill = kPanel, border = kBorder, text = kText;
    if (b.kind == Button::Primary)
    {
        fill = down ? kCrimsonDown : hot ? kCrimsonHi : kCrimson;
        border = Color(255, 255, 206, 206);
        text = kText;
        GraphicsPath s;
        platePath(s, RectF(b.r.X + 5, b.r.Y + 6, b.r.Width, b.r.Height), 16.0f);
        SolidBrush sh(kRed);
        g.FillPath(&sh, &s);
    }
    else if (b.selected)
    {
        fill = Color(255, 96, 22, 38);
        border = kCrimson;
        text = kCrimsonHi;
    }
    else
        fill = down ? kBorder : hot ? kPanelHi : kPanel;
    SolidBrush fb(fill);
    g.FillPath(&fb, &p);
    Pen pen(border, b.kind == Button::Primary ? 1.6f : 1.0f);
    g.DrawPath(&pen, &p);
    if (b.kind == Button::Primary)
    {
        shuriken(g, b.r.X + 44, b.r.Y + b.r.Height / 2, 18, static_cast<float>(hot ? g_time * 7.0 : 0.4), text, fill);
        drawText(g, b.text, RectF(b.r.X + 40, b.r.Y + 1, b.r.Width - 56, b.r.Height), 27, text, FontStyleRegular, StringAlignmentCenter, StringAlignmentCenter, L"Impact");
    }
    else
        drawText(g, b.text, b.r, 13.5f, text, b.selected ? FontStyleBold : FontStyleRegular, StringAlignmentCenter, StringAlignmentCenter);
}

// What never changes: night sky, the crimson slab with the spiral, the picture, the title
void drawBackground(Graphics &g)
{
    LinearGradientBrush night(PointF(0, 0), PointF(0, static_cast<float>(kH)), kNight2, kNight);
    g.FillRectangle(&night, 0, 0, kW, kH);

    const PointF slab[4] = {{0, 0}, {452, 0}, {372, static_cast<float>(kH)}, {0, static_cast<float>(kH)}};
    GraphicsPath sp;
    sp.AddPolygon(slab, 4);
    LinearGradientBrush sun(PointF(0, 0), PointF(300, static_cast<float>(kH)), Color(255, 214, 58, 66), Color(255, 92, 12, 30));
    sun.SetWrapMode(WrapModeTileFlipXY);
    g.FillPath(&sun, &sp);
    const GraphicsState st = g.Save();
    g.SetClip(&sp);
    for (int i = 0; i < 40; ++i) // speed lines
    {
        const float a = i * 0.15708f, w = 0.018f + 0.022f * ((i * 7) % 5) / 5.0f;
        const PointF ray[3] = {{205 + std::cos(a) * 190, 282 + std::sin(a) * 190}, {205 + std::cos(a - w) * 700, 282 + std::sin(a - w) * 700}, {205 + std::cos(a + w) * 700, 282 + std::sin(a + w) * 700}};
        SolidBrush rb(Color(30, 255, 214, 214));
        g.FillPolygon(&rb, ray, 3);
    }
    spiral(g, 205, 282, 330, 5.0f, 24, 0.6f, Color(70, 70, 4, 20));
    g.Restore(st);
    Pen cut(Color(255, 14, 9, 12), 14.0f);
    g.DrawLine(&cut, slab[1].X + 1, -8.0f, slab[2].X - 1, kH + 8.0f);
    Pen cream(kPaper, 2.5f);
    g.DrawLine(&cream, slab[1].X + 11, -8.0f, slab[2].X + 9, kH + 8.0f);
    if (g_hero)
    {
        g.SetInterpolationMode(InterpolationModeHighQualityBicubic);
        g.DrawImage(g_hero.get(), RectF(4, 74, 408, 408));
    }
    drawText(g, L"NARUTO SHIPPUDEN", RectF(470, 44, 400, 26), 17, kCrimsonHi, FontStyleBold);
    drawText(g, L"ULTIMATE NINJA 5", RectF(471, 63, 440, 64), 47, kCrimsonDown, FontStyleItalic, StringAlignmentNear, StringAlignmentNear, L"Impact");
    drawText(g, L"ULTIMATE NINJA 5", RectF(467, 60, 440, 64), 47, kText, FontStyleItalic, StringAlignmentNear, StringAlignmentNear, L"Impact");
}

void drawSteps(Graphics &g)
{
    const bool done = !g_busy && installed();
    const int cur = done ? 3 : g_busy ? g_phase : 0; // 0 choose, 1 verify, 2 install, 3 play
    const wchar_t *names[4] = {T(L"Choose ISO", L"Escolher ISO"), T(L"Verify", L"Verificar"), T(L"Install", L"Instalar"), T(L"Play", L"Jogar")};
    const float x0 = 508, dx = 108, y = 184;
    Pen road(kBorder, 3), walked(kCrimson, 3);
    for (int i = 0; i < 3; ++i)
        g.DrawLine(i < cur ? &walked : &road, x0 + i * dx + 20, y, x0 + (i + 1) * dx - 20, y);
    for (int i = 0; i < 4; ++i)
    {
        const bool now = i == cur;
        const float spin = now && g_busy ? static_cast<float>(g_time * 6.0) : 0.4f;
        shuriken(g, x0 + i * dx, y, now ? 17.0f : 13.0f, spin, i <= cur ? (now ? kCrimsonHi : kCrimson) : kBorder, kNight);
        drawText(g, names[i], RectF(x0 + i * dx - 54, y + 19, 108, 20), 12.5f, now ? kText : kMuted, now ? FontStyleBold : FontStyleRegular, StringAlignmentCenter);
    }
}

// The status on a scroll, with the progress as a chakra gauge
void drawScroll(Graphics &g)
{
    const RectF r(478, 242, 384, 124);
    LinearGradientBrush paper(PointF(r.X, r.Y), PointF(r.X, r.GetBottom()), kPaper, kPaperDark);
    g.FillRectangle(&paper, r);
    for (const float x : {r.X - 12, r.GetRight() - 2})
    {
        LinearGradientBrush wood(PointF(x, 0), PointF(x + 14, 0), kWoodHi, kWood);
        g.FillRectangle(&wood, x, r.Y - 8, 14.0f, r.Height + 16);
        SolidBrush knob(kRed);
        g.FillRectangle(&knob, x + 2, r.Y - 14, 10.0f, 6.0f);
        g.FillRectangle(&knob, x + 2, r.GetBottom() + 8, 10.0f, 6.0f);
    }
    spiral(g, r.GetRight() - 48, r.Y + 42, 32, 3.0f, 4, 0.0f, Color(34, 150, 40, 10));
    drawText(g, g_status, RectF(r.X + 16, r.Y + 10, r.Width - 34, 60), 14, g_error ? kRed : kInk, g_error ? FontStyleBold : FontStyleRegular);

    const float bx = r.X + 16, by = r.Y + 92, bw = r.Width - 76, bh = 14;
    const int pct = g_busy ? g_percent : (installed() ? 100 : 0);
    SolidBrush track(Color(255, 74, 26, 36));
    g.FillRectangle(&track, bx - 2, by - 2, bw + 4, bh + 4);
    if (pct > 0)
    {
        const RectF f(bx, by, bw * pct / 100.0f, bh);
        LinearGradientBrush chakra(PointF(bx - 1, 0), PointF(bx + bw + 1, 0), kRose, kViolet);
        g.FillRectangle(&chakra, f);
        if (g_busy)
            shuriken(g, bx + f.Width, by + bh / 2, 13, static_cast<float>(g_time * 12.0), kInk, kPaper);
    }
    drawText(g, std::to_wstring(pct) + L"%", RectF(bx + bw + 4, by - 6, 54, 26), 15, kInk, FontStyleBold, StringAlignmentFar, StringAlignmentCenter);
}

void layout()
{
    g_buttons.clear();
    g_buttons.push_back({ID_LANG_EN, RectF(724, 14, 70, 24), Button::Toggle, L"English", !g_pt});
    g_buttons.push_back({ID_LANG_PT, RectF(800, 14, 80, 24), Button::Toggle, L"Português", g_pt});
    const bool have = installed(), runner = fs::exists(runnerPath());
    if (g_busy)
        g_buttons.push_back({ID_CANCEL, RectF(466, 412, 396, 54), Button::Secondary, T(L"Cancel", L"Cancelar")});
    else
    {
        if (have && runner)
        {
            g_buttons.push_back({ID_PLAY, RectF(462, 406, 396, 66), Button::Primary, T(L"PLAY", L"JOGAR")});
            g_buttons.push_back({ID_INSTALL, RectF(462, 490, 128, 28), Button::Secondary, T(L"Reinstall...", L"Reinstalar...")});
            g_buttons.push_back({ID_SHORTCUT, RectF(596, 490, 140, 28), Button::Secondary, T(L"Desktop shortcut", L"Criar atalho")});
            g_buttons.push_back({ID_FOLDER, RectF(742, 490, 120, 28), Button::Secondary, T(L"Open folder", L"Abrir pasta")});
        }
        else
        {
            g_buttons.push_back({ID_INSTALL, RectF(462, 406, 396, 66), Button::Primary, T(L"INSTALL FROM ISO", L"INSTALAR DA ISO")});
            g_buttons.push_back({ID_FOLDER, RectF(742, 490, 120, 28), Button::Secondary, T(L"Open folder", L"Abrir pasta")});
        }
    }
}

void render(Graphics &out, int w, int h)
{
    if (!g_back || static_cast<int>(g_back->GetWidth()) != w || static_cast<int>(g_back->GetHeight()) != h)
    {
        g_back = std::make_unique<Bitmap>(w, h, PixelFormat32bppPARGB);
        Graphics b(g_back.get());
        b.SetSmoothingMode(SmoothingModeAntiAlias);
        b.SetTextRenderingHint(TextRenderingHintAntiAliasGridFit);
        b.ScaleTransform(g_scale, g_scale);
        drawBackground(b);
    }
    out.DrawImage(g_back.get(), 0, 0, w, h);
    out.SetSmoothingMode(SmoothingModeAntiAlias);
    out.SetTextRenderingHint(TextRenderingHintAntiAliasGridFit);
    out.ScaleTransform(g_scale, g_scale);
    const GraphicsState st = out.Save();
    const PointF sky[4] = {{474, 0}, {static_cast<float>(kW), 0}, {static_cast<float>(kW), static_cast<float>(kH)}, {392, static_cast<float>(kH)}};
    GraphicsPath sp;
    sp.AddPolygon(sky, 4);
    out.SetClip(&sp);
    for (int i = 0; i < 9; ++i) // red leaves in the wind
    {
        const double t = g_time * (14 + i % 4 * 5) + i * 137.0;
        const float x = static_cast<float>(kW + 30 - std::fmod(t * 1.7, kW - 360.0)), y = static_cast<float>(std::fmod(t + i * 71.0, kH + 60.0) - 30);
        const float gap = std::max(24.0f - y, y - 146.0f); // they fade out behind the title
        const int alpha = x < 455.0f ? 80 : static_cast<int>(std::clamp(gap / 24.0f, 0.0f, 1.0f) * 80.0f);
        leaf(out, x, y, 7.0f + i % 3 * 2, static_cast<float>(g_time * (20 + i * 5) + i * 60), Color(static_cast<BYTE>(alpha), 200, 70, 92));
    }
    out.Restore(st);
    drawText(out, T(L"Static recompilation for PC  -  v1.1", L"Recompilação estática para PC  -  v1.1"), RectF(472, 122, 390, 20), 13.5f, kMuted);
    drawSteps(out);
    drawScroll(out);
    for (const Button &b : g_buttons)
        drawButton(out, b);
    drawText(out, T(L"Uses your own disc: no game data comes with this program.", L"Usa o seu próprio disco: nenhum dado do jogo vem com o programa."), RectF(462, 530, 410, 18), 11, kMuted);
}

// ---- state -------------------------------------------------------------------------------------------------------
void redraw()
{
    if (g_wnd)
        InvalidateRect(g_wnd, nullptr, FALSE);
}

void setStatus(const std::wstring &s, bool err = false)
{
    g_status = s;
    g_error = err;
    redraw();
}

const wchar_t *phaseText(int phase)
{
    if (phase == 1)
        return T(L"Verifying every file of the disc...", L"Verificando todos os arquivos do disco...");
    return T(L"Installing the game...", L"Instalando o jogo...");
}

void refreshUi()
{
    if (g_busy)
        setStatus(phaseText(g_phase));
    else if (!fs::exists(runnerPath()))
        setStatus(T(L"ps2EntryRunner.exe was not found next to this program.", L"ps2EntryRunner.exe não foi encontrado ao lado deste programa."), true);
    else if (installed())
        setStatus(T(L"The game is installed. Believe it!", L"O jogo está instalado. Tô certo!"));
    else
        setStatus(T(L"Choose (or drop here) the ISO of your own disc: European PAL release, SLES-55605.",
                    L"Escolha (ou arraste aqui) a ISO do seu próprio disco: versão europeia PAL, SLES-55605."));
    layout();
    redraw();
}

void loadSettings()
{
    wchar_t b[32] = {};
    // the language: the game's settings, else the launcher's, else the system's
    b[0] = 0;
    GetPrivateProfileStringW(L"interface", L"language", L"", b, 32, settingsPath().c_str());
    if (!b[0])
        GetPrivateProfileStringW(L"interface", L"language", L"", b, 32, g_iniPath.c_str());
    g_pt = b[0] ? std::wstring(b) == L"pt" : PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_PORTUGUESE;
}

void saveLanguage()
{
    WritePrivateProfileStringW(L"interface", L"language", g_pt ? L"pt" : L"en", g_iniPath.c_str());
    if (installed())
        WritePrivateProfileStringW(L"interface", L"language", g_pt ? L"pt" : L"en", settingsPath().c_str());
}

void post(bool ok, const std::wstring &msg)
{
    PostMessageW(g_wnd, WM_APP_DONE, ok ? 1 : 0, reinterpret_cast<LPARAM>(new std::wstring(msg)));
}

// The installer's own messages (iso_install.h, hostfs_install.h, cvm_image.h, gunzip.h) are in English
std::wstring reason(const std::string &err)
{
    std::wstring s = widen(err);
    if (!g_pt)
        return s;
    static const wchar_t *const words[][2] = {
        {L"not a CVM file", L"não é um arquivo CVM"},
        {L"cannot read the CVM table of contents", L"não foi possível ler o índice do CVM"},
        {L"could not find the CVM password in the game executable", L"a senha do CVM não foi achada no executável do jogo"},
        {L"not a gzip file", L"não é um arquivo gzip"},
        {L"truncated gzip", L"gzip incompleto"},
        {L"corrupt deflate stream", L"dados compactados corrompidos"},
        {L"gzip CRC or size mismatch", L"CRC ou tamanho do gzip não confere"},
        {L"the disc has no DATA.CVM or executable", L"o disco não tem o DATA.CVM ou o executável"},
        {L"cannot read the game executable", L"não foi possível ler o executável do jogo"},
        {L"cannot read the DATA.CVM table of contents", L"não foi possível ler o índice do DATA.CVM"},
        {L"read error in directory", L"erro de leitura em uma pasta"},
        {L"disk full or write error in ", L"disco cheio ou erro de gravação em "},
        {L"read error in ", L"erro de leitura em "},
        {L"cannot decompress ", L"não foi possível descompactar "},
        {L"cannot write ", L"não foi possível gravar "},
        {L"cannot create ", L"não foi possível criar "},
        {L"cannot open file", L"não foi possível abrir o arquivo"},
        {L"not an ISO9660 image", L"não é uma imagem ISO9660"},
        {L"directory tree too deep or too large", L"pastas demais na imagem"},
        {L" not found in the image", L" não está na imagem"},
        {L"the disc has ", L"o disco tem "},
        {L" files, expected ", L" arquivos, o esperado são "},
        {L"missing file: ", L"falta o arquivo: "},
        {L"corrupt widescreen table", L"tabela do widescreen corrompida"},
        {L"wrong size: ", L"tamanho errado: "},
        {L"corrupted or modified file: ", L"arquivo corrompido ou modificado: "},
    };
    for (const auto &w : words)
        if (const size_t at = s.find(w[0]); at != std::wstring::npos)
            s.replace(at, wcslen(w[0]), w[1]);
    return s;
}

// The table of the widescreen copies, inside this program
const std::vector<uint8_t> &wideTable()
{
    static const std::vector<uint8_t> table = [] {
        std::vector<uint8_t> t;
        if (const HRSRC res = FindResourceW(nullptr, MAKEINTRESOURCEW(102), MAKEINTRESOURCEW(10) /*RT_RCDATA*/))
        {
            const auto *d = static_cast<const uint8_t *>(LockResource(LoadResource(nullptr, res)));
            t.assign(d, d + SizeofResource(nullptr, res));
        }
        return t;
    }();
    return table;
}

bool wideMissing()
{
    std::error_code ec;
    return !wideTable().empty() && fs::is_directory(g_gameDir / un5install::kRofsDir, ec) &&
           !un5install::wideIsCurrent(g_gameDir, un5install::widePatchId(wideTable()));
}

bool makeWide(std::string &err)
{
    return !wideMissing() || un5install::applyWidePatch(
                                 wideTable(), g_gameDir,
                                 [](uint64_t d, uint64_t t) {
                                     PostMessageW(g_wnd, WM_APP_PROGRESS, static_cast<WPARAM>(t ? d * 100 / t : 100), 4);
                                     return !g_cancelReq.load();
                                 },
                                 err);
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
            swprintf(buf, 320, T(L"Wrong disc: its program has CRC %08X (expected %08X). Use the European PAL version (SLES-55605).",
                                 L"Disco errado: o programa dele tem CRC %08X (esperado %08X). Use a versão europeia PAL (SLES-55605)."),
                     v.crc, kElfCrc);
        else
            swprintf(buf, 320, T(L"Cannot read the ISO: %ls", L"Não foi possível ler a ISO: %ls"), reason(v.error).c_str());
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
        post(false, g_cancelReq ? std::wstring(T(L"Cancelled.", L"Cancelado.")) : T(L"The ISO is not intact: ", L"A ISO não está íntegra: ") + reason(err));
        return;
    }
    PostMessageW(g_wnd, WM_APP_PROGRESS, 0, 2);
    InstallProgress prog;
    prog.cb = [](int phase, uint64_t d, uint64_t t) {
        PostMessageW(g_wnd, WM_APP_PROGRESS, static_cast<WPARAM>(t ? d * 100 / t : 100), phase + 1);
        return !g_cancelReq.load();
    };
    // Loose files (DATA.CVM extracted to DATA\ROFS) are the default; [install] hostfs=0 keeps DATA.CVM as on the disc.
    const bool hostfs = GetPrivateProfileIntW(L"install", L"hostfs", 1, g_iniPath.c_str()) != 0;
    g_hostfsInstall = hostfs;
    bool ok = hostfs ? installHostFs(img, files, g_gameDir, prog, err)
                           : extractAll(img, files, g_gameDir, [&](uint64_t d, uint64_t t) { return prog.cb(2, d, t); }, err);
    ok = ok && makeWide(err);
    if (!ok)
        post(false, g_cancelReq ? std::wstring(T(L"Cancelled.", L"Cancelado.")) : T(L"Installation failed: ", L"Falha na instalação: ") + reason(err));
    else
        post(true, T(L"Installation complete. Press Play!", L"Instalação concluída. Aperte Jogar!"));
}

void startInstall(const fs::path &iso)
{
    if (g_busy)
        return;
    if (g_worker.joinable())
        g_worker.join();
    g_busy = true;
    g_wideOnly = false;
    g_phase = 1;
    g_percent = 0;
    g_cancelReq = false;
    refreshUi();
    g_worker = std::thread(installWorker, iso);
}

void onInstall()
{
    wchar_t file[MAX_PATH] = {};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = g_wnd;
    ofn.lpstrFilter = g_pt ? L"Imagens de disco (*.iso;*.bin)\0*.iso;*.bin\0Todos os arquivos\0*.*\0" : L"Disc images (*.iso;*.bin)\0*.iso;*.bin\0All files\0*.*\0";
    ofn.lpstrFile = file;
    ofn.nMaxFile = MAX_PATH;
    ofn.lpstrTitle = T(L"Select the game's ISO", L"Selecione a ISO do jogo");
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_EXPLORER | OFN_NOCHANGEDIR;
    if (GetOpenFileNameW(&ofn))
        startInstall(fs::path(file));
}

void onPlay()
{
    static bool s_wideTried = false;
    if (!s_wideTried && wideMissing()) // installed by a version without these files, or with older ones
    {
        s_wideTried = true;
        if (g_worker.joinable())
            g_worker.join();
        g_busy = true;
        g_phase = 2;
        g_percent = 0;
        g_cancelReq = false;
        refreshUi();
        setStatus(phaseText(2));
        g_wideOnly = true;
        g_worker = std::thread([] {
            std::string err;
            makeWide(err); // the game runs without them too
            PostMessageW(g_wnd, WM_APP_DONE, 2, 0);
        });
        return;
    }
    saveLanguage();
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
        setStatus(T(L"Could not start ps2EntryRunner.exe.", L"Não foi possível iniciar o ps2EntryRunner.exe."), true);
}

void onShortcut()
{
    wchar_t self[MAX_PATH], desk[MAX_PATH];
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    bool ok = false;
    IShellLinkW *link = nullptr;
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_DESKTOPDIRECTORY, nullptr, 0, desk)) &&
        SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link))))
    {
        link->SetPath(self);
        link->SetWorkingDirectory(g_exeDir.c_str());
        IPersistFile *file = nullptr;
        if (SUCCEEDED(link->QueryInterface(IID_PPV_ARGS(&file))))
        {
            ok = SUCCEEDED(file->Save((fs::path(desk) / L"Ultimate Ninja 5.lnk").c_str(), TRUE));
            file->Release();
        }
        link->Release();
    }
    setStatus(ok ? T(L"Shortcut created on the desktop.", L"Atalho criado na área de trabalho.") : T(L"Could not create the shortcut.", L"Não foi possível criar o atalho."), !ok);
}

void command(int id)
{
    switch (id)
    {
    case ID_INSTALL: onInstall(); return;
    case ID_PLAY: onPlay(); return;
    case ID_CANCEL: g_cancelReq = true; return;
    case ID_SHORTCUT: onShortcut(); return;
    case ID_FOLDER: ShellExecuteW(g_wnd, L"open", g_exeDir.c_str(), nullptr, nullptr, SW_SHOWNORMAL); return;
    case ID_LANG_EN:
    case ID_LANG_PT:
        g_pt = id == ID_LANG_PT;
        saveLanguage();
        refreshUi();
        break;
    }
    layout();
    redraw();
}

int hit(LPARAM l)
{
    const PointF p(GET_X_LPARAM(l) / g_scale, GET_Y_LPARAM(l) / g_scale);
    for (const Button &b : g_buttons)
        if (b.r.Contains(p))
            return b.id;
    return ID_NONE;
}

// ---- main window -------------------------------------------------------------------------------------------------
LRESULT CALLBACK wndProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    switch (m)
    {
    case WM_ERASEBKGND:
        return 1;
    case WM_TIMER:
        g_time = GetTickCount64() / 1000.0;
        if (!IsIconic(h) && (g_busy || GetForegroundWindow() == h))
            redraw();
        return 0;
    case WM_PAINT:
    {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        RECT rc;
        GetClientRect(h, &rc);
        Bitmap bmp(rc.right, rc.bottom, PixelFormat32bppPARGB);
        {
            Graphics g(&bmp);
            render(g, rc.right, rc.bottom);
        }
        Graphics out(dc);
        out.DrawImage(&bmp, 0, 0);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_MOUSEMOVE:
    {
        const int id = hit(l);
        if (id != g_hot)
        {
            g_hot = id;
            redraw();
        }
        TRACKMOUSEEVENT t{sizeof(t), TME_LEAVE, h, 0};
        TrackMouseEvent(&t);
        return 0;
    }
    case WM_MOUSELEAVE:
        g_hot = ID_NONE;
        redraw();
        return 0;
    case WM_SETCURSOR:
        if (LOWORD(l) != HTCLIENT)
            break;
        SetCursor(LoadCursorW(nullptr, g_hot ? IDC_HAND : IDC_ARROW));
        return TRUE;
    case WM_LBUTTONDOWN:
        g_down = hit(l);
        SetCapture(h);
        redraw();
        return 0;
    case WM_LBUTTONUP:
    {
        const int id = hit(l), was = g_down;
        g_down = ID_NONE;
        ReleaseCapture();
        redraw();
        if (id && id == was)
            command(id);
        return 0;
    }
    case WM_KEYDOWN:
        if (w == VK_RETURN && !g_busy)
            command(installed() && fs::exists(runnerPath()) ? ID_PLAY : ID_INSTALL);
        else if (w == VK_ESCAPE && g_busy)
            command(ID_CANCEL);
        return 0;
    case WM_DROPFILES:
    {
        wchar_t file[MAX_PATH * 4] = {};
        const HDROP d = reinterpret_cast<HDROP>(w);
        if (DragQueryFileW(d, 0, file, static_cast<UINT>(std::size(file))))
            startInstall(fs::path(file));
        DragFinish(d);
        return 0;
    }
    case WM_APP_PROGRESS:
    {
        const int phase = static_cast<int>(l), pct = static_cast<int>(w);
        // Installing on one bar: the disc's files (25%), DATA.CVM (70%), the widescreen copies (5%). Without loose files
        // there is only phase 2; from Play there is only phase 4.
        if (phase == 2)
            g_percent = g_hostfsInstall ? pct * 25 / 100 : pct;
        else if (phase == 3)
            g_percent = 25 + pct * 70 / 100;
        else if (phase == 4)
            g_percent = g_wideOnly ? pct : 95 + pct * 5 / 100;
        else
            g_percent = pct;
        const int step = phase == 1 ? 1 : 2;
        if (g_busy && step != g_phase)
        {
            g_phase = step;
            setStatus(phaseText(phase));
        }
        redraw();
        return 0;
    }
    case WM_APP_DONE:
    {
        std::unique_ptr<std::wstring> msg(reinterpret_cast<std::wstring *>(l));
        if (g_worker.joinable())
            g_worker.join();
        g_busy = false;
        refreshUi();
        if (w == 2) // the files of 16:9 are made: go on to the game
        {
            if (!g_cancelReq)
                onPlay();
            return 0;
        }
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

std::unique_ptr<Bitmap> loadHero(HINSTANCE inst)
{
    const HRSRC res = FindResourceW(inst, MAKEINTRESOURCEW(101), MAKEINTRESOURCEW(10) /*RT_RCDATA*/);
    if (!res)
        return nullptr;
    const DWORD size = SizeofResource(inst, res);
    const HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, size);
    if (!mem)
        return nullptr;
    memcpy(GlobalLock(mem), LockResource(LoadResource(inst, res)), size);
    GlobalUnlock(mem);
    IStream *stream = nullptr;
    CreateStreamOnHGlobal(mem, TRUE, &stream);
    auto b = std::make_unique<Bitmap>(stream); // the stream lives as long as the picture
    return b->GetLastStatus() == Ok ? std::move(b) : nullptr;
}

// UN5Launcher --render <file.png> <en|pt> <none|busy|done|error>: the window as a picture, without opening it
int renderToFile(int argc, wchar_t **argv)
{
    g_pt = argc > 3 && !wcscmp(argv[3], L"pt");
    const std::wstring state = argc > 4 ? argv[4] : L"none";
    g_time = 12.3;
    if (state == L"none")
        g_gameDir = L"?";
    if (state == L"busy")
        g_busy = true, g_phase = 2, g_percent = 47;
    refreshUi();
    if (state == L"error")
        setStatus(T(L"The ISO is not intact: DATA.CVM", L"A ISO não está íntegra: DATA.CVM"), true);
    Bitmap out(static_cast<int>(kW * g_scale), static_cast<int>(kH * g_scale), PixelFormat32bppARGB);
    {
        Graphics g(&out);
        render(g, out.GetWidth(), out.GetHeight());
    }
    const CLSID png = {0x557cf406, 0x1a04, 0x11d3, {0x9a, 0x73, 0x00, 0x00, 0xf8, 0x1e, 0xf3, 0x2e}};
    return out.Save(argv[2], &png, nullptr) == Ok ? 0 : 1;
}
} // namespace

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int show)
{
    SetProcessDPIAware();
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    g_exeDir = fs::path(exe).parent_path();
    g_gameDir = g_exeDir / L"game";
    g_iniPath = g_exeDir / L"launcher.ini";
    loadSettings();

    HDC sdc = GetDC(nullptr);
    g_scale = GetDeviceCaps(sdc, LOGPIXELSX) / 96.0f;
    ReleaseDC(nullptr, sdc);

    GdiplusStartupInput gsi;
    ULONG_PTR token;
    GdiplusStartup(&token, &gsi, nullptr);
    g_hero = loadHero(inst);

    int argc = 0;
    wchar_t **argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv && argc > 2 && !wcscmp(argv[1], L"--render"))
    {
        const int r = renderToFile(argc, argv);
        ExitProcess(static_cast<UINT>(r));
    }

    WNDCLASSW wc{};
    wc.lpfnWndProc = wndProc;
    wc.hInstance = inst;
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = L"UN5Launcher";
    RegisterClassW(&wc);

    RECT r{0, 0, static_cast<LONG>(kW * g_scale), static_cast<LONG>(kH * g_scale)};
    const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    AdjustWindowRect(&r, style, FALSE);
    const int w = r.right - r.left, h = r.bottom - r.top;
    g_wnd = CreateWindowExW(0, wc.lpszClassName, L"Naruto Shippuden: Ultimate Ninja 5", style, (GetSystemMetrics(SM_CXSCREEN) - w) / 2,
                            (GetSystemMetrics(SM_CYSCREEN) - h) / 2, w, h, nullptr, nullptr, inst, nullptr);
    const BOOL dark = TRUE;
    DwmSetWindowAttribute(g_wnd, 20 /*DWMWA_USE_IMMERSIVE_DARK_MODE*/, &dark, sizeof(dark));
    DragAcceptFiles(g_wnd, TRUE);

    refreshUi();
    SetTimer(g_wnd, kTimer, 40, nullptr);
    ShowWindow(g_wnd, show);
    if (argv && argc == 2 && fs::is_regular_file(argv[1])) // an ISO dropped on the program's icon
        startInstall(fs::path(argv[1]));
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0)
    {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    g_back.reset();
    g_hero.reset();
    GdiplusShutdown(token);
    return 0;
}

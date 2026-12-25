// OSD de estatisticas no estilo do PCSX2 (F3, ou F1 > Video > Mostrar estatisticas): os mesmos blocos (canto de cima a
// direita: velocidade, GS, resolucao, hardware, CPU/GPU; embaixo a direita: patches e configuracoes; embaixo a
// esquerda: controles e texturas HD), com a fonte do OSD do PCSX2 (Roboto Mono Medium, embutida) e um fundo escuro
// meio transparente atras de cada bloco. Numeros atualizados a cada meio segundo.
#include "ps2_ui_lang.h"
#include "ps2_osd.h"
#include "ps2_video_settings.h"
#include "ps2_pad_config.h"
#include "runtime/gs/gs_texreplace.h"
#include "ps2_runtime.h"
#include "runtime/ee_scheduler.h"

#include "raylib.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <unordered_map>
#include <vector>

#include "ps2_osd_font.inc"

// ps2_runtime.cpp / EeScheduler.cpp / gs_cpu_backend.cpp
extern std::atomic<uint64_t> g_ps2GameFrames;
extern std::atomic<uint64_t> g_gsNewFramesTotal;
extern std::atomic<bool> g_ps2Widescreen;
extern std::atomic<bool> g_ps2HostVsync;
extern std::atomic<int> g_ps2DrawDist;
uint32_t ps2VBlankPeriodUs();
uint32_t ps2ForcedVideoMode();
bool ps2HostFsLayout();
// ps2_osd_win.cpp
struct Ps2OsdThreadTime
{
    std::string name;
    uint64_t cycles = 0;
    uint32_t tid = 0;
};
uint64_t ps2OsdTsc();
double ps2OsdGpuUtilization();
std::string ps2OsdCpuName();
uint32_t ps2OsdCurrentThreadId();
std::vector<Ps2OsdThreadTime> ps2OsdSampleThreads();

extern "C" __declspec(dllimport) const unsigned char *__stdcall glGetString(unsigned int name); // opengl32

std::atomic<bool> g_ps2OsdItems[kOsdItemCount] = {true, true, true, true, true, true, true, true, true,
                                                  true, true, true, true, true, true, true, true};

namespace
{
    struct ItemInfo
    {
        const char *key, *label, *labelPt;
    };
    constexpr ItemInfo kItems[kOsdItemCount] = {
        {"speed", "Speed percentage", "Porcentagem de velocidade"},
        {"fps", "FPS", "FPS"},
        {"vps", "VPS", "VPS"},
        {"resolution", "Resolution", "Resolução"},
        {"gs_stats", "GS statistics", "Estatísticas do GS"},
        {"cpu", "CPU usage", "Uso da CPU"},
        {"gpu", "GPU usage", "Uso da GPU"},
        {"indicators", "Status indicators", "Indicadores de status"},
        {"gpu_debug", "GPU debug information", "Informações de depuração da GPU"},
        {"gpu_pipeline", "GPU pipeline statistics", "Estatísticas do pipeline da GPU"},
        {"shaders", "Shader compilation", "Compilação de shaders"},
        {"hardware", "Hardware information", "Informações de hardware"},
        {"version", "Version", "Versão"},
        {"settings", "Settings", "Configurações"},
        {"fixes", "Fixes (patches)", "Correções (patches)"},
        {"inputs", "Inputs", "Entradas"},
        {"texreplace", "Texture replacement status", "Status da substituição de texturas"},
    };

    bool on(int item) { return g_ps2OsdItems[item].load(std::memory_order_relaxed); }

    // tempos entre flips do jogo (ns): o thread do jogo grava, o OSD le e zera
    std::atomic<int64_t> g_ftLast{0};
    std::atomic<uint64_t> g_ftMin{~0ull}, g_ftMax{0}, g_ftSum{0}, g_ftCount{0};

    struct Snapshot
    {
        double fps = 0, vps = 0, vpsAvg = 0, speed = 0, hz = 60;
        double ftMin = 0, ftAvg = 0, ftMax = 0;
        double draws = 0, verts = 0, batches = 0, uploads = 0, newTex = 0, downloads = 0, copies = 0;
        double gpuPct = 0, gpuMs = 0, vsi = 0, psi = 0;
        bool gpuValid = false, pipeValid = false;
        struct Cpu
        {
            const char *label;
            double pct, ms;
        };
        std::vector<Cpu> cpu;
        uint64_t texMB = 0, tgtMB = 0, texCount = 0, tgtCount = 0;
    };

    Font g_font{};
    int g_fontSize = 0;
    bool g_fontOk = false;

    void ensureFont(int size)
    {
        if (g_fontOk && size == g_fontSize)
            return;
        if (g_fontOk)
            UnloadFont(g_font);
        // ASCII + Latin-1 (acentos)
        std::vector<int> cps;
        for (int c = 32; c < 256; ++c)
            if (c < 127 || c >= 160)
                cps.push_back(c);
        g_font = LoadFontFromMemory(".ttf", kOsdFontTtf, static_cast<int>(sizeof(kOsdFontTtf)), size, cps.data(),
                                    static_cast<int>(cps.size()));
        g_fontOk = g_font.texture.id != 0;
        if (g_fontOk)
            SetTextureFilter(g_font.texture, TEXTURE_FILTER_BILINEAR);
        else
            g_font = GetFontDefault();
        g_fontSize = size;
    }

    float textWidth(const std::string &s) { return MeasureTextEx(g_font, s.c_str(), static_cast<float>(g_fontSize), 0.0f).x; }

    struct Line
    {
        std::string text;
        Color color;
    };

    // bloco de linhas com fundo escuro; align 0 = esquerda (x e a borda esquerda), 1 = direita (x e a borda direita)
    void drawBlock(const std::vector<Line> &lines, float x, float y, int align)
    {
        if (lines.empty())
            return;
        const float fs = static_cast<float>(g_fontSize);
        const float lh = std::floor(fs * 1.18f), pad = std::floor(fs * 0.45f);
        float w = 0.0f;
        for (const Line &l : lines)
            w = std::max(w, textWidth(l.text));
        const float bw = w + pad * 2.0f, bh = lh * static_cast<float>(lines.size()) + pad * 2.0f - (lh - fs);
        const float bx = align ? x - bw : x;
        DrawRectangleRounded(Rectangle{bx, y, bw, bh}, std::min(0.5f, pad * 2.0f / std::max(1.0f, std::min(bw, bh))), 6,
                             Color{0, 0, 0, 140});
        float ty = y + pad;
        for (const Line &l : lines)
        {
            const float tw = textWidth(l.text);
            const float tx = std::floor(align ? bx + bw - pad - tw : bx + pad);
            const Vector2 p{tx, std::floor(ty)};
            DrawTextEx(g_font, l.text.c_str(), Vector2{p.x + 1.0f, p.y + 1.0f}, fs, 0.0f, Color{0, 0, 0, 200});
            DrawTextEx(g_font, l.text.c_str(), p, fs, 0.0f, l.color);
            ty += lh;
        }
    }

    std::string fmt(const char *f, ...)
    {
        char buf[512];
        va_list ap;
        va_start(ap, f);
        std::vsnprintf(buf, sizeof(buf), f, ap);
        va_end(ap);
        return buf;
    }

    std::string siCount(double v) // 6.6612K / 72.046M, como o PCSX2
    {
        if (v >= 1e9)
            return fmt("%.3fG", v / 1e9);
        if (v >= 1e6)
            return fmt("%.3fM", v / 1e6);
        if (v >= 1e3)
            return fmt("%.3fK", v / 1e3);
        return fmt("%.0f", v);
    }

    const std::string &gpuName()
    {
        static const std::string s_name = []
        {
            const unsigned char *r = glGetString(0x1F01 /* GL_RENDERER */);
            std::string n = r ? reinterpret_cast<const char *>(r) : "GPU";
            const size_t slash = n.find('/');
            if (slash != std::string::npos)
                n.erase(slash);
            return n;
        }();
        return s_name;
    }

    const std::string &cpuName()
    {
        static const std::string s_name = ps2OsdCpuName();
        return s_name;
    }

    // nome da thread -> rotulo do OSD (as threads do emulador sem nome e as do driver ficam de fora)
    const char *threadLabel(const std::string &name, uint32_t tid, uint32_t mainTid)
    {
        if (name == "GameThread")
            return "EE";
        if (name == "GsThread")
            return "GS";
        if (name == "Vif1Thread")
            return "VU";
        if (name == "GifThread")
            return "GIF";
        if (tid == mainTid)
            return "Window";
        return nullptr;
    }

    Snapshot g_snap;
    bool g_snapValid = false;

    void sample(PS2Runtime *rt)
    {
        using clock = std::chrono::steady_clock;
        static clock::time_point s_t0 = clock::now();
        static uint64_t s_game0 = g_ps2GameFrames.load(), s_gs0 = g_gsNewFramesTotal.load(),
                        s_vsync0 = rt->eeScheduler().currentVSyncTick();
        static Ps2OsdGsCounters s_last;
        static std::unordered_map<uint32_t, uint64_t> s_thread0;
        static double s_vpsHist[10] = {};
        static int s_vpsN = 0;
        const auto now = clock::now();
        const double secs = std::chrono::duration<double>(now - s_t0).count();
        if (secs < 0.5 && g_snapValid)
            return;
        Snapshot s;
        const uint64_t game = g_ps2GameFrames.load(std::memory_order_relaxed);
        const uint64_t gs = g_gsNewFramesTotal.load(std::memory_order_relaxed);
        const uint64_t vsync = rt->eeScheduler().currentVSyncTick();
        const bool gameCounts = game != s_game0;
        const double frames = static_cast<double>(gameCounts ? game - s_game0 : gs - s_gs0);
        s.fps = frames / secs;
        s.vps = static_cast<double>(vsync - s_vsync0) / secs;
        s.hz = 1.0e6 / std::max<uint32_t>(1u, ps2VBlankPeriodUs());
        s.speed = s.vps * 100.0 / s.hz;
        s_vpsHist[s_vpsN++ % 10] = s.vps;
        const int n = std::min(s_vpsN, 10);
        for (int i = 0; i < n; ++i)
            s.vpsAvg += s_vpsHist[i] / n;

        const uint64_t ftN = g_ftCount.exchange(0);
        const uint64_t ftSum = g_ftSum.exchange(0), ftMin = g_ftMin.exchange(~0ull), ftMax = g_ftMax.exchange(0);
        if (ftN)
        {
            s.ftMin = ftMin / 1e6;
            s.ftMax = ftMax / 1e6;
            s.ftAvg = ftSum / 1e6 / ftN;
        }

        Ps2OsdGsCounters &c = ps2OsdGs();
        const double presents = static_cast<double>(std::max<uint64_t>(1u, c.presents.load() - s_last.presents.load()));
        auto per = [&](std::atomic<uint64_t> &now, std::atomic<uint64_t> &last)
        {
            const uint64_t a = now.load(std::memory_order_relaxed), b = last.load();
            last = a;
            return static_cast<double>(a - b);
        };
        s.draws = per(c.draws, s_last.draws) / presents;
        s.verts = per(c.verts, s_last.verts) / presents;
        s.batches = per(c.batches, s_last.batches) / presents;
        s.uploads = per(c.uploads, s_last.uploads) / presents;
        s.newTex = per(c.newTex, s_last.newTex) / presents;
        s.downloads = per(c.downloads, s_last.downloads) / presents;
        s.copies = per(c.copies, s_last.copies) / presents;
        per(c.uploadBytes, s_last.uploadBytes);
        per(c.shaderCompiles, s_last.shaderCompiles);
        s_last.presents = c.presents.load();
        const double gpuFrames = per(c.gpuFrames, s_last.gpuFrames), gpuNs = per(c.gpuNs, s_last.gpuNs);
        const double vsi = per(c.vsInv, s_last.vsInv), psi = per(c.psInv, s_last.psInv);
        (void)gpuNs;
        // utilizacao do motor 3D do processo (como o Gerenciador de Tarefas); ms = a fracao do tempo de cada quadro
        if (on(kOsdGpu))
        {
            const double util = ps2OsdGpuUtilization();
            s.gpuValid = util >= 0.0;
            if (s.gpuValid)
            {
                s.gpuPct = util;
                s.gpuMs = frames > 0 ? util / 100.0 * secs * 1000.0 / frames : 0.0;
            }
        }
        // com PS2_GL_STATS=1 as consultas de pipeline vem sem a de tempo (pipeFrames)
        const double pipeFrames = gpuFrames; // gpuFrames = presents com consultas fechadas
        s.pipeValid = c.pipeStats.load() && pipeFrames > 0;
        if (s.pipeValid)
        {
            s.vsi = vsi / pipeFrames;
            s.psi = psi / pipeFrames;
        }
        s.texMB = c.texBytes.load() >> 20;
        s.tgtMB = c.targetBytes.load() >> 20;
        s.texCount = c.texCount.load();
        s.tgtCount = c.targetCount.load();

        if (on(kOsdCpu))
        {
            static const uint32_t s_mainTid = ps2OsdCurrentThreadId();
            static uint64_t s_tsc0 = 0;
            const uint64_t tsc = ps2OsdTsc();
            const double cyclesPerSec = s_tsc0 && tsc > s_tsc0 ? (tsc - s_tsc0) / secs : 0.0;
            s_tsc0 = tsc;
            const double perFrame = std::max(1.0, frames);
            static const char *kOrder[] = {"EE", "GS", "VU", "GIF", "Window"};
            double pct[5] = {}, ms[5] = {};
            bool seen[5] = {};
            std::unordered_map<uint32_t, uint64_t> next;
            for (const Ps2OsdThreadTime &t : ps2OsdSampleThreads())
            {
                next[t.tid] = t.cycles;
                const char *label = threadLabel(t.name, t.tid, s_mainTid);
                if (!label)
                    continue;
                auto it = s_thread0.find(t.tid);
                const uint64_t dc = it != s_thread0.end() && t.cycles >= it->second ? t.cycles - it->second : 0u;
                const double d = cyclesPerSec > 0.0 ? dc / cyclesPerSec * 1e9 : 0.0; // ns
                for (int i = 0; i < 5; ++i)
                    if (std::string(kOrder[i]) == label)
                    {
                        pct[i] += d / 1e9 / secs * 100.0;
                        ms[i] += d / 1e6 / perFrame;
                        seen[i] = true;
                    }
            }
            s_thread0.swap(next);
            for (int i = 0; i < 5; ++i)
                if (seen[i])
                    s.cpu.push_back({kOrder[i], std::min(100.0, pct[i]), ms[i]});
        }

        s_t0 = now;
        s_game0 = game;
        s_gs0 = gs;
        s_vsync0 = vsync;
        g_snap = std::move(s);
        g_snapValid = true;
    }

    const char *padButtonShort(uint16_t mask)
    {
        switch (mask)
        {
        case 1u << 4: return ps2Tr("Up", "Cima");
        case 1u << 6: return ps2Tr("Down", "Baixo");
        case 1u << 7: return ps2Tr("Left", "Esq");
        case 1u << 5: return ps2Tr("Right", "Dir");
        case 1u << 14: return "X";
        case 1u << 13: return "O";
        case 1u << 15: return ps2Tr("Square", "Quadrado");
        case 1u << 12: return ps2Tr("Triangle", "Triangulo");
        case 1u << 10: return "L1";
        case 1u << 11: return "R1";
        case 1u << 8: return "L2";
        case 1u << 9: return "R2";
        case 1u << 1: return "L3";
        case 1u << 2: return "R3";
        case 1u << 0: return "Select";
        case 1u << 3: return "Start";
        default: return "?";
        }
    }
}

const char *ps2OsdItemKey(int item) { return item >= 0 && item < kOsdItemCount ? kItems[item].key : ""; }
const char *ps2OsdItemLabel(int item) { return item >= 0 && item < kOsdItemCount ? ps2Tr(kItems[item].label, kItems[item].labelPt) : ""; }

std::atomic<void (*)()> g_ps2OsdGsIdleFn{nullptr};
void ps2OsdGsIdle()
{
    if (void (*fn)() = g_ps2OsdGsIdleFn.load(std::memory_order_relaxed))
        fn();
}

Ps2OsdGsCounters &ps2OsdGs()
{
    static Ps2OsdGsCounters s_c;
    return s_c;
}

bool ps2OsdWantGpu()
{
    return g_ps2ShowFps.load(std::memory_order_relaxed) && on(kOsdGpuPipe); // o uso da GPU vem do Windows
}

bool ps2OsdWantPipe()
{
    return g_ps2ShowFps.load(std::memory_order_relaxed) && on(kOsdGpuPipe);
}

void ps2OsdNoteFrame()
{
    const int64_t now = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    const int64_t last = g_ftLast.exchange(now, std::memory_order_relaxed);
    if (!last || now <= last)
        return;
    const uint64_t d = static_cast<uint64_t>(now - last);
    if (d > 1000000000ull) // pausa / carregamento: fora da conta
        return;
    g_ftSum.fetch_add(d, std::memory_order_relaxed);
    g_ftCount.fetch_add(1u, std::memory_order_relaxed);
    for (uint64_t m = g_ftMin.load(std::memory_order_relaxed); d < m && !g_ftMin.compare_exchange_weak(m, d);)
    {
    }
    for (uint64_t m = g_ftMax.load(std::memory_order_relaxed); d > m && !g_ftMax.compare_exchange_weak(m, d);)
    {
    }
}

void ps2OsdDraw(PS2Runtime *rt, int presentW, int presentH, bool paused)
{
    static const bool s_init = []
    {
        const char *e = std::getenv("PS2_FPS_OVERLAY");
        if (e && e[0] == '0')
            g_ps2ShowFps = false;
        return true;
    }();
    (void)s_init;
    if (IsKeyPressed(KEY_F3))
        g_ps2ShowFps = !g_ps2ShowFps.load();
    // a amostragem continua com o OSD desligado (barata) para os numeros ja estarem certos quando ligar
    sample(rt);
    if (!g_ps2ShowFps.load(std::memory_order_relaxed))
        return;

    const int sh = GetScreenHeight(), sw = GetScreenWidth();
    ensureFont(std::clamp(sh / 60, 12, 40));
    const Snapshot &s = g_snap;
    const Ps2VideoSettings &vs = ps2VideoSettings();
    const Color white{255, 255, 255, 255}, yellow{255, 210, 80, 255}, grey{200, 200, 200, 255};
    const float margin = std::floor(static_cast<float>(g_fontSize) * 0.6f);
    const uint32_t mode = ps2ForcedVideoMode();
    const char *modeName = mode == 3u ? "PAL" : "NTSC";

    // ---- canto de cima, a direita
    std::vector<Line> tr;
    if (on(kOsdIndicators) && paused)
        tr.push_back({ps2Tr("|| PAUSED  (P goes on, F7 steps 1 vsync)", "|| PAUSADO  (P continua, F7 avanca 1 vsync)"), yellow});
    {
        std::string l;
        auto sep = [&l] { if (!l.empty()) l += " | "; };
        if (on(kOsdFps))
            l += fmt("FPS: %.2f", s.fps);
        if (on(kOsdVps))
        {
            sep();
            l += fmt("VPS: %.2f (Avg. %.2f)", s.vps, s.vpsAvg);
        }
        if (on(kOsdSpeed))
        {
            sep();
            l += fmt("Speed: %.0f%% (T: 100%%)", s.speed);
        }
        if (on(kOsdVersion))
        {
            sep();
            l += "PS2Recomp " __DATE__;
        }
        if (!l.empty())
            tr.push_back({l, white});
    }
    if (on(kOsdGsStats))
        tr.push_back({fmt("OpenGL HW | %.0f VTX | %.0f DRW | %.0f LOTE | %.0f TEX | %.0f UP | %.0f RB | %.0f CP", s.verts, s.draws,
                          s.batches, s.newTex, s.uploads, s.downloads, s.copies),
                      white});
    if (on(kOsdGpuDebug))
        tr.push_back({fmt("TEX: %llu MB (%llu) | TGT: %llu MB (%llu) | Scale: %dx", (unsigned long long)s.texMB,
                          (unsigned long long)s.texCount, (unsigned long long)s.tgtMB, (unsigned long long)s.tgtCount,
                          vs.activeScale.load()),
                      white});
    if (on(kOsdGsStats))
        tr.push_back({fmt("Min: %.2fms | Avg: %.2fms | Max: %.2fms", s.ftMin, s.ftAvg, s.ftMax), white});
    if (on(kOsdResolution))
        tr.push_back({fmt("%dx%d %s %.0f Hz", presentW, presentH, modeName, s.hz), white});
    if (on(kOsdHardware))
    {
        tr.push_back({"CPU: " + cpuName(), white});
        tr.push_back({"GPU: " + gpuName(), white});
    }
    if (on(kOsdCpu))
        for (const Snapshot::Cpu &c : s.cpu)
            tr.push_back({fmt("%s: %.1f%% (%.2fms)", std::strcmp(c.label, "Window") ? c.label : ps2Tr("Window", "Janela"), c.pct, c.ms), white});
    if (on(kOsdGpu))
        tr.push_back({s.gpuValid ? fmt("GPU: %.1f%% (%.2fms)", s.gpuPct, s.gpuMs) : std::string("GPU: --"), white});
    if (on(kOsdGpuPipe) && s.pipeValid)
        tr.push_back({"VSI: " + siCount(s.vsi) + " | PSI: " + siCount(s.psi), white});
    if (on(kOsdShaders))
    {
        static uint64_t s_lastCompiles = 0;
        static double s_until = 0.0;
        const uint64_t n = ps2OsdGs().shaderCompiles.load();
        if (n != s_lastCompiles)
        {
            s_lastCompiles = n;
            s_until = GetTime() + 2.0;
        }
        if (GetTime() < s_until)
            tr.push_back({fmt("Compilando shaders... (%llu)", (unsigned long long)n), yellow});
    }
    drawBlock(tr, static_cast<float>(sw) - margin, margin, 1);

    // ---- canto de baixo, a direita: patches e configuracoes
    std::vector<Line> br;
    if (on(kOsdFixes))
    {
        std::string l = "Patches:";
        l += mode == 2u ? " NTSCMode" : " PAL";
        if (mode == 2u && vs.fps.load() > 30)
            l += fmt(" | %d FPS", vs.fps.load());
        if (g_ps2Widescreen.load())
            l += " | Widescreen";
        if (ps2HostFsLayout())
            l += " | HostFS";
        br.push_back({l, grey});
    }
    if (on(kOsdSettings))
    {
        const int aspect = vs.aspect.load();
        std::string l = fmt("%s | FPS=%d | IR=%d | AR=%s | %s | VSYNC=%d | HD=%d | DD=%dx", modeName,
                            vs.activeFps.load() > 0 ? vs.activeFps.load() : vs.fps.load(), vs.activeScale.load(),
                            aspect == kPs2Aspect16x9 ? "16:9" : aspect == kPs2AspectStretch ? ps2Tr("Stretch", "Esticar") : "4:3",
                            vs.linearFilter.load() ? "Bilinear" : "Nearest", g_ps2HostVsync.load() ? 1 : 0,
                            ps2TexReplaceSettings().replace.load() ? 1 : 0, g_ps2DrawDist.load());
        br.push_back({l, grey});
    }
    if (!br.empty())
    {
        const float fs = static_cast<float>(g_fontSize);
        const float h = std::floor(fs * 1.18f) * br.size() + std::floor(fs * 0.45f) * 2.0f - (std::floor(fs * 1.18f) - fs);
        drawBlock(br, static_cast<float>(sw) - margin, static_cast<float>(sh) - margin - h, 1);
    }

    // ---- canto de baixo, a esquerda: controles e texturas HD
    std::vector<Line> bl;
    if (on(kOsdTexReplace) && ps2TexReplaceSettings().replace.load())
        bl.push_back({fmt("Texturas HD: %zu no pacote, %llu trocadas", ps2texrep::indexedCount(),
                          (unsigned long long)ps2texrep::replacedCount()),
                      grey});
    if (on(kOsdInputs))
    {
        for (int p = 0; p < kPadPlayers; ++p)
        {
            const Ps2PadSample pad = ps2PadConfigPoll(p, true);
            std::string l = fmt("P%d |", p + 1);
            bool any = false;
            static const uint16_t kOrder[] = {1u << 4, 1u << 6, 1u << 7, 1u << 5, 1u << 14, 1u << 13, 1u << 15, 1u << 12,
                                              1u << 10, 1u << 11, 1u << 8, 1u << 9, 1u << 1, 1u << 2, 1u << 0, 1u << 3};
            for (uint16_t m : kOrder)
                if (!(pad.buttons & m))
                {
                    l += " ";
                    l += padButtonShort(m);
                    any = true;
                }
            auto axis = [](uint8_t v) { return (static_cast<int>(v) - 128) / 127.0f; };
            if (pad.lx != 0x80 || pad.ly != 0x80)
            {
                l += fmt(" | L %+.2f %+.2f", axis(pad.lx), axis(pad.ly));
                any = true;
            }
            if (pad.rx != 0x80 || pad.ry != 0x80)
            {
                l += fmt(" | R %+.2f %+.2f", axis(pad.rx), axis(pad.ry));
                any = true;
            }
            if (p == 0 || any)
                bl.push_back({l, white});
        }
    }
    if (!bl.empty())
    {
        const float fs = static_cast<float>(g_fontSize);
        const float h = std::floor(fs * 1.18f) * bl.size() + std::floor(fs * 0.45f) * 2.0f - (std::floor(fs * 1.18f) - fs);
        drawBlock(bl, margin, static_cast<float>(sh) - margin - h, 0);
    }
}

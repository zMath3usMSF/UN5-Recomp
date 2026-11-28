#include "runtime/gs/gs_trace.h"
#include "runtime/gs/gs_types.h"
#include "runtime/ps2_memory.h"

#include <algorithm>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

namespace GsTrace
{
    namespace
    {
        int levelFromEnv()
        {
            const char *e = std::getenv("PS2_GS_TRACE");
            if (e && (std::strcmp(e, "lite") == 0 || std::strcmp(e, "leve") == 0))
                return 2;
            if (e && e[0] && e[0] != '0')
                return 1;
            const char *at = std::getenv("PS2_GS_TRACE_AT");
            return (at && at[0]) ? 1 : 0;
        }
    }

    std::atomic<int> g_level{levelFromEnv()};
    std::atomic<bool> g_liteBusy{false};

    namespace
    {
        using Clock = std::chrono::steady_clock;

        const char *kPrimNames[8] = {"POINT", "LINE", "LSTRIP", "TRI", "TSTRIP", "TFAN", "SPRITE", "RESERV7"};

        const char *regName(uint8_t a)
        {
            switch (a)
            {
            case 0x00: return "PRIM";
            case 0x01: return "RGBAQ";
            case 0x02: return "ST";
            case 0x03: return "UV";
            case 0x04: return "XYZF2";
            case 0x05: return "XYZ2";
            case 0x06: return "TEX0_1";
            case 0x07: return "TEX0_2";
            case 0x08: return "CLAMP_1";
            case 0x09: return "CLAMP_2";
            case 0x0A: return "FOG";
            case 0x0C: return "XYZF3";
            case 0x0D: return "XYZ3";
            case 0x14: return "TEX1_1";
            case 0x15: return "TEX1_2";
            case 0x16: return "TEX2_1";
            case 0x17: return "TEX2_2";
            case 0x18: return "XYOFFSET_1";
            case 0x19: return "XYOFFSET_2";
            case 0x1A: return "PRMODECONT";
            case 0x1B: return "PRMODE";
            case 0x1C: return "TEXCLUT";
            case 0x22: return "SCANMSK";
            case 0x34: return "MIPTBP1_1";
            case 0x35: return "MIPTBP1_2";
            case 0x36: return "MIPTBP2_1";
            case 0x37: return "MIPTBP2_2";
            case 0x3B: return "TEXA";
            case 0x3D: return "FOGCOL";
            case 0x3F: return "TEXFLUSH";
            case 0x40: return "SCISSOR_1";
            case 0x41: return "SCISSOR_2";
            case 0x42: return "ALPHA_1";
            case 0x43: return "ALPHA_2";
            case 0x44: return "DIMX";
            case 0x45: return "DTHE";
            case 0x46: return "COLCLAMP";
            case 0x47: return "TEST_1";
            case 0x48: return "TEST_2";
            case 0x49: return "PABE";
            case 0x4A: return "FBA_1";
            case 0x4B: return "FBA_2";
            case 0x4C: return "FRAME_1";
            case 0x4D: return "FRAME_2";
            case 0x4E: return "ZBUF_1";
            case 0x4F: return "ZBUF_2";
            case 0x50: return "BITBLTBUF";
            case 0x51: return "TRXPOS";
            case 0x52: return "TRXREG";
            case 0x53: return "TRXDIR";
            case 0x54: return "HWREG";
            case 0x60: return "SIGNAL";
            case 0x61: return "FINISH";
            case 0x62: return "LABEL";
            default: return nullptr;
            }
        }

        bool knownTexPsm(uint32_t psm)
        {
            switch (psm)
            {
            case GS_PSM_CT32: case GS_PSM_CT24: case GS_PSM_CT16: case GS_PSM_CT16S:
            case GS_PSM_T8: case GS_PSM_T4: case GS_PSM_T8H: case GS_PSM_T4HL: case GS_PSM_T4HH:
            case GS_PSM_Z32: case GS_PSM_Z24: case GS_PSM_Z16: case GS_PSM_Z16S:
                return true;
            default:
                return false;
            }
        }

        bool knownFramePsm(uint32_t psm)
        {
            switch (psm)
            {
            case GS_PSM_CT32: case GS_PSM_CT24: case GS_PSM_CT16: case GS_PSM_CT16S:
            case GS_PSM_Z32: case GS_PSM_Z24: case GS_PSM_Z16: case GS_PSM_Z16S:
                return true;
            default:
                return false;
            }
        }

        uint32_t psmBits(uint32_t psm)
        {
            switch (psm)
            {
            case GS_PSM_CT32: case GS_PSM_Z32: case GS_PSM_T8H: case GS_PSM_T4HL: case GS_PSM_T4HH: return 32u;
            case GS_PSM_CT24: case GS_PSM_Z24: return 32u;
            case GS_PSM_CT16: case GS_PSM_CT16S: case GS_PSM_Z16: case GS_PSM_Z16S: return 16u;
            case GS_PSM_T8: return 8u;
            case GS_PSM_T4: return 4u;
            default: return 32u;
            }
        }

        // Grupo de desenho: o que e desenhado (alvo, textura, tipo) sem as coordenadas. Usado para achar
        // coisas que somem em um quadro e voltam no seguinte.
        struct Group
        {
            uint32_t prims = 0;
            uint64_t area = 0;
            std::string example;
        };

        struct VuProg
        {
            uint32_t runs = 0;
            uint64_t cycles = 0;
            uint32_t xgkicks = 0;
            uint64_t ns = 0;
            uint32_t interp = 0;
            uint32_t budget = 0;
        };

        struct Upload
        {
            uint32_t dbp = 0, endBlock = 0, psm = 0;
        };

        struct Frame
        {
            uint32_t packets[6] = {};
            uint64_t packetBytes = 0;
            uint32_t tags[4] = {};
            uint32_t prims[8] = {};
            uint32_t texPrims = 0, abePrims = 0;
            uint64_t area = 0;
            uint32_t xfers = 0, xferDir[4] = {};
            uint64_t imageBytes = 0;
            uint32_t cluts = 0, texFlushes = 0;
            uint32_t vuRuns = 0, vuJit = 0, vuInterp = 0, vuXgkick = 0;
            uint64_t vuCycles = 0, vuNs = 0, vuNetNs = 0, gifNs = 0, queueWaitNs = 0;
            uint32_t queueWaits = 0;
            uint32_t dmaChains = 0, dmaTagsMax = 0;
            uint32_t reorders = 0, path3Masked = 0, issues = 0;
            std::map<uint32_t, uint32_t> targets; // FRAME.fbp -> primitivas
            std::map<uint64_t, Group> groups;
            std::map<uint32_t, VuProg> vu;        // pc inicial
            std::vector<Upload> uploads;
            Clock::time_point start{};
            uint64_t vsyncStart = 0;
            bool any = false;
        };

        struct Issue
        {
            uint64_t count = 0;
            std::string first;
        };

        struct State
        {
            std::mutex mutex;
            bool initialized = false;
            std::string dir = "gs_trace";
            Clock::time_point t0 = Clock::now();

            Frame frame;
            uint64_t frameIndex = 0;
            std::vector<std::map<uint64_t, Group>> history; // grupos dos ultimos quadros (mais novo no fim)
            std::FILE *framesFile = nullptr;
            std::FILE *flickerFile = nullptr;
            uint32_t flickerLines = 0;

            // fronteira de quadro
            bool drewDisplay = false;
            uint64_t lastDispfb1 = ~0ull, lastDispfb2 = ~0ull;
            uint32_t displayFbp1 = ~0u, displayFbp2 = ~0u;
            uint64_t vsyncNow = 0;

            // pacote atual
            int path = -1;
            uint64_t packetSeq = 0;
            Clock::time_point packetStart{};
            uint32_t packetDepth = 0;

            // captura completa
            std::FILE *capture = nullptr;
            uint32_t captureFramesLeft = 0;
            bool captureArmed = false;
            uint32_t captureCount = 0;
            std::string pendingShot; // imagem da tela da captura atual, ainda nao gravada
            uint32_t captureFrames = 4;
            std::vector<double> captureAt;
            size_t captureAtNext = 0;
            int64_t lastKeyPollMs = 0;
            bool keyWasDown = false;

            // nao tratado
            std::map<std::string, Issue> issues;
            Clock::time_point lastIssueDump{};

            // linha por segundo
            Clock::time_point secStart = Clock::now();
            uint32_t secFrames = 0;
            uint64_t secPrims = 0, secVuRuns = 0, secVuNs = 0, secGifNs = 0, secVuInterp = 0;
            uint32_t secFlicker = 0;
            uint64_t secQueueNs = 0, secVuNetNs = 0;
        };

        State &S()
        {
            static State s;
            return s;
        }

        double nowSecs(const State &s)
        {
            return std::chrono::duration<double>(Clock::now() - s.t0).count();
        }

        std::FILE *openOut(State &s, const char *name, const char *mode)
        {
            std::error_code ec;
            std::filesystem::create_directories(s.dir, ec);
            return std::fopen((s.dir + "/" + name).c_str(), mode);
        }

        void initUnlocked(State &s)
        {
            if (s.initialized)
                return;
            s.initialized = true;
            if (const char *d = std::getenv("PS2_GS_TRACE_DIR"); d && d[0])
                s.dir = d;
            if (const char *n = std::getenv("PS2_GS_TRACE_FRAMES"); n && n[0])
                s.captureFrames = std::max(1, std::atoi(n));
            for (const char *p = std::getenv("PS2_GS_TRACE_AT"); p && *p;)
            {
                char *end = nullptr;
                const double v = std::strtod(p, &end);
                if (end == p)
                    break;
                s.captureAt.push_back(v);
                p = (*end == ',') ? end + 1 : end;
            }
            std::sort(s.captureAt.begin(), s.captureAt.end());
            s.framesFile = openOut(s, "quadros.txt", "w");
            s.flickerFile = openOut(s, "piscadas.txt", "w");
            if (s.framesFile)
                std::fprintf(s.framesFile,
                             "# um quadro do jogo por linha (fronteira: primeiro desenho fora do buffer exibido depois de desenhar nele,\n"
                             "# ou troca de DISPFB). pac=pacotes por caminho (p1 VU1, p2 VIF1, p3 GIF, p3n GIF sem arbitro),\n"
                             "# prims por tipo, vu1 por programa (pc:execucoes/ciclos/xgkick, i=interpretado), alvos FRAME.fbp:prims.\n");
            s.frame.start = Clock::now();
            std::fprintf(stderr, "[GS trace] ligado: saida em %s/ (F11 grava %u quadros completos)\n", s.dir.c_str(), s.captureFrames);
        }

        void cap(State &s, const char *fmt, ...)
        {
            if (!s.capture)
                return;
            va_list ap;
            va_start(ap, fmt);
            std::vfprintf(s.capture, fmt, ap);
            va_end(ap);
        }

        void noteUnlocked(State &s, const std::string &key, const std::string &text)
        {
            Issue &is = s.issues[key];
            if (is.count++ == 0u)
            {
                is.first = text;
                std::fprintf(stderr, "[GS trace] NAO TRATADO (%s): %s  [quadro %llu]\n", key.c_str(), text.c_str(),
                             static_cast<unsigned long long>(s.frameIndex));
            }
            ++s.frame.issues;
            cap(s, "  !! NAO TRATADO (%s): %s\n", key.c_str(), text.c_str());
        }

        void dumpIssuesUnlocked(State &s)
        {
            std::FILE *f = openOut(s, "nao_tratado.txt", "w");
            if (!f)
                return;
            std::vector<std::pair<std::string, const Issue *>> v;
            for (const auto &kv : s.issues)
                v.emplace_back(kv.first, &kv.second);
            std::sort(v.begin(), v.end(), [](const auto &a, const auto &b) { return a.second->count > b.second->count; });
            std::fprintf(f, "# o que a emulacao da GS/VU1 nao trata, ate o quadro %llu (t=%.1fs). contagem | chave | primeira ocorrencia\n",
                         static_cast<unsigned long long>(s.frameIndex), nowSecs(s));
            for (const auto &e : v)
                std::fprintf(f, "%10llu | %s | %s\n", static_cast<unsigned long long>(e.second->count), e.first.c_str(), e.second->first.c_str());
            std::fclose(f);
        }

        void startCaptureUnlocked(State &s)
        {
            char name[64];
            std::snprintf(name, sizeof(name), "captura_%u.txt", s.captureCount);
            s.pendingShot = s.dir + "/captura_" + std::to_string(s.captureCount) + ".png";
            ++s.captureCount;
            s.capture = openOut(s, name, "w");
            s.captureFramesLeft = s.captureFrames;
            s.captureArmed = false;
            std::fprintf(stderr, "[GS trace] gravando %u quadros em %s/%s (quadro %llu)\n", s.captureFrames, s.dir.c_str(), name,
                         static_cast<unsigned long long>(s.frameIndex));
            cap(s, "# captura completa: cada pacote GIF (caminho, tamanho), tags, registradores, primitivas (coordenadas ja sem o\n"
                   "# XYOFFSET), transferencias e execucoes do VU1, na ordem em que a GS recebe. t=%.3fs\n",
                nowSecs(s));
        }

        std::string groupDesc(const GSPrimitiveBatch &b, int path)
        {
            const GSDrawState &st = b.state;
            const GSContext &c = st.context;
            char buf[256];
            if (st.prim.tme)
                std::snprintf(buf, sizeof(buf), "p%d %s ctx%d fb=%u psm=0x%x tex tbp=%u psm=0x%x %ux%u cbp=%u abe=%d",
                              path, kPrimNames[st.prim.type & 7u], st.prim.ctxt ? 1 : 0, c.frame.fbp, c.frame.psm, c.tex0.tbp0,
                              c.tex0.psm, 1u << c.tex0.tw, 1u << c.tex0.th, c.tex0.cbp, st.prim.abe ? 1 : 0);
            else
                std::snprintf(buf, sizeof(buf), "p%d %s ctx%d fb=%u psm=0x%x sem textura abe=%d", path,
                              kPrimNames[st.prim.type & 7u], st.prim.ctxt ? 1 : 0, c.frame.fbp, c.frame.psm, st.prim.abe ? 1 : 0);
            return buf;
        }

        void endFrameUnlocked(State &s, const char *why)
        {
            Frame &f = s.frame;
            if (!f.any)
            {
                f.start = Clock::now();
                f.vsyncStart = s.vsyncNow;
                return;
            }
            const auto now = Clock::now();
            const double ms = std::chrono::duration<double, std::milli>(now - f.start).count();

            // grupos que estavam dois quadros atras, sumiram no anterior e voltaram agora (ou o contrario)
            uint32_t flicker = 0;
            if (s.history.size() >= 2u)
            {
                const auto &prev = s.history[s.history.size() - 1u];
                const auto &prev2 = s.history[s.history.size() - 2u];
                for (const auto &kv : f.groups)
                {
                    if (prev2.count(kv.first) && !prev.count(kv.first))
                    {
                        ++flicker;
                        if (s.flickerFile && s.flickerLines < 4000u)
                        {
                            ++s.flickerLines;
                            std::fprintf(s.flickerFile, "q=%llu SUMIU no quadro anterior e voltou: (prims=%u area=%llu) ex: %s\n",
                                         static_cast<unsigned long long>(s.frameIndex), kv.second.prims, static_cast<unsigned long long>(kv.second.area), kv.second.example.c_str());
                        }
                    }
                }
                for (const auto &kv : prev)
                {
                    if (prev2.count(kv.first) && !f.groups.count(kv.first))
                        continue; // sumiu agora; se voltar no proximo, aparece acima
                    if (!prev2.count(kv.first) && !f.groups.count(kv.first) && kv.second.prims > 0u)
                    {
                        ++flicker;
                        if (s.flickerFile && s.flickerLines < 4000u)
                        {
                            ++s.flickerLines;
                            std::fprintf(s.flickerFile, "q=%llu APARECEU SO no quadro anterior: (prims=%u area=%llu) ex: %s\n",
                                         static_cast<unsigned long long>(s.frameIndex), kv.second.prims,
                                         static_cast<unsigned long long>(kv.second.area), kv.second.example.c_str());
                        }
                    }
                }
            }

            if (s.framesFile)
            {
                std::string targets, vu;
                char tmp[96];
                for (const auto &kv : f.targets)
                {
                    std::snprintf(tmp, sizeof(tmp), " %u:%u", kv.first, kv.second);
                    targets += tmp;
                }
                std::vector<std::pair<uint32_t, const VuProg *>> progs;
                for (const auto &kv : f.vu)
                    progs.emplace_back(kv.first, &kv.second);
                std::sort(progs.begin(), progs.end(), [](const auto &a, const auto &b) { return a.second->ns > b.second->ns; });
                for (size_t i = 0; i < progs.size() && i < 6u; ++i)
                {
                    const VuProg &p = *progs[i].second;
                    std::snprintf(tmp, sizeof(tmp), " %x:%u/%lluk/%u%s%s/%.2fms", progs[i].first, p.runs,
                                  static_cast<unsigned long long>(p.cycles / 1000u), p.xgkicks, p.interp ? "/i" : "",
                                  p.budget ? "/ESTOUROU" : "", p.ns / 1e6);
                    vu += tmp;
                }
                std::fprintf(s.framesFile,
                             "q=%llu t=%.3fs dur=%.1fms vs=%llu fim=%s | pac p1=%u p2=%u p3=%u p3n=%u ?=%u (%lluKB) tags P%u R%u I%u D%u | "
                             "prims=%u [pt%u ln%u ls%u tri%u str%u fan%u spr%u] tex=%u abe=%u area=%llu | xfer=%u (h2l%u l2h%u l2l%u, %lluKB) "
                             "clut=%u tflush=%u | vu1 runs=%u jit=%u int=%u ciclos=%lluk xg=%u %.2fms (so microcodigo %.2fms) [%s ] | gif %.2fms | fila GS cheia %ux %.2fms | dma cadeias=%u maxTags=%u | reord=%u p3mask=%u "
                             "naoTrat=%u piscadas=%u | alvos%s\n",
                             static_cast<unsigned long long>(s.frameIndex), nowSecs(s), ms,
                             static_cast<unsigned long long>(s.vsyncNow - f.vsyncStart), why, f.packets[1], f.packets[2], f.packets[3],
                             f.packets[kPathNative], f.packets[0], static_cast<unsigned long long>(f.packetBytes / 1024u), f.tags[0],
                             f.tags[1], f.tags[2], f.tags[3], f.prims[0] + f.prims[1] + f.prims[2] + f.prims[3] + f.prims[4] + f.prims[5] + f.prims[6] + f.prims[7],
                             f.prims[0], f.prims[1], f.prims[2], f.prims[3], f.prims[4], f.prims[5], f.prims[6], f.texPrims, f.abePrims,
                             static_cast<unsigned long long>(f.area), f.xfers, f.xferDir[0], f.xferDir[1], f.xferDir[2],
                             static_cast<unsigned long long>(f.imageBytes / 1024u), f.cluts, f.texFlushes, f.vuRuns, f.vuJit, f.vuInterp,
                             static_cast<unsigned long long>(f.vuCycles / 1000u), f.vuXgkick, f.vuNs / 1e6, f.vuNetNs / 1e6, vu.c_str(), f.gifNs / 1e6,
                             f.queueWaits, f.queueWaitNs / 1e6, f.dmaChains, f.dmaTagsMax, f.reorders, f.path3Masked, f.issues, flicker, targets.c_str());
            }

            cap(s, "==== fim do quadro %llu (%s) dur=%.1fms prims=%u vu1=%u piscadas=%u ====\n",
                static_cast<unsigned long long>(s.frameIndex), why, ms,
                f.prims[0] + f.prims[1] + f.prims[2] + f.prims[3] + f.prims[4] + f.prims[5] + f.prims[6] + f.prims[7], f.vuRuns, flicker);

            // linha por segundo
            ++s.secFrames;
            for (uint32_t i = 0; i < 8u; ++i)
                s.secPrims += f.prims[i];
            s.secVuRuns += f.vuRuns;
            s.secVuNs += f.vuNs;
            s.secVuNetNs += f.vuNetNs;
            s.secGifNs += f.gifNs;
            s.secVuInterp += f.vuInterp;
            s.secFlicker += flicker;
            s.secQueueNs += f.queueWaitNs;
            const double secs = std::chrono::duration<double>(now - s.secStart).count();
            if (secs >= 1.0)
            {
                std::fprintf(stderr, "[GS trace] %.1fs: quadros do jogo=%.1f/s prims/quadro=%.0f vu1/quadro=%.0f (interp %.0f) "
                                     "vu1=%.1fms/s (microcodigo %.1fms/s) gif=%.1fms/s espera fila GS=%.1fms/s piscadas=%u naoTratados=%zu\n",
                             nowSecs(s), s.secFrames / secs, s.secFrames ? double(s.secPrims) / s.secFrames : 0.0,
                             s.secFrames ? double(s.secVuRuns) / s.secFrames : 0.0, s.secFrames ? double(s.secVuInterp) / s.secFrames : 0.0,
                             s.secVuNs / 1e6 / secs, s.secVuNetNs / 1e6 / secs, s.secGifNs / 1e6 / secs, s.secQueueNs / 1e6 / secs, s.secFlicker, s.issues.size());
                s.secStart = now;
                s.secQueueNs = 0;
                s.secVuNetNs = 0;
                s.secFrames = 0;
                s.secPrims = s.secVuRuns = s.secVuNs = s.secGifNs = s.secVuInterp = 0;
                s.secFlicker = 0;
                if (s.framesFile)
                    std::fflush(s.framesFile);
                if (s.flickerFile)
                    std::fflush(s.flickerFile);
            }
            if (std::chrono::duration<double>(now - s.lastIssueDump).count() >= 5.0)
            {
                s.lastIssueDump = now;
                dumpIssuesUnlocked(s);
            }

            s.history.push_back(std::move(f.groups));
            if (s.history.size() > 3u)
                s.history.erase(s.history.begin());
            f = Frame{};
            f.start = now;
            f.vsyncStart = s.vsyncNow;
            ++s.frameIndex;

            if (s.capture && s.captureFramesLeft > 0u && --s.captureFramesLeft == 0u)
            {
                std::fclose(s.capture);
                s.capture = nullptr;
                dumpIssuesUnlocked(s);
                std::fprintf(stderr, "[GS trace] captura terminada\n");
                if (g_level.load(std::memory_order_relaxed) == 2 && !s.captureArmed)
                    g_liteBusy.store(false, std::memory_order_relaxed);
            }
            if (!s.capture && s.captureArmed)
                startCaptureUnlocked(s);
            if (s.capture)
                cap(s, "==== quadro %llu t=%.3fs vsync=%llu ====\n", static_cast<unsigned long long>(s.frameIndex), nowSecs(s),
                    static_cast<unsigned long long>(s.vsyncNow));
        }

        void pollTriggersUnlocked(State &s)
        {
            const double t = nowSecs(s);
            if (s.captureAtNext < s.captureAt.size() && t >= s.captureAt[s.captureAtNext])
            {
                ++s.captureAtNext;
                if (!s.capture)
                    s.captureArmed = true;
            }
#if defined(_WIN32)
            const int64_t ms = static_cast<int64_t>(t * 1000.0);
            if (ms - s.lastKeyPollMs >= 50)
            {
                s.lastKeyPollMs = ms;
                const bool down = (GetAsyncKeyState(VK_F11) & 0x8000) != 0;
                if (down && !s.keyWasDown && !s.capture)
                {
                    s.captureArmed = true;
                    std::fprintf(stderr, "[GS trace] F11: captura no proximo quadro\n");
                }
                s.keyWasDown = down;
            }
#endif
        }

        // execucao do VU1 em andamento nesta thread e o tempo dos pacotes GIF processados dentro dela
        thread_local bool t_inVu1 = false;
        thread_local uint64_t t_vu1NestedGifNs = 0;

        int pathSlot(int path)
        {
            return (path >= 1 && path <= kPathNative) ? path : 0;
        }
    }

    // Captura no proximo quadro, como o F11 (sem o trace ligado nao faz nada). Declarada por quem usa
    // (EeScheduler.cpp, PS2_UN5_UJ_TRACE), para nao mexer no gs_trace.h.
    void armCapture()
    {
        if (g_level.load(std::memory_order_relaxed) == 0)
            return;
        State &s = S();
        std::lock_guard<std::mutex> lock(s.mutex);
        if (!s.capture)
        {
            s.captureArmed = true;
            g_liteBusy.store(true, std::memory_order_relaxed);
            std::fprintf(stderr, "[GS trace] captura pedida pelo diagnostico do UJ\n");
        }
    }

    void packetBegin(int path, const uint8_t *data, uint32_t sizeBytes, const GSRegisters *priv)
    {
        State &s = S();
        std::lock_guard<std::mutex> lock(s.mutex);
        initUnlocked(s);
        pollTriggersUnlocked(s);
        if (priv)
        {
            s.vsyncNow = priv->vsyncTick.load(std::memory_order_relaxed);
            if (priv->dispfb1 != s.lastDispfb1 || priv->dispfb2 != s.lastDispfb2)
            {
                const bool had = s.lastDispfb1 != ~0ull;
                s.lastDispfb1 = priv->dispfb1;
                s.lastDispfb2 = priv->dispfb2;
                const bool en1 = (priv->pmode & 1u) != 0u, en2 = (priv->pmode & 2u) != 0u;
                s.displayFbp1 = en1 || !en2 ? static_cast<uint32_t>(priv->dispfb1 & 0x1FFu) : ~0u;
                s.displayFbp2 = en2 ? static_cast<uint32_t>(priv->dispfb2 & 0x1FFu) : ~0u;
                if (had)
                    endFrameUnlocked(s, "dispfb");
            }
            // sem desenho no buffer exibido por muito tempo (tela de loading etc.): corta por vsync
            if (s.frame.any && s.vsyncNow - s.frame.vsyncStart >= 30u)
                endFrameUnlocked(s, "vsync");
        }
        if (!s.capture && s.captureArmed && !s.frame.any)
            startCaptureUnlocked(s);
        s.path = path;
        ++s.packetSeq;
        if (s.packetDepth++ == 0u)
            s.packetStart = Clock::now();
        Frame &f = s.frame;
        ++f.packets[pathSlot(path)];
        f.packetBytes += sizeBytes;
        if (s.capture && data && sizeBytes >= 16u)
            cap(s, "PACOTE #%llu path%d %uB (%u qw)\n", static_cast<unsigned long long>(s.packetSeq), path, sizeBytes, sizeBytes / 16u);
    }

    void packetEnd()
    {
        State &s = S();
        std::lock_guard<std::mutex> lock(s.mutex);
        if (s.packetDepth == 0u)
            return;
        if (--s.packetDepth == 0u)
        {
            const uint64_t ns = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - s.packetStart).count());
            s.frame.gifNs += ns;
            if (t_inVu1)
                t_vu1NestedGifNs += ns;
        }
        s.path = -1;
    }

    void gifTag(uint32_t offset, uint64_t tagLo, uint64_t tagHi)
    {
        State &s = S();
        std::lock_guard<std::mutex> lock(s.mutex);
        const uint32_t nloop = static_cast<uint32_t>(tagLo & 0x7FFFu);
        const uint32_t eop = static_cast<uint32_t>((tagLo >> 15) & 1u);
        const uint32_t pre = static_cast<uint32_t>((tagLo >> 46) & 1u);
        const uint32_t prim = static_cast<uint32_t>((tagLo >> 47) & 0x7FFu);
        const uint32_t flg = static_cast<uint32_t>((tagLo >> 58) & 3u);
        uint32_t nreg = static_cast<uint32_t>((tagLo >> 60) & 0xFu);
        if (nreg == 0u)
            nreg = 16u;
        ++s.frame.tags[flg];
        if (flg == GIF_FMT_DISABLED)
        {
            char t[96];
            std::snprintf(t, sizeof(t), "tag FLG=3 path%d nloop=%u: o frontend ignora; no hardware vira IMAGE", s.path, nloop);
            noteUnlocked(s, "gif-flg3", t);
        }
        if (s.capture)
        {
            static const char *kFlg[4] = {"PACKED", "REGLIST", "IMAGE", "DESLIG"};
            char regs[64] = {};
            for (uint32_t i = 0; i < nreg && i < 16u; ++i)
                regs[i] = "0123456789ABCDEF"[(tagHi >> (i * 4u)) & 0xFu];
            cap(s, " TAG @%u %s nloop=%u nreg=%u regs=%s eop=%u", offset, kFlg[flg], nloop, nreg, flg < 2u ? regs : "-", eop);
            if (pre)
                cap(s, " PRE prim=0x%03x(%s)", prim, kPrimNames[prim & 7u]);
            cap(s, "\n");
        }
    }

    void packetTruncated(uint32_t offset, uint32_t sizeBytes, const char *where)
    {
        State &s = S();
        std::lock_guard<std::mutex> lock(s.mutex);
        // IMAGE do PATH2 que continua no proximo DIRECT: o VIF1 manda o resto com uma tag IMAGE nova
        if (s.path == 2 && std::strcmp(where, "IMAGE") == 0)
        {
            cap(s, "  (IMAGE continua no proximo DIRECT)\n");
            return;
        }
        char t[128];
        std::snprintf(t, sizeof(t), "pacote path%d acabou no meio do %s (offset %u de %u): o resto da tag foi descartado", s.path, where,
                      offset, sizeBytes);
        noteUnlocked(s, std::string("gif-truncado-") + where, t);
    }

    void reg(uint8_t addr, uint64_t value)
    {
        State &s = S();
        std::lock_guard<std::mutex> lock(s.mutex);
        if (!s.capture)
            return;
        // vertices e cores aparecem na linha da primitiva; aqui so o estado
        switch (addr)
        {
        case 0x01: case 0x02: case 0x03: case 0x04: case 0x05: case 0x0A: case 0x0C: case 0x0D: case 0x54:
            return;
        default:
            break;
        }
        const char *n = regName(addr);
        if (n)
            cap(s, "  %s=%016llx\n", n, static_cast<unsigned long long>(value));
        else
            cap(s, "  reg0x%02x=%016llx\n", addr, static_cast<unsigned long long>(value));
    }

    void unknownReg(uint8_t addr, uint64_t value)
    {
        State &s = S();
        std::lock_guard<std::mutex> lock(s.mutex);
        char key[32], t[128];
        std::snprintf(key, sizeof(key), "reg-0x%02x", addr);
        std::snprintf(t, sizeof(t), "registrador GS 0x%02x (%s) escrito pelo path%d valor %016llx: sem tratamento", addr,
                      regName(addr) ? regName(addr) : "desconhecido", s.path, static_cast<unsigned long long>(value));
        noteUnlocked(s, key, t);
    }

    void prim(const GSPrimitiveBatch &b)
    {
        State &s = S();
        std::lock_guard<std::mutex> lock(s.mutex);
        initUnlocked(s);
        Frame &f = s.frame;
        const GSDrawState &st = b.state;
        const GSContext &c = st.context;
        const uint32_t type = st.prim.type & 7u;

        // fronteira: desenhou no buffer exibido e agora desenha em outro
        const bool toDisplay = c.frame.fbp == s.displayFbp1 || c.frame.fbp == s.displayFbp2;
        if (toDisplay)
            s.drewDisplay = true;
        else if (s.drewDisplay)
        {
            s.drewDisplay = false;
            endFrameUnlocked(s, "flip");
        }
        if (!s.capture && s.captureArmed && !f.any)
            startCaptureUnlocked(s);

        f.any = true;
        ++f.prims[type];
        f.texPrims += st.prim.tme ? 1u : 0u;
        f.abePrims += st.prim.abe ? 1u : 0u;
        ++f.targets[c.frame.fbp];

        const float ox = c.xyoffset.ofx / 16.0f, oy = c.xyoffset.ofy / 16.0f;
        float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
        for (uint32_t i = 0; i < b.vertexCount; ++i)
        {
            x0 = std::min(x0, b.vertices[i].x - ox);
            y0 = std::min(y0, b.vertices[i].y - oy);
            x1 = std::max(x1, b.vertices[i].x - ox);
            y1 = std::max(y1, b.vertices[i].y - oy);
        }
        double area = (x1 > x0 && y1 > y0) ? double(x1 - x0) * double(y1 - y0) : 0.0;
        if (type >= GS_PRIM_TRIANGLE && type <= GS_PRIM_TRIFAN)
            area *= 0.5;
        f.area += static_cast<uint64_t>(area);

        const uint64_t key = (uint64_t(c.frame.fbp & 0x1FFu)) | (uint64_t(c.frame.psm & 0x3Fu) << 9) |
                             (uint64_t(st.prim.tme ? 1u : 0u) << 15) |
                             (st.prim.tme ? (uint64_t(c.tex0.tbp0 & 0x3FFFu) << 16) | (uint64_t(c.tex0.psm & 0x3Fu) << 30) |
                                                (uint64_t(c.tex0.cbp & 0x3FFFu) << 36)
                                          : 0ull) |
                             (uint64_t(type) << 50) | (uint64_t(st.prim.abe ? 1u : 0u) << 53) |
                             (uint64_t(pathSlot(s.path)) << 54);
        Group &g = f.groups[key];
        if (g.prims++ == 0u)
        {
            char ex[160];
            std::snprintf(ex, sizeof(ex), " | 1a em (%.0f,%.0f)-(%.0f,%.0f) rgba=%u,%u,%u,%u", x0, y0, x1, y1, b.vertices[0].r,
                          b.vertices[0].g, b.vertices[0].b, b.vertices[0].a);
            g.example = groupDesc(b, s.path) + ex;
        }
        g.area += static_cast<uint64_t>(area);

        // o que o backend nao implementa
        if (type == 7u)
            noteUnlocked(s, "prim-tipo7", "PRIM tipo 7 (reservado): o frontend descarta");
        if (!knownFramePsm(c.frame.psm))
        {
            char t[96];
            std::snprintf(t, sizeof(t), "FRAME psm=0x%x fbp=%u: formato de alvo desconhecido", c.frame.psm, c.frame.fbp);
            noteUnlocked(s, "frame-psm", t);
        }
        if (c.frame.fbw == 0u)
            noteUnlocked(s, "frame-fbw0", "FRAME fbw=0 (largura zero)");
        if (st.prim.tme)
        {
            if (!knownTexPsm(c.tex0.psm))
            {
                char t[96];
                std::snprintf(t, sizeof(t), "TEX0 psm=0x%x tbp=%u: formato de textura desconhecido", c.tex0.psm, c.tex0.tbp0);
                noteUnlocked(s, "tex-psm", t);
            }
            if (c.tex0.tw > 10u || c.tex0.th > 10u)
                noteUnlocked(s, "tex-tamanho", "TEX0 tw/th > 10 (textura > 1024): limitado a 1024");
            const uint32_t mxl = static_cast<uint32_t>((c.tex1 >> 2) & 7u);
            const uint32_t mmin = static_cast<uint32_t>((c.tex1 >> 6) & 7u);
            if (mxl > 0u && mmin >= 2u && mmin <= 5u)
            {
                char t[96];
                std::snprintf(t, sizeof(t), "mipmap MXL=%u MMIN=%u tbp=%u: so o nivel 0 e amostrado (MIPTBP ignorado)", mxl, mmin, c.tex0.tbp0);
                noteUnlocked(s, "mipmap", t);
            }
            if (!st.prim.fst)
            {
                for (uint32_t i = 0; i < b.vertexCount; ++i)
                    if (!(b.vertices[i].q > 0.0f))
                    {
                        noteUnlocked(s, "stq-q<=0", "textura STQ com Q <= 0 (ou NaN) em um vertice");
                        break;
                    }
            }
        }
        if (st.dthe & 1u)
            noteUnlocked(s, "dthe", "DTHE=1 (dither) ligado: o backend nao faz dither");
        if (!(st.colclamp & 1u))
            noteUnlocked(s, "colclamp0", "COLCLAMP=0 (cor da mistura da a volta): o backend sempre satura");
        if ((st.scanmsk & 3u) >= 2u)
            noteUnlocked(s, "scanmsk", "SCANMSK (pula linhas pares/impares) ignorado");
        if (st.prim.aa1)
            noteUnlocked(s, "aa1", "PRIM AA1 (antialias) ignorado");
        if (c.scissor.x0 > c.scissor.x1 || c.scissor.y0 > c.scissor.y1)
            noteUnlocked(s, "scissor-vazio", "SCISSOR vazio (x0>x1 ou y0>y1): nada e desenhado");

        // textura usada logo depois de ser enviada no mesmo quadro: so marca na captura
        bool fresh = false;
        if (st.prim.tme)
            for (const Upload &u : f.uploads)
                if (c.tex0.tbp0 >= u.dbp && c.tex0.tbp0 < u.endBlock)
                    fresh = true;

        if (s.capture)
        {
            cap(s, " PRIM %s%s%s%s%s%s ctx%d | fb=%u w%u psm%x msk%08x z=%u psm%x%s | ", kPrimNames[type], st.prim.tme ? " tme" : "",
                st.prim.abe ? " abe" : "", st.prim.iip ? " gouraud" : "", st.prim.fst ? " uv" : " stq", st.prim.fge ? " fog" : "",
                st.prim.ctxt ? 1 : 0, c.frame.fbp, c.frame.fbw, c.frame.psm, c.frame.fbmsk, c.zbuf.zbp, c.zbuf.psm,
                c.zbuf.zmask ? " zmsk" : "");
            if (st.prim.tme)
                cap(s, "tex tbp=%u w%u psm%x %ux%u tcc%u tfx%u cbp=%u cpsm%x csm%u csa%u clamp=%llx tex1=%llx%s | ", c.tex0.tbp0, c.tex0.tbw,
                    c.tex0.psm, 1u << c.tex0.tw, 1u << c.tex0.th, c.tex0.tcc, c.tex0.tfx, c.tex0.cbp, c.tex0.cpsm, c.tex0.csm, c.tex0.csa,
                    static_cast<unsigned long long>(c.clamp), static_cast<unsigned long long>(c.tex1), fresh ? " (enviada neste quadro)" : "");
            cap(s, "alpha=%llx test=%llx pabe%d fba%llx | scis %u,%u-%u,%u |", static_cast<unsigned long long>(c.alpha),
                static_cast<unsigned long long>(c.test), st.pabe ? 1 : 0, static_cast<unsigned long long>(c.fba), c.scissor.x0, c.scissor.y0,
                c.scissor.x1, c.scissor.y1);
            for (uint32_t i = 0; i < b.vertexCount; ++i)
            {
                const GSVertex &v = b.vertices[i];
                if (st.prim.tme && st.prim.fst)
                    cap(s, " v%u(%.1f,%.1f z%.0f uv%.1f,%.1f c%u,%u,%u,%u f%u)", i, v.x - ox, v.y - oy, v.z, v.u / 16.0f, v.v / 16.0f, v.r, v.g, v.b, v.a, v.fog);
                else if (st.prim.tme)
                    cap(s, " v%u(%.1f,%.1f z%.0f stq%.4g,%.4g,%.4g c%u,%u,%u,%u f%u)", i, v.x - ox, v.y - oy, v.z, v.s, v.t, v.q, v.r, v.g, v.b, v.a, v.fog);
                else
                    cap(s, " v%u(%.1f,%.1f z%.0f c%u,%u,%u,%u f%u)", i, v.x - ox, v.y - oy, v.z, v.r, v.g, v.b, v.a, v.fog);
            }
            cap(s, "\n");
        }
    }

    void transfer(const GSTransferCommand &cmd)
    {
        State &s = S();
        std::lock_guard<std::mutex> lock(s.mutex);
        Frame &f = s.frame;
        const uint32_t dir = cmd.direction & 3u;
        if (dir == 3u)
        {
            cap(s, " XFER desligada (TRXDIR=3)\n");
            return;
        }
        ++f.xfers;
        ++f.xferDir[dir];
        const GSBitBltBuf &bb = cmd.bitbltbuf;
        const uint32_t psm = dir == 1u ? bb.spsm : bb.dpsm;
        if (!knownTexPsm(psm))
        {
            char t[96];
            std::snprintf(t, sizeof(t), "transferencia dir=%u com psm=0x%x desconhecido", dir, psm);
            noteUnlocked(s, "xfer-psm", t);
        }
        if (cmd.trxreg.rrw == 0u || cmd.trxreg.rrh == 0u)
            noteUnlocked(s, "xfer-vazia", "transferencia com RRW ou RRH = 0");
        if (dir != 1u && bb.dbw == 0u)
            noteUnlocked(s, "xfer-dbw0", "transferencia com DBW=0");
        if (dir == 0u || dir == 2u)
        {
            const uint64_t bytes = uint64_t(std::max<uint32_t>(bb.dbw, 1u)) * 64u * (cmd.trxpos.dsay + cmd.trxreg.rrh) * psmBits(bb.dpsm) / 8u;
            f.uploads.push_back(Upload{bb.dbp, bb.dbp + static_cast<uint32_t>((bytes + 255u) / 256u), bb.dpsm});
        }
        static const char *kDir[4] = {"host->local", "local->host", "local->local", "off"};
        cap(s, " XFER %s dbp=%u dbw=%u dpsm%x sbp=%u sbw=%u spsm%x %ux%u src(%u,%u) dst(%u,%u)\n", kDir[dir], bb.dbp, bb.dbw, bb.dpsm, bb.sbp,
            bb.sbw, bb.spsm, cmd.trxreg.rrw, cmd.trxreg.rrh, cmd.trxpos.ssax, cmd.trxpos.ssay, cmd.trxpos.dsax, cmd.trxpos.dsay);
    }

    void imageData(uint32_t sizeBytes, const uint8_t *data)
    {
        State &s = S();
        std::lock_guard<std::mutex> lock(s.mutex);
        s.frame.imageBytes += sizeBytes;
        uint32_t h = 2166136261u; // [diag] FNV-1a do conteudo (qual imagem foi enviada)
        if (data)
            for (uint32_t i = 0; i < sizeBytes; ++i)
                h = (h ^ data[i]) * 16777619u;
        cap(s, "  IMAGE %uB hash=%08x\n", sizeBytes, data ? h : 0u);
    }

    void clutLoad(const GSTex0Reg &t)
    {
        State &s = S();
        std::lock_guard<std::mutex> lock(s.mutex);
        if (t.cld == 0u)
            return;
        ++s.frame.cluts;
        cap(s, "  CLUT cld=%u cbp=%u cpsm%x csm%u csa%u (tbp=%u psm%x)\n", t.cld, t.cbp, t.cpsm, t.csm, t.csa, t.tbp0, t.psm);
    }

    void texFlush()
    {
        State &s = S();
        std::lock_guard<std::mutex> lock(s.mutex);
        ++s.frame.texFlushes;
    }

    void arbiterReordered(uint32_t packets, uint32_t moved)
    {
        State &s = S();
        std::lock_guard<std::mutex> lock(s.mutex);
        ++s.frame.reorders;
        cap(s, "ARBITRO: drain de %u pacotes mudou a ordem de %u (prioridade de caminho)\n", packets, moved);
    }

    void path3Masked(uint32_t sizeBytes)
    {
        State &s = S();
        std::lock_guard<std::mutex> lock(s.mutex);
        ++s.frame.path3Masked;
        cap(s, "PATH3 mascarado: pacote de %uB guardado na fila\n", sizeBytes);
    }

    void dmaChain(uint32_t channelBase, uint32_t startTadr, uint32_t endTadr, uint32_t tags, uint32_t bytes, bool ended)
    {
        State &s = S();
        std::lock_guard<std::mutex> lock(s.mutex);
        initUnlocked(s);
        const char *ch = channelBase == 0x10009000u ? "VIF1" : channelBase == 0x10008000u ? "VIF0" : channelBase == 0x1000A000u ? "GIF" : "?";
        ++s.frame.dmaChains;
        s.frame.dmaTagsMax = std::max(s.frame.dmaTagsMax, tags);
        if (!ended)
        {
            char key[48], t[192];
            std::snprintf(key, sizeof(key), "dma-cadeia-cortada-%s", ch);
            std::snprintf(t, sizeof(t), "cadeia DMA %s de 0x%x parou no limite de %u tags em 0x%x (%u bytes): o resto da lista nao foi enviado",
                          ch, startTadr, tags, endTadr, bytes);
            noteUnlocked(s, key, t);
        }
        cap(s, "DMA %s cadeia 0x%x -> 0x%x tags=%u %uB%s\n", ch, startTadr, endTadr, tags, bytes, ended ? "" : " CORTADA");
    }

    void gsQueueWait(uint64_t ns)
    {
        State &s = S();
        std::lock_guard<std::mutex> lock(s.mutex);
        ++s.frame.queueWaits;
        s.frame.queueWaitNs += ns;
        cap(s, "FILA GS CHEIA: EE esperou %.3fms\n", ns / 1e6);
    }

    void vu1Begin()
    {
        t_inVu1 = true;
        t_vu1NestedGifNs = 0;
    }

    void vu1Run(uint32_t startPc, uint32_t endPc, uint64_t cycles, uint32_t xgkicks, const char *how, int jit, uint64_t hash,
                uint64_t ns, uint32_t top, uint32_t itop)
    {
        State &s = S();
        std::lock_guard<std::mutex> lock(s.mutex);
        initUnlocked(s);
        Frame &f = s.frame;
        ++f.vuRuns;
        f.vuCycles += cycles;
        f.vuXgkick += xgkicks;
        f.vuNs += ns;
        const uint64_t nested = t_inVu1 ? std::min(t_vu1NestedGifNs, ns) : 0u;
        f.vuNetNs += ns - nested;
        t_inVu1 = false;
        if (jit)
            ++f.vuJit;
        else
            ++f.vuInterp;
        VuProg &p = f.vu[startPc];
        ++p.runs;
        p.cycles += cycles;
        p.xgkicks += xgkicks;
        p.ns += ns;
        p.interp += jit ? 0u : 1u;
        const bool budget = std::strcmp(how, "ciclos") == 0;
        p.budget += budget ? 1u : 0u;
        char key[64], t[192];
        if (!jit)
        {
            std::snprintf(key, sizeof(key), "vu1-interp-%016llx-%x", static_cast<unsigned long long>(hash), startPc);
            std::snprintf(t, sizeof(t), "VU1 programa %016llx pc 0x%x rodou no interpretador (nao compilado: rode com PS2X_VUMICRO=1 e gere de novo)",
                          static_cast<unsigned long long>(hash), startPc);
            noteUnlocked(s, key, t);
        }
        if (budget)
        {
            std::snprintf(key, sizeof(key), "vu1-ciclos-%x", startPc);
            std::snprintf(t, sizeof(t), "VU1 pc 0x%x estourou o limite de ciclos (parou em 0x%x, %llu ciclos): continua na proxima chamada",
                          startPc, endPc, static_cast<unsigned long long>(cycles));
            noteUnlocked(s, key, t);
        }
        else if (std::strcmp(how, "fim") != 0)
        {
            std::snprintf(key, sizeof(key), "vu1-%s-%x", how, startPc);
            std::snprintf(t, sizeof(t), "VU1 pc 0x%x terminou por '%s' em 0x%x", startPc, how, endPc);
            noteUnlocked(s, key, t);
        }
        cap(s, "VU1 pc 0x%x -> 0x%x %s %s hash=%016llx ciclos=%llu xgkick=%u top=0x%x itop=0x%x %.3fms\n", startPc, endPc, how,
            jit ? "jit" : "INTERP", static_cast<unsigned long long>(hash), static_cast<unsigned long long>(cycles), xgkicks, top, itop, ns / 1e6);
    }

    void litePoll()
    {
#if defined(_WIN32)
        static std::atomic<int64_t> s_lastMs{0};
        static std::atomic<bool> s_wasDown{false};
        const int64_t ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count();
        if (ms - s_lastMs.load(std::memory_order_relaxed) < 50)
            return;
        s_lastMs.store(ms, std::memory_order_relaxed);
        const bool down = (GetAsyncKeyState(VK_F11) & 0x8000) != 0;
        const bool was = s_wasDown.exchange(down, std::memory_order_relaxed);
        if (down && !was)
        {
            State &s = S();
            std::lock_guard<std::mutex> lock(s.mutex);
            initUnlocked(s);
            if (!s.capture)
            {
                s.captureArmed = true;
                s.keyWasDown = true; // o poll do modo completo nao arma de novo pelo mesmo aperto
                g_liteBusy.store(true, std::memory_order_relaxed);
                std::fprintf(stderr, "[GS trace] F11 (modo leve): captura no proximo quadro\n");
            }
        }
#endif
    }

    bool takeShot(std::string &path)
    {
        if (g_level.load(std::memory_order_relaxed) == 0)
            return false;
        State &s = S();
        std::lock_guard<std::mutex> lock(s.mutex);
        if (s.pendingShot.empty())
            return false;
        path.swap(s.pendingShot);
        s.pendingShot.clear();
        return true;
    }

    void note(const char *key, const char *fmt, ...)
    {
        char t[256];
        va_list ap;
        va_start(ap, fmt);
        std::vsnprintf(t, sizeof(t), fmt, ap);
        va_end(ap);
        State &s = S();
        std::lock_guard<std::mutex> lock(s.mutex);
        initUnlocked(s);
        noteUnlocked(s, key, t);
    }
}

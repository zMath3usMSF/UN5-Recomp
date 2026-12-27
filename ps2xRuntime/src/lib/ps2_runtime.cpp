#include "ps2_runtime.h"
#include "ps2_log.h"
#include "ps2_stubs.h"
#include "ps2_syscalls.h"
#include "game_overrides.h"
#include "ps2_runtime_macros.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/gs/gs_trace.h"
#include "runtime/ee_scheduler.h"
#include "ThreadNaming.h"
#include "Kernel/Stubs/Audio.h"
#include "Kernel/Stubs/GS.h"
#include "Kernel/Stubs/MPEG.h"
#include "ps2_host_backend.h"
#include "ps2_iop_host.h"
#include "ps2x/iop/iop_subsystem.h"
#ifdef PS2X_GS_PARALLEL
#include "gs/gs_parallel_backend.h"
#endif
#include "ps2_ui_lang.h"
#include "ps2_video_settings.h"
#include "runtime/gs/gs_texreplace.h"
#include "ps2_pad_config.h"
#include "ps2_osd.h"
#include <mutex>

#include <iostream>
#include <stdexcept>
#include <fstream>
#include <algorithm>
#include <filesystem>
#include <array>
#include <cstring>
#include <limits>
#include <chrono>
#include <atomic>
#include <thread>
#include <unordered_map>
#include <sstream>

namespace ps2_stubs
{
    void resetSifState();
}

#define ELF_MAGIC 0x464C457F // "\x7FELF" in little endian
#define ET_EXEC 2            // Executable file
#define EM_MIPS 8            // MIPS architecture
#define PT_LOAD 1            // Loadable segment

static constexpr int FB_WIDTH = 640;
static constexpr int FB_HEIGHT = 512;
static constexpr int DEFAULT_DISPLAY_HEIGHT = 448;
static constexpr uint32_t DEFAULT_FB_SIZE = FB_WIDTH * FB_HEIGHT * 4;
static constexpr uint32_t DEFAULT_FB_ADDR = (PS2_RAM_SIZE - DEFAULT_FB_SIZE - 0x10000u);
#if defined(PLATFORM_VITA)
static constexpr int HOST_WINDOW_WIDTH = 960;
static constexpr int HOST_WINDOW_HEIGHT = 544;
#else
static constexpr int HOST_WINDOW_WIDTH = FB_WIDTH;
static constexpr int HOST_WINDOW_HEIGHT = DEFAULT_DISPLAY_HEIGHT;
#endif
struct ElfHeader
{
    uint32_t magic;
    uint8_t elf_class;
    uint8_t endianness;
    uint8_t version;
    uint8_t os_abi;
    uint8_t abi_version;
    uint8_t padding[7];
    uint16_t type;
    uint16_t machine;
    uint32_t version2;
    uint32_t entry;
    uint32_t phoff;
    uint32_t shoff;
    uint32_t flags;
    uint16_t ehsize;
    uint16_t phentsize;
    uint16_t phnum;
    uint16_t shentsize;
    uint16_t shnum;
    uint16_t shstrndx;
};

struct ProgramHeader
{
    uint32_t type;
    uint32_t offset;
    uint32_t vaddr;
    uint32_t paddr;
    uint32_t filesz;
    uint32_t memsz;
    uint32_t flags;
    uint32_t align;
};

namespace
{
    constexpr uint32_t kGuestHeapDefaultBase = 0x00100000u;
    constexpr uint32_t kGuestHeapDefaultAlignment = 16u;
    constexpr uint32_t kGuestHeapSafetyPad = 0x1000u;
    // O heap do jogo vai ate a pilha da thread principal (SetupHeap/EndOfHeap), como no kernel do PS2.
    constexpr uint32_t kGuestHeapHardLimit = PS2_RAM_SIZE;
    // Pilhas de invocacao (interrupcoes, callbacks) do EeScheduler: fora da memoria do jogo, primeiro entre
    // as areas do runtime e o ELF, depois na area do kernel (acima do espelho da tabela de syscalls).
    // Antes desciam de 0x02000000, por cima da pilha da thread principal e do fim do heap.
    constexpr uint32_t kAsyncStackRegions[][2] = {{0x000B4000u, 0x00100000u}, {0x00020000u, 0x00080000u}};

    constexpr uint32_t COP0_CAUSE_EXCCODE_MASK = 0x0000007Cu;
    constexpr uint32_t COP0_CAUSE_BD = 0x80000000u;
    constexpr uint32_t COP0_STATUS_EXL = 0x00000002u;
    constexpr uint32_t COP0_STATUS_BEV = 0x00400000u;
    constexpr uint32_t EXCEPTION_VECTOR_GENERAL = 0x80000080u;
    constexpr uint32_t EXCEPTION_VECTOR_TLB_REFILL = 0x80000000u;
    constexpr uint32_t EXCEPTION_VECTOR_BOOT = 0xBFC00200u;

    struct DispatchHistory
    {
        std::array<uint32_t, 64> pcs{};
        uint32_t next = 0u;
        bool wrapped = false;
    };

    thread_local DispatchHistory g_dispatchHistory;

    bool computeFileCrc32(const std::string &path, uint32_t &crcOut)
    {
        std::ifstream file(path, std::ios::binary);
        if (!file.is_open())
        {
            return false;
        }

        static const std::array<uint32_t, 256> table = []
        {
            std::array<uint32_t, 256> values{};
            for (uint32_t i = 0; i < values.size(); ++i)
            {
                uint32_t value = i;
                for (uint32_t bit = 0; bit < 8; ++bit)
                {
                    value = (value & 1u) ? (0xEDB88320u ^ (value >> 1u)) : (value >> 1u);
                }
                values[i] = value;
            }
            return values;
        }();

        uint32_t crc = 0xFFFFFFFFu;
        std::array<uint8_t, 16 * 1024> buffer{};
        while (file.good())
        {
            file.read(reinterpret_cast<char *>(buffer.data()), static_cast<std::streamsize>(buffer.size()));
            const std::streamsize count = file.gcount();
            for (std::streamsize i = 0; i < count; ++i)
            {
                crc = table[(crc ^ buffer[static_cast<size_t>(i)]) & 0xFFu] ^ (crc >> 8u);
            }
        }
        if (file.bad())
        {
            return false;
        }
        crcOut = ~crc;
        return true;
    }

    void pushDispatchPc(uint32_t pc)
    {
        DispatchHistory &h = g_dispatchHistory;
        h.pcs[h.next] = pc;
        h.next = (h.next + 1u) % static_cast<uint32_t>(h.pcs.size());
        if (h.next == 0u)
        {
            h.wrapped = true;
        }
    }

    std::string formatDispatchHistory()
    {
        const DispatchHistory &h = g_dispatchHistory;
        const uint32_t count = h.wrapped ? static_cast<uint32_t>(h.pcs.size()) : h.next;
        if (count == 0u)
        {
            return "(empty)";
        }

        std::ostringstream oss;
        bool first = true;
        for (uint32_t i = 0u; i < count; ++i)
        {
            const uint32_t idx = (h.next + h.pcs.size() - count + i) % static_cast<uint32_t>(h.pcs.size());
            if (!first)
            {
                oss << " -> ";
            }
            first = false;
            oss << "0x" << std::hex << h.pcs[idx];
        }
        return oss.str();
    }

    uint32_t selectExceptionVector(const R5900Context *ctx, bool tlbRefill)
    {
        if (ctx->cop0_status & COP0_STATUS_BEV)
        {
            return EXCEPTION_VECTOR_BOOT;
        }
        return tlbRefill ? EXCEPTION_VECTOR_TLB_REFILL : EXCEPTION_VECTOR_GENERAL;
    }

    void seedVu0IdleSuccess(R5900Context *ctx)
    {
        if (!ctx)
        {
            return;
        }

        ctx->vu0_clip_flags = 0;
        ctx->vu0_clip_flags2 = 0;
        ctx->vu0_mac_flags = 0;
        ctx->vu0_status = 0;
        ctx->vu0_q = 1.0f;
        ctx->vu0_r = _mm_castsi128_ps(_mm_set1_epi32(0x3F800000));
        ctx->vu0_vpu_stat = 0;
        ctx->vu0_vpu_stat2 = 0;
    }

    void copyVu0ContextToState(const R5900Context *ctx, VU1State &state)
    {
        std::memset(&state, 0, sizeof(state));

        for (uint32_t i = 0; i < 32u; ++i)
        {
            _mm_storeu_ps(state.vf[i], ctx->vu0_vf[i]);
        }
        for (uint32_t i = 0; i < 16u; ++i)
        {
            state.vi[i] = static_cast<int16_t>(ctx->vi[i]);
        }

        _mm_storeu_ps(state.acc, ctx->vu0_acc);
        state.q = ctx->vu0_q;
        state.p = ctx->vu0_p;
        state.i = ctx->vu0_i;
        alignas(16) uint32_t rWords[4]{};
        _mm_storeu_si128(reinterpret_cast<__m128i *>(rWords), _mm_castps_si128(ctx->vu0_r));
        state.r = 0x3F800000u | (rWords[0] & 0x007FFFFFu);
        state.pc = ctx->vu0_pc;
        state.mac = ctx->vu0_mac_flags;
        state.clip = ctx->vu0_clip_flags;
        state.status = ctx->vu0_status;
        state.itop = ctx->vu0_itop;
        state.dBitEnabled = (ctx->vu0_fbrst & (1u << 2)) != 0u;
        state.tBitEnabled = (ctx->vu0_fbrst & (1u << 3)) != 0u;

        state.vf[0][0] = 0.0f;
        state.vf[0][1] = 0.0f;
        state.vf[0][2] = 0.0f;
        state.vf[0][3] = 1.0f;
        state.vi[0] = 0;
    }

    void copyVu0StateToContext(const VU1State &state, R5900Context *ctx)
    {
        for (uint32_t i = 0; i < 32u; ++i)
        {
            ctx->vu0_vf[i] = _mm_loadu_ps(state.vf[i]);
        }
        for (uint32_t i = 0; i < 16u; ++i)
        {
            ctx->vi[i] = static_cast<uint16_t>(state.vi[i]);
        }

        ctx->vu0_acc = _mm_loadu_ps(state.acc);
        ctx->vu0_q = state.q;
        ctx->vu0_p = state.p;
        ctx->vu0_i = state.i;
        ctx->vu0_r = _mm_castsi128_ps(_mm_set1_epi32(static_cast<int32_t>(state.r)));
        ctx->vu0_mac_flags = state.mac;
        ctx->vu0_clip_flags = state.clip;
        ctx->vu0_clip_flags2 = state.clip;
        ctx->vu0_status = static_cast<uint16_t>(state.status);
        ctx->vu0_itop = state.itop;
        ctx->vu0_pc = state.pc;
        ctx->vu0_tpc = state.pc;
        ctx->vu0_vpu_stat = (ctx->vu0_vpu_stat & 0xFF00u) | (state.stoppedByD ? (1u << 1) : 0u) | (state.stoppedByT ? (1u << 2) : 0u);
        ctx->vu0_vpu_stat2 = 0;

        ctx->vu0_vf[0] = _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f);
        ctx->vi[0] = 0;
    }

    void raiseCop0Exception(R5900Context *ctx, uint32_t exceptionCode, bool tlbRefill = false)
    {
        if (ctx->in_delay_slot)
        {
            ctx->cop0_epc = ctx->branch_pc;
            ctx->cop0_cause = (ctx->cop0_cause & ~COP0_CAUSE_EXCCODE_MASK) |
                              ((exceptionCode << 2) & COP0_CAUSE_EXCCODE_MASK) |
                              COP0_CAUSE_BD;
        }
        else
        {
            ctx->cop0_epc = ctx->pc;
            ctx->cop0_cause = (ctx->cop0_cause & ~(COP0_CAUSE_EXCCODE_MASK | COP0_CAUSE_BD)) |
                              ((exceptionCode << 2) & COP0_CAUSE_EXCCODE_MASK);
        }

        ctx->cop0_status |= COP0_STATUS_EXL;
        ctx->pc = selectExceptionVector(ctx, tlbRefill);
        ctx->in_delay_slot = false;
    }

    std::filesystem::path normalizeAbsolutePath(const std::filesystem::path &path)
    {
        if (path.empty())
        {
            return {};
        }

#if defined(PLATFORM_VITA)
        const std::string generic = path.generic_string();
        const std::size_t colon = generic.find(':');
        if (colon != std::string::npos && colon != 0u)
        {
            const std::size_t slash = generic.find_first_of("/\\");
            if (slash == std::string::npos || colon < slash)
            {
                return path.lexically_normal();
            }
        }
#endif

        std::error_code ec;
        const std::filesystem::path absolute = std::filesystem::absolute(path, ec);
        if (ec)
        {
            return path.lexically_normal();
        }
        return absolute.lexically_normal();
    }

    PS2Runtime::IoPaths &runtimeIoPaths()
    {
        static PS2Runtime::IoPaths paths = []()
        {
            PS2Runtime::IoPaths defaults;
            std::error_code ec;
            const std::filesystem::path cwd = std::filesystem::current_path(ec);
            defaults.elfDirectory = ec ? std::filesystem::path(".") : cwd.lexically_normal();
            defaults.hostRoot = defaults.elfDirectory;
            defaults.cdRoot = defaults.elfDirectory;
            defaults.mcRoot = defaults.elfDirectory / "mc0";
            return defaults;
        }();

        return paths;
    }

    std::string readGuestPrintableString(const uint8_t *rdram, uint32_t addr, size_t maxLen)
    {
        std::string out;
        if (!rdram || maxLen == 0)
        {
            return out;
        }

        out.reserve(std::min<size_t>(maxLen, 64));
        for (size_t i = 0; i < maxLen; ++i)
        {
            const char ch = static_cast<char>(rdram[(addr + static_cast<uint32_t>(i)) & PS2_RAM_MASK]);
            if (ch == '\0')
            {
                break;
            }
            if (ch >= 0x20 && ch < 0x7F)
            {
                out.push_back(ch);
            }
            else
            {
                out.push_back('.');
            }
        }
        return out;
    }
}

// Pedido de ee_dump pelo runtime (primeiro missing-target: o jogo travou). A janela grava na proxima volta.
static std::atomic<bool> g_ps2AutoEeDump{false};

// F12: grava ee_dump_<n>.txt com as threads do EE (registradores, memoria apontada pelos argumentos e
// enderecos de codigo na pilha) para achar onde o jogo travou. Duas vezes seguidas mostram se ele anda.
// Sai sozinho no primeiro missing-target e nos segundos de PS2_EE_DUMP_SECS=a,b,c (testes automaticos).
static void PollEeDumpKey(PS2Runtime *rt)
{
    static bool s_wasDown = false;
    static const std::vector<double> s_dumpSecs = []
    {
        std::vector<double> v;
        for (const char *p = std::getenv("PS2_EE_DUMP_SECS"); p && *p;)
        {
            char *end = nullptr;
            const double t = std::strtod(p, &end);
            if (end == p)
                break;
            v.push_back(t);
            p = (*end == ',') ? end + 1 : end;
        }
        return v;
    }();
    static const auto s_dumpStart = std::chrono::steady_clock::now();
    static size_t s_nextDump = 0u;
    bool timed = false;
    if (s_nextDump < s_dumpSecs.size() &&
        std::chrono::duration<double>(std::chrono::steady_clock::now() - s_dumpStart).count() >= s_dumpSecs[s_nextDump])
    {
        ++s_nextDump;
        timed = true;
    }
    const bool down = IsKeyDown(KEY_F12);
    const bool pressed = (down && !s_wasDown) || g_ps2AutoEeDump.exchange(false) || timed;
    s_wasDown = down;
    if (!pressed)
        return;
    static int s_count = 0;
    char name[64];
    std::snprintf(name, sizeof(name), "ee_dump_%d.txt", s_count++);
    std::FILE *f = std::fopen(name, "w");
    if (!f)
        return;
    const EeKernelSnapshot snap = rt->eeScheduler().snapshot();
    const uint8_t *ram = rt->memory().getRDRAM();
    auto inRam = [](uint32_t a) { return (a & 0x1FFFFFFFu) < PS2_RAM_SIZE && (a & 0x1FFFFFFFu) >= 0x1000u; };
    auto rd32 = [&](uint32_t a) -> uint32_t
    {
        uint32_t v = 0;
        std::memcpy(&v, ram + ((a & 0x1FFFFFFFu) & ~3u), 4);
        return v;
    };
    static const char *kReg[32] = {"zero", "at", "v0", "v1", "a0", "a1", "a2", "a3", "t0", "t1", "t2", "t3", "t4", "t5", "t6", "t7",
                                   "s0", "s1", "s2", "s3", "s4", "s5", "s6", "s7", "t8", "t9", "k0", "k1", "gp", "sp", "fp", "ra"};
    std::fprintf(f, "EE ciclo=%llu rodando=%d threads=%zu\n", static_cast<unsigned long long>(snap.eeCycle), snap.runningThreadId,
                 snap.threads.size());
    for (const EeThreadSnapshot &t : snap.threads)
    {
        std::fprintf(f, "\n== thread %d status=%d espera=%d id=%d prio=%d/%d pc=%08x ra=%08x sp=%08x entrada=%08x pilha=%08x/%u wake=%u susp=%d inv=%u\n",
                     t.id, static_cast<int>(t.status), static_cast<int>(t.waitReason), t.waitId, t.currentPriority, t.initialPriority, t.pc,
                     t.ra, t.sp, t.entry, t.stack, t.stackSize, t.wakeupCount, t.suspendCount, t.invocationDepth);
        for (int r = 0; r < 32; ++r)
            std::fprintf(f, "%s=%08x%s", kReg[r], t.gpr[r], (r % 8 == 7) ? "\n" : " ");
        if (!ram)
            continue;
        // memoria apontada por a0-a3, v0, s0-s7
        static const int kPtrRegs[] = {4, 5, 6, 7, 2, 16, 17, 18, 19, 20, 21, 22, 23};
        for (int r : kPtrRegs)
        {
            const uint32_t a = t.gpr[r];
            if (!inRam(a))
                continue;
            std::fprintf(f, "  [%s] %08x:", kReg[r], a);
            char txt[65] = {};
            for (uint32_t i = 0; i < 64u; ++i)
            {
                const uint8_t b = ram[((a & 0x1FFFFFFFu) + i) % PS2_RAM_SIZE];
                if (i < 32u)
                    std::fprintf(f, " %02x", b);
                txt[i] = (b >= 32 && b < 127) ? static_cast<char>(b) : '.';
            }
            std::fprintf(f, " |%s|\n", txt);
        }
        // enderecos de codigo na pilha (provaveis enderecos de retorno)
        const uint32_t sp = t.gpr[29];
        if (inRam(sp))
        {
            std::fprintf(f, "  pilha:");
            int n = 0;
            for (uint32_t off = 0; off < 0x1000u && n < 48; off += 4u)
            {
                const uint32_t v = rd32(sp + off);
                if (v >= 0x00100000u && v < 0x00400000u && (v & 3u) == 0u)
                {
                    std::fprintf(f, " +%x:%08x", off, v);
                    ++n;
                }
            }
            std::fprintf(f, "\n");
            // pilha crua em volta do sp (sp-0x200 .. sp+0x300): frames ja desfeitos e os vivos, para ver quem gravou
            // um valor estranho num slot de ra
            for (uint32_t off = 0; off < 0x500u; off += 0x20u)
            {
                const uint32_t a = sp - 0x200u + off;
                std::fprintf(f, "  %08x%s", a, a == sp ? "*" : " ");
                for (uint32_t k = 0; k < 0x20u; k += 4u)
                    std::fprintf(f, " %08x", rd32(a + k));
                std::fprintf(f, "\n");
            }
            // ponteiros na pilha que apontam para texto (o que o strtod/sscanf estava lendo, nomes de arquivo...)
            int texts = 0;
            for (uint32_t off = 0; off < 0x1000u && texts < 24; off += 4u)
            {
                const uint32_t p = rd32(sp + off);
                if (!inRam(p))
                    continue;
                char txt[49] = {};
                uint32_t len = 0;
                for (; len < 48u; ++len)
                {
                    const uint8_t b = ram[((p & 0x1FFFFFFFu) + len) % PS2_RAM_SIZE];
                    if (b < 32 || b >= 127)
                        break;
                    txt[len] = static_cast<char>(b);
                }
                if (len >= 6u)
                {
                    std::fprintf(f, "  texto pilha+%x -> %08x: \"%s\"\n", off, p, txt);
                    ++texts;
                }
            }
        }
    }
    std::fclose(f);
    std::fprintf(stderr, "[EE dump] F12: gravado %s\n", name);
}

#ifdef PS2X_GS_PARALLEL
// PS2_GS_RENDERER=parallel: a GS roda no parallel-gs e o quadro chega como textura compartilhada.
static bool s_parallelGs = false;
static Texture2D s_parallelTex{};
static float s_parallelAspect = 0.0f;

static void ShutdownParallelGs(PS2Runtime *rt)
{
    if (!s_parallelGs)
        return;
    ParallelGSDropFrame();
    if (s_parallelTex.id)
        UnloadTexture(s_parallelTex);
    s_parallelTex = {};
    rt->gs().setRasterBackend(nullptr); // volta para o backend de CPU; o Vulkan sai antes do contexto GL
    s_parallelGs = false;
}
#endif

// [VIF1 async] ps2_memory.cpp
bool ps2Vif1AsyncOnWorker();
void ps2Vif1AsyncFence();
bool ps2GifAsyncEnabled();                                                      // ps2_memory.cpp
void ps2GifAsyncSubmit(GS &gs, const uint8_t *data, uint32_t sizeBytes, int path); // ps2_memory.cpp
void ps2Vif1AsyncSetNotify(void (*fn)());
static PS2Runtime *s_vif1NotifyRuntime = nullptr;

extern std::atomic<uint64_t> g_ps2GameFrames; // flips do jogo (abaixo)
extern std::atomic<uint64_t> g_ps2EeIdleNs;      // EeScheduler.cpp
extern std::atomic<uint64_t> g_ps2GsQueueFullNs; // gs_threaded_backend.cpp
extern std::atomic<uint64_t> g_ps2GsCallWaitNs;

// A janela mostrou o quadro da GPU (resolucao interna > 1x) na ultima atualizacao: o UploadFrame so pede o present e
// nao copia/envia a imagem da CPU para a textura reserva. Esse glTexSubImage a cada atualizacao esperava o driver
// (ocupado com a thread da GS) e a janela caia para ~14 atualizacoes/s na luta a 3x. PS2_HOST_CPUFRAME=1 volta.
static bool g_hostGpuFrameActive = false;

static void UploadFrame(Texture2D &tex, PS2Runtime *rt, uint32_t &outWidth, uint32_t &outHeight)
{
    static uint64_t s_lastPresentationTick = std::numeric_limits<uint64_t>::max();
    static bool s_hasLatchedInitialFrame = false;
    static uint32_t s_lastDisplayFbp = std::numeric_limits<uint32_t>::max();
    static uint32_t s_lastSourceFbp = std::numeric_limits<uint32_t>::max();
    static bool s_lastPreferred = false;
    static uint32_t s_lastWidth = 0u;
    static uint32_t s_lastHeight = 0u;
    static bool s_hasUploadedFrame = false;
    static std::vector<uint8_t> s_scratch;
    static std::vector<uint8_t> s_uploadBuffer(DEFAULT_FB_SIZE, 0u);

    // [diag] PS2_PACELOG=1: a cada 5 s, o intervalo entre atualizacoes da janela (maior, e quantas passaram de 25 e 40
    // ms) e, para cada imagem nova que chega na tela, por quantas atualizacoes a anterior ficou (25 fps num monitor de
    // 60 Hz: 2 e 3 alternados; 4+ e um quadro que demorou).
    static const bool s_pace = std::getenv("PS2_PACELOG") != nullptr;
    static auto s_paceLast = std::chrono::steady_clock::now();
    static auto s_paceT0 = s_paceLast;
    static double s_paceMax = 0.0;
    static uint32_t s_paceHost = 0u, s_paceOver25 = 0u, s_paceOver40 = 0u, s_paceNew = 0u, s_paceHold = 0u;
    static uint32_t s_paceHist[6] = {};
    static uint64_t s_paceHash = 0u;
    if (s_pace)
    {
        const auto now = std::chrono::steady_clock::now();
        const double ms = std::chrono::duration<double, std::milli>(now - s_paceLast).count();
        s_paceLast = now;
        ++s_paceHost;
        ++s_paceHold;
        s_paceMax = std::max(s_paceMax, ms);
        s_paceOver25 += ms > 25.0 ? 1u : 0u;
        s_paceOver40 += ms > 40.0 ? 1u : 0u;
        const double secs = std::chrono::duration<double>(now - s_paceT0).count();
        if (secs >= 5.0)
        {
            // com o tempo desde o inicio e o fps do jogo (flips) e dos vsyncs, para cruzar com o profiler
            static const auto s_paceStart = now;
            static uint64_t s_paceGame0 = 0u, s_paceVsync0 = 0u;
            const uint64_t game = g_ps2GameFrames.load(std::memory_order_relaxed);
            const uint64_t vsync = rt->eeScheduler().currentVSyncTick();
            // EE: parado sem nada para rodar (esperando o relogio/vsync), esperando a fila da GS e chamadas sincronas da GS
            const double idleMs = static_cast<double>(g_ps2EeIdleNs.exchange(0u, std::memory_order_relaxed)) / 1e6 / secs;
            const double queueMs = static_cast<double>(g_ps2GsQueueFullNs.exchange(0u, std::memory_order_relaxed)) / 1e6 / secs;
            const double callMs = static_cast<double>(g_ps2GsCallWaitNs.exchange(0u, std::memory_order_relaxed)) / 1e6 / secs;
            std::fprintf(stderr, "[ritmo tela] t=%.0fs jogo %.1f fps, vsync %.1f/s, EE ms/s: ocioso %.0f fila GS cheia %.0f chamadas GS %.0f | "
                                 "janela %.1f/s (maior intervalo %.0f ms, >25ms %u, >40ms %u) | "
                                 "imagens novas %.1f/s, atualizacoes por imagem 1:%u 2:%u 3:%u 4:%u 5+:%u\n",
                         std::chrono::duration<double>(now - s_paceStart).count() + secs, (game - s_paceGame0) / secs,
                         (vsync - s_paceVsync0) / secs, idleMs, queueMs, callMs, s_paceHost / secs, s_paceMax, s_paceOver25,
                         s_paceOver40, s_paceNew / secs, s_paceHist[1], s_paceHist[2], s_paceHist[3], s_paceHist[4], s_paceHist[5]);
            s_paceGame0 = game;
            s_paceVsync0 = vsync;
            s_paceT0 = now;
            s_paceMax = 0.0;
            s_paceHost = s_paceOver25 = s_paceOver40 = s_paceNew = 0u;
            std::fill(std::begin(s_paceHist), std::end(s_paceHist), 0u);
        }
    }

    const uint64_t currentTick = rt->eeScheduler().currentVSyncTick();
    // Com o present no vsync (padrao) o latch so copia o ultimo quadro pronto: a cada atualizacao da janela, para o
    // quadro aparecer assim que fica pronto. PS2_GS_PRESENT_SYNC=1: so quando o vsync muda (o latch espera a fila).
    static const bool s_latchEveryFrame = []
    {
        const char *e = std::getenv("PS2_GS_PRESENT_SYNC");
        return !(e && e[0] == '1');
    }();
    const bool needsLatch = !s_hasLatchedInitialFrame || currentTick != s_lastPresentationTick || s_latchEveryFrame;
    if (needsLatch)
    {
        rt->gs().latchHostPresentationFrame();
        s_lastPresentationTick = currentTick;
        s_hasLatchedInitialFrame = true;
    }
    else if (s_hasUploadedFrame)
    {
        outWidth = (s_lastWidth != 0u) ? s_lastWidth : FB_WIDTH;
        outHeight = (s_lastHeight != 0u) ? s_lastHeight : DEFAULT_DISPLAY_HEIGHT;
        return;
    }

    // (o pulo fica depois do else do latch: antes ele pegava o else e a imagem da CPU nunca mais era atualizada - na
    // troca para PSS/telas sem quadro da GPU aparecia a imagem velha do boot, rosa)
    static const bool s_cpuFrameAlways = [] { const char *e = std::getenv("PS2_HOST_CPUFRAME"); return e && e[0] == '1'; }();
    if (g_hostGpuFrameActive && !s_cpuFrameAlways && s_hasUploadedFrame)
    {
        outWidth = (s_lastWidth != 0u) ? s_lastWidth : FB_WIDTH;
        outHeight = (s_lastHeight != 0u) ? s_lastHeight : DEFAULT_DISPLAY_HEIGHT;
        return;
    }

    s_scratch.clear();
    uint32_t width = 0u;
    uint32_t height = 0u;
    uint32_t displayFbp = 0u;
    uint32_t sourceFbp = 0u;
    bool usedPreferredDisplaySource = false;
    if (!rt->gs().copyLatchedHostPresentationFrame(s_scratch,
                                                   width,
                                                   height,
                                                   &displayFbp,
                                                   &sourceFbp,
                                                   &usedPreferredDisplaySource))
    {
        Image blank = GenImageColor(FB_WIDTH, FB_HEIGHT, MAGENTA);
        UpdateTexture(tex, blank.data);
        UnloadImage(blank);
        outWidth = FB_WIDTH;
        outHeight = DEFAULT_DISPLAY_HEIGHT;
        s_lastWidth = outWidth;
        s_lastHeight = outHeight;
        s_hasUploadedFrame = true;
        return;
    }

    if (s_pace && !s_scratch.empty())
    {
        uint64_t h = 1469598103934665603ull;
        for (size_t i = 0; i + 4u <= s_scratch.size(); i += 4u * 211u)
        {
            uint32_t v;
            std::memcpy(&v, &s_scratch[i], 4u);
            h = (h ^ v) * 1099511628211ull;
        }
        if (h != s_paceHash)
        {
            s_paceHash = h;
            ++s_paceNew;
            ++s_paceHist[std::min<uint32_t>(s_paceHold > 0u ? s_paceHold - 1u : 0u, 5u)];
            s_paceHold = 1u;
        }
    }

    {
        // imagem da tela junto da captura do trace da GS (F11), ou nos segundos de PS2_SHOT_SECS=a,b,c (shot_<s>.png
        // no diretorio atual, sem precisar do trace)
        std::string shotPath;
        static const std::vector<double> s_shotSecs = []
        {
            std::vector<double> v;
            for (const char *p = std::getenv("PS2_SHOT_SECS"); p && *p;)
            {
                char *end = nullptr;
                const double t = std::strtod(p, &end);
                if (end == p)
                    break;
                v.push_back(t);
                p = (*end == ',') ? end + 1 : end;
            }
            return v;
        }();
        static const auto s_shotStart = std::chrono::steady_clock::now();
        static size_t s_nextShot = 0u;
        bool shot = GsTrace::takeShot(shotPath);
        if (!shot && s_nextShot < s_shotSecs.size() &&
            std::chrono::duration<double>(std::chrono::steady_clock::now() - s_shotStart).count() >= s_shotSecs[s_nextShot])
        {
            char name[64];
            std::snprintf(name, sizeof(name), "shot_%05.1f.png", s_shotSecs[s_nextShot++]);
            shotPath = name;
            shot = true;
        }
        if (shot && width && height && s_scratch.size() >= size_t(width) * height * 4u)
        {
            std::vector<uint8_t> rgba(s_scratch.begin(), s_scratch.begin() + size_t(width) * height * 4u);
            for (size_t i = 3; i < rgba.size(); i += 4)
                rgba[i] = 0xFFu;
            Image shot{rgba.data(), static_cast<int>(width), static_cast<int>(height), 1, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8};
            ExportImage(shot, shotPath.c_str());
        }
    }

    PS2_IF_AGRESSIVE_LOGS({
        static uint32_t s_uploadDebugCount = 0u;
        if (s_uploadDebugCount < 128u ||
            displayFbp != s_lastDisplayFbp ||
            sourceFbp != s_lastSourceFbp ||
            usedPreferredDisplaySource != s_lastPreferred ||
            width != s_lastWidth ||
            height != s_lastHeight)
        {
            std::cout << "[frame:upload] idx=" << s_uploadDebugCount
                      << " tick=" << currentTick
                      << " displayFbp=" << displayFbp
                      << " sourceFbp=" << sourceFbp
                      << " size=" << width << "x" << height
                      << " preferred=" << static_cast<uint32_t>(usedPreferredDisplaySource ? 1u : 0u)
                      << std::endl;
        }
        ++s_uploadDebugCount;
    });
    s_lastDisplayFbp = displayFbp;
    s_lastSourceFbp = sourceFbp;
    s_lastPreferred = usedPreferredDisplaySource;
    s_lastWidth = width;
    s_lastHeight = height;

    std::fill(s_uploadBuffer.begin(), s_uploadBuffer.end(), 0u);
    if (!s_scratch.empty() && width != 0u && height != 0u)
    {
        const uint32_t copyWidth = std::min<uint32_t>(width, FB_WIDTH);
        const uint32_t copyHeight = std::min<uint32_t>(height, FB_HEIGHT);
        const size_t srcRowBytes = static_cast<size_t>(width) * 4u;
        const size_t dstRowBytes = static_cast<size_t>(FB_WIDTH) * 4u;
        const size_t copyRowBytes = static_cast<size_t>(copyWidth) * 4u;
        for (uint32_t y = 0; y < copyHeight; ++y)
        {
            const size_t srcOffset = static_cast<size_t>(y) * srcRowBytes;
            const size_t dstOffset = static_cast<size_t>(y) * dstRowBytes;
            if (srcOffset + copyRowBytes > s_scratch.size() ||
                dstOffset + copyRowBytes > s_uploadBuffer.size())
            {
                break;
            }
            std::memcpy(s_uploadBuffer.data() + dstOffset, s_scratch.data() + srcOffset, copyRowBytes);
        }
    }

    UpdateTexture(tex, s_uploadBuffer.data());
    outWidth = width;
    outHeight = height;
    s_hasUploadedFrame = true;
}

// [fps na tela] Contador no canto da janela. F3 liga/desliga; PS2_FPS_OVERLAY=0 comeca desligado.
//   FPS = quadros do jogo por segundo: o override do jogo chama ps2NoteGameFrame() no flip (UN5); sem isso,
//         quadros com desenho novo que chegaram ao present (o mesmo numero do [GS fps]).
//   VPS = vsyncs emulados por segundo, e a velocidade em relacao ao modo de video (50/60 Hz).
std::atomic<uint64_t> g_ps2GameFrames{0};
void ps2NoteGameFrame()
{
    g_ps2GameFrames.fetch_add(1u, std::memory_order_relaxed);
    ps2OsdNoteFrame(); // tempos de quadro do OSD
}
extern std::atomic<uint64_t> g_gsNewFramesTotal; // gs_cpu_backend.cpp
extern std::atomic<uint32_t> g_ps2VBlankPeriodUs; // EeScheduler.cpp
uint32_t ps2VBlankPeriodUs();                          // EeScheduler.cpp: com o periodo imposto pelo jogo (120 fps)

// [pausa] P ou Pause/Break na janela congela o jogo: a thread do EE (todas as threads do jogo e o IOP) espera antes
// do proximo vsync (EeScheduler::processDueDeadlines) e o audio sai mudo sem gastar o que ja estava na fila
// (ps2_audio.cpp). A janela segue mostrando o ultimo quadro, e o F1/F3 continuam. Pausado, F7 avanca um vsync.
std::atomic<bool> g_ps2Paused{false};
std::atomic<uint32_t> g_ps2PauseSteps{0};

// [diag] PS2_CALL_HIST=1: conta as chamadas (JAL/JALR) por destino. F6 grava call_hist_N.txt com as contagens desde o
// F6 anterior (e os flips do jogo no intervalo) e zera; serve para achar o codigo de uma tela comparando duas janelas.
std::atomic<uint32_t> *g_ps2CallHist = nullptr;
static void PollCallHistKey()
{
    static const bool on = []
    {
        const char *e = std::getenv("PS2_CALL_HIST");
        if (e && *e && *e != '0')
            g_ps2CallHist = new std::atomic<uint32_t>[0x2000000u >> 2]();
        return g_ps2CallHist != nullptr;
    }();
    if (!on || !IsKeyPressed(KEY_F6))
        return;
    static int n = 0;
    static uint64_t lastFrames = 0;
    const uint64_t frames = g_ps2GameFrames.load(std::memory_order_relaxed);
    char name[64];
    std::snprintf(name, sizeof(name), "call_hist_%d.txt", n++);
    if (FILE *f = std::fopen(name, "w"))
    {
        std::fprintf(f, "# flips %llu\n", (unsigned long long)(frames - lastFrames));
        for (uint32_t i = 0; i < (0x2000000u >> 2); ++i)
        {
            const uint32_t c = g_ps2CallHist[i].exchange(0, std::memory_order_relaxed);
            if (c)
                std::fprintf(f, "%08x\t%u\n", i << 2, c);
        }
        std::fclose(f);
    }
    lastFrames = frames;
    std::fprintf(stderr, "[callhist] %s gravado\n", name);
}

static void PollPauseKeys()
{
    PollCallHistKey();
    if (IsKeyPressed(KEY_P) || IsKeyPressed(KEY_PAUSE))
    {
        const bool paused = !g_ps2Paused.load(std::memory_order_relaxed);
        g_ps2PauseSteps.store(0u, std::memory_order_relaxed);
        g_ps2Paused.store(paused, std::memory_order_release);
        std::fprintf(stderr, "[pausa] %s\n", paused ? "jogo pausado (P de novo continua, F7 avanca um vsync)" : "jogo continuando");
    }
    if (IsKeyPressed(KEY_F7) && g_ps2Paused.load(std::memory_order_relaxed))
        g_ps2PauseSteps.fetch_add(1u, std::memory_order_release);
}

static void DrawPauseOverlay()
{
    if (!g_ps2Paused.load(std::memory_order_relaxed))
        return;
    const char *title = ps2Tr("PAUSED", "PAUSADO");
    const char *hint = ps2Tr("P goes on  |  F7 steps one vsync", "P continua  |  F7 avanca um vsync");
    const int big = std::max(24, GetScreenHeight() / 14);
    const int small = std::max(12, big / 3);
    const int tw = MeasureText(title, big), hw = MeasureText(hint, small);
    const int w = std::max(tw, hw) + 40, h = big + small + 32;
    const int x = (GetScreenWidth() - w) / 2, y = (GetScreenHeight() - h) / 2;
    DrawRectangle(x, y, w, h, Color{0, 0, 0, 170});
    DrawText(title, x + (w - tw) / 2, y + 12, big, Color{255, 255, 255, 255});
    DrawText(hint, x + (w - hw) / 2, y + 20 + big, small, Color{210, 210, 210, 255});
}

// Contador de FPS ligado: F3 ou a caixa "Mostrar FPS" no F1; gravado em ps2recomp_settings.ini (show_fps).
std::atomic<bool> g_ps2ShowFps{false};
// VSync da janela (F1 > Video): a troca de buffers espera o monitor (sem rasgos); desligado a janela segue o
// SetTargetFPS com a taxa do monitor. Aplicado pela thread da janela (ApplyHostVsync); gravado como vsync.
std::atomic<bool> g_ps2HostVsync{false};
static int s_hostTargetFps = 60;
// Fullscreen at a refresh rate that is a multiple of the game's fps (F1 > Video); saved as match_refresh.
std::atomic<bool> g_ps2MatchRefresh{true};
extern std::atomic<bool> g_ps2Fullscreen;
extern std::atomic<int64_t> g_ps2VBlankNudgeNs; // EeScheduler.cpp
uint32_t ps2VBlankPeriodUs();
// When the window shows a picture. Without VSync: as soon as the game finishes one (a clock of its own, even at the
// monitor's rate, showed some for two updates and lost others). With VSync: at every refresh, and if the monitor's rate
// is a multiple of the game's the game's vsyncs are kept in step with it, with the picture ready a third of a refresh early.
double ps2PictureTime(unsigned long long pic); // ps2_host_win.cpp
void ps2WaitUntilMs(double ms);
static void PaceWindow()
{
    static int s_vsync = -1, s_hz = 0;
    static double s_checked = -10.0;
    static unsigned long long s_shown = 0;
    static const bool s_free = [] { const char *e = std::getenv("PS2_HOST_PACE"); return e && e[0] == '0'; }(); // as before
    const int gameHz = ps2VideoSettings().fps.load(std::memory_order_relaxed) == 120 ? 120 : 60;
    const bool full = g_ps2Fullscreen.load(std::memory_order_relaxed) && g_ps2MatchRefresh.load(std::memory_order_relaxed);
    static bool s_wasMatched = false;
    const bool match = full && IsWindowFocused();
    if (match != s_wasMatched || GetTime() - s_checked > 1.0)
    {
        s_wasMatched = match;
        s_checked = GetTime();
        s_hz = ps2MatchRefresh(GetWindowHandle(), gameHz, match);
    }
    const bool inStep = s_hz >= gameHz - 1 && std::abs((s_hz + gameHz / 2) / gameHz * gameHz - s_hz) <= 1;
    const int want = g_ps2HostVsync.load(std::memory_order_relaxed) || (match && inStep) ? 1 : 0;
    if (want != s_vsync)
    {
        s_vsync = want;
        if (want)
            SetWindowState(FLAG_VSYNC_HINT); // glfwSwapInterval(1)
        else
            ClearWindowState(FLAG_VSYNC_HINT); // glfwSwapInterval(0)
        SetTargetFPS(s_free && !want ? s_hostTargetFps : 0);
        std::fprintf(stderr, "[window] vsync %s\n", want ? "on" : "off");
    }
    double age = 0.0;
    const unsigned long long pic = ps2WaitPicture(s_shown, want || s_free ? 0.0 : 25.0, &age);
    if (pic == s_shown)
        return;
    static const bool s_even = [] { const char *e = std::getenv("PS2_EVEN_PACE"); return !(e && e[0] == '0'); }(); // 0: shown as finished
    if (s_even && !want && !s_free)
        if (const double ms = ps2PictureTime(pic); ms > 0.0)
            ps2WaitUntilMs(ms);
    static const bool s_log = std::getenv("PS2_PACELOG") != nullptr;
    if (s_log)
    {
        static Ps2PaceStat s_stat;
        static double s_last = GetTime();
        static unsigned long long s_lost = 0;
        const double now = GetTime();
        s_stat.note((now - s_last) * 1000.0, ps2VBlankPeriodUs() / 1000.0);
        s_last = now;
        s_lost += pic - s_shown - 1u;
        if (s_stat.sum >= 5000.0)
        {
            s_stat.print("pictures shown");
            std::fprintf(stderr, "[pace] never shown: %llu, age when taken %.1f ms, monitor %d Hz\n", s_lost, age, s_hz);
            s_lost = 0;
        }
    }
    s_shown = pic;
    if (want && inStep)
    {
        const double refresh = 1000.0 / s_hz;
        if (age < refresh * 1.5) // (a late picture says nothing about the phase)
            g_ps2VBlankNudgeNs.store(static_cast<int64_t>(std::clamp((age - refresh * 0.35) * 0.03, -0.1, 0.1) * 1e6), std::memory_order_relaxed);
    }
}
// Widescreen 16:9 (camera do jogo, aplicado pelo override do UN5): F1 > Video; gravado como widescreen=1.
std::atomic<bool> g_ps2Widescreen{false};
// Options that only change when the game starts: what F1 has now (saved in the .ini), next to what is in use
// (ps2VideoSettings().fps, g_ps2Widescreen, g_ps2Card100).
std::atomic<int> g_ps2FpsNext{30};
std::atomic<bool> g_ps2WideNext{false};
// Memory card with everything unlocked: <game folder>/card100 in place of mc0 / mc1.
std::atomic<bool> g_ps2Card100{false}, g_ps2Card100Next{false};
std::atomic<int> g_ps2UiLang{kPs2LangEn};
// Tela cheia (F11 ou F1 > Video): janela sem borda do tamanho do monitor, sem trocar o modo de video; gravado como
// fullscreen=1. Aplicado na thread principal antes de cada quadro.
std::atomic<bool> g_ps2Fullscreen{false};
static void PollFullscreenKey()
{
    if (IsKeyPressed(KEY_F11))
        g_ps2Fullscreen = !g_ps2Fullscreen.load();
    if (g_ps2Fullscreen.load(std::memory_order_relaxed) != IsWindowState(FLAG_BORDERLESS_WINDOWED_MODE))
        ToggleBorderlessWindowed();
}
// Draw distance do RPG (F1 > Game): multiplicador inteiro (1 = original .. 10) das distancias de NPCs, bandidos,
// itens/baus/caixas e armadilhas, lido pelos patches do overlay ADV (un5_fps.cpppatch via un5DrawDistBits);
// gravado como draw_distance.
std::atomic<int> g_ps2DrawDist{1};
// Cheats do UN5 (F1 > Game): sem Extra Hit, sem JanKenPon, sem personagem de suporte. Lidos pelas trocas de instrucao
// do modulo PNACH_CHEATS (tools/overlays/un5_cheats.cpppatch) e pelo un5_overrides.cpp; gravados como no_extra_hit etc.
std::atomic<bool> g_ps2NoExtraHit{false};
std::atomic<bool> g_ps2NoJankenpon{false};
std::atomic<bool> g_ps2NoSupport{false};

PS2Runtime::PS2Runtime()
{
    m_iopHost = std::make_unique<PS2IopHostAdapter>(*this);
    m_iopSubsystem = std::make_unique<ps2x::iop::IopSubsystem>(*m_iopHost);

    m_eeScheduler = std::make_unique<EeScheduler>(*this);

    // Assign rather than memset: R5900Context's constructor zeroes itself and
    // then applies the COP0 reset values, which a memset here would discard.
    m_cpuContext = R5900Context{};

    // R0 is always zero in MIPS
    m_cpuContext.r[0] = _mm_set1_epi32(0);
    m_cpuContext.vu0_vf[0] = _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f);
    m_cpuContext.vu0_q = 1.0f;
    m_cpuContext.vu0_r = _mm_castsi128_ps(_mm_set1_epi32(0x3F800000));

    // Stack pointer (SP) and global pointer (GP) will be set by the loaded ELF

    m_loadedModules.clear();
    m_guestHeapBlocks.clear();
    m_guestHeapBase = kGuestHeapDefaultBase;
    m_guestHeapEnd = kGuestHeapDefaultBase;
    m_guestHeapLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
    m_guestHeapSuggestedBase = kGuestHeapDefaultBase;
    m_guestHeapConfigured = false;
    m_asyncCallbackStackRegion = 0u;
    m_asyncCallbackStackFloor = kAsyncStackRegions[0][0];
    m_asyncCallbackStackTop = kAsyncStackRegions[0][1];
    m_mainStackBase = 0u;
}

void PS2Runtime::setDebugUiCallbacks(DebugUiCallback initCallback,
                                     DebugUiCallback drawCallback,
                                     DebugUiCallback shutdownCallback,
                                     void *userData)
{
    if (m_debugUiInitialized && m_debugUiShutdownCallback)
    {
        m_debugUiShutdownCallback(*this, m_debugUiUserData);
        m_debugUiInitialized = false;
    }

    m_debugUiInitCallback = initCallback;
    m_debugUiDrawCallback = drawCallback;
    m_debugUiShutdownCallback = shutdownCallback;
    m_debugUiUserData = userData;
}

PS2Runtime::~PS2Runtime()
{
    try
    {
        requestStop();
        m_iopSubsystem.reset();
        m_iopHost.reset();
#if defined(PLATFORM_VITA)
        m_audioBackend.stopAll();
        m_audioBackend.setAudioReady(false);
#else
        if (IsAudioDeviceReady())
        {
            CloseAudioDevice();
            m_audioBackend.setAudioReady(false);
        }
#endif
        if (m_debugUiInitialized && m_debugUiShutdownCallback)
        {
            m_debugUiShutdownCallback(*this, m_debugUiUserData);
            m_debugUiInitialized = false;
        }

        if (IsWindowReady())
        {
#ifdef PS2X_GS_PARALLEL
            ShutdownParallelGs(this);
#endif
            CloseWindow();
        }

        m_loadedModules.clear();
    }
    catch (const std::exception &e)
    {
        std::cerr << "[~PS2Runtime] cleanup exception: " << e.what() << std::endl;
    }
    catch (...)
    {
        std::cerr << "[~PS2Runtime] cleanup exception: unknown" << std::endl;
    }
}

ps2x::iop::ModuleLoadResult PS2Runtime::loadIopModule(std::string_view path, const void *arguments, uint32_t argumentSize)
{
    auto scope = m_iopHost->enterCall(nullptr, m_memory.getRDRAM());
    return m_iopSubsystem->loadModule(path, arguments, argumentSize);
}

ps2x::iop::ModuleLoadResult PS2Runtime::loadIopModuleBuffer(uint32_t guestAddress, const void *arguments, uint32_t argumentSize)
{
    auto scope = m_iopHost->enterCall(nullptr, m_memory.getRDRAM());
    return m_iopSubsystem->loadModuleBuffer(guestAddress, arguments, argumentSize);
}

bool PS2Runtime::stopIopModule(int32_t moduleId, int32_t *result)
{
    auto scope = m_iopHost->enterCall(nullptr, m_memory.getRDRAM());
    return m_iopSubsystem->stopModule(moduleId, result);
}

ps2x::iop::RpcAbi PS2Runtime::selectIopRpcAbi(const ps2x::iop::RpcAbiRequest &request) const
{
    return m_iopSubsystem->selectRpcAbi(request);
}

bool PS2Runtime::canBindIopRpc(uint32_t sid) const noexcept
{
    return m_iopSubsystem->canBindRpc(sid);
}

ps2x::iop::RpcResult PS2Runtime::handleIopRpc(uint8_t *rdram, R5900Context *ctx, ps2x::iop::RpcRequest request)
{
    auto scope = m_iopHost->enterCall(ctx, rdram);
    request.callToken = scope.token();
    return m_iopSubsystem->handleRpc(request);
}

void PS2Runtime::notifyIopSifTransfer(uint8_t *rdram, const ps2x::iop::SifTransfer &transfer)
{
    auto scope = m_iopHost->enterCall(nullptr, rdram);
    m_iopSubsystem->onSifTransfer(transfer);
}

void PS2Runtime::advanceIopEeCycles(uint64_t eeCycles) noexcept
{
    m_iopSubsystem->runEeCycles(eeCycles);
}

void PS2Runtime::resetIop()
{
    m_iopSubsystem->reset();
}

ps2x::iop::DebugSnapshot PS2Runtime::iopDebugSnapshot() const
{
    return m_iopSubsystem->debugSnapshot();
}

uint32_t PS2Runtime::allocateIopMemory(uint32_t size, uint32_t alignment)
{
    return m_iopSubsystem ? m_iopSubsystem->allocateMemory(size, alignment) : 0u;
}

bool PS2Runtime::freeIopMemory(uint32_t address)
{
    return m_iopSubsystem && m_iopSubsystem->freeMemory(address);
}

bool PS2Runtime::readIopMemory(uint32_t address, void *destination, size_t size) const
{
    return m_iopSubsystem && m_iopSubsystem->readMemory(address, destination, size);
}

bool PS2Runtime::writeIopMemory(uint32_t address, const void *source, size_t size)
{
    return m_iopSubsystem && m_iopSubsystem->writeMemory(address, source, size);
}

bool PS2Runtime::zeroIopMemory(uint32_t address, size_t size)
{
    return m_iopSubsystem && m_iopSubsystem->zeroMemory(address, size);
}

bool PS2Runtime::isIopMemoryRange(uint32_t address, size_t size) const
{
    return m_iopSubsystem && m_iopSubsystem->isMemoryRange(address, size);
}

bool PS2Runtime::syncCoreSubsystems()
{
    uint8_t *const rdram = m_memory.getRDRAM();
    uint8_t *const gsVram = m_memory.getGSVRAM();
    if (!rdram || !gsVram)
    {
        return false;
    }

    if (m_boundRdram == rdram && m_boundGSVram == gsVram)
    {
        return true;
    }

    m_gs.init(gsVram, static_cast<uint32_t>(PS2_GS_VRAM_SIZE), &m_memory.gs());
    // [GIF async] o arbitro so ordena; o processamento vai para a fila da thread do GIF (ps2_memory.cpp)
    m_gifArbiter.setProcessPacketFn([this](const uint8_t *data, uint32_t size)
                                    {
                                        extern int g_un5CurGifPath;
                                        if (ps2GifAsyncEnabled())
                                            ps2GifAsyncSubmit(m_gs, data, size, g_un5CurGifPath);
                                        else
                                            m_gs.processGIFPacket(data, size); });
    extern GS *g_ps2DirectGifGs; // ps2_memory.cpp: o mesmo processamento, sem a copia da fila do arbitro
    g_ps2DirectGifGs = &m_gs;
    extern VU1Interpreter *g_ps2Vu1Main; // vif1_lane.h
    g_ps2Vu1Main = &m_vu1;
    // [VIF1 async] a thread do VIF1 avisa o escalonador do EE quando termina uma cadeia (evento Dmac)
    s_vif1NotifyRuntime = this;
    ps2Vif1AsyncSetNotify([]
                          {
                              if (s_vif1NotifyRuntime)
                                  s_vif1NotifyRuntime->postEeEvent(EeEvent{EeEventType::Dmac, 1u, 0u}); });
    m_memory.setGifArbiter(&m_gifArbiter);
    m_memory.setVu1MscalCallback([this](uint32_t startPC, uint32_t top, uint32_t itop)
                                 {
                                     // [VIF1 async] na thread do VIF1 o contexto do EE e de outra thread: usa um so dela
                                     static R5900Context s_vif1ThreadContext{};
                                     R5900Context *cpuContext = ps2Vif1AsyncOnWorker() ? &s_vif1ThreadContext
                                                                : (m_eeScheduler ? m_eeScheduler->currentContext() : nullptr);
                                     if (!cpuContext)
                                     {
                                         cpuContext = &m_cpuContext;
                                     }
                                     m_vu1.state().dBitEnabled =
                                         (cpuContext->vu0_fbrst & (1u << 10)) != 0u;
                                     m_vu1.state().tBitEnabled =
                                         (cpuContext->vu0_fbrst & (1u << 11)) != 0u;
                                     m_vu1.execute(m_memory.getVU1Code(), PS2_VU1_CODE_SIZE,
                                                   m_memory.getVU1Data(), PS2_VU1_DATA_SIZE,
                                                   m_gs, &m_memory, startPC, top, itop, 65536);
                                     cpuContext->vu0_vpu_stat =
                                         (cpuContext->vu0_vpu_stat & ~0x0600u) |
                                         (m_vu1.state().stoppedByD ? 0x0200u : 0u) |
                                         (m_vu1.state().stoppedByT ? 0x0400u : 0u); });
    m_memory.setVu1MscntCallback([this](uint32_t top, uint32_t itop)
                                 {
                                     // [VIF1 async] na thread do VIF1 o contexto do EE e de outra thread: usa um so dela
                                     static R5900Context s_vif1ThreadContext{};
                                     R5900Context *cpuContext = ps2Vif1AsyncOnWorker() ? &s_vif1ThreadContext
                                                                : (m_eeScheduler ? m_eeScheduler->currentContext() : nullptr);
                                     if (!cpuContext)
                                     {
                                         cpuContext = &m_cpuContext;
                                     }
                                     m_vu1.state().dBitEnabled =
                                         (cpuContext->vu0_fbrst & (1u << 10)) != 0u;
                                     m_vu1.state().tBitEnabled =
                                         (cpuContext->vu0_fbrst & (1u << 11)) != 0u;
                                     m_vu1.resume(m_memory.getVU1Code(), PS2_VU1_CODE_SIZE,
                                                  m_memory.getVU1Data(), PS2_VU1_DATA_SIZE,
                                                  m_gs, &m_memory, top, itop, 65536);
                                     cpuContext->vu0_vpu_stat =
                                         (cpuContext->vu0_vpu_stat & ~0x0600u) |
                                         (m_vu1.state().stoppedByD ? 0x0200u : 0u) |
                                         (m_vu1.state().stoppedByT ? 0x0400u : 0u); });
    resetIop();
    m_vu0.reset();
    m_vu1.reset();

    m_boundRdram = rdram;
    m_boundGSVram = gsVram;
    return true;
}

bool PS2Runtime::initialize(const char *title)
{
    try
    {
        if (!m_memory.initialize())
        {
            std::cerr << "Failed to initialize PS2 memory" << std::endl;
            return false;
        }

        if (!syncCoreSubsystems())
        {
            std::cerr << "Failed to bind runtime core subsystems" << std::endl;
            return false;
        }
#if defined(PLATFORM_VITA)
        InitWindow(HOST_WINDOW_WIDTH, HOST_WINDOW_HEIGHT, title); // raylib vita does not support audio
#else
        SetConfigFlags(FLAG_WINDOW_RESIZABLE);
        InitWindow(HOST_WINDOW_WIDTH, HOST_WINDOW_HEIGHT, title);
        ps2GpuPresentInitHost(); // resolucao interna: o contexto da GS divide as texturas com o da janela
        InitAudioDevice();
        if (std::getenv("PS2_MUTE")) // tests
            SetMasterVolume(0.0f);
        m_audioBackend.setAudioReady(IsAudioDeviceReady());
#endif
#ifdef PS2X_GS_PARALLEL
        if (ParallelGSRequested())
        {
            try
            {
                m_gs.setRasterBackend(CreateParallelGSBackend(m_memory.gs()));
                s_parallelGs = true;
            }
            catch (const std::exception &e)
            {
                std::cerr << "[GS] parallel-gs indisponivel, seguindo com o backend padrao: " << e.what() << std::endl;
            }
        }
#endif
        {
            // Janela no ritmo do monitor (antes fixa em 60): com o jogo entre 80 e 100 fps a janela de 60/s mostrava
            // 1 ou 2 quadros por atualizacao de forma irregular e a luta parecia travada. PS2_HOST_FPS=<n> forca.
            int hostFps = 60;
#if !defined(PLATFORM_VITA)
            const int refresh = GetMonitorRefreshRate(GetCurrentMonitor());
            if (refresh >= 30 && refresh <= 500)
                hostFps = refresh;
#endif
            // (PaceWindow: only used with PS2_HOST_PACE=0)
            if (const char *e = std::getenv("PS2_HOST_FPS"); e && std::atoi(e) > 0)
                hostFps = std::atoi(e);
            std::fprintf(stderr, "[janela] %d atualizacoes por segundo\n", hostFps);
            s_hostTargetFps = hostFps;
            SetTargetFPS(hostFps);
        }
        if (m_debugUiInitCallback)
        {
            m_debugUiInitCallback(*this, m_debugUiUserData);
            m_debugUiInitialized = true;
        }

        return true;
    }
    catch (const std::exception &e)
    {
        std::cerr << "Failed to initialize PS2 runtime: " << e.what() << std::endl;
    }
    catch (...)
    {
        std::cerr << "Failed to initialize PS2 runtime: unknown exception" << std::endl;
    }

    return false;
}

bool PS2Runtime::loadELF(const std::string &elfPath)
{
    configureIoPathsFromElf(elfPath);

    std::ifstream file(elfPath, std::ios::binary);
    if (!file)
    {
        std::cerr << "Failed to open ELF file: " << elfPath << std::endl;
        return false;
    }

    file.seekg(0, std::ios::end);
    const std::streamoff fileSize = file.tellg();
    if (fileSize < static_cast<std::streamoff>(sizeof(ElfHeader)))
    {
        std::cerr << "ELF file is too small: " << elfPath << std::endl;
        return false;
    }
    file.seekg(0, std::ios::beg);

    ElfHeader header{};
    if (!file.read(reinterpret_cast<char *>(&header), sizeof(header)))
    {
        std::cerr << "Failed to read ELF header from: " << elfPath << std::endl;
        return false;
    }

    if (header.magic != ELF_MAGIC)
    {
        std::cerr << "Invalid ELF magic number" << std::endl;
        return false;
    }

    if (header.elf_class != 1u || header.endianness != 1u)
    {
        std::cerr << "Unsupported ELF format (expected 32-bit little-endian)." << std::endl;
        return false;
    }

    if (header.machine != EM_MIPS || header.type != ET_EXEC)
    {
        std::cerr << "Not a MIPS executable ELF file" << std::endl;
        return false;
    }

    if (header.phnum != 0u && header.phentsize < sizeof(ProgramHeader))
    {
        std::cerr << "Unsupported ELF program-header entry size: " << header.phentsize << std::endl;
        return false;
    }

    const uint64_t programHeaderTableEnd =
        static_cast<uint64_t>(header.phoff) +
        static_cast<uint64_t>(header.phnum) * static_cast<uint64_t>(header.phentsize);
    if (programHeaderTableEnd > static_cast<uint64_t>(fileSize))
    {
        std::cerr << "ELF program-header table is out of range." << std::endl;
        return false;
    }

    m_cpuContext.pc = header.entry;
    m_debugPc.store(m_cpuContext.pc, std::memory_order_relaxed);

    uint32_t maxLoadedRdramEnd = kGuestHeapDefaultBase;
    uint32_t moduleBase = std::numeric_limits<uint32_t>::max();
    uint32_t moduleEnd = 0u;
    bool loadedAnySegment = false;

    for (uint16_t i = 0; i < header.phnum; i++)
    {
        const uint64_t phOffset =
            static_cast<uint64_t>(header.phoff) +
            static_cast<uint64_t>(i) * static_cast<uint64_t>(header.phentsize);
        if (phOffset + sizeof(ProgramHeader) > static_cast<uint64_t>(fileSize))
        {
            std::cerr << "ELF program header " << i << " is out of range." << std::endl;
            return false;
        }

        ProgramHeader ph{};
        file.seekg(static_cast<std::streamoff>(phOffset), std::ios::beg);
        if (!file.read(reinterpret_cast<char *>(&ph), sizeof(ph)))
        {
            std::cerr << "Failed to read ELF program header " << i << std::endl;
            return false;
        }

        if (ph.type != PT_LOAD || ph.memsz == 0u)
        {
            continue;
        }

        if (ph.filesz > ph.memsz)
        {
            std::cerr << "ELF segment " << i << " has filesz > memsz." << std::endl;
            return false;
        }

        const uint64_t segmentFileEnd = static_cast<uint64_t>(ph.offset) + static_cast<uint64_t>(ph.filesz);
        if (segmentFileEnd > static_cast<uint64_t>(fileSize))
        {
            std::cerr << "ELF segment " << i << " exceeds file bounds." << std::endl;
            return false;
        }

        const bool scratch =
            ph.vaddr >= PS2_SCRATCHPAD_BASE &&
            ph.vaddr < (PS2_SCRATCHPAD_BASE + PS2_SCRATCHPAD_SIZE);

        uint32_t physAddr = 0u;
        try
        {
            physAddr = m_memory.translateAddress(ph.vaddr);
        }
        catch (const std::exception &e)
        {
            std::cerr << "Failed to translate ELF segment " << i
                      << " virtual address 0x" << std::hex << ph.vaddr
                      << std::dec << ": " << e.what() << std::endl;
            return false;
        }
        const uint64_t regionSize = scratch ? static_cast<uint64_t>(PS2_SCRATCHPAD_SIZE)
                                            : static_cast<uint64_t>(PS2_RAM_SIZE);
        const uint64_t segmentMemEnd = static_cast<uint64_t>(physAddr) + static_cast<uint64_t>(ph.memsz);
        if (segmentMemEnd > regionSize)
        {
            std::cerr << "ELF segment " << i << " exceeds "
                      << (scratch ? "scratchpad" : "RDRAM")
                      << " bounds (vaddr=0x" << std::hex << ph.vaddr
                      << " memsz=0x" << ph.memsz << std::dec << ")." << std::endl;
            return false;
        }

        uint8_t *destBase = scratch ? m_memory.getScratchpad() : m_memory.getRDRAM();
        if (!destBase)
        {
            std::cerr << "ELF segment " << i << " has no destination memory backing." << std::endl;
            return false;
        }

        uint8_t *dest = destBase + physAddr;
        if (ph.filesz > 0u)
        {
            file.seekg(static_cast<std::streamoff>(ph.offset), std::ios::beg);
            if (!file.read(reinterpret_cast<char *>(dest), ph.filesz))
            {
                std::cerr << "Failed to read ELF segment " << i << " payload." << std::endl;
                return false;
            }
        }

        if (ph.memsz > ph.filesz)
        {
            std::memset(dest + ph.filesz, 0, ph.memsz - ph.filesz);
        }

        RUNTIME_LOG("Loading segment: 0x" << std::hex << ph.vaddr
                                          << " - 0x" << (static_cast<uint64_t>(ph.vaddr) + static_cast<uint64_t>(ph.memsz))
                                          << " (filesz: 0x" << ph.filesz
                                          << ", memsz: 0x" << ph.memsz << ")"
                                          << std::dec << std::endl);

        if (!scratch)
        {
            maxLoadedRdramEnd = std::max(maxLoadedRdramEnd, static_cast<uint32_t>(segmentMemEnd));
        }

        if (ph.flags & 0x1u) // PF_X
        {
            const uint64_t execEnd = static_cast<uint64_t>(ph.vaddr) + static_cast<uint64_t>(ph.filesz);
            if (execEnd <= std::numeric_limits<uint32_t>::max())
            {
                m_memory.registerCodeRegion(ph.vaddr, static_cast<uint32_t>(execEnd));
            }
        }

        loadedAnySegment = true;
        moduleBase = std::min(moduleBase, ph.vaddr);
        const uint64_t segmentVirtualEnd = static_cast<uint64_t>(ph.vaddr) + static_cast<uint64_t>(ph.memsz);
        const uint32_t clampedVirtualEnd =
            (segmentVirtualEnd > std::numeric_limits<uint32_t>::max())
                ? std::numeric_limits<uint32_t>::max()
                : static_cast<uint32_t>(segmentVirtualEnd);
        moduleEnd = std::max(moduleEnd, clampedVirtualEnd);
    }

    if (!loadedAnySegment)
    {
        std::cerr << "ELF contains no loadable PT_LOAD segments." << std::endl;
        return false;
    }

    if (maxLoadedRdramEnd > PS2_RAM_SIZE)
    {
        maxLoadedRdramEnd = PS2_RAM_SIZE;
    }

    const uint32_t paddedEnd = (maxLoadedRdramEnd > (PS2_RAM_SIZE - kGuestHeapSafetyPad))
                                   ? PS2_RAM_SIZE
                                   : (maxLoadedRdramEnd + kGuestHeapSafetyPad);
    const uint32_t suggestedHeapBase = alignGuestHeapValue(paddedEnd, kGuestHeapDefaultAlignment);
    {
        std::lock_guard<std::mutex> lock(m_guestHeapMutex);
        if (!m_guestHeapConfigured)
        {
            const uint32_t hardLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
            m_guestHeapSuggestedBase = std::min(suggestedHeapBase, hardLimit);
            m_guestHeapBase = m_guestHeapSuggestedBase;
            m_guestHeapEnd = m_guestHeapSuggestedBase;
            m_guestHeapLimit = hardLimit;
        }
    }
    {
        std::lock_guard<std::mutex> lock(m_asyncCallbackStackMutex);
        m_asyncCallbackStackRegion = 0u;
        m_asyncCallbackStackFloor = kAsyncStackRegions[0][0];
        m_asyncCallbackStackTop = kAsyncStackRegions[0][1];
    }

    LoadedModule module;
    module.name = elfPath.substr(elfPath.find_last_of("/\\") + 1);
    module.baseAddress = (moduleBase == std::numeric_limits<uint32_t>::max()) ? 0x00100000u : moduleBase;
    module.size = (moduleEnd > module.baseAddress) ? static_cast<size_t>(moduleEnd - module.baseAddress) : 0u;
    module.active = true;

    m_loadedModules.push_back(module);

    uint32_t elfCrc32 = 0u;
    const bool elfCrc32Valid = computeFileCrc32(elfPath, elfCrc32);
    if (!elfCrc32Valid)
    {
        std::cerr << "[ps2xIOP] failed to compute ELF CRC32 for '" << elfPath << "'" << std::endl;
    }
    ps2x::iop::GameIdentity identity;
    identity.elfName = module.name;
    identity.entryPoint = m_cpuContext.pc;
    identity.crc32 = elfCrc32;
    std::string romError;
    if (!m_romDevice.configure(identity, &romError))
    {
        std::cerr << "[ROM0] failed to configure profile: " << romError << std::endl;
        return false;
    }

    m_iopSubsystem->reset();

    ps2_game_overrides::applyMatching(*this,
                                      elfPath,
                                      m_cpuContext.pc,
                                      elfCrc32,
                                      elfCrc32Valid);

    RUNTIME_LOG("ELF file loaded successfully. Entry point: 0x" << std::hex << m_cpuContext.pc << std::dec);
    return true;
}

const PS2Runtime::IoPaths &PS2Runtime::getIoPaths()
{
    return runtimeIoPaths();
}

void PS2Runtime::setIoPaths(const IoPaths &paths)
{
    IoPaths normalized = paths;
    normalized.elfPath = normalizeAbsolutePath(normalized.elfPath);
    normalized.elfDirectory = normalizeAbsolutePath(normalized.elfDirectory);
    normalized.hostRoot = normalizeAbsolutePath(normalized.hostRoot);
    normalized.cdRoot = normalizeAbsolutePath(normalized.cdRoot);
    normalized.mcRoot = normalizeAbsolutePath(normalized.mcRoot);
    normalized.cdImage = normalizeAbsolutePath(normalized.cdImage);

    if (normalized.elfDirectory.empty() && !normalized.elfPath.empty())
    {
        normalized.elfDirectory = normalized.elfPath.parent_path();
    }

    if (normalized.hostRoot.empty())
    {
        normalized.hostRoot = normalized.elfDirectory;
    }
    if (normalized.cdRoot.empty())
    {
        normalized.cdRoot = normalized.elfDirectory;
    }
    if (normalized.mcRoot.empty())
    {
        normalized.mcRoot = normalized.elfDirectory / "mc0";
    }

    runtimeIoPaths() = normalized;
}

// ---------------------------------------------------------------- configuracoes de video (janela do F1)
namespace
{
    std::filesystem::path videoSettingsPath()
    {
        return runtimeIoPaths().elfDirectory / "ps2recomp_settings.ini";
    }

    void videoSettingsLoad(Ps2VideoSettings &s)
    {
        g_ps2UiLang = ps2SystemLangIsPortuguese() ? kPs2LangPt : kPs2LangEn;
        std::ifstream in(videoSettingsPath());
        std::string line;
        while (std::getline(in, line))
        {
            const size_t eq = line.find('=');
            if (eq == std::string::npos || line.empty() || line[0] == '#' || line[0] == '[')
                continue;
            std::string key = line.substr(0, eq), value = line.substr(eq + 1);
            auto trim = [](std::string &t)
            {
                while (!t.empty() && (t.back() == ' ' || t.back() == '\r' || t.back() == '\t'))
                    t.pop_back();
                while (!t.empty() && (t.front() == ' ' || t.front() == '\t'))
                    t.erase(t.begin());
            };
            trim(key);
            trim(value);
            if (key == "aspect")
                s.aspect = value == "16:9" ? kPs2Aspect16x9 : (value == "stretch" ? kPs2AspectStretch : kPs2Aspect4x3);
            else if (key == "filter")
                s.linearFilter = value != "nearest";
            else if (key == "render_scale")
                s.renderScale = std::clamp(std::atoi(value.c_str()), 1, kPs2MaxRenderScale);
            else if (key == "show_fps")
                g_ps2ShowFps = value != "0";
            else if (key == "vsync")
                g_ps2HostVsync = value != "0";
            else if (key == "match_refresh")
                g_ps2MatchRefresh = value != "0";
            else if (key.rfind("osd_", 0) == 0)
            {
                for (int i = 0; i < kOsdItemCount; ++i)
                    if (key.compare(4, std::string::npos, ps2OsdItemKey(i)) == 0)
                        g_ps2OsdItems[i] = value != "0";
            }
            else if (key == "widescreen")
                g_ps2Widescreen = value != "0";
            else if (key == "fullscreen")
                g_ps2Fullscreen = value != "0";
            else if (key == "texture_replace")
                ps2TexReplaceSettings().replace = value != "0";
            else if (key == "texture_dump")
                ps2TexReplaceSettings().dump = value != "0";
            else if (ps2PadConfigLoadKey(key, value))
            {
            }
            else if (key == "fps")
            {
                const int f = std::atoi(value.c_str());
                s.fps = f >= 120 ? 120 : (f >= 60 ? 60 : 30);
            }
            else if (key == "uj_interp")
                s.ujInterp = value != "0";
            else if (key == "draw_distance")
                g_ps2DrawDist = std::clamp(std::atoi(value.c_str()), 1, 10);
            else if (key == "no_extra_hit")
                g_ps2NoExtraHit = value != "0";
            else if (key == "no_jankenpon")
                g_ps2NoJankenpon = value != "0";
            else if (key == "no_support")
                g_ps2NoSupport = value != "0";
            else if (key == "card100")
                g_ps2Card100 = value != "0";
            else if (key == "language")
                g_ps2UiLang = value == "pt" ? kPs2LangPt : kPs2LangEn;
        }
        g_ps2FpsNext = s.fps.load();
        g_ps2WideNext = g_ps2Widescreen.load();
        g_ps2Card100Next = g_ps2Card100.load();
    }
}

Ps2VideoSettings &ps2VideoSettings()
{
    static Ps2VideoSettings s_settings;
    static std::once_flag s_once;
    std::call_once(s_once, [] { videoSettingsLoad(s_settings); });
    return s_settings;
}

// Instalacao em arquivos soltos (o launcher extrai o DATA.CVM em DATA\ROFS): o patch de HostFS do jogo
// (tools/overlays/hostfs.pnach) so liga com essa pasta; sem ela o jogo le o DATA.CVM como no disco.
bool ps2HostFsLayout()
{
    static const bool s_on = []
    {
        const char *e = std::getenv("PS2_HOSTFS");
        if (e && e[0] == '0')
            return false;
        std::error_code ec;
        const bool dir = std::filesystem::is_directory(runtimeIoPaths().elfDirectory / "DATA" / "ROFS", ec);
        std::fprintf(stderr, "[hostfs] %s\n", dir ? "DATA/ROFS encontrada: o jogo le arquivos soltos (host0:)" : "sem DATA/ROFS: o jogo le o DATA.CVM");
        return dir;
    }();
    return s_on;
}

static std::string buildSettingsIni()
{
    const Ps2VideoSettings &s = ps2VideoSettings();
    std::ostringstream out;
    int aspect = s.aspect.load();
    // the widescreen that starts (or ends) with the next run takes the window's shape with it
    if (g_ps2WideNext != g_ps2Widescreen && aspect != kPs2AspectStretch)
        aspect = g_ps2WideNext ? kPs2Aspect16x9 : kPs2Aspect4x3;
    out << "# PS2Recomp: settings (F1 window, saved by themselves)\n[interface]\n";
    out << "language=" << (g_ps2UiLang.load() == kPs2LangPt ? "pt" : "en") << "\n[video]\n";
    out << "aspect=" << (aspect == kPs2Aspect16x9 ? "16:9" : aspect == kPs2AspectStretch ? "stretch" : "4:3") << "\n";
    out << "filter=" << (s.linearFilter.load() ? "linear" : "nearest") << "\n";
    out << "render_scale=" << s.renderScale.load() << "\n";
    out << "fps=" << g_ps2FpsNext.load() << "\n";
    out << "uj_interp=" << (s.ujInterp.load() ? 1 : 0) << "\n";
    out << "show_fps=" << (g_ps2ShowFps.load() ? 1 : 0) << "\n";
    out << "vsync=" << (g_ps2HostVsync.load() ? 1 : 0) << "\n";
    out << "match_refresh=" << (g_ps2MatchRefresh.load() ? 1 : 0) << "\n";
    for (int i = 0; i < kOsdItemCount; ++i)
        out << "osd_" << ps2OsdItemKey(i) << "=" << (g_ps2OsdItems[i].load() ? 1 : 0) << "\n";
    out << "widescreen=" << (g_ps2WideNext.load() ? 1 : 0) << "\n";
    out << "fullscreen=" << (g_ps2Fullscreen.load() ? 1 : 0) << "\n";
    out << "texture_replace=" << (ps2TexReplaceSettings().replace.load() ? 1 : 0) << "\n";
    out << "texture_dump=" << (ps2TexReplaceSettings().dump.load() ? 1 : 0) << "\n";
    out << "[game]\n";
    out << "draw_distance=" << g_ps2DrawDist.load() << "\n";
    out << "no_extra_hit=" << (g_ps2NoExtraHit.load() ? 1 : 0) << "\n";
    out << "no_jankenpon=" << (g_ps2NoJankenpon.load() ? 1 : 0) << "\n";
    out << "no_support=" << (g_ps2NoSupport.load() ? 1 : 0) << "\n";
    out << "card100=" << (g_ps2Card100Next.load() ? 1 : 0) << "\n";
    ps2PadConfigWrite(out);
    return out.str();
}

const char *ps2VideoSettingsSave()
{
    static std::string s_path;
    s_path = videoSettingsPath().string();
    std::ofstream out(videoSettingsPath(), std::ios::binary);
    if (!out)
        return "";
    out << buildSettingsIni();
    return s_path.c_str();
}

// Grava o .ini so quando algo mudou desde a ultima gravacao (chamado pelo F1 a cada quadro). Devolve o caminho
// (vazio se nao conseguiu gravar).
const char *ps2VideoSettingsAutoSave()
{
    static std::string s_last;
    static bool s_primed = false;
    if (!s_primed)
    {
        std::ifstream in(videoSettingsPath(), std::ios::binary);
        std::ostringstream ss;
        ss << in.rdbuf();
        s_last = ss.str();
        s_primed = true;
    }
    const std::string now = buildSettingsIni();
    if (now == s_last)
        return nullptr;
    const char *path = ps2VideoSettingsSave();
    if (*path)
        s_last = now;
    return path;
}

void PS2Runtime::configureIoPathsFromElf(const std::string &elfPath)
{
    IoPaths paths = runtimeIoPaths();
    paths.elfPath = normalizeAbsolutePath(std::filesystem::path(elfPath));
    if (!paths.elfPath.empty())
    {
        paths.elfDirectory = paths.elfPath.parent_path();
    }

    if (!paths.elfDirectory.empty())
    {
        paths.hostRoot = paths.elfDirectory;
        paths.cdRoot = paths.elfDirectory;
        paths.mcRoot = paths.elfDirectory / "mc0";
    }

    setIoPaths(paths);
    ps2VideoSettings(); // the .ini is in the folder just set
    std::error_code ec;
    if (g_ps2Card100 && !paths.elfDirectory.empty() && std::filesystem::is_directory(paths.elfDirectory / "card100" / "mc0", ec))
    {
        paths.mcRoot = paths.elfDirectory / "card100" / "mc0";
        setIoPaths(paths);
        std::fprintf(stderr, "[mc] memory card: card100\n");
    }
    else
        g_ps2Card100 = false;
}

namespace
{
    bool generatedFunctionTableSlot(uint32_t address, uint32_t &slot)
    {
        if ((address & 3u) != 0u || g_ps2RecompiledFunctionTableSlotCount == 0u)
        {
            return false;
        }

        if (address < g_ps2RecompiledFunctionTableBase || address >= g_ps2RecompiledFunctionTableEnd)
        {
            return false;
        }

        const uint32_t offset = address - g_ps2RecompiledFunctionTableBase;
        slot = offset >> 2;
        return slot < g_ps2RecompiledFunctionTableSlotCount;
    }

    constexpr uint32_t kOverlayHeaderMagic = 0x336F574Du; // 'MWo3'

    std::vector<PS2OverlayTable> &overlayTables()
    {
        static std::vector<PS2OverlayTable> tables;
        return tables;
    }

    // Ordem de carga dos overlays em cada endereco base (mais recente no fim). Um overlay menor carregado por cima de
    // um maior deixa o resto do anterior na memoria, e o jogo usa essa sobra: o UJ do Collection (ETC carregado)
    // chama 0x8a0880 do BTL, que ficou depois do fim do ETC.
    struct OverlayLoadHistory
    {
        uint32_t loadBase = 0u;
        std::atomic<uint32_t> count{0u};
        std::atomic<uint32_t> ids[8];
    };
    OverlayLoadHistory g_overlayHistory[4];
    std::mutex g_overlayHistoryMutex;

    OverlayLoadHistory *overlayHistoryFor(uint32_t loadBase, uint32_t currentId)
    {
        for (OverlayLoadHistory &h : g_overlayHistory)
        {
            const uint32_t n = h.count.load(std::memory_order_acquire);
            if (n && h.loadBase == loadBase && h.ids[n - 1u].load(std::memory_order_relaxed) == currentId)
                return &h; // caminho comum: nada mudou
        }
        std::lock_guard<std::mutex> lock(g_overlayHistoryMutex);
        OverlayLoadHistory *slot = nullptr;
        for (OverlayLoadHistory &h : g_overlayHistory)
        {
            if (h.count.load(std::memory_order_relaxed) && h.loadBase == loadBase)
            {
                slot = &h;
                break;
            }
            if (!slot && !h.count.load(std::memory_order_relaxed))
                slot = &h;
        }
        if (!slot)
            return nullptr;
        slot->loadBase = loadBase;
        uint32_t n = slot->count.load(std::memory_order_relaxed);
        if (n && slot->ids[n - 1u].load(std::memory_order_relaxed) == currentId)
            return slot;
        // tira o id da lista (se ja estava) e poe no fim
        uint32_t w = 0u;
        for (uint32_t i = 0; i < n; ++i)
        {
            const uint32_t id = slot->ids[i].load(std::memory_order_relaxed);
            if (id != currentId)
                slot->ids[w++].store(id, std::memory_order_relaxed);
        }
        if (w == 8u)
        {
            for (uint32_t i = 1; i < 8u; ++i)
                slot->ids[i - 1u].store(slot->ids[i].load(std::memory_order_relaxed), std::memory_order_relaxed);
            --w;
        }
        slot->ids[w++].store(currentId, std::memory_order_relaxed);
        slot->count.store(w, std::memory_order_release);
        return slot;
    }

    const PS2OverlayTable *overlayById(uint32_t loadBase, uint32_t id)
    {
        for (const PS2OverlayTable &overlay : overlayTables())
            if (overlay.loadBase == loadBase && overlay.overlayId == id)
                return &overlay;
        return nullptr;
    }

    // Function of the overlay currently loaded in guest memory, or nullptr.
    PS2Runtime::RecompiledFunction overlayFunction(const uint8_t *rdram, uint32_t address)
    {
        if (!rdram || (address & 3u) != 0u)
        {
            return nullptr;
        }

        for (const PS2OverlayTable &overlay : overlayTables())
        {
            if (address < overlay.tableBase || address >= overlay.tableEnd)
            {
                continue;
            }
            if (overlay.loadBase > PS2_RAM_SIZE - 8u)
            {
                continue;
            }

            uint32_t magic = 0u;
            uint32_t id = 0u;
            std::memcpy(&magic, rdram + overlay.loadBase, sizeof(magic));
            std::memcpy(&id, rdram + overlay.loadBase + 4u, sizeof(id));
            if (magic != kOverlayHeaderMagic)
            {
                continue;
            }
            if (id == overlay.overlayId)
            {
                overlayHistoryFor(overlay.loadBase, id);
                const uint32_t slot = (address - overlay.tableBase) >> 2;
                return slot < overlay.slotCount ? overlay.table[slot] : nullptr;
            }

            // outro overlay no lugar: vale a sobra do mais recente que cobria o endereco (o atual primeiro)
            OverlayLoadHistory *h = overlayHistoryFor(overlay.loadBase, id);
            if (!h)
                continue;
            const uint32_t n = h->count.load(std::memory_order_acquire);
            for (uint32_t i = n; i-- > 0u;)
            {
                const PS2OverlayTable *o = overlayById(overlay.loadBase, h->ids[i].load(std::memory_order_relaxed));
                if (!o || address < o->tableBase || address >= o->tableEnd)
                    continue;
                if (o->overlayId != overlay.overlayId)
                    break; // um carregado depois cobre o endereco: nao e sobra deste
                const uint32_t slot = (address - overlay.tableBase) >> 2;
                return slot < overlay.slotCount ? overlay.table[slot] : nullptr;
            }
        }
        return nullptr;
    }
}

void ps2RegisterOverlayTable(const PS2OverlayTable &table)
{
    overlayTables().push_back(table);
}

bool ps2_game_overrides::replaceOverlayFunction(const char *overlayName, uint32_t address, RecompiledFn fn)
{
    for (PS2OverlayTable &overlay : overlayTables())
    {
        if (!overlay.name || !overlayName || std::strcmp(overlay.name, overlayName) != 0)
            continue;
        if (address < overlay.tableBase || address >= overlay.tableEnd || (address & 3u) != 0u)
            return false;
        const uint32_t slot = (address - overlay.tableBase) >> 2;
        if (slot >= overlay.slotCount)
            return false;
        overlay.table[slot] = fn;
        return true;
    }
    return false;
}

ps2_game_overrides::RecompiledFn ps2_game_overrides::lookupOverlayFunction(const char *overlayName, uint32_t address)
{
    for (const PS2OverlayTable &overlay : overlayTables())
    {
        if (!overlay.name || !overlayName || std::strcmp(overlay.name, overlayName) != 0)
            continue;
        if (address < overlay.tableBase || address >= overlay.tableEnd || (address & 3u) != 0u)
            return nullptr;
        const uint32_t slot = (address - overlay.tableBase) >> 2;
        return slot < overlay.slotCount ? overlay.table[slot] : nullptr;
    }
    return nullptr;
}

bool PS2Runtime::replaceFunction(uint32_t address, RecompiledFunction func)
{
    uint32_t slot = 0u;
    if (!generatedFunctionTableSlot(address, slot))
    {
        std::cerr << "[function-table] cannot replace guest PC 0x" << std::hex << address
                  << ": outside generated dense table [0x" << g_ps2RecompiledFunctionTableBase
                  << ", 0x" << g_ps2RecompiledFunctionTableEnd << ")"
                  << std::dec << std::endl;
        return false;
    }

    g_ps2RecompiledFunctionTable[slot] = func;
    return true;
}

bool PS2Runtime::registerFunction(uint32_t address, RecompiledFunction func)
{
    return replaceFunction(address, func);
}

bool PS2Runtime::hasFunction(uint32_t address) const
{
    uint32_t slot = 0u;
    if (generatedFunctionTableSlot(address, slot) && g_ps2RecompiledFunctionTable[slot] != nullptr)
    {
        return true;
    }
    return overlayFunction(const_cast<PS2Memory &>(m_memory).getRDRAM(), address) != nullptr;
}

const char *describeGuestBranchKind(PS2Runtime::GuestBranchKind kind)
{
    switch (kind)
    {
    case PS2Runtime::GuestBranchKind::DirectJump:
        return "DirectJump";
    case PS2Runtime::GuestBranchKind::DirectCall:
        return "DirectCall";
    case PS2Runtime::GuestBranchKind::IndirectJump:
        return "IndirectJump";
    case PS2Runtime::GuestBranchKind::IndirectCall:
        return "IndirectCall";
    case PS2Runtime::GuestBranchKind::Return:
        return "Return";
    default:
        return "Unknown";
    }
}

PS2Runtime::RecompiledFunction PS2Runtime::lookupFunction(uint32_t address)
{
    pushDispatchPc(address);

    uint32_t slot = 0u;
    if (generatedFunctionTableSlot(address, slot))
    {
        RecompiledFunction fn = g_ps2RecompiledFunctionTable[slot];
        if (fn != nullptr)
        {
            return fn;
        }
    }

    if (RecompiledFunction fn = overlayFunction(m_memory.getRDRAM(), address))
    {
        return fn;
    }

    std::cerr << "Error: No exact recompiled function for guest PC 0x" << std::hex << address
              << " tableBase=0x" << g_ps2RecompiledFunctionTableBase
              << " tableEnd=0x" << g_ps2RecompiledFunctionTableEnd
              << " codeRegion=" << (m_memory.isCodeAddress(address) ? "yes" : "no")
              << " trace=" << formatDispatchHistory()
              << std::dec << std::endl;

    static RecompiledFunction missingFunction = [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t badPc = ctx->pc;
        runtime->reportMissingFunction(rdram,
                                       ctx,
                                       badPc,
                                       0u,
                                       PS2Runtime::GuestBranchKind::IndirectJump,
                                       "dispatch");
    };

    return missingFunction;
}

void PS2Runtime::setMissingFunctionPolicy(MissingFunctionPolicy policy)
{
    m_missingFunctionPolicy.store(static_cast<uint32_t>(policy), std::memory_order_release);
}

PS2Runtime::MissingFunctionPolicy PS2Runtime::missingFunctionPolicy() const
{
    return static_cast<MissingFunctionPolicy>(m_missingFunctionPolicy.load(std::memory_order_acquire));
}

void PS2Runtime::resetMissingFunctionReportOnce()
{
    m_missingFunctionReported.store(false, std::memory_order_release);
}

// Um checkpoint disparou e o codigo gerado esta voltando ate o escalonador (cada moldura retorna). O escalonador
// limpa antes de despachar a proxima funcao (ps2GuestUnwindClear).
bool g_ps2GuestUnwinding = false;
void ps2GuestUnwindClear()
{
    g_ps2GuestUnwinding = false;
}

// [diag] PS2_FLOW_RING=1: anel com as ultimas transferencias de controle do EE (chamadas pelo dispatchGuestBranch,
// a volta delas e cada funcao que o escalonador poe para rodar), com sp/ra. Sai no primeiro missing-target.
extern const bool g_ps2FlowRingOn = []
{
    const char *e = std::getenv("PS2_FLOW_RING");
    return e && e[0] == '1';
}();
namespace
{
    struct FlowEvent
    {
        char kind; // C chamada, J salto, V volta da chamada, P preempcao no checkpoint, S escalonador
        uint32_t target, source, sp, ra;
        const void *ctx;
    };
    FlowEvent g_flowRing[256] = {};
    uint32_t g_flowPos = 0;
}
void ps2FlowRecord(char kind, uint32_t target, uint32_t source, const R5900Context *ctx)
{
    FlowEvent &e = g_flowRing[g_flowPos++ & 255u];
    e.kind = kind;
    e.target = target;
    e.source = source;
    e.sp = getRegU32(ctx, 29);
    e.ra = getRegU32(ctx, 31);
    e.ctx = ctx;
}
static void ps2FlowDump(const R5900Context *badCtx)
{
    std::fprintf(stderr, "[flow] ultimas transferencias (mais antiga primeiro; * = contexto do erro):\n");
    for (uint32_t k = 0; k < 256u; ++k)
    {
        const FlowEvent &e = g_flowRing[(g_flowPos + k) & 255u];
        if (!e.kind)
            continue;
        std::fprintf(stderr, "[flow] %c%c alvo=%08x origem=%08x sp=%08x ra=%08x\n", e.ctx == badCtx ? '*' : ' ', e.kind, e.target, e.source,
                     e.sp, e.ra);
    }
}

void PS2Runtime::reportMissingFunction(uint8_t *rdram,
                                       R5900Context *ctx,
                                       uint32_t targetPc,
                                       uint32_t sourcePc,
                                       GuestBranchKind kind,
                                       const char *debugName)
{
    const MissingFunctionPolicy policy = missingFunctionPolicy();
    const bool firstReport = !m_missingFunctionReported.exchange(true, std::memory_order_acq_rel);
    if (firstReport)
        g_ps2AutoEeDump.store(true); // threads e pilhas no ee_dump_<n>.txt
    if (firstReport && g_ps2FlowRingOn)
        ps2FlowDump(ctx);

    const uint32_t pc = ctx->pc;
    const uint32_t ra = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[31], 0));
    const uint32_t sp = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[29], 0));
    const uint32_t gp = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[28], 0));
    const uint32_t a0 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[4], 0));
    const uint32_t a1 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[5], 0));
    const uint32_t a2 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[6], 0));
    const uint32_t a3 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[7], 0));
    const uint32_t s0 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[16], 0));
    const uint32_t s1 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[17], 0));
    const uint32_t v0 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[2], 0));
    const uint32_t v1 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[3], 0));

    auto readGuestU32At = [rdram](uint32_t addr, uint32_t &out) -> bool
    {
        // TODO this !rdram exist only because of test fix those test later
        if (!rdram || addr > PS2_RAM_SIZE - sizeof(uint32_t))
        {
            out = 0u;
            return false;
        }

        std::memcpy(&out, rdram + addr, sizeof(uint32_t));
        return true;
    };

    auto readGuestU32Offset = [&readGuestU32At](uint32_t base, uint32_t offset, uint32_t &out) -> bool
    {
        if (base > PS2_RAM_SIZE - sizeof(uint32_t) || offset > PS2_RAM_SIZE - sizeof(uint32_t) - base)
        {
            out = 0u;
            return false;
        }

        return readGuestU32At(base + offset, out);
    };

    uint32_t a0Word0 = 0u;
    uint32_t a0Word4 = 0u;
    uint32_t a0Word8 = 0u;
    uint32_t a0WordC = 0u;
    const bool a0Readable =
        readGuestU32Offset(a0, 0x00u, a0Word0) &&
        readGuestU32Offset(a0, 0x04u, a0Word4) &&
        readGuestU32Offset(a0, 0x08u, a0Word8) &&
        readGuestU32Offset(a0, 0x0cu, a0WordC);

    uint32_t s0Word0 = 0u;
    uint32_t s0Word4 = 0u;
    uint32_t s0Word8 = 0u;
    uint32_t s0WordC = 0u;
    const bool s0Readable =
        readGuestU32Offset(s0, 0x00u, s0Word0) &&
        readGuestU32Offset(s0, 0x04u, s0Word4) &&
        readGuestU32Offset(s0, 0x08u, s0Word8) &&
        readGuestU32Offset(s0, 0x0cu, s0WordC);

    uint32_t recordWord0 = 0u;
    uint32_t recordWord4 = 0u;
    uint32_t recordWord8 = 0u;
    uint32_t recordWordC = 0u;
    const bool recordReadable =
        s0Readable && s0Word4 != 0u &&
        readGuestU32Offset(s0Word4, 0x00u, recordWord0) &&
        readGuestU32Offset(s0Word4, 0x04u, recordWord4) &&
        readGuestU32Offset(s0Word4, 0x08u, recordWord8) &&
        readGuestU32Offset(s0Word4, 0x0cu, recordWordC);

    uint32_t vtableSlot0 = 0u;
    uint32_t vtableSlot4 = 0u;
    uint32_t vtableSlot8 = 0u;
    uint32_t vtableSlotC = 0u;
    const bool vtableReadable =
        a0Readable && a0Word0 != 0u &&
        readGuestU32Offset(a0Word0, 0x00u, vtableSlot0) &&
        readGuestU32Offset(a0Word0, 0x04u, vtableSlot4) &&
        readGuestU32Offset(a0Word0, 0x08u, vtableSlot8) &&
        readGuestU32Offset(a0Word0, 0x0cu, vtableSlotC);

    if (firstReport)
    {
        std::ostringstream oss;
        oss << "[guest-branch:missing-target] kind=" << describeGuestBranchKind(kind)
            << " op=" << (debugName ? debugName : "<unknown>")
            << " source=0x" << std::hex << sourcePc
            << " target=0x" << targetPc
            << " pc=0x" << pc
            << " ra=0x" << ra
            << " sp=0x" << sp
            << " gp=0x" << gp
            << " a0=0x" << a0
            << " a1=0x" << a1
            << " a2=0x" << a2
            << " a3=0x" << a3
            << " s0=0x" << s0
            << " s1=0x" << s1
            << " v0=0x" << v0
            << " v1=0x" << v1
            << " a0Readable=" << (a0Readable ? "yes" : "no")
            << " a0[0]=0x" << a0Word0
            << " a0[4]=0x" << a0Word4
            << " a0[8]=0x" << a0Word8
            << " a0[c]=0x" << a0WordC
            << " s0Readable=" << (s0Readable ? "yes" : "no")
            << " s0[0]=0x" << s0Word0
            << " s0[4]=0x" << s0Word4
            << " s0[8]=0x" << s0Word8
            << " s0[c]=0x" << s0WordC
            << " recordReadable=" << (recordReadable ? "yes" : "no")
            << " record[0]=0x" << recordWord0
            << " record[4]=0x" << recordWord4
            << " record[8]=0x" << recordWord8
            << " record[c]=0x" << recordWordC
            << " vtableReadable=" << (vtableReadable ? "yes" : "no")
            << " vtbl[0]=0x" << vtableSlot0
            << " vtbl[4]=0x" << vtableSlot4
            << " vtbl[8]=0x" << vtableSlot8
            << " vtbl[c]=0x" << vtableSlotC
            << " codeRegion=" << (m_memory.isCodeAddress(targetPc) ? "yes" : "no")
            << " policy=" << static_cast<uint32_t>(policy)
            << " trace=" << formatDispatchHistory()
            << std::dec;

        static std::mutex s_missingFunctionLogMutex;
        {
            std::lock_guard<std::mutex> lock(s_missingFunctionLogMutex);
            std::cerr << oss.str() << std::endl;
        }
    }

    if (firstReport && policy == MissingFunctionPolicy::BreakOnce)
    {
#if defined(_MSC_VER)
        __debugbreak();
#endif // TODO others breakpoints
    }

    if (ctx)
    {
        ctx->pc = targetPc;
    }

    if (policy == MissingFunctionPolicy::Stop)
    {
        requestStop();
    }
}

// [diag] PS2_CALL_ORDER=arquivo: grava a primeira chamada de cada funcao (ordem, alvo, origem) para saber o que o jogo
// executa e em que ordem.
static std::FILE *const g_ps2CallOrderFile = []() -> std::FILE *
{
    const char *e = std::getenv("PS2_CALL_ORDER");
    return (e && e[0]) ? std::fopen(e, "w") : nullptr;
}();
static inline std::FILE *ps2CallOrderFile()
{
    return g_ps2CallOrderFile; // sem static local: e consultado a cada chamada do jogo
}
static void ps2CallOrderRecord(uint32_t target, uint32_t source)
{
    static std::atomic<uint8_t> seen[0x2000000u / 4u];
    static std::mutex mtx;
    static uint32_t seq = 0;
    const uint32_t idx = (target & 0x1FFFFFFu) >> 2;
    if (seen[idx].load(std::memory_order_relaxed))
        return;
    if (seen[idx].exchange(1, std::memory_order_relaxed))
        return;
    std::lock_guard<std::mutex> lock(mtx);
    std::fprintf(ps2CallOrderFile(), "%u\t%08x\t%08x\n", seq++, target, source);
    std::fflush(ps2CallOrderFile());
}

// [diag] PS2_CALL_TRACE=lo-hi (hex) + PS2_CALL_TRACE_AFTER=texto: depois de um open() cujo caminho contem o texto,
// registra as proximas chamadas (JAL/JALR) para enderecos dentro da faixa (ate 400), com o ra e a thread.
static std::atomic<int> g_ps2CallTraceLeft{0};
void ps2CallTraceArm(const char *openedPath)
{
    static const char *after = std::getenv("PS2_CALL_TRACE_AFTER");
    if (after && openedPath && std::strstr(openedPath, after))
        g_ps2CallTraceLeft.store(400);
}
static bool ps2CallTraceRange(uint32_t &lo, uint32_t &hi)
{
    static uint32_t s_lo = 0, s_hi = 0;
    static const bool ok = []
    {
        const char *e = std::getenv("PS2_CALL_TRACE");
        return e && std::sscanf(e, "%x-%x", &s_lo, &s_hi) == 2;
    }();
    lo = s_lo;
    hi = s_hi;
    return ok;
}

extern int g_ps2EeNoPreempt; // EeScheduler.cpp
bool PS2Runtime::dispatchGuestBranch(uint8_t *rdram,
                                     R5900Context *ctx,
                                     uint32_t targetPc,
                                     uint32_t sourcePc,
                                     uint32_t fallthroughPc,
                                     GuestBranchKind kind,
                                     const char *debugName)
{
    ctx->pc = targetPc;
    const bool isCall = (kind == GuestBranchKind::DirectCall || kind == GuestBranchKind::IndirectCall);
    if (g_ps2CallHist && isCall)
        g_ps2CallHist[(targetPc & 0x1FFFFFFu) >> 2].fetch_add(1, std::memory_order_relaxed);
    if (g_ps2CallTraceLeft.load(std::memory_order_relaxed) > 0 && isCall)
    {
        uint32_t lo, hi;
        if (ps2CallTraceRange(lo, hi) && targetPc >= lo && targetPc < hi &&
            g_ps2CallTraceLeft.fetch_sub(1, std::memory_order_relaxed) > 0)
            std::fprintf(stderr, "[call] tid %d -> 0x%x from 0x%x\n", m_eeScheduler ? m_eeScheduler->currentThreadId() : -1, targetPc, sourcePc);
    }
    if (g_ps2FlowRingOn)
        ps2FlowRecord(isCall ? 'C' : 'J', targetPc, sourcePc, ctx);
    if (ps2CallOrderFile())
        ps2CallOrderRecord(targetPc, sourcePc);

    // Every inter-function transfer is also a deterministic EE safe point.
    // Backward edges inside generated functions use eeCheckpointDue(), while
    // this charge bounds straight-line call chains that have no local loop.
    if (m_eeScheduler && m_eeScheduler->checkpointDue(EeScheduler::kGuestDispatchCycles))
    {
        if (g_ps2FlowRingOn)
            ps2FlowRecord('P', targetPc, sourcePc, ctx);
        g_ps2GuestUnwinding = true;
        return false;
    }

    if (!isCall)
    {
        if (!hasFunction(targetPc))
        {
            reportMissingFunction(rdram, ctx, targetPc, sourcePc, kind, debugName);
        }

        ctx->pc = targetPc;
        return false;
    }

    // caso comum: uma consulta so a tabela (antes hasFunction + lookupFunction)
    RecompiledFunction targetFn = nullptr;
    {
        uint32_t slot = 0u;
        if (generatedFunctionTableSlot(targetPc, slot))
            targetFn = g_ps2RecompiledFunctionTable[slot];
    }
    if (targetFn)
        pushDispatchPc(targetPc);
    else if (!hasFunction(targetPc))
    {
        reportMissingFunction(rdram, ctx, targetPc, sourcePc, kind, debugName);

        const MissingFunctionPolicy policy = missingFunctionPolicy();

        if (policy == MissingFunctionPolicy::SkipCallDebug && isCall)
        {
            ctx->pc = fallthroughPc;
            return true;
        }

        if (policy == MissingFunctionPolicy::ContinueToTarget)
        {
            ctx->pc = targetPc;
            // if you need the app to keep open to open debug pannel change this to false
            return false;
        }

        return false;
    }

    if (!targetFn)
        targetFn = lookupFunction(targetPc);
    const uint32_t entryPc = ctx->pc;
    const uint32_t entrySp = static_cast<uint32_t>(_mm_cvtsi128_si32(ctx->r[29]));
    targetFn(rdram, ctx, this);
    if (g_ps2FlowRingOn)
        ps2FlowRecord('V', ctx->pc, targetPc, ctx);

    if (isStopRequested() || ctx->pc == 0u)
    {
        return false;
    }

    // Preempcao mais para dentro (checkpoint no JAL ou num laco): todas as molduras voltam ao escalonador, que
    // retoma em ctx->pc. Sem isso, com uma chamada recursiva a mesma funcao (__vec_delete -> destrutor ->
    // __vec_delete), o pc da chamada de dentro era igual a entrada da de fora, a regra abaixo tomava como retorno e
    // o chamador de fora seguia com o sp da de dentro: o epilogo lia o ra do lugar errado (UN5, "pc no heap").
    if (g_ps2GuestUnwinding)
    {
        return false;
    }

    // Handler do host que nao mexe no pc: trata como retorno.
    if (ctx->pc == entryPc)
    {
        ctx->pc = fallthroughPc;
    }

    // A function that calls itself is a jump inside the generated code (no C++ frame), so when the inner call returns, the
    // whole C++ function returns, with pc at the place after the inner call; the same with a jump to another function.
    // All frames then go back to the scheduler, which goes on from pc. A hook that holds the thread (GuestNoPreempt)
    // is a frame that cannot be left: it took this for the end of its call and went on with the stack of the inner one
    // (UN5: the game froze when Naruto's Fuuma shuriken hit). So here the call goes on until it is really over.
    if (g_ps2EeNoPreempt > 0)
    {
        while (ctx->pc != fallthroughPc || static_cast<uint32_t>(_mm_cvtsi128_si32(ctx->r[29])) != entrySp)
        {
            const uint32_t at = ctx->pc;
            RecompiledFunction fn = hasFunction(at) ? lookupFunction(at) : nullptr;
            if (!fn)
                break;
            fn(rdram, ctx, this);
            if (isStopRequested() || ctx->pc == 0u || g_ps2GuestUnwinding)
                return false;
        }
    }

    return ctx->pc == fallthroughPc;
}

void PS2Runtime::SignalException(R5900Context *ctx, PS2Exception exception)
{
    if (exception == EXCEPTION_INTEGER_OVERFLOW)
    {
        HandleIntegerOverflow(ctx);
        return;
    }

    raiseCop0Exception(ctx, static_cast<uint32_t>(exception),
                       exception == EXCEPTION_TLB_REFILL);
}

thread_local extern bool g_vuJitForceOff; // ps2_vu1_jit.cpp (PS2X_VU0CHECK)

void PS2Runtime::executeVU0Microprogram(uint8_t *rdram, R5900Context *ctx, uint32_t address)
{
    (void)rdram;

    uint8_t *const vu0Code = m_memory.getVU0Code();
    uint8_t *const vu0Data = m_memory.getVU0Data();
    const uint32_t startPC = address & ~0x7u;

    if (!vu0Code || !vu0Data || startPC + 8u > PS2_VU0_CODE_SIZE)
    {
        seedVu0IdleSuccess(ctx);
        return;
    }

    // PS2X_VU0CHECK=1: roda o microprograma no JIT e no interpretador (o resultado que vale) e compara registradores
    // e memoria de dados; as diferencas vao para o stderr (ate 40).
    static const bool s_vu0Check = [] { const char *e = std::getenv("PS2X_VU0CHECK"); return e && e[0] == '1'; }();
    if (s_vu0Check)
    {
        static uint32_t s_reports = 0u, s_calls = 0u;
        std::vector<uint8_t> dataBefore(vu0Data, vu0Data + PS2_VU0_DATA_SIZE);
        m_vu0.reset();
        copyVu0ContextToState(ctx, m_vu0.state());
        m_vu0.execute(vu0Code, PS2_VU0_CODE_SIZE, vu0Data, PS2_VU0_DATA_SIZE, m_gs, &m_memory, startPC, 0u, ctx->vu0_itop, 4096);
        const VU1State jitState = m_vu0.state();
        std::vector<uint8_t> dataJit(vu0Data, vu0Data + PS2_VU0_DATA_SIZE);
        std::memcpy(vu0Data, dataBefore.data(), PS2_VU0_DATA_SIZE);
        g_vuJitForceOff = true;
        m_vu0.reset();
        copyVu0ContextToState(ctx, m_vu0.state());
        m_vu0.execute(vu0Code, PS2_VU0_CODE_SIZE, vu0Data, PS2_VU0_DATA_SIZE, m_gs, &m_memory, startPC, 0u, ctx->vu0_itop, 4096);
        g_vuJitForceOff = false;
        const VU1State &it = m_vu0.state();
        ++s_calls;
        char diff[256] = "";
        if (std::memcmp(jitState.vf, it.vf, sizeof(it.vf)) != 0)
        {
            for (uint32_t r = 0; r < 32u && !diff[0]; ++r)
                if (std::memcmp(jitState.vf[r], it.vf[r], sizeof(it.vf[r])) != 0)
                {
                    uint32_t a[4], b[4];
                    std::memcpy(a, jitState.vf[r], 16);
                    std::memcpy(b, it.vf[r], 16);
                    std::snprintf(diff, sizeof(diff), "VF%u jit=(%08x,%08x,%08x,%08x) interp=(%08x,%08x,%08x,%08x)", r, a[0], a[1], a[2], a[3], b[0], b[1],
                                  b[2], b[3]);
                }
        }
        else if (std::memcmp(jitState.vi, it.vi, sizeof(it.vi)) != 0)
            std::snprintf(diff, sizeof(diff), "VI");
        else if (jitState.mac != it.mac || jitState.status != it.status || jitState.clip != it.clip)
            std::snprintf(diff, sizeof(diff), "flags jit mac=%04x st=%03x clip=%06x interp mac=%04x st=%03x clip=%06x", jitState.mac,
                          jitState.status, jitState.clip, it.mac, it.status, it.clip);
        else if (std::memcmp(jitState.acc, it.acc, sizeof(it.acc)) != 0 || jitState.q != it.q || jitState.p != it.p)
            std::snprintf(diff, sizeof(diff), "ACC/Q/P");
        else if (std::memcmp(dataJit.data(), vu0Data, PS2_VU0_DATA_SIZE) != 0)
            std::snprintf(diff, sizeof(diff), "dados");
        if (diff[0] && s_reports < 40u)
        {
            ++s_reports;
            std::fprintf(stderr, "[VU0 check] chamada %u pc 0x%x -> jit 0x%x interp 0x%x: %s\n", s_calls, startPC, jitState.pc, it.pc, diff);
        }
        if ((s_calls % 20000u) == 0u)
            std::fprintf(stderr, "[VU0 check] %u chamadas, %u com diferenca reportadas\n", s_calls, s_reports);
        copyVu0StateToContext(m_vu0.state(), ctx);
        return;
    }

    m_vu0.reset();
    copyVu0ContextToState(ctx, m_vu0.state());
    m_vu0.execute(vu0Code, PS2_VU0_CODE_SIZE,
                  vu0Data, PS2_VU0_DATA_SIZE,
                  m_gs, &m_memory,
                  startPC, 0u, ctx->vu0_itop, 4096);
    copyVu0StateToContext(m_vu0.state(), ctx);
}

void PS2Runtime::vu0StartMicroProgram(uint8_t *rdram, R5900Context *ctx, uint32_t address)
{
    // VCALLMS and VCALLMSR both route here.
    executeVU0Microprogram(rdram, ctx, address);
}

void PS2Runtime::handleSyscall(uint8_t *rdram, R5900Context *ctx)
{
    handleSyscall(rdram, ctx, 0);
}

void PS2Runtime::handleSyscall(uint8_t *rdram, R5900Context *ctx, uint32_t encodedSyscallId)
{
    if (ctx->in_delay_slot)
    {
        throw std::runtime_error("Attempted to execute a syscall inside a branch delay slot! "
                                 "This breaks the atomic basic block model and is structurally unsupported by the emulator.");
    }

    const uint32_t syscallId = (encodedSyscallId != 0u)
                                   ? encodedSyscallId
                                   : getRegU32(ctx, 3); // $v1 / $3 is the EE kernel syscall number

    if (ps2_syscalls::dispatchNumericSyscall(syscallId, rdram, ctx, this))
    {
        return;
    }

    // God help you
    ps2_syscalls::TODO(rdram, ctx, this, encodedSyscallId);
}

void PS2Runtime::handleBreak(uint8_t *rdram, R5900Context *ctx)
{
    raiseCop0Exception(ctx, EXCEPTION_BREAKPOINT);
}

void PS2Runtime::drainCompletedDmacHandlers(uint8_t *rdram)
{
    for (uint32_t cause : m_memory.consumeCompletedDmacCauses())
    {
        ps2_syscalls::dispatchDmacHandlersForCause(rdram, this, cause);
    }
}

void PS2Runtime::handleTrap(uint8_t *rdram, R5900Context *ctx)
{
    raiseCop0Exception(ctx, EXCEPTION_TRAP);
}

void PS2Runtime::handleTLBR(uint8_t *rdram, R5900Context *ctx)
{
    uint32_t vpn = 0;
    uint32_t pfn = 0;
    uint32_t mask = 0;
    bool valid = false;

    const uint32_t index = ctx->cop0_index & 0x3Fu;
    if (!m_memory.tlbRead(index, vpn, pfn, mask, valid))
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
        return;
    }

    // Preserve low ASID bits in EntryHi.
    ctx->cop0_entryhi = (ctx->cop0_entryhi & 0x00000FFFu) | (vpn & 0xFFFFF000u);
    ctx->cop0_entrylo0 = (ctx->cop0_entrylo0 & ~0x03FFFFC2u) |
                         ((pfn & 0x000FFFFFu) << 6) |
                         (valid ? 0x2u : 0u);
    ctx->cop0_pagemask = mask & 0x01FFE000u;
}

void PS2Runtime::handleTLBWI(uint8_t *rdram, R5900Context *ctx)
{
    const uint32_t index = ctx->cop0_index & 0x3Fu;
    const uint32_t vpn = ctx->cop0_entryhi & 0xFFFFF000u;
    const uint32_t pfn = (ctx->cop0_entrylo0 >> 6) & 0x000FFFFFu;
    const uint32_t mask = ctx->cop0_pagemask & 0x01FFE000u;
    const bool valid = (ctx->cop0_entrylo0 & 0x2u) != 0u;

    if (!m_memory.tlbWrite(index, vpn, pfn, mask, valid))
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
    }
}

void PS2Runtime::handleTLBWR(uint8_t *rdram, R5900Context *ctx)
{
    const uint32_t entryCount = static_cast<uint32_t>(m_memory.tlbEntryCount());
    if (entryCount == 0)
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
        return;
    }

    const uint32_t wired = std::min(ctx->cop0_wired, entryCount - 1);
    uint32_t random = ctx->cop0_random % entryCount;
    if (random < wired)
    {
        random = wired;
    }

    const uint32_t vpn = ctx->cop0_entryhi & 0xFFFFF000u;
    const uint32_t pfn = (ctx->cop0_entrylo0 >> 6) & 0x000FFFFFu;
    const uint32_t mask = ctx->cop0_pagemask & 0x01FFE000u;
    const bool valid = (ctx->cop0_entrylo0 & 0x2u) != 0u;

    if (!m_memory.tlbWrite(random, vpn, pfn, mask, valid))
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
        return;
    }

    // Keep COP0 bookkeeping in sync with the selected slot.
    ctx->cop0_index = (ctx->cop0_index & ~0x3Fu) | (random & 0x3Fu);
    ctx->cop0_random = (random <= wired) ? (entryCount - 1) : (random - 1);
}

void PS2Runtime::handleTLBP(uint8_t *rdram, R5900Context *ctx)
{
    const int32_t index = m_memory.tlbProbe(ctx->cop0_entryhi & 0xFFFFF000u);
    if (index >= 0)
    {
        ctx->cop0_index = (ctx->cop0_index & ~0x8000003Fu) |
                          (static_cast<uint32_t>(index) & 0x3Fu);
    }
    else
    {
        // MIPS sets probe failure bit (P) in Index[31].
        ctx->cop0_index |= 0x80000000u;
    }
}

void PS2Runtime::clearLLBit(R5900Context *ctx)
{
    // LL/SC reservation is tracked separately from COP0 Status.
    ctx->llbit = 0;
    ctx->lladdr = 0;
}

uint32_t PS2Runtime::alignGuestHeapValue(uint32_t value, uint32_t alignment)
{
    if (alignment == 0)
    {
        return value;
    }

    const uint32_t mask = alignment - 1u;
    if (value > (std::numeric_limits<uint32_t>::max() - mask))
    {
        return std::numeric_limits<uint32_t>::max();
    }
    return (value + mask) & ~mask;
}

bool PS2Runtime::isGuestHeapAlignmentValid(uint32_t alignment)
{
    return alignment != 0u && (alignment & (alignment - 1u)) == 0u;
}

uint32_t PS2Runtime::normalizeGuestHeapAlignment(uint32_t alignment)
{
    if (!isGuestHeapAlignmentValid(alignment))
    {
        return kGuestHeapDefaultAlignment;
    }
    return std::max(alignment, kGuestHeapDefaultAlignment);
}

uint32_t PS2Runtime::clampGuestHeapBase(uint32_t guestBase) const
{
    uint32_t normalized = guestBase;
    if (normalized >= PS2_RAM_SIZE)
    {
        normalized &= PS2_RAM_MASK;
    }
    const uint32_t hardLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
    return std::min(normalized, hardLimit);
}

uint32_t PS2Runtime::clampGuestHeapLimit(uint32_t guestLimit) const
{
    const uint32_t hardLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
    if (guestLimit == 0u || guestLimit > hardLimit)
    {
        return hardLimit;
    }
    return guestLimit;
}

void PS2Runtime::resetGuestHeapLocked(uint32_t guestBase, uint32_t guestLimit)
{
    uint32_t base = alignGuestHeapValue(clampGuestHeapBase(guestBase), kGuestHeapDefaultAlignment);
    uint32_t limit = clampGuestHeapLimit(guestLimit);
    if (base == 0u)
    {
        const uint32_t fallbackBase = (m_guestHeapSuggestedBase != 0u) ? m_guestHeapSuggestedBase : kGuestHeapDefaultBase;
        base = alignGuestHeapValue(clampGuestHeapBase(fallbackBase), kGuestHeapDefaultAlignment);
    }

    if (limit <= base)
    {
        base = alignGuestHeapValue(clampGuestHeapBase(m_guestHeapSuggestedBase), kGuestHeapDefaultAlignment);
        limit = clampGuestHeapLimit(0u);
    }

    if (limit <= base)
    {
        base = 0u;
        limit = 0u;
    }

    m_guestHeapBlocks.clear();
    if (limit > base)
    {
        m_guestHeapBlocks.push_back({base, limit - base, true});
    }

    m_guestHeapBase = base;
    m_guestHeapEnd = base;
    m_guestHeapLimit = limit;
    m_guestHeapConfigured = true;
}

void PS2Runtime::ensureGuestHeapInitializedLocked()
{
    if (m_guestHeapConfigured)
    {
        return;
    }

    const uint32_t suggested = (m_guestHeapSuggestedBase == 0u) ? kGuestHeapDefaultBase : m_guestHeapSuggestedBase;
    resetGuestHeapLocked(suggested, clampGuestHeapLimit(0u));
}

int32_t PS2Runtime::findGuestHeapBlockIndexLocked(uint32_t guestAddr) const
{
    const uint32_t normalizedAddr = guestAddr & PS2_RAM_MASK;
    for (size_t i = 0; i < m_guestHeapBlocks.size(); ++i)
    {
        const GuestHeapBlock &block = m_guestHeapBlocks[i];
        if (!block.free && block.addr == normalizedAddr)
        {
            return static_cast<int32_t>(i);
        }
    }
    return -1;
}

uint32_t PS2Runtime::allocateGuestBlockLocked(uint32_t size, uint32_t alignment)
{
    if (size == 0u)
    {
        return 0u;
    }

    const uint32_t normalizedAlignment = normalizeGuestHeapAlignment(alignment);
    if (size > (std::numeric_limits<uint32_t>::max() - (kGuestHeapDefaultAlignment - 1u)))
    {
        return 0u;
    }

    const uint32_t allocSize = alignGuestHeapValue(size, kGuestHeapDefaultAlignment);
    if (allocSize == 0u)
    {
        return 0u;
    }

    for (size_t i = 0; i < m_guestHeapBlocks.size(); ++i)
    {
        const GuestHeapBlock block = m_guestHeapBlocks[i];
        if (!block.free)
        {
            continue;
        }

        const uint64_t blockStart = block.addr;
        const uint64_t blockEnd = blockStart + static_cast<uint64_t>(block.size);
        const uint32_t alignedAddr = alignGuestHeapValue(block.addr, normalizedAlignment);
        if (alignedAddr < block.addr)
        {
            continue;
        }

        const uint64_t alignedStart = alignedAddr;
        if (alignedStart > blockEnd)
        {
            continue;
        }

        const uint64_t allocEnd = alignedStart + static_cast<uint64_t>(allocSize);
        if (allocEnd > blockEnd)
        {
            continue;
        }

        const uint32_t prefixSize = static_cast<uint32_t>(alignedStart - blockStart);
        const uint32_t suffixSize = static_cast<uint32_t>(blockEnd - allocEnd);

        std::vector<GuestHeapBlock> replacement;
        replacement.reserve(3);
        if (prefixSize > 0u)
        {
            replacement.push_back({block.addr, prefixSize, true});
        }
        replacement.push_back({alignedAddr, allocSize, false});
        if (suffixSize > 0u)
        {
            replacement.push_back({static_cast<uint32_t>(allocEnd), suffixSize, true});
        }

        m_guestHeapBlocks.erase(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(i));
        m_guestHeapBlocks.insert(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(i),
                                 replacement.begin(),
                                 replacement.end());

        m_guestHeapEnd = std::max(m_guestHeapEnd, static_cast<uint32_t>(allocEnd));
        return alignedAddr;
    }

    return 0u;
}

void PS2Runtime::coalesceGuestHeapLocked()
{
    if (m_guestHeapBlocks.empty())
    {
        return;
    }

    size_t i = 1;
    while (i < m_guestHeapBlocks.size())
    {
        GuestHeapBlock &prev = m_guestHeapBlocks[i - 1];
        GuestHeapBlock &curr = m_guestHeapBlocks[i];
        const uint64_t prevEnd = static_cast<uint64_t>(prev.addr) + static_cast<uint64_t>(prev.size);
        if (prev.free && curr.free && prevEnd == curr.addr)
        {
            prev.size += curr.size;
            m_guestHeapBlocks.erase(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(i));
            continue;
        }
        ++i;
    }
}

void PS2Runtime::freeGuestBlockLocked(uint32_t guestAddr)
{
    const int32_t index = findGuestHeapBlockIndexLocked(guestAddr);
    if (index < 0)
    {
        return;
    }

    m_guestHeapBlocks[static_cast<size_t>(index)].free = true;
    coalesceGuestHeapLocked();
}

void PS2Runtime::configureGuestHeap(uint32_t guestBase, uint32_t guestLimit)
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    uint32_t normalizedBase = alignGuestHeapValue(clampGuestHeapBase(guestBase), kGuestHeapDefaultAlignment);
    if (normalizedBase == 0u)
    {
        normalizedBase = (m_guestHeapSuggestedBase != 0u) ? m_guestHeapSuggestedBase : kGuestHeapDefaultBase;
    }
    m_guestHeapSuggestedBase = normalizedBase;
    resetGuestHeapLocked(normalizedBase, guestLimit);
}

uint32_t PS2Runtime::guestMalloc(uint32_t size, uint32_t alignment)
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    ensureGuestHeapInitializedLocked();
    return allocateGuestBlockLocked(size, alignment);
}

uint32_t PS2Runtime::guestCalloc(uint32_t count, uint32_t size, uint32_t alignment)
{
    if (count == 0u || size == 0u)
    {
        return 0u;
    }
    if (count > (std::numeric_limits<uint32_t>::max() / size))
    {
        return 0u;
    }

    const uint32_t totalSize = count * size;
    const uint32_t guestAddr = guestMalloc(totalSize, alignment);
    if (guestAddr != 0u)
    {
        uint8_t *rdram = m_memory.getRDRAM();
        if (rdram)
        {
            uint32_t physAddr = guestAddr & PS2_RAM_MASK;
            if (physAddr + totalSize <= PS2_RAM_SIZE)
                std::memset(rdram + physAddr, 0, totalSize);
        }
    }

    return guestAddr;
}

uint32_t PS2Runtime::guestRealloc(uint32_t guestAddr, uint32_t newSize, uint32_t alignment)
{
    if (guestAddr == 0u)
    {
        return guestMalloc(newSize, alignment);
    }
    if (newSize == 0u)
    {
        guestFree(guestAddr);
        return 0u;
    }

    if (newSize > (std::numeric_limits<uint32_t>::max() - (kGuestHeapDefaultAlignment - 1u)))
    {
        return 0u;
    }

    const uint32_t normalizedAlignment = normalizeGuestHeapAlignment(alignment);
    const uint32_t requestedSize = alignGuestHeapValue(newSize, kGuestHeapDefaultAlignment);

    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    ensureGuestHeapInitializedLocked();

    const int32_t index = findGuestHeapBlockIndexLocked(guestAddr);
    if (index < 0)
    {
        return 0u;
    }

    const size_t blockIndex = static_cast<size_t>(index);
    const uint32_t oldAddr = m_guestHeapBlocks[blockIndex].addr;
    const uint32_t oldSize = m_guestHeapBlocks[blockIndex].size;

    if (requestedSize <= oldSize)
    {
        if (requestedSize < oldSize)
        {
            const uint32_t tailAddr = oldAddr + requestedSize;
            const uint32_t tailSize = oldSize - requestedSize;
            m_guestHeapBlocks[blockIndex].size = requestedSize;
            m_guestHeapBlocks.insert(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(blockIndex + 1u),
                                     GuestHeapBlock{tailAddr, tailSize, true});
            coalesceGuestHeapLocked();
        }
        return oldAddr;
    }

    if (blockIndex + 1u < m_guestHeapBlocks.size())
    {
        GuestHeapBlock &next = m_guestHeapBlocks[blockIndex + 1u];
        const uint64_t blockEnd = static_cast<uint64_t>(m_guestHeapBlocks[blockIndex].addr) +
                                  static_cast<uint64_t>(m_guestHeapBlocks[blockIndex].size);
        if (next.free && blockEnd == next.addr)
        {
            const uint64_t combined = static_cast<uint64_t>(m_guestHeapBlocks[blockIndex].size) +
                                      static_cast<uint64_t>(next.size);
            if (combined >= requestedSize)
            {
                const uint32_t extraNeeded = requestedSize - m_guestHeapBlocks[blockIndex].size;
                m_guestHeapBlocks[blockIndex].size = requestedSize;
                if (next.size == extraNeeded)
                {
                    m_guestHeapBlocks.erase(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(blockIndex + 1u));
                }
                else
                {
                    next.addr += extraNeeded;
                    next.size -= extraNeeded;
                }
                m_guestHeapEnd = std::max(m_guestHeapEnd, oldAddr + requestedSize);
                return oldAddr;
            }
        }
    }

    const uint32_t newAddr = allocateGuestBlockLocked(newSize, normalizedAlignment);
    if (newAddr == 0u)
    {
        return 0u;
    }

    uint8_t *rdram = m_memory.getRDRAM();
    if (rdram)
    {
        const uint32_t copyBytes = std::min(oldSize, newSize);
        uint32_t dstPhys = newAddr & PS2_RAM_MASK;
        uint32_t srcPhys = oldAddr & PS2_RAM_MASK;
        if (dstPhys + copyBytes <= PS2_RAM_SIZE && srcPhys + copyBytes <= PS2_RAM_SIZE)
            std::memmove(rdram + dstPhys, rdram + srcPhys, copyBytes);
    }

    freeGuestBlockLocked(oldAddr);
    return newAddr;
}

void PS2Runtime::guestFree(uint32_t guestAddr)
{
    if (guestAddr == 0u)
    {
        return;
    }

    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    ensureGuestHeapInitializedLocked();
    freeGuestBlockLocked(guestAddr);
}

uint32_t PS2Runtime::guestHeapBase() const
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    return m_guestHeapConfigured ? m_guestHeapBase : m_guestHeapSuggestedBase;
}

uint32_t PS2Runtime::guestHeapEnd() const
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    return m_guestHeapConfigured ? m_guestHeapEnd : m_guestHeapSuggestedBase;
}

void PS2Runtime::setMainStackBase(uint32_t base)
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    m_mainStackBase = base;
}

uint32_t PS2Runtime::mainStackBase() const
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    return m_mainStackBase;
}

uint32_t PS2Runtime::guestHeapLimit() const
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    return m_guestHeapConfigured ? m_guestHeapLimit : m_guestHeapSuggestedBase;
}

uint32_t PS2Runtime::reserveAsyncCallbackStack(uint32_t size, uint32_t alignment)
{
    if (size == 0u)
    {
        return 0u;
    }

    const uint32_t normalizedAlignment = normalizeGuestHeapAlignment(alignment);
    const uint32_t allocSize = alignGuestHeapValue(size, kGuestHeapDefaultAlignment);
    if (allocSize == 0u)
    {
        return 0u;
    }

    std::lock_guard<std::mutex> lock(m_asyncCallbackStackMutex);
    uint32_t top = m_asyncCallbackStackTop;
    if (top > PS2_RAM_SIZE)
    {
        top = PS2_RAM_SIZE;
    }
    top &= ~(kGuestHeapDefaultAlignment - 1u);

    if (top <= allocSize)
    {
        return 0u;
    }

    uint32_t base = top - allocSize;
    base &= ~(normalizedAlignment - 1u);
    while (base < m_asyncCallbackStackFloor || base >= top)
    {
        // regiao cheia: passa para a proxima
        constexpr uint32_t kRegions = sizeof(kAsyncStackRegions) / sizeof(kAsyncStackRegions[0]);
        if (++m_asyncCallbackStackRegion >= kRegions)
        {
            m_asyncCallbackStackRegion = kRegions;
            return 0u;
        }
        m_asyncCallbackStackFloor = kAsyncStackRegions[m_asyncCallbackStackRegion][0];
        top = kAsyncStackRegions[m_asyncCallbackStackRegion][1];
        if (top <= allocSize)
            return 0u;
        base = (top - allocSize) & ~(normalizedAlignment - 1u);
    }

    m_asyncCallbackStackTop = base;
    return top - 0x10u;
}

uint8_t PS2Runtime::Load8(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    try
    {
        return m_memory.read8(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0;
    }
}

uint16_t PS2Runtime::Load16(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    try
    {
        return m_memory.read16(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0;
    }
}

extern uint32_t g_ps2FenceReadPc, g_ps2FenceReadRa; // ps2_memory.cpp (PS2_FENCE_STATS)

uint32_t PS2Runtime::Load32(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    try
    {
        if ((vaddr & 0xFFFFF000u) == 0x10003000u && ctx)
        {
            g_ps2FenceReadPc = ctx->pc;
            g_ps2FenceReadRa = GPR_U32(ctx, 31);
        }
        return m_memory.read32(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0;
    }
}

uint64_t PS2Runtime::Load64(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    try
    {
        return m_memory.read64(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0;
    }
}

__m128i PS2Runtime::Load128(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    try
    {
        return m_memory.read128(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return _mm_setzero_si128();
    }
}

void PS2Runtime::Store8(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint8_t value)
{
    ps2TraceGuestWrite(rdram, vaddr, 1u, value, 0u, "WRITE8", ctx);
    try
    {
        m_memory.write8(vaddr, value);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store16(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint16_t value)
{
    ps2TraceGuestWrite(rdram, vaddr, 2u, value, 0u, "WRITE16", ctx);
    try
    {
        m_memory.write16(vaddr, value);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store32(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint32_t value)
{
    ps2TraceGuestWrite(rdram, vaddr, 4u, value, 0u, "WRITE32", ctx);
    try
    {
        m_memory.write32(vaddr, value);
        drainCompletedDmacHandlers(rdram);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store64(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint64_t value)
{
    ps2TraceGuestWrite(rdram, vaddr, 8u, value, 0u, "WRITE64", ctx);
    try
    {
        m_memory.write64(vaddr, value);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store128(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, __m128i value)
{
    alignas(16) uint64_t _parts[2];
    _mm_storeu_si128(reinterpret_cast<__m128i *>(_parts), value);
    ps2TraceGuestWrite(rdram, vaddr, 16u, _parts[0], _parts[1], "WRITE128", ctx);
    try
    {
        m_memory.write128(vaddr, value);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::kickGifDmaChainFromMMIO(uint8_t *rdram,
                                         R5900Context *ctx,
                                         uint32_t dPcrValue,
                                         uint32_t dStatValue,
                                         uint32_t tadr,
                                         uint32_t chcr)
{
    constexpr uint32_t D_PCR = 0x1000E020u;
    constexpr uint32_t D_STAT = 0x1000E010u;
    constexpr uint32_t GIF_TADR = 0x1000A030u;
    constexpr uint32_t GIF_CHCR = 0x1000A000u;

    ps2TraceGuestWrite(rdram, D_PCR, 4u, dPcrValue, 0u, "WRITE32", ctx);
    m_memory.writeIORegister(D_PCR, dPcrValue);
    ps2TraceGuestWrite(rdram, D_STAT, 4u, dStatValue, 0u, "WRITE32", ctx);
    m_memory.writeIORegister(D_STAT, dStatValue);
    ps2TraceGuestWrite(rdram, GIF_TADR, 4u, tadr, 0u, "WRITE32", ctx);
    m_memory.writeIORegister(GIF_TADR, tadr);
    ps2TraceGuestWrite(rdram, GIF_CHCR, 4u, chcr, 0u, "WRITE32", ctx);
    if (m_memory.tryProcessNativeGifImageUploadChain(m_gs, tadr, chcr))
    {
        drainCompletedDmacHandlers(rdram);
        return;
    }
    if (m_memory.tryProcessNativeGifPackedChain(m_gs, tadr, chcr))
    {
        drainCompletedDmacHandlers(rdram);
        return;
    }
    m_memory.writeIORegister(GIF_CHCR, chcr);
    m_memory.processPendingTransfers();
    drainCompletedDmacHandlers(rdram);
}

void PS2Runtime::requestStop()
{
    m_stopRequested.store(true, std::memory_order_relaxed);
    if (m_eeScheduler)
    {
        m_eeScheduler->requestStop();
    }
}

bool PS2Runtime::isStopRequested() const
{
    return m_stopRequested.load(std::memory_order_relaxed);
}

EeScheduler &PS2Runtime::eeScheduler()
{
    return *m_eeScheduler;
}

const EeScheduler &PS2Runtime::eeScheduler() const
{
    return *m_eeScheduler;
}

void PS2Runtime::postEeEvent(EeEvent event)
{
    m_eeScheduler->postEvent(event);
}

bool PS2Runtime::eeCheckpointDue(uint32_t cycles) noexcept
{
    if (!m_eeScheduler->checkpointDue(cycles))
        return false;
    g_ps2GuestUnwinding = true; // o codigo gerado volta ate o escalonador
    return true;
}

[[noreturn]] void PS2Runtime::eeWaitVSyncTicks(uint32_t ticks, uint32_t resumePc)
{
    const uint64_t currentTick = m_eeScheduler->currentVSyncTick();
    const uint64_t waitTicks = std::max<uint64_t>(1u, ticks);
    m_eeScheduler->waitVSync(currentTick + waitTicks - 1u,
                             0,
                             [resumePc](R5900Context &context)
                             {
                                 context.pc = resumePc;
                             });
}

void PS2Runtime::addEeExitHandler(int threadId, uint32_t function, uint32_t argument)
{
    std::lock_guard lock(m_eeKernelStateMutex);
    m_eeExitHandlers[threadId].push_back({function, argument});
}

std::vector<PS2Runtime::EeExitHandlerRegistration> PS2Runtime::takeEeExitHandlers(int threadId)
{
    std::lock_guard lock(m_eeKernelStateMutex);
    auto it = m_eeExitHandlers.find(threadId);
    if (it == m_eeExitHandlers.end())
    {
        return {};
    }
    auto handlers = std::move(it->second);
    m_eeExitHandlers.erase(it);
    return handlers;
}

void PS2Runtime::removeEeExitHandlers(int threadId)
{
    std::lock_guard lock(m_eeKernelStateMutex);
    m_eeExitHandlers.erase(threadId);
}

bool PS2Runtime::findEeSyscallOverride(uint32_t syscallNumber, uint32_t &handler) const
{
    std::lock_guard lock(m_eeKernelStateMutex);
    const auto it = m_eeSyscallOverrides.find(syscallNumber);
    if (it == m_eeSyscallOverrides.end())
    {
        return false;
    }
    handler = it->second;
    return true;
}

void PS2Runtime::setEeSyscallOverride(uint8_t *rdram, uint32_t syscallNumber, uint32_t handler)
{
    constexpr uint32_t kTableBase = 0x80011F80u & 0x1FFFFFFFu;
    constexpr uint32_t kMirrorLimit = 0x00080000u;
    const int64_t offset = static_cast<int64_t>(static_cast<int32_t>(syscallNumber)) * 4;
    const int64_t address = static_cast<int64_t>(kTableBase) + offset;

    std::lock_guard lock(m_eeKernelStateMutex);
    if (handler == 0u)
    {
        m_eeSyscallOverrides.erase(syscallNumber);
    }
    else
    {
        m_eeSyscallOverrides[syscallNumber] = handler;
    }
    if (!rdram || address < 0 || address + 4 > kMirrorLimit)
    {
        return;
    }
    const uint32_t guestAddress = static_cast<uint32_t>(address);
    std::memcpy(rdram + guestAddress, &handler, sizeof(handler));
    if (handler == 0u)
    {
        m_eeSyscallMirrorAddresses.erase(guestAddress);
    }
    else
    {
        m_eeSyscallMirrorAddresses.insert(guestAddress);
    }
}

void PS2Runtime::initializeEeKernelState(uint8_t *rdram)
{
    if (!rdram)
    {
        return;
    }
    constexpr uint32_t kTableGuestBase = 0x80011F80u;
    constexpr uint32_t kTableBase = kTableGuestBase & 0x1FFFFFFFu;
    constexpr uint32_t kMirrorLimit = 0x00080000u;
    constexpr uint32_t kProbeBase = 0x000002F0u;

    std::lock_guard lock(m_eeKernelStateMutex);
    for (const uint32_t address : m_eeSyscallMirrorAddresses)
    {
        const uint32_t zero = 0u;
        std::memcpy(rdram + address, &zero, sizeof(zero));
    }
    m_eeSyscallMirrorAddresses.clear();
    const uint32_t high = kTableGuestBase >> 16;
    const uint32_t low = kTableGuestBase & 0xFFFFu;
    std::memcpy(rdram + kProbeBase, &high, sizeof(high));
    std::memcpy(rdram + kProbeBase + 8u, &low, sizeof(low));
    m_eeSyscallMirrorAddresses.insert(kProbeBase);
    m_eeSyscallMirrorAddresses.insert(kProbeBase + 8u);

    for (const auto &[syscallNumber, handler] : m_eeSyscallOverrides)
    {
        const int64_t offset = static_cast<int64_t>(static_cast<int32_t>(syscallNumber)) * 4;
        const int64_t address = static_cast<int64_t>(kTableBase) + offset;
        if (address < 0 || address + 4 > kMirrorLimit)
        {
            continue;
        }
        const uint32_t guestAddress = static_cast<uint32_t>(address);
        std::memcpy(rdram + guestAddress, &handler, sizeof(handler));
        m_eeSyscallMirrorAddresses.insert(guestAddress);
    }
}

void PS2Runtime::HandleIntegerOverflow(R5900Context *ctx)
{
    raiseCop0Exception(ctx, EXCEPTION_INTEGER_OVERFLOW);
}

void PS2Runtime::run()
{
    m_stopRequested.store(false, std::memory_order_relaxed);
    ps2_stubs::resetSifState();
    resetIop();
    ps2_stubs::resetAudioStubState();
    ps2_stubs::resetMpegStubState();
    initializeEeKernelState(m_memory.getRDRAM());
    m_cpuContext.r[4] = _mm_setzero_si128();
    m_cpuContext.r[5] = _mm_setzero_si128();
    m_cpuContext.r[29] = _mm_set_epi64x(0, static_cast<int64_t>(PS2_RAM_SIZE - 0x10u));
    m_debugPc.store(m_cpuContext.pc, std::memory_order_relaxed);
    m_debugRa.store(static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[31], 0)), std::memory_order_relaxed);
    m_debugSp.store(static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[29], 0)), std::memory_order_relaxed);
    m_debugGp.store(static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[28], 0)), std::memory_order_relaxed);

    RUNTIME_LOG("Starting execution at address 0x" << std::hex << m_cpuContext.pc << std::dec);

    // A blank image to use as a framebuffer
    Image blank = GenImageColor(FB_WIDTH, FB_HEIGHT, BLANK);
    Texture2D frameTex = LoadTextureFromImage(blank);
    UnloadImage(blank);

    std::atomic<bool> gameThreadFinished{false};

    std::thread gameThread([&]()
                           {
        ThreadNaming::SetCurrentThreadName("GameThread");
        try
        {
            m_eeScheduler->reset(m_memory.getRDRAM(), m_cpuContext);
            m_eeScheduler->run();
            uint32_t pc = m_debugPc.load(std::memory_order_relaxed);
            RUNTIME_LOG("Game thread returned. PC=0x" << std::hex << pc
                      << " RA=0x" << static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[31], 0)) << std::dec << std::endl);
        }
        catch (const std::exception &e)
        {
            std::cerr << "Error during program execution: " << e.what() << std::endl;
        }
        catch (...)
        {
            std::cerr << "Error during program execution: unknown exception" << std::endl;
        }
        gameThreadFinished.store(true, std::memory_order_release); });

    uint64_t tick = 0;
    while (!isStopRequested() && !gameThreadFinished.load(std::memory_order_acquire))
    {
        PaceWindow();
        PS2_IF_AGRESSIVE_LOGS({
            tick++;
            if ((tick % 120) == 0)
            {
                uint64_t curDma = m_memory.dmaStartCount();
                uint64_t curGif = m_memory.gifCopyCount();
                uint64_t curGs = m_memory.gsWriteCount();
                uint64_t curVif = m_memory.vifWriteCount();
                const GSRegisters &gs = m_memory.gs();
                const uint32_t dbgPc = m_debugPc.load(std::memory_order_relaxed);
                const uint32_t dbgRa = m_debugRa.load(std::memory_order_relaxed);
                const uint32_t dbgSp = m_debugSp.load(std::memory_order_relaxed);
                const uint32_t dbgGp = m_debugGp.load(std::memory_order_relaxed);
                const auto eeSnapshot = m_eeScheduler->snapshot();

                RUNTIME_LOG("[run:tick] tick=" << tick
                                               << " pc=0x" << std::hex << dbgPc
                                               << " ra=0x" << dbgRa
                                               << " sp=0x" << dbgSp
                                               << " gp=0x" << dbgGp
                                               << " dispfb1=0x" << gs.dispfb1
                                               << " display1=0x" << gs.display1
                                               << std::dec
                                               << " activeThreads=" << eeSnapshot.threads.size()
                                               << " dma=" << curDma
                                               << " gif=" << curGif
                                               << " gsw=" << curGs
                                               << " vif=" << curVif
                                               << std::endl);

            }
        });
        uint32_t presentWidth = FB_WIDTH;
        uint32_t presentHeight = DEFAULT_DISPLAY_HEIGHT;
        Texture2D presentationTexture = frameTex;
        float aspectRatio = 0.0f;
#ifdef PS2X_GS_PARALLEL
        if (s_parallelGs)
        {
            static uint64_t s_lastParallelTick = std::numeric_limits<uint64_t>::max();
            const uint64_t currentTick = m_eeScheduler->currentVSyncTick();
            if (currentTick != s_lastParallelTick)
            {
                m_gs.latchHostPresentationFrame();
                s_lastParallelTick = currentTick;
            }
            static ParallelGSFrame s_frame;
            static uint64_t s_frameSerial = 0;
            if (ParallelGSTakeFrame(s_frame, s_frameSerial))
            {
                for (size_t i = 3; i < s_frame.pixels.size(); i += 4)
                    s_frame.pixels[i] = 0xFFu; // o alfa da GS nao e transparencia na tela
                if (s_parallelTex.id == 0 || s_parallelTex.width != int(s_frame.width) || s_parallelTex.height != int(s_frame.height))
                {
                    if (s_parallelTex.id)
                        UnloadTexture(s_parallelTex);
                    Image image{s_frame.pixels.data(), int(s_frame.width), int(s_frame.height), 1, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8};
                    s_parallelTex = LoadTextureFromImage(image);
                }
                else
                {
                    UpdateTexture(s_parallelTex, s_frame.pixels.data());
                }
                s_parallelAspect = s_frame.aspectRatio;
            }
            presentationTexture = s_parallelTex;
            presentWidth = s_parallelTex.id ? uint32_t(s_parallelTex.width) : FB_WIDTH;
            presentHeight = s_parallelTex.id ? uint32_t(s_parallelTex.height) : DEFAULT_DISPLAY_HEIGHT;
            aspectRatio = s_parallelAspect;
        }
        else
#endif
            UploadFrame(frameTex, this, presentWidth, presentHeight);
        // Resolucao interna maior (F1): o quadro vem direto da GPU, numa textura do backend OpenGL. O UploadFrame acima
        // continua (ele pede o present e mantem a imagem da CPU para quando a GPU nao tiver quadro).
        bool gpuFrame = false;
        {
            unsigned gpuTex = 0u;
            int gpuW = 0, gpuH = 0;
            if (ps2GpuPresentAcquire(gpuTex, gpuW, gpuH))
            {
                gpuFrame = true;
                g_hostGpuFrameActive = true;
                presentationTexture = Texture2D{gpuTex, gpuW, gpuH, 1, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8};
                presentWidth = static_cast<uint32_t>(gpuW);
                presentHeight = static_cast<uint32_t>(gpuH);
            }
        }
        if (!gpuFrame && g_hostGpuFrameActive)
        {
            // a GPU parou de entregar quadro (PSS, troca de modo de tela): a imagem da CPU estava parada desde a
            // ultima vez - envia a atual agora, senao a janela mostra um quadro velho (piscada rosa)
            g_hostGpuFrameActive = false;
#ifdef PS2X_GS_PARALLEL
            if (!s_parallelGs)
#endif
                UploadFrame(frameTex, this, presentWidth, presentHeight);
        }
        PollEeDumpKey(this);
        PollPauseKeys();
        PollFullscreenKey();

        BeginDrawing();
        ClearBackground(BLACK);
        const float srcWidth = static_cast<float>(std::max<uint32_t>(1u, presentWidth));
        const float srcHeight = static_cast<float>(std::max<uint32_t>(1u, presentHeight));
        const float screenWidth = static_cast<float>(GetScreenWidth());
        const float screenHeight = static_cast<float>(GetScreenHeight());
        // Proporcao da janela de configuracoes (F1): a imagem do PS2 e 4:3 numa TV (o quadro tem pixels nao quadrados:
        // 512x448/512 linhas), 16:9 estica na largura, "esticar" preenche a janela. O parallel-gs informa o aspecto.
        Ps2VideoSettings &videoSettings = ps2VideoSettings();
        const int aspectMode = videoSettings.aspect.load(std::memory_order_relaxed);
        (void)aspectRatio;
        Rectangle dstRect{0.0f, 0.0f, screenWidth, screenHeight};
        if (aspectMode != kPs2AspectStretch)
        {
            const float want = aspectMode == kPs2Aspect16x9 ? 16.0f / 9.0f : 4.0f / 3.0f;
            float dstWidth = screenWidth, dstHeight = screenWidth / want;
            if (dstHeight > screenHeight)
            {
                dstHeight = screenHeight;
                dstWidth = screenHeight * want;
            }
            dstRect = Rectangle{(screenWidth - dstWidth) * 0.5f, (screenHeight - dstHeight) * 0.5f, dstWidth, dstHeight};
        }
        const Rectangle srcRect{0.0f, 0.0f, srcWidth, srcHeight};
        // filtro ao ampliar (bilinear ou pixelado), aplicado quando muda ou a textura e recriada
        static unsigned int s_filterTex = 0;
        static int s_filterMode = -1;
        const int filterMode = videoSettings.linearFilter.load(std::memory_order_relaxed) ? TEXTURE_FILTER_BILINEAR : TEXTURE_FILTER_POINT;
        if (presentationTexture.id && (presentationTexture.id != s_filterTex || filterMode != s_filterMode))
        {
            SetTextureFilter(presentationTexture, filterMode);
            s_filterTex = presentationTexture.id;
            s_filterMode = filterMode;
        }
        if (presentationTexture.id)
            DrawTexturePro(presentationTexture, srcRect, dstRect, Vector2{0.0f, 0.0f}, 0.0f, WHITE);
        {
            // [diag] F10: grava os proximos 60 quadros mostrados (sem overlays) em ps2_debug_dumps/rajada_NN_q<quadro do
            // jogo>.ppm, reduzidos a 640 de largura; guardados na memoria e gravados no fim (para nao atrasar a captura).
            static int s_burstLeft = 0;
            static std::vector<std::pair<Image, uint64_t>> s_burst;
            if (IsKeyPressed(KEY_F10) && s_burstLeft == 0)
                s_burstLeft = 60;
            if (s_burstLeft > 0 && presentationTexture.id)
            {
                Image im = LoadImageFromTexture(presentationTexture);
                ImageResize(&im, 640, std::max(1, im.height * 640 / std::max(1, im.width)));
                ImageFormat(&im, PIXELFORMAT_UNCOMPRESSED_R8G8B8);
                s_burst.emplace_back(im, g_ps2GameFrames.load(std::memory_order_relaxed));
                if (--s_burstLeft == 0)
                {
                    std::filesystem::create_directories("ps2_debug_dumps");
                    for (size_t i = 0; i < s_burst.size(); ++i)
                    {
                        Image &b = s_burst[i].first;
                        char path[128];
                        std::snprintf(path, sizeof(path), "ps2_debug_dumps/rajada_%02zu_q%llu.ppm", i, static_cast<unsigned long long>(s_burst[i].second));
                        if (std::FILE *f = std::fopen(path, "wb"))
                        {
                            std::fprintf(f, "P6\n%d %d\n255\n", b.width, b.height);
                            std::fwrite(b.data, 1, static_cast<size_t>(b.width) * b.height * 3u, f);
                            std::fclose(f);
                        }
                        UnloadImage(b);
                    }
                    std::fprintf(stderr, "[rajada] %zu quadros em ps2_debug_dumps/rajada_*.ppm\n", s_burst.size());
                    s_burst.clear();
                }
            }
        }
        ps2OsdDraw(this, static_cast<int>(presentWidth), static_cast<int>(presentHeight), g_ps2Paused.load(std::memory_order_relaxed));
        DrawPauseOverlay();
        if (m_debugUiInitialized && m_debugUiDrawCallback)
        {
            m_debugUiDrawCallback(*this, m_debugUiUserData);
        }
        EndDrawing();
        if (gpuFrame)
            ps2GpuPresentRelease();

        if (WindowShouldClose() || ps2RestartAsked())
        {
            RUNTIME_LOG("[run] window close requested, breaking out of loop");
            requestStop();
            break;
        }
    }

    ps2MatchRefresh(nullptr, 0, false);
    requestStop();
    if (gameThread.joinable())
    {
        gameThread.join();
    }
    ps2Vif1AsyncFence(); // a thread do VIF1 termina a cadeia antes da GS ser desmontada

    if (m_debugUiInitialized && m_debugUiShutdownCallback)
    {
        m_debugUiShutdownCallback(*this, m_debugUiUserData);
        m_debugUiInitialized = false;
    }
    UnloadTexture(frameTex);
#ifdef PS2X_GS_PARALLEL
    ShutdownParallelGs(this);
#endif
    CloseWindow();

    RUNTIME_LOG("[run] exiting loop");
}

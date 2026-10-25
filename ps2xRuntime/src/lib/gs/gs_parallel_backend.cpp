#include "gs_parallel_backend.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/gs/ps2_gs_memory.h"
#include "runtime/ps2_memory.h"
#include "ps2_log.h"
#include "gs_gl_interop.h"
#include "gs_interface.hpp"
#include "thread_id.hpp"
#include <algorithm>
#include <cstring>
#include <mutex>
#include <stdexcept>
#include <cstdlib>
#include <iostream>
#include <thread>
#include <windows.h>
#include <chrono>
#include <cstdio>

extern std::atomic<uint32_t> g_ps2VBlankPeriodUs; // EeScheduler.cpp

extern std::atomic<uint64_t> g_gsNewFramesTotal; // gs_cpu_backend.cpp (contador de fps na tela)

namespace
{
    constexpr size_t VramSize = 4 * 1024 * 1024;
    uint64_t word(const void *data)
    {
        uint64_t value;
        std::memcpy(&value, data, 8);
        return value;
    }

    unsigned bitsPerPixel(unsigned psm)
    {
        switch (psm & 63)
        {
        case GS_PSM_CT24:
        case GS_PSM_Z24:
            return 24;
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
        case GS_PSM_Z16:
        case GS_PSM_Z16S:
            return 16;
        case GS_PSM_T8:
        case GS_PSM_T8H:
            return 8;
        case GS_PSM_T4:
        case GS_PSM_T4HL:
        case GS_PSM_T4HH:
            return 4;
        default:
            return 32;
        }
    }

    using Reader = uint32_t (*)(uint8_t *, uint32_t, uint32_t, uint32_t, uint32_t);
    using Writer = void (*)(uint8_t *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
    struct PixelAccess
    {
        Reader read;
        Writer write;
    };

    PixelAccess pixelAccess(unsigned psm)
    {
        using namespace GSMem;
        switch (psm & 63)
        {
#define PSM(id, name) \
    case GS_PSM_##id: \
        return {Read##name, Write##name}
            PSM(CT32, CT32);
            PSM(CT24, CT24);
            PSM(CT16, CT16);
            PSM(CT16S, CT16S);
            PSM(T8, P8);
            PSM(T8H, P8H);
            PSM(T4, P4);
            PSM(T4HL, P4HL);
            PSM(T4HH, P4HH);
            PSM(Z32, Z32);
            PSM(Z24, Z24);
            PSM(Z16, Z16);
            PSM(Z16S, Z16S);
#undef PSM
        default:
            return {ReadNull, WriteNull};
        }
    }

    // [diag] PS2_PGS_WATCH=1: a cada 3 s mostra onde cada thread esta dentro do backend.
    struct PgsSlot
    {
        std::atomic<unsigned long> tid{0};
        std::atomic<const char *> state{""};
        std::atomic<const char *> fn{""};
    };
    PgsSlot g_pgsSlots[8];
    std::atomic<uint64_t> g_pgsGifCalls{0}, g_pgsGifBytes{0};
    bool pgsWatchOn()
    {
        static const bool on = [] { const char *e = std::getenv("PS2_PGS_WATCH"); return e && e[0] == '1'; }();
        return on;
    }
    void pgsPhase(const char *state, const char *fn)
    {
        if (!pgsWatchOn())
            return;
        thread_local int slot = -1;
        if (slot < 0)
        {
            static std::atomic<int> next{0};
            slot = next.fetch_add(1) & 7;
            g_pgsSlots[slot].tid = GetCurrentThreadId();
            static std::once_flag once;
            std::call_once(once, [] {
                std::thread([] {
                    for (;;)
                    {
                        std::this_thread::sleep_for(std::chrono::seconds(3));
                        std::fprintf(stderr, "[PGS watch] gif chamadas=%llu bytes=%llu\n",
                                     (unsigned long long)g_pgsGifCalls.load(), (unsigned long long)g_pgsGifBytes.load());
                        for (auto &sl : g_pgsSlots)
                            if (sl.tid)
                                std::fprintf(stderr, "[PGS watch] tid=%lu %s %s\n", sl.tid.load(), sl.state.load(), sl.fn.load());
                    }
                }).detach();
            });
        }
        g_pgsSlots[slot].state = state;
        g_pgsSlots[slot].fn = fn;
    }

    // O SetGsCrt/sceGsResetGraph e HLE e nao escreve o SMODE1; sem ele o parallel-gs nao sabe o modo
    // ("Unknown video format") e nao gera imagem. Monta o valor do BIOS pelo vsync do runtime.
    uint64_t videoSmode1(uint64_t smode1)
    {
        const unsigned lc = unsigned(smode1 >> 3) & 127u;
        if (lc == 32u || lc == 22u || lc == 15u || lc == 29u)
            return smode1;
        constexpr uint64_t kNtsc = 0x17424504ull; // LC=32, CMOD=2
        const bool pal = g_ps2VBlankPeriodUs.load(std::memory_order_relaxed) >= 20000u;
        return pal ? (kNtsc | (1ull << 13)) : kNtsc; // CMOD=3 no PAL
    }

    // Ultimo quadro apresentado (thread da janela: Present grava, o loop de desenho le).
    std::mutex g_frameMutex;
    GSGLPresented g_frame;
    uint64_t g_frameSerial = 0;

    class ParallelBackend final : public GSRasterBackend, public GSRawSink, private ParallelGS::SignalInterface
    {
        // All GSInterface/Device entry points are serialized, including presentation.
        mutable std::recursive_mutex mutex;
        GSGLInterop interop;
        mutable ParallelGS::GSInterface gs;
        GSRegisters &priv;
        struct Lock
        {
            const char *where;
            std::unique_lock<std::recursive_mutex> guard;
            Lock(std::recursive_mutex &m, const char *fn) : where(fn), guard((pgsPhase("espera", fn), m))
            {
                pgsPhase("dentro", fn);
                Util::register_thread_index(0);
            }
            ~Lock() { pgsPhase("saiu", where); }
        };
        uint64_t bitblt = 0, trxreg = 0;
        GSTransferSnapshot transfer;
        size_t transferBytes = 0, uploadedBytes = 0;
        std::array<uint8_t, 8> uploadTail{};
        size_t uploadTailSize = 0;
        std::array<uint8_t, 16> fifoTail{};
        size_t fifoOffset = 16;
        mutable uint64_t readbacks = 0;
        uint64_t workSerial = 0;

        void observeRegister(uint8_t addr, uint64_t value)
        {
            if (addr == GS_REG_BITBLTBUF)
                bitblt = value;
            if (addr == GS_REG_TRXREG)
                trxreg = value;
            if (addr == GS_REG_TRXDIR)
            {
                transfer = {};
                transfer.direction = value & 3;
                transfer.totalPixels = uint32_t(trxreg & 0xfff) * uint32_t((trxreg >> 32) & 0xfff);
                unsigned psm = unsigned(bitblt >> (transfer.direction == 1 ? 24 : 56)) & 63;
                transferBytes = (size_t(transfer.totalPixels) * bitsPerPixel(psm) + 7) / 8;
                transfer.localToHostPendingBytes = transfer.direction == 1 ? transferBytes : 0;
                if (transfer.direction == 1 && transferBytes)
                    ++readbacks;
                transfer.copiedPixels = transfer.direction == 2 ? transfer.totalPixels : 0;
                uploadedBytes = uploadTailSize = 0;
                fifoOffset = fifoTail.size();
            }

            if (addr == GS_REG_HWREG)
                observeImage(8);
        }
        void observeImage(size_t bytes)
        {
            if (transfer.direction != 0)
                return;
            uploadedBytes = std::min(transferBytes, uploadedBytes + bytes);
            transfer.copiedPixels = std::min<size_t>(transfer.totalPixels, uploadedBytes * 8 / bitsPerPixel(unsigned(bitblt >> 56)));
            auto width = uint32_t(trxreg & 0xfff);
            if (width)
            {
                transfer.x = transfer.copiedPixels % width;
                transfer.y = transfer.copiedPixels / width;
            }
        }

        // Observe transfer boundaries only; the upstream decoder alone executes commands.
        // Start from upstream's saved PATH state, including packets split across DMA calls.
        // PSM que nao existe na GS (o UN5 manda SPSM=11 num sceGsExecStoreImage) trava o parallel-gs
        // dentro do gif_transfer depois do readback. Vira CT32, que e como o nosso lado conta os bytes.
        static bool validPsm(unsigned psm)
        {
            switch (psm)
            {
            case 0: case 1: case 2: case 10: case 19: case 20: case 27: case 36: case 44:
            case 48: case 49: case 50: case 58:
                return true;
            default:
                return false;
            }
        }
        static uint64_t sanitizeBitblt(uint64_t value)
        {
            if (!validPsm(unsigned(value >> 24) & 63))
                value &= ~(63ull << 24);
            if (!validPsm(unsigned(value >> 56) & 63))
                value &= ~(63ull << 56);
            return value;
        }
        std::vector<size_t> badBitblt;
        bool readbackInPacket = false;
        std::vector<uint8_t> patched;

        void observeGIF(uint32_t path, const uint8_t *data, size_t size)
        {
            auto state = gs.get_gif_path(path);
            for (size_t offset = 0; offset < size;)
            {
                if (state.loop == state.tag.NLOOP)
                {
                    std::memcpy(&state.tag, data + offset, 16);
                    state.reg = state.loop = 0;
                    offset += 16;
                    continue;
                }
                unsigned nreg = state.tag.NREG ? state.tag.NREG : 16;
                if (state.tag.FLG >= 2)
                {
                    size_t count = std::min<size_t>(state.tag.NLOOP - state.loop, (size - offset) / 16);
                    observeImage(count * 16);
                    state.loop += uint32_t(count);
                    offset += count * 16;
                }
                else
                {
                    // Only packed A+D can address the transfer registers (>= 0x50).
                    const uint64_t descriptors = word(reinterpret_cast<const uint8_t *>(&state.tag) + 8);
                    if (state.tag.FLG == 0 && ((descriptors >> (state.reg * 4)) & 15) == 14)
                    {
                        const uint8_t addr = uint8_t(word(data + offset + 8) & 127);
                        const uint64_t value = word(data + offset);
                        if (addr == GS_REG_BITBLTBUF && sanitizeBitblt(value) != value)
                            badBitblt.push_back(offset);
                        if (addr == GS_REG_TRXDIR && (value & 3) == 1)
                            readbackInPacket = true;
                        observeRegister(addr, sanitizeBitblt(value));
                    }
                    unsigned count = state.tag.FLG == 0 ? 1 : 2;
                    while (count-- && state.loop < state.tag.NLOOP)
                        if (++state.reg == nreg)
                        {
                            state.reg = 0;
                            ++state.loop;
                        }
                    offset += 16;
                }
            }
        }

        bool on_signal(uint64_t value) override
        {
            auto mask = uint32_t(value >> 32);
            auto id = (uint32_t(priv.siglblid) & ~mask) | (uint32_t(value) & mask);
            priv.siglblid = (priv.siglblid & 0xffffffff00000000ull) | id;
            priv.csr.fetch_or(1);
            return false;
        }

        bool on_finish(uint64_t) override
        {
            gs.flush();
            interop.device().wait_idle();
            priv.csr.fetch_or(2);
            return false;
        }

        bool on_label(uint64_t value) override
        {
            auto mask = uint32_t(value >> 32);
            auto id = (uint32_t(priv.siglblid >> 32) & ~mask) | (uint32_t(value) & mask);
            priv.siglblid = (uint64_t(id) << 32) | uint32_t(priv.siglblid);
            return false;
        }

    public:
        explicit ParallelBackend(GSRegisters &registers) : priv(registers)
        {
            if (!gs.init(&interop.device(), ParallelGS::GSOptions{}))
                throw std::runtime_error("parallel-gs: GS initialization failed; check Vulkan feature diagnostics above");
            gs.set_signal_interface(this);
        }

        ~ParallelBackend() override
        {
            Lock lock(mutex, __func__);
            gs.flush();
            interop.device().wait_idle();
        }

        void Initialize(uint8_t *vram, uint32_t size) override
        {
            Lock lock(mutex, __func__);
            if (!vram || size < VramSize)
                throw std::invalid_argument("parallel-gs requires 4 MiB initial VRAM");
            std::memcpy(gs.map_vram_write(0, VramSize), vram, VramSize);
            gs.end_vram_write(0, VramSize);
        }

        void Reset() override
        {
            Lock lock(mutex, __func__);
            gs.flush();
            interop.device().wait_idle();
            gs.reset_context_state();
            bitblt = trxreg = transferBytes = uploadedBytes = uploadTailSize = 0;
            fifoOffset = 16;
            transfer = {};
        }

        void ProcessGIF(uint32_t path, const uint8_t *data, uint32_t size) override
        {
            Lock lock(mutex, __func__);
            if (path < 1 || path > 3 || size % 16)
                throw std::invalid_argument("parallel-gs: invalid GIF path or size");
            if (!data || !size)
                return;
            g_pgsGifCalls.fetch_add(1, std::memory_order_relaxed);
            g_pgsGifBytes.fetch_add(size, std::memory_order_relaxed);
            pgsPhase("observeGIF", __func__);
            badBitblt.clear();
            readbackInPacket = false;
            observeGIF(path, data, size);
            // O readback espera a linha do tempo da GPU; sem submeter antes o que esta pendente,
            // essa espera nunca termina (travava no sceGsExecStoreImage do UN5).
            if (readbackInPacket)
                gs.flush();
            if (!badBitblt.empty())
            {
                patched.assign(data, data + size);
                for (size_t offset : badBitblt)
                {
                    const uint64_t value = sanitizeBitblt(word(patched.data() + offset));
                    std::memcpy(patched.data() + offset, &value, 8);
                }
                data = patched.data();
            }
            pgsPhase("gif_transfer", __func__);
            gs.gif_transfer(path, data, size);
            pgsPhase("gif_transfer-ok", __func__);
            ++workSerial;
        }

        void WriteRegisterRaw(uint8_t addr, uint64_t value) override
        {
            Lock lock(mutex, __func__);
            if (addr >= 128)
                return; // Reserved addresses never index upstream's 128-entry table.
            if (addr == GS_REG_BITBLTBUF)
                value = sanitizeBitblt(value);
            observeRegister(addr, value);
            // Compatibility aliases used by native stubs, not actual GIF registers.
            switch (addr)
            {
            case 0x59:
                priv.dispfb1 = value;
                return;
            case 0x5a:
                priv.display1 = value;
                return;
            case 0x5b:
                priv.dispfb2 = value;
                return;
            case 0x5c:
                priv.display2 = value;
                return;
            case 0x5f:
                priv.bgcolor = value;
                return;
            }
            gs.write_register(static_cast<ParallelGS::RegisterAddr>(addr), value);
        }

        void Submit(const GSPrimitiveBatch &) override
        {
            throw std::logic_error("parallel-gs received a CPU primitive batch");
        }

        void LoadClut(const GSTex0Reg &, const GSTexClutReg &) override
        {
        }

        void BeginTransfer(const GSTransferCommand &) override
        {
            throw std::logic_error("parallel-gs requires raw transfer registers");
        }

        void UploadImage(const uint8_t *data, uint32_t size) override
        {
            Lock lock(mutex, __func__);
            if (!data || transfer.direction != 0)
                return;
            size = uint32_t(std::min<size_t>(size, transferBytes - uploadedBytes));
            observeImage(size);
            while (size)
            {
                auto n = std::min<size_t>(size, 8 - uploadTailSize);
                std::memcpy(uploadTail.data() + uploadTailSize, data, n);
                uploadTailSize += n;
                data += n;
                size -= uint32_t(n);
                if (uploadTailSize == 8 || uploadedBytes == transferBytes && size == 0)
                {
                    std::fill(uploadTail.begin() + uploadTailSize, uploadTail.end(), 0);
                    gs.write_register(ParallelGS::RegisterAddr::HWREG, word(uploadTail.data()));
                    uploadTailSize = 0;
                }
            }
        }

        void Flush() override
        {
            Lock lock(mutex, __func__);
            gs.flush();
        }

        void TextureFlush() override
        {
            WriteRegisterRaw(GS_REG_TEXFLUSH, 0);
        }

        void Sync(GSSyncReason reason) override
        {
            Lock lock(mutex, __func__);
            if (reason == GSSyncReason::Finish || reason == GSSyncReason::Reset)
            {
                gs.flush();
                interop.device().wait_idle();
            }
            // map_vram_read and the upstream FIFO synchronize their own readbacks.
        }

        PresentationFrame Present(const GSPresentationRequest &request) override
        {
            Lock lock(mutex, __func__);
            {
                // [GS fps] igual ao do backend de CPU: quadros com GIF novo desde o present anterior.
                static uint64_t s_lastSerial = ~0ull;
                static uint32_t s_newFrames = 0u;
                static auto s_start = std::chrono::steady_clock::now();
                if (workSerial != s_lastSerial)
                {
                    s_lastSerial = workSerial;
                    ++s_newFrames;
                    g_gsNewFramesTotal.fetch_add(1u, std::memory_order_relaxed);
                }
                const auto now = std::chrono::steady_clock::now();
                const double seconds = std::chrono::duration<double>(now - s_start).count();
                if (seconds >= 2.0)
                {
                    std::fprintf(stderr, "[GS fps] quadros novos=%.1f/s (parallel-gs)\n", s_newFrames / seconds);
                    s_newFrames = 0u;
                    s_start = now;
                }
            }
            gs.flush();
            auto &p = gs.get_priv_register_state();
            p.qwords_lo[0] = request.pmode;
            p.qwords_lo[2] = videoSmode1(priv.smode1);
            p.qwords_lo[4] = request.smode2;
            p.qwords_lo[12] = priv.syncv;
            p.qwords_lo[14] = request.dispfb1;
            p.qwords_lo[16] = request.display1;
            p.qwords_lo[18] = request.dispfb2;
            p.qwords_lo[20] = request.display2;
            p.qwords_lo[28] = request.bgcolor;
            ParallelGS::VSyncInfo info{};
            info.phase = uint32_t((priv.csr.load() >> 13u) & 1u);
            info.dst_layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            info.dst_stage = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
            info.dst_access = VK_ACCESS_2_TRANSFER_READ_BIT;
            info.crtc_offsets = true;
            // O quadro fica guardado aqui; o frontend recebe um PresentationFrame vazio e o loop
            // de desenho pega os pixels por ParallelGSTakeFrame (com o aspecto do modo de video).
            GSGLPresented presented;
            bool ok = false;
            try
            {
                ok = interop.readback(gs.vsync(info), presented);
            }
            catch (const std::exception &e)
            {
                static int s_logged = 0;
                if (s_logged++ < 5)
                    std::fprintf(stderr, "[GS] parallel-gs present falhou: %s\n", e.what());
            }
            if (ok)
            {
                std::lock_guard<std::mutex> frameLock(g_frameMutex);
                g_frame = std::move(presented);
                ++g_frameSerial;
            }
            return {};
        }

        uint32_t ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const override
        {
            Lock lock(mutex, __func__);
            auto *mapped = const_cast<uint8_t *>(static_cast<const uint8_t *>(gs.map_vram_read(0, VramSize)));
            ++readbacks;
            return pixelAccess(psm).read(mapped, base, bw, x, y);
        }

        void WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value) override
        {
            Lock lock(mutex, __func__);
            gs.map_vram_read(0, VramSize); // Preserve untouched pixels and packed-format lanes.
            auto *mapped = static_cast<uint8_t *>(gs.map_vram_write(0, VramSize));
            ++readbacks;
            pixelAccess(psm).write(mapped, base, bw, x, y, value);
            gs.end_vram_write(0, VramSize);
        }

        void SnapshotVram(std::vector<uint8_t> &out) const override
        {
            Lock lock(mutex, __func__);
            auto *mapped = static_cast<const uint8_t *>(gs.map_vram_read(0, VramSize));
            ++readbacks;
            out.assign(mapped, mapped + VramSize);
        }

        bool ClearFramebuffer(const GSContext &ctx, uint32_t rgba) override
        {
            Lock lock(mutex, __func__);
            if (!ctx.frame.fbw || (ctx.frame.psm != GS_PSM_CT32 && ctx.frame.psm != GS_PSM_CT24 &&
                                   ctx.frame.psm != GS_PSM_CT16 && ctx.frame.psm != GS_PSM_CT16S))
                return false;

            gs.map_vram_read(0, VramSize); // FBMSK and untouched VRAM require current contents.
            auto *mapped = static_cast<uint8_t *>(gs.map_vram_write(0, VramSize));
            ++readbacks;
            auto access = pixelAccess(ctx.frame.psm);

            if (ctx.fba & 1)
                rgba |= 0x80000000u;
            if (bitsPerPixel(ctx.frame.psm) == 16)
                rgba = ((rgba >> 3) & 31) | ((rgba >> 6) & 0x3e0) | ((rgba >> 9) & 0x7c00) | ((rgba >> 16) & 0x8000);

            for (uint32_t y = ctx.scissor.y0; y <= ctx.scissor.y1; ++y)
                for (uint32_t x = ctx.scissor.x0; x <= ctx.scissor.x1; ++x)
                {
                    auto old = access.read(mapped, ctx.frame.fbp * 32, ctx.frame.fbw, x, y);
                    access.write(mapped, ctx.frame.fbp * 32, ctx.frame.fbw, x, y,
                                 (rgba & ~ctx.frame.fbmsk) | (old & ctx.frame.fbmsk));
                }
            gs.end_vram_write(0, VramSize);
            return true;
        }

        uint32_t ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes) override
        {
            Lock lock(mutex, __func__);
            if (!dst)
                return 0;
            auto count = uint32_t(std::min<size_t>(maxBytes, transfer.localToHostPendingBytes));
            for (uint32_t i = 0; i < count; ++i)
            {
                if (fifoOffset == 16)
                {
                    gs.read_transfer_fifo(fifoTail.data(), 1);
                    fifoOffset = 0;
                }
                dst[i] = fifoTail[fifoOffset++];
            }
            transfer.localToHostPendingBytes -= count;
            return count;
        }

        GSTransferSnapshot GetTransferSnapshot() const override
        {
            Lock lock(mutex, __func__);
            return transfer;
        }

        GSContext ContextState(int index) const override
        {
            Lock lock(mutex, __func__);
            const auto &v = gs.get_register_state().ctx[index ? 1 : 0];
            const uint64_t f = v.frame.bits, sc = v.scissor.bits;
            GSContext c{};
            c.frame.fbp = uint32_t(f & 511);
            c.frame.fbw = uint32_t((f >> 16) & 63);
            c.frame.psm = uint8_t((f >> 24) & 63);
            c.frame.fbmsk = uint32_t(f >> 32);
            c.scissor.x0 = uint16_t(sc & 2047);
            c.scissor.x1 = uint16_t((sc >> 16) & 2047);
            c.scissor.y0 = uint16_t((sc >> 32) & 2047);
            c.scissor.y1 = uint16_t((sc >> 48) & 2047);
            c.fba = v.fba.bits;
            return c;
        }

        int ActiveContext() const override
        {
            Lock lock(mutex, __func__);
            return (gs.get_register_state().prim.bits & 512) ? 1 : 0;
        }
    };
}

bool ParallelGSRequested()
{
    const char *e = std::getenv("PS2_GS_RENDERER");
    return e && (e[0] == 'p' || e[0] == 'P' || e[0] == 'v' || e[0] == 'V');
}

std::unique_ptr<GSRasterBackend> CreateParallelGSBackend(GSRegisters &registers)
{
    std::cerr << "[GS] usando o parallel-gs (Vulkan), experimental." << std::endl;
    return std::make_unique<ParallelBackend>(registers);
}

bool ParallelGSTakeFrame(ParallelGSFrame &out, uint64_t &serial)
{
    std::lock_guard<std::mutex> lock(g_frameMutex);
    if (g_frame.pixels.empty() || serial == g_frameSerial)
        return false;
    serial = g_frameSerial;
    out.pixels.swap(g_frame.pixels); // o backend aloca outro no proximo present
    g_frame.pixels.clear();
    out.width = g_frame.width;
    out.height = g_frame.height;
    out.aspectRatio = g_frame.aspectRatio;
    return true;
}

void ParallelGSDropFrame()
{
    std::lock_guard<std::mutex> lock(g_frameMutex);
    g_frame = {};
}

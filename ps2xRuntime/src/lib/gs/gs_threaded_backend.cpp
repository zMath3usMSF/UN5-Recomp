#include "runtime/gs/gs_threaded_backend.h"
#include "runtime/gs/gs_trace.h"

#include <chrono>

#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <mutex>
#include <vector>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

namespace
{
    // Um bloco vai para a thread do GS quando junta isto de comandos (ou de bytes de upload), ou
    // antes, se ela estiver parada esperando trabalho.
    constexpr size_t kPublishCmds = 256;
    // Com a thread parada, publica a partir disto (antes era a cada comando: uma notificacao e um despertar da
    // thread da GS por primitiva quando ela dava conta). Flush/Sync/Present publicam o resto.
    constexpr size_t kPublishCmdsIdle = 32;
    constexpr size_t kPublishBytes = 1u << 20;
    // Quantos blocos podem esperar na fila antes de quem chama parar (limita a memoria e o atraso). Com 16 (~4 mil
    // comandos, 20% de um quadro da luta do UN5) cada espera da GPU na thread da GS (descida de alvo) parava o EE.
    constexpr size_t kMaxQueuedBlocks = 128;

    bool sameFrame(const GSFrameReg &a, const GSFrameReg &b)
    {
        return a.fbp == b.fbp && a.fbw == b.fbw && a.psm == b.psm && a.fbmsk == b.fbmsk;
    }

    // Tudo menos o vsyncTick (so usado no modo campo, PS2_GS_FIELD_BOB=1, que nao usa o cache).
    bool samePresentation(const GSPresentationRequest &a, const GSPresentationRequest &b)
    {
        return a.pmode == b.pmode && a.smode2 == b.smode2 && a.dispfb1 == b.dispfb1 && a.display1 == b.display1 &&
               a.dispfb2 == b.dispfb2 && a.display2 == b.display2 && a.bgcolor == b.bgcolor &&
               sameFrame(a.contextFrames[0], b.contextFrames[0]) && sameFrame(a.contextFrames[1], b.contextFrames[1]) &&
               sameFrame(a.preferredSource, b.preferredSource) && a.preferredDestFbp == b.preferredDestFbp &&
               a.hasPreferredSource == b.hasPreferredSource;
    }

    bool asyncPresent()
    {
        static const bool s_on = []
        {
            const char *e = std::getenv("PS2_GS_PRESENT_SYNC");
            return !(e && e[0] == '1');
        }();
        return s_on;
    }

    // Quanto o host espera pelo quadro que pediu antes de levar o ultimo pronto (PS2_GS_PRESENT_WAIT_MS, padrao 12):
    // com a thread do GS em dia sai o quadro certo (ritmo igual ao present sincrono); atrasada, a janela nao trava.
    std::chrono::milliseconds presentWait()
    {
        static const long s_ms = []
        {
            const char *e = std::getenv("PS2_GS_PRESENT_WAIT_MS");
            return e ? std::strtol(e, nullptr, 10) : 12L;
        }();
        return std::chrono::milliseconds(s_ms);
    }

    void nameThisThread()
    {
#if defined(_WIN32)
        using SetThreadDescriptionFn = HRESULT(WINAPI *)(HANDLE, PCWSTR);
        if (HMODULE k32 = GetModuleHandleW(L"kernel32.dll"))
        {
            if (auto fn = reinterpret_cast<SetThreadDescriptionFn>(GetProcAddress(k32, "SetThreadDescription")))
                fn(GetCurrentThread(), L"GsThread");
        }
#endif
    }
}

// [diag] PS2_UN5_UJ=1: o EeScheduler anota em cada vsync o quadro do Ultimate Jutsu do UN5 (-1 fora dele). Cada imagem
// nova que a tela mostra durante o UJ vai para un5_uj/uj_c<contador desde o inicio>_v<vsyncs desde o inicio>.bmp (metade
// do tamanho) e uma linha em un5_uj/indice.txt, para achar o quadro com defeito sem depender de quem esta jogando.
namespace
{
    struct UjNote
    {
        uint64_t tick = ~0ull;
        int32_t rel = -1, vs = -1, abs = -1, run = 0;
    };
    std::mutex g_ujMutex;
    UjNote g_ujRing[256];

    bool ujLookup(uint64_t tick, UjNote &out)
    {
        std::lock_guard<std::mutex> lock(g_ujMutex);
        const UjNote &n = g_ujRing[tick % 256u];
        if (n.tick != tick)
            return false;
        out = n;
        return true;
    }

    bool ujDumpOn()
    {
        static const bool s_on = [] { const char *e = std::getenv("PS2_UN5_UJ"); return e && e[0] == '1'; }();
        return s_on;
    }

    void ujDump(uint64_t tick, const PresentationFrame &f)
    {
        UjNote n;
        if (!f || !ujLookup(tick, n) || n.rel < 0)
            return;
        static uint64_t s_lastHash = 0;
        static int32_t s_lastRun = -1;
        uint64_t h = 0xcbf29ce484222325ull;
        for (size_t i = 0; i + 8u <= f.pixels.size(); i += 8u)
        {
            uint64_t v;
            std::memcpy(&v, f.pixels.data() + i, 8u);
            h = (h ^ v) * 0x100000001b3ull;
        }
        if (h == s_lastHash && n.run == s_lastRun)
            return; // a mesma imagem
        s_lastHash = h;
        s_lastRun = n.run;
        CreateDirectoryA("un5_uj", nullptr);
        char name[128];
        std::snprintf(name, sizeof(name), "un5_uj/uj%d_c%04d_v%04d.bmp", n.run, n.rel, n.vs);
        // PS2_UN5_UJ_FULL=a-b: os quadros a..b do UJ no tamanho inteiro (o resto pela metade)
        static int32_t s_fullA = -1, s_fullB = -1;
        static const bool s_fullParsed = []
        {
            if (const char *e = std::getenv("PS2_UN5_UJ_FULL"))
                std::sscanf(e, "%d-%d", &s_fullA, &s_fullB);
            return true;
        }();
        (void)s_fullParsed;
        const uint32_t sc = (n.rel >= s_fullA && n.rel <= s_fullB) ? 1u : 2u;
        const uint32_t w = f.width / sc, h2 = f.height / sc, rowBytes = (w * 3u + 3u) & ~3u;
        std::vector<uint8_t> bmp(54u + static_cast<size_t>(rowBytes) * h2, 0u);
        auto put32 = [&](size_t at, uint32_t v) { std::memcpy(bmp.data() + at, &v, 4u); };
        bmp[0] = 'B';
        bmp[1] = 'M';
        put32(2, static_cast<uint32_t>(bmp.size()));
        put32(10, 54u);
        put32(14, 40u);
        put32(18, w);
        put32(22, h2);
        bmp[26] = 1;
        bmp[28] = 24;
        put32(34, static_cast<uint32_t>(bmp.size() - 54u));
        // linhas de 640 pixels (kHostFrameWidth do GSCpuBackend) mesmo com a imagem mais estreita
        size_t stride = f.width;
        if (f.height && f.pixels.size() % (static_cast<size_t>(4u) * 512u) == 0u && f.pixels.size() / (4u * 512u) >= f.width)
            stride = f.pixels.size() / (4u * 512u);
        for (uint32_t y = 0; y < h2; ++y)
        {
            const uint8_t *src = f.pixels.data() + static_cast<size_t>(y * sc) * stride * 4u;
            uint8_t *dst = bmp.data() + 54u + static_cast<size_t>(h2 - 1u - y) * rowBytes;
            for (uint32_t x = 0; x < w; ++x)
            {
                const uint8_t *px = src + static_cast<size_t>(x * sc) * 4u;
                dst[x * 3u + 0u] = px[2];
                dst[x * 3u + 1u] = px[1];
                dst[x * 3u + 2u] = px[0];
            }
        }
        if (std::FILE *fp = std::fopen(name, "wb"))
        {
            std::fwrite(bmp.data(), 1u, bmp.size(), fp);
            std::fclose(fp);
        }
        if (std::FILE *ix = std::fopen("un5_uj/indice.txt", "a"))
        {
            std::fprintf(ix, "uj=%d contador=%d (+%d) vsync=%llu (+%d) %ux%u disp=%u fonte=%u hash=%016llx\n", n.run, n.abs, n.rel,
                         static_cast<unsigned long long>(tick), n.vs, f.width, f.height, f.displayFbp, f.sourceFbp,
                         static_cast<unsigned long long>(h));
            std::fclose(ix);
        }
    }
}

void ps2Un5UjNote(uint64_t tick, int32_t rel, int32_t vs, int32_t abs, int32_t run)
{
    std::lock_guard<std::mutex> lock(g_ujMutex);
    g_ujRing[tick % 256u] = UjNote{tick, rel, vs, abs, run};
}

// [diag] tempo (ns) que quem desenha (o EE) esperou a fila da GS ter espaco e as chamadas sincronas (call) terminarem.
// Lido pelo PS2_PACELOG ([ritmo tela]).
std::atomic<uint64_t> g_ps2GsQueueFullNs{0};
std::atomic<uint64_t> g_ps2GsCallWaitNs{0};

struct GSThreadedBackendCallSlot
{
    const std::function<void()> *fn = nullptr;
    bool done = false;
};

void GSThreadedBackend::Block::clear()
{
    cmds.clear();
    batches.clear();
    clutTex0.clear();
    clutReg.clear();
    transfers.clear();
    contexts.clear();
    bytes.clear();
    calls.clear();
    presents.clear();
}

bool GSThreadedBackend::EnabledByEnvironment()
{
    const char *e = std::getenv("PS2_GS_ASYNC");
    return !(e && e[0] == '0');
}

GSThreadedBackend::GSThreadedBackend(std::unique_ptr<GSRasterBackend> inner)
    : m_inner(std::move(inner)), m_pending(std::make_unique<Block>())
{
    m_worker = std::thread([this] { workerLoop(); });
}

GSThreadedBackend::~GSThreadedBackend()
{
    {
        std::lock_guard<std::mutex> lock(m_pendingMutex);
        pushUnlocked(Op::Stop);
        publishPendingUnlocked();
    }
    if (m_worker.joinable())
        m_worker.join();
}

GSThreadedBackend::Block &GSThreadedBackend::pendingUnlocked()
{
    return *m_pending;
}

void GSThreadedBackend::pushUnlocked(Op op, uint32_t index, uint32_t size, GSSyncReason reason)
{
    m_pending->cmds.push_back(Cmd{op, reason, index, size});
    const size_t cmds = m_pending->cmds.size();
    if (cmds >= kPublishCmds || m_pending->bytes.size() >= kPublishBytes ||
        (cmds >= kPublishCmdsIdle && m_workerIdle.load(std::memory_order_relaxed)))
    {
        publishPendingUnlocked();
    }
}

void GSThreadedBackend::publishPendingUnlocked()
{
    if (m_pending->empty())
        return;
    std::unique_lock<std::mutex> lock(m_queueMutex);
    if (GsTrace::on() && m_queue.size() >= kMaxQueuedBlocks)
    {
        const auto t0 = std::chrono::steady_clock::now();
        m_spaceCv.wait(lock, [this] { return m_queue.size() < kMaxQueuedBlocks; });
        GsTrace::gsQueueWait(static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count()));
    }
    else if (m_queue.size() >= kMaxQueuedBlocks)
    {
        const auto t0 = std::chrono::steady_clock::now();
        m_spaceCv.wait(lock, [this] { return m_queue.size() < kMaxQueuedBlocks; });
        g_ps2GsQueueFullNs.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                         std::chrono::steady_clock::now() - t0).count()),
                                     std::memory_order_relaxed);
    }
    enqueuePendingLocked();
    lock.unlock();
    m_queueCv.notify_one();
}

void GSThreadedBackend::tryPublishPendingUnlocked()
{
    if (m_pending->empty())
        return;
    std::unique_lock<std::mutex> lock(m_queueMutex);
    if (m_queue.size() >= kMaxQueuedBlocks)
        return;
    enqueuePendingLocked();
    lock.unlock();
    m_queueCv.notify_one();
}

// com m_queueMutex
void GSThreadedBackend::enqueuePendingLocked()
{
    m_queue.push_back(std::move(m_pending));
    if (!m_free.empty())
    {
        m_pending = std::move(m_free.back());
        m_free.pop_back();
    }
    else
    {
        m_pending = std::make_unique<Block>();
    }
    m_workerIdle.store(false, std::memory_order_relaxed);
}

bool GSThreadedBackend::onPresentThread() const
{
    return asyncPresent() && std::this_thread::get_id() == m_presentThread.load(std::memory_order_relaxed);
}

void GSThreadedBackend::call(const std::function<void()> &fn) const
{
    auto *self = const_cast<GSThreadedBackend *>(this);
    GSThreadedBackendCallSlot slot;
    slot.fn = &fn;
    {
        std::lock_guard<std::mutex> lock(m_pendingMutex);
        Block &b = self->pendingUnlocked();
        b.calls.push_back(&slot);
        b.cmds.push_back(Cmd{Op::Call, GSSyncReason::Finish, static_cast<uint32_t>(b.calls.size() - 1u), 0u});
        self->publishPendingUnlocked();
    }
    const auto t0 = std::chrono::steady_clock::now();
    std::unique_lock<std::mutex> lock(m_queueMutex);
    m_doneCv.wait(lock, [&] { return slot.done; });
    g_ps2GsCallWaitNs.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                    std::chrono::steady_clock::now() - t0).count()),
                                std::memory_order_relaxed);
}

void GSThreadedBackend::workerLoop()
{
    nameThisThread();
    for (;;)
    {
        std::unique_ptr<Block> block;
        {
            std::unique_lock<std::mutex> lock(m_queueMutex);
            if (m_queue.empty())
                m_workerIdle.store(true, std::memory_order_relaxed);
            m_queueCv.wait(lock, [this] { return !m_queue.empty(); });
            block = std::move(m_queue.front());
            m_queue.pop_front();
        }
        m_spaceCv.notify_one();

        bool stop = false;
        const size_t cmdCount = block->cmds.size();
        for (size_t ci = 0; ci < cmdCount; ++ci)
        {
            const Cmd &cmd = block->cmds[ci];
            if (cmd.op == Op::Submit)
            {
                // Submits seguidos (indices consecutivos em batches) vao juntos: o backend
                // desenha o lote por faixas em todas as threads.
                size_t run = 1;
                while (ci + run < cmdCount && block->cmds[ci + run].op == Op::Submit &&
                       block->cmds[ci + run].index == cmd.index + run)
                    ++run;
                m_dirty = true;
                if (run == 1)
                    m_inner->Submit(block->batches[cmd.index]);
                else
                    m_inner->SubmitMany(&block->batches[cmd.index], run);
                ci += run - 1;
                continue;
            }
            if (cmd.op != Op::Flush && cmd.op != Op::Sync && cmd.op != Op::TextureFlush && cmd.op != Op::Call && cmd.op != Op::Present)
                m_dirty = true;
            switch (cmd.op)
            {
            case Op::Submit:
                m_inner->Submit(block->batches[cmd.index]);
                break;
            case Op::LoadClut:
                m_inner->LoadClut(block->clutTex0[cmd.index], block->clutReg[cmd.index]);
                break;
            case Op::BeginTransfer:
                m_inner->BeginTransfer(block->transfers[cmd.index]);
                break;
            case Op::Upload:
                m_inner->UploadImage(block->bytes.data() + cmd.index, cmd.size);
                break;
            case Op::Flush:
                m_inner->Flush();
                break;
            case Op::TextureFlush:
                m_inner->TextureFlush();
                break;
            case Op::Sync:
                m_inner->Sync(cmd.reason);
                break;
            case Op::Clear:
                m_inner->ClearFramebuffer(block->contexts[cmd.index], cmd.size);
                break;
            case Op::Call:
            {
                auto *slot = reinterpret_cast<GSThreadedBackendCallSlot *>(block->calls[cmd.index]);
                (*slot->fn)();
                {
                    std::lock_guard<std::mutex> lock(m_queueMutex);
                    slot->done = true;
                }
                m_doneCv.notify_all();
                break;
            }
            case Op::Present:
            {
                GSPresentationRequest request;
                uint64_t serial;
                {
                    std::lock_guard<std::mutex> lock(m_presentMutex);
                    if (cmd.size == 1u)
                    {
                        request = block->presents[cmd.index]; // do vsync, com os registradores daquele momento
                        serial = m_presentDoneSerial;         // nao atende pedido do host
                    }
                    else
                    {
                        request = m_presentRequest; // do host: o mais novo (pedidos com este na fila se juntam)
                        serial = m_presentReqSerial;
                        m_presentQueued = false;
                    }
                }
                PresentationFrame frame = presentOnWorker(request);
                {
                    std::lock_guard<std::mutex> lock(m_presentMutex);
                    m_presentedFrame = std::move(frame);
                    m_hasPresented = true;
                    m_presentDoneSerial = serial;
                }
                m_presentCv.notify_all();
                break;
            }
            case Op::Stop:
                stop = true;
                break;
            }
            if (stop)
                break;
        }

        {
            std::lock_guard<std::mutex> lock(m_queueMutex);
            block->clear();
            m_free.push_back(std::move(block));
        }
        if (stop)
            return;
    }
}

void GSThreadedBackend::Initialize(uint8_t *vram, uint32_t vramSize)
{
    call([&] { m_inner->Initialize(vram, vramSize); m_dirty = true; m_hasLastFrame = false; });
}

void GSThreadedBackend::Reset()
{
    call([&] { m_inner->Reset(); m_dirty = true; m_hasLastFrame = false; });
}

void GSThreadedBackend::Submit(const GSPrimitiveBatch &batch)
{
    std::lock_guard<std::mutex> lock(m_pendingMutex);
    m_pending->batches.push_back(batch);
    pushUnlocked(Op::Submit, static_cast<uint32_t>(m_pending->batches.size() - 1u));
}

void GSThreadedBackend::LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut)
{
    std::lock_guard<std::mutex> lock(m_pendingMutex);
    m_pending->clutTex0.push_back(tex0);
    m_pending->clutReg.push_back(texclut);
    pushUnlocked(Op::LoadClut, static_cast<uint32_t>(m_pending->clutTex0.size() - 1u));
}

void GSThreadedBackend::BeginTransfer(const GSTransferCommand &command)
{
    std::lock_guard<std::mutex> lock(m_pendingMutex);
    m_pending->transfers.push_back(command);
    pushUnlocked(Op::BeginTransfer, static_cast<uint32_t>(m_pending->transfers.size() - 1u));
}

void GSThreadedBackend::UploadImage(const uint8_t *data, uint32_t sizeBytes)
{
    if (!data || sizeBytes == 0u)
        return;
    std::lock_guard<std::mutex> lock(m_pendingMutex);
    std::vector<uint8_t> &bytes = m_pending->bytes;
    const size_t offset = bytes.size();
    bytes.resize(offset + sizeBytes);
    std::memcpy(bytes.data() + offset, data, sizeBytes);
    pushUnlocked(Op::Upload, static_cast<uint32_t>(offset), sizeBytes);
}

void GSThreadedBackend::Flush()
{
    if (onPresentThread())
        return; // o present assincrono vai na ordem da fila: o host nao precisa empurrar nada (nem esperar fila cheia)
    std::lock_guard<std::mutex> lock(m_pendingMutex);
    pushUnlocked(Op::Flush);
    publishPendingUnlocked();
}

void GSThreadedBackend::TextureFlush()
{
    std::lock_guard<std::mutex> lock(m_pendingMutex);
    pushUnlocked(Op::TextureFlush);
}

void GSThreadedBackend::Sync(GSSyncReason reason)
{
    if (onPresentThread())
        return;
    std::lock_guard<std::mutex> lock(m_pendingMutex);
    pushUnlocked(Op::Sync, 0u, 0u, reason);
    publishPendingUnlocked();
}

PresentationFrame GSThreadedBackend::presentOnWorker(const GSPresentationRequest &request)
{
    static const bool s_fieldBob = [] { const char *e = std::getenv("PS2_GS_FIELD_BOB"); return e && e[0] == '1'; }();
    if (!s_fieldBob && !m_dirty && m_hasLastFrame && samePresentation(request, m_lastRequest))
        return m_lastFrame;
    PresentationFrame frame = m_inner->Present(request);
    if (ujDumpOn())
        ujDump(request.vsyncTick, frame);
    m_dirty = false;
    m_lastRequest = request;
    m_lastFrame = frame;
    m_hasLastFrame = true;
    return frame;
}

PresentationFrame GSThreadedBackend::Present(const GSPresentationRequest &request)
{
    if (!asyncPresent())
    {
        PresentationFrame frame{};
        call([&] { frame = presentOnWorker(request); });
        return frame;
    }
    m_presentThread.store(std::this_thread::get_id(), std::memory_order_relaxed);
    if (m_vsyncPresents.load(std::memory_order_acquire))
    {
        // o EE ja poe um present na fila a cada vsync: leva o ultimo quadro pronto
        std::lock_guard<std::mutex> lock(m_presentMutex);
        if (m_hasPresented)
            return m_presentedFrame;
    }
    bool push = false, first = false;
    uint64_t serial;
    {
        std::lock_guard<std::mutex> lock(m_presentMutex);
        m_presentRequest = request;
        serial = ++m_presentReqSerial;
        if (!m_presentQueued)
        {
            m_presentQueued = true;
            push = true;
        }
        first = !m_hasPresented;
    }
    {
        std::lock_guard<std::mutex> lock(m_pendingMutex);
        if (push)
            m_pending->cmds.push_back(Cmd{Op::Present, GSSyncReason::Presentation, 0u, 0u});
        if (first)
            publishPendingUnlocked(); // o primeiro quadro espera (senao a janela comeca sem imagem)
        else
            tryPublishPendingUnlocked();
    }
    std::unique_lock<std::mutex> lock(m_presentMutex);
    if (first)
        m_presentCv.wait(lock, [this] { return m_hasPresented; });
    else
        m_presentCv.wait_for(lock, presentWait(), [&] { return m_presentDoneSerial >= serial; });
    return m_presentedFrame;
}

bool GSThreadedBackend::QueueVsyncPresent(const GSPresentationRequest &request)
{
    if (!asyncPresent())
        return false;
    m_vsyncPresents.store(true, std::memory_order_release);
    std::lock_guard<std::mutex> lock(m_pendingMutex);
    m_pending->presents.push_back(request);
    pushUnlocked(Op::Present, static_cast<uint32_t>(m_pending->presents.size() - 1u), 1u, GSSyncReason::Presentation);
    publishPendingUnlocked(); // a tela quer o quadro logo
    return true;
}

bool GSThreadedBackend::ClearFramebuffer(const GSContext &context, uint32_t rgba)
{
    // Quem chama ignora o retorno; o GSCpuBackend so recusa sem VRAM ou com FBW 0.
    if (context.frame.fbw == 0u)
        return false;
    std::lock_guard<std::mutex> lock(m_pendingMutex);
    m_pending->contexts.push_back(context);
    pushUnlocked(Op::Clear, static_cast<uint32_t>(m_pending->contexts.size() - 1u), rgba);
    return true;
}

uint32_t GSThreadedBackend::ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes)
{
    uint32_t result = 0u;
    call([&] { result = m_inner->ConsumeLocalToHostBytes(dst, maxBytes); m_dirty = true; });
    return result;
}

uint32_t GSThreadedBackend::ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const
{
    uint32_t result = 0u;
    call([&] { result = m_inner->ReadVram(psm, base, bw, x, y); });
    return result;
}

void GSThreadedBackend::WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value)
{
    call([&] { m_inner->WriteVram(psm, base, bw, x, y, value); m_dirty = true; });
}

void GSThreadedBackend::SnapshotVram(std::vector<uint8_t> &out) const
{
    call([&] { m_inner->SnapshotVram(out); });
}

GSTransferSnapshot GSThreadedBackend::GetTransferSnapshot() const
{
    GSTransferSnapshot result{};
    call([&] { result = m_inner->GetTransferSnapshot(); });
    return result;
}

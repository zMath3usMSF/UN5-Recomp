#include "runtime/ps2_memory.h"
#include "ps2_runtime.h"
#include "runtime/ps2_address.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/gs/gs_trace.h"
#include "ps2_log.h"
#include <atomic>
#include <cstdio>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <algorithm>
#include <string>
#include <vector>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <thread>
#include <xmmintrin.h>
#if defined(_WIN32)
extern "C" __declspec(dllimport) void *__stdcall GetCurrentThread();
extern "C" __declspec(dllimport) long __stdcall SetThreadDescription(void *thread, const wchar_t *description);
#endif

// [VIF1 assincrono] (padrao; PS2_VIF1_ASYNC=0 desliga): a cadeia de DMA do VIF1 (UNPACK, microprogramas da VU1, XGKICK e o GIF que
// eles geram) roda numa thread propria enquanto o EE segue com o jogo. Na luta do UN5 o jogo manda UMA cadeia por
// quadro (~6700 tags) e processa-la levava ~30 ms dentro do kick, com o EE parado.
// - A cadeia ja e copiada no kick (o walker monta o chainData), entao o EE pode mexer na RAM depois.
// - O canal fica ocupado (CHCR.STR=1, sem bit no D_STAT) ate a thread terminar; a conclusao e aplicada na thread do
//   EE (evento Dmac do escalonador, ou numa leitura dos registradores do DMAC) e ai roda o handler do jogo.
// - O EE espera a thread (fence) antes de tocar no que ela usa: registradores do GIF/VIF1 e FIFOs, memoria da VU1,
//   registradores privilegiados da GS, chamadas ao frontend da GS e kicks de GIF/VIF0.
// Desligado com o trace da GS (nao e thread-safe).
void ps2GifAsyncKick(); // abaixo

namespace vif1async
{
    struct Seg
    {
        const uint8_t *p;
        uint32_t n;
    };
    struct State
    {
        std::mutex m;
        std::condition_variable work;
        std::condition_variable idle;
        std::deque<std::vector<uint8_t>> queue;
        std::deque<uint64_t> queueSeq;               // por cadeia: numero da copia pendente (0 = ja copiada)
        std::vector<std::vector<uint8_t>> freeBufs; // buffers usados, voltam para o pool do EE
        uint32_t inFlight = 0;                       // na fila + rodando (sob m)
        bool started = false;
        PS2Memory *mem = nullptr;
        // Copia da cadeia fora do EE: o EE so percorre as tags e anota os trechos da RAM; a thread de copia monta o
        // buffer logo depois do kick (a cadeia na fila do VIF1 so roda depois de copiada).
        struct CopyJob
        {
            std::vector<uint8_t> *dst = nullptr; // elemento da queue (deque: referencia estavel)
            std::vector<Seg> segs;
            uint64_t seq = 0;
        };
        std::condition_variable copyWork;
        std::deque<CopyJob> copyQueue;
        std::vector<std::vector<Seg>> segPool;
        uint64_t lazySeq = 0;   // ultima copia pedida (sob m)
        uint64_t copiedSeq = 0; // ultima copia terminada (sob m)
    };
    State &state()
    {
        static State *s = new State(); // nunca destruido: a thread e destacada
        return *s;
    }
    std::atomic<uint32_t> g_inFlight{0};
    std::atomic<uint32_t> g_completed{0}; // cadeias terminadas que o EE ainda nao aplicou
    std::atomic<uint64_t> g_fenceNs{0};
    std::atomic<uint64_t> g_fenceCount{0};
    std::atomic<uint64_t> g_workNs{0};
    thread_local bool t_onWorker = false;
    void (*g_notify)() = nullptr;

    void workerLoop(State &s)
    {
        t_onWorker = true;
#if defined(_WIN32)
        SetThreadDescription(GetCurrentThread(), L"Vif1Thread");
#endif
        for (;;)
        {
            std::vector<uint8_t> job;
            {
                std::unique_lock<std::mutex> lock(s.m);
                s.work.wait(lock, [&] { return !s.queue.empty() && s.queueSeq.front() <= s.copiedSeq; });
                job = std::move(s.queue.front());
                s.queue.pop_front();
                s.queueSeq.pop_front();
            }
            const auto t0 = std::chrono::steady_clock::now();
            s.mem->processVIF1Data(job.data(), static_cast<uint32_t>(job.size()));
            if (s.mem->m_gifArbiter)
                s.mem->m_gifArbiter->drain();
            ps2GifAsyncKick(); // o que a cadeia mandou para a fila do GIF
            g_workNs.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                         std::chrono::steady_clock::now() - t0).count()),
                               std::memory_order_relaxed);
            {
                std::lock_guard<std::mutex> lock(s.m);
                job.clear();
                if (s.freeBufs.size() < 8u)
                    s.freeBufs.push_back(std::move(job));
                --s.inFlight;
                g_inFlight.store(s.inFlight, std::memory_order_release);
                g_completed.fetch_add(1u, std::memory_order_acq_rel);
                s.idle.notify_all(); // tambem acorda quem espera so a fila baixar (ps2Vif1AsyncFenceDepth)
            }
            if (g_notify)
                g_notify();
        }
    }

    void copyLoop(State &s)
    {
#if defined(_WIN32)
        SetThreadDescription(GetCurrentThread(), L"Vif1Copy");
#endif
        for (;;)
        {
            State::CopyJob cj;
            {
                std::unique_lock<std::mutex> lock(s.m);
                s.copyWork.wait(lock, [&] { return !s.copyQueue.empty(); });
                cj = std::move(s.copyQueue.front());
                s.copyQueue.pop_front();
            }
            size_t total = 0;
            for (const Seg &g : cj.segs)
                total += g.n;
            std::vector<uint8_t> &d = *cj.dst;
            d.resize(total);
            uint8_t *w = d.data();
            for (const Seg &g : cj.segs)
            {
                std::memcpy(w, g.p, g.n);
                w += g.n;
            }
            cj.segs.clear();
            {
                std::lock_guard<std::mutex> lock(s.m);
                s.copiedSeq = cj.seq;
                if (s.segPool.size() < 4u)
                    s.segPool.push_back(std::move(cj.segs));
            }
            s.work.notify_one();
            s.idle.notify_all();
        }
    }
}

// [GIF async] Os pacotes GIF (PATH1 do XGKICK, PATH2 do DIRECT, PATH3 do DMA) sao processados pelo frontend da GS numa
// thread propria, na ordem em que chegam: antes o processamento (GIF -> primitivas -> fila do backend) rodava na thread
// do VIF1 junto com o UNPACK e o VU1 (~240 ms/s nas cenas pesadas do UN5). Quem envia copia o pacote para a fila; o
// fence do EE (ps2Vif1AsyncFence) tambem espera a fila esvaziar, entao todo ponto que hoje sincroniza ve o mesmo
// estado. A thread e acordada por volume ou no fim de cada cadeia do VIF1 (nao a cada pacote). PS2_GIF_ASYNC=0 desliga;
// desligado com o trace da GS.
// Cada pacote leva o MXCSR de quem enviou e e processado com ele: o PATH1 sai de dentro da VU1 (arredondamento para
// zero; no JIT tambem FTZ/DAZ) e as contas de float do frontend dependem disso. Processados com o arredondamento padrao
// da thread, as particulas do UN5 (chakra, poeira de corrida) saiam erradas, mesmo com os pacotes na ordem.
extern int g_un5CurGifPath; // gs_frontend.cpp
void ps2GsRunGifPresentToken(GS &gs, const uint8_t *data); // gs_frontend.cpp
namespace gifasync
{
    struct Packet
    {
        uint32_t off;
        uint32_t size;
        int path;
        uint32_t csr; // MXCSR de quem enviou (sem os bits de excecao)
    };
    struct State
    {
        std::mutex m;
        std::condition_variable work, idle, space;
        std::vector<uint8_t> bytes, bytesW; // fila de quem envia / lote da thread
        std::vector<Packet> pkts, pktsW;
        size_t pendingBytes = 0;            // na fila + no lote
        size_t sinceKick = 0;               // bytes desde o ultimo despertar
        bool busy = false;
        bool waiting = false;               // a thread esta esperando trabalho
        bool started = false;
        GS *gs = nullptr;
    };
    State &state()
    {
        static State *s = new State(); // nunca destruido: a thread e destacada
        return *s;
    }
    constexpr size_t kMaxPendingBytes = 16u << 20; // quem envia espera acima disto
    constexpr size_t kKickBytes = 256u << 10;      // acorda a thread a cada tanto de dados
    thread_local bool t_onWorker = false;
    std::atomic<bool> g_any{false};                // algo na fila ou rodando
    std::atomic<uint64_t> g_workNs{0}, g_drainNs{0}, g_drains{0}, g_pkts{0};

    void workerLoop(State &s)
    {
        t_onWorker = true;
#if defined(_WIN32)
        SetThreadDescription(GetCurrentThread(), L"GifThread");
#endif
        for (;;)
        {
            {
                std::unique_lock<std::mutex> lock(s.m);
                s.waiting = true;
                s.work.wait(lock, [&] { return !s.pkts.empty(); });
                s.waiting = false;
                std::swap(s.bytes, s.bytesW);
                std::swap(s.pkts, s.pktsW);
                s.sinceKick = 0;
                s.busy = true;
            }
            const auto t0 = std::chrono::steady_clock::now();
            uint32_t csr = _mm_getcsr() & ~0x3Fu;
            for (const Packet &p : s.pktsW)
            {
                if (p.path == -7) // present do vsync (gs_frontend.cpp)
                {
                    ps2GsRunGifPresentToken(*s.gs, s.bytesW.data() + p.off);
                    continue;
                }
                if (p.csr != csr)
                {
                    csr = p.csr;
                    _mm_setcsr(csr);
                }
                g_un5CurGifPath = p.path;
                s.gs->processGIFPacket(s.bytesW.data() + p.off, p.size);
            }
            g_un5CurGifPath = -1;
            g_pkts.fetch_add(s.pktsW.size(), std::memory_order_relaxed);
            g_workNs.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                         std::chrono::steady_clock::now() - t0).count()),
                               std::memory_order_relaxed);
            {
                std::lock_guard<std::mutex> lock(s.m);
                s.pendingBytes -= s.bytesW.size();
                s.bytesW.clear();
                s.pktsW.clear();
                s.busy = false;
                if (s.pkts.empty())
                {
                    g_any.store(false, std::memory_order_release);
                    s.idle.notify_all();
                }
                s.space.notify_all();
            }
        }
    }

    // com s.m
    void kickLocked(State &s)
    {
        if (s.waiting && !s.pkts.empty())
            s.work.notify_one();
        s.sinceKick = 0;
    }
}

bool ps2GifAsyncEnabled()
{
    static const bool s_on = []
    {
        const char *e = std::getenv("PS2_GIF_ASYNC");
        const bool on = !(e && e[0] == '0') && !GsTrace::on();
        std::fprintf(stderr, "[GIF async] %s\n", on ? "ligado: pacotes GIF processados numa thread propria"
                                                   : "desligado (PS2_GIF_ASYNC=0 ou trace da GS)");
        return on;
    }();
    return s_on;
}

bool ps2GifAsyncOnWorker()
{
    return gifasync::t_onWorker;
}

void ps2GifAsyncSubmit(GS &gs, const uint8_t *data, uint32_t sizeBytes, int path)
{
    using namespace gifasync;
    State &s = state();
    std::unique_lock<std::mutex> lock(s.m);
    if (!s.started)
    {
        s.started = true;
        s.gs = &gs;
        s.bytes.reserve(4u << 20);
        s.bytesW.reserve(4u << 20);
        std::thread(workerLoop, std::ref(s)).detach();
    }
    if (s.pendingBytes >= kMaxPendingBytes)
    {
        kickLocked(s);
        s.space.wait(lock, [&] { return s.pendingBytes < kMaxPendingBytes; });
    }
    s.pkts.push_back(Packet{static_cast<uint32_t>(s.bytes.size()), sizeBytes, path, _mm_getcsr() & ~0x3Fu});
    s.bytes.insert(s.bytes.end(), data, data + sizeBytes);
    s.pendingBytes += sizeBytes;
    s.sinceKick += sizeBytes;
    g_any.store(true, std::memory_order_release);
    if (s.sinceKick >= kKickBytes)
        kickLocked(s);
}

// Acorda a thread com o que estiver na fila (fim de uma cadeia do VIF1, antes de esperar).
void ps2GifAsyncKick()
{
    using namespace gifasync;
    if (!g_any.load(std::memory_order_acquire))
        return;
    State &s = state();
    std::lock_guard<std::mutex> lock(s.m);
    kickLocked(s);
}

// Espera a fila esvaziar (nao faz nada na propria thread).
void ps2GifAsyncDrain()
{
    using namespace gifasync;
    if (t_onWorker || !g_any.load(std::memory_order_acquire))
        return;
    State &s = state();
    const auto t0 = std::chrono::steady_clock::now();
    {
        std::unique_lock<std::mutex> lock(s.m);
        kickLocked(s);
        s.idle.wait(lock, [&] { return s.pkts.empty() && !s.busy; });
    }
    g_drainNs.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                  std::chrono::steady_clock::now() - t0).count()),
                        std::memory_order_relaxed);
    g_drains.fetch_add(1u, std::memory_order_relaxed);
}

bool ps2Vif1AsyncEnabled()
{
    static const bool s_on = []
    {
        const char *e = std::getenv("PS2_VIF1_ASYNC");
        // ligado por padrao desde 2026-10-26: sem o catch-up do vsync, o tempo do kick (VU1 + GIF) esticava o quadro
        const bool on = !(e && e[0] == '0') && !GsTrace::on();
        std::fprintf(stderr, "[VIF1 async] %s\n", on ? "ligado: cadeia do VIF1 (VU1 + GIF) numa thread propria"
                                                    : "desligado (PS2_VIF1_ASYNC=0 ou trace da GS)");
        return on;
    }();
    return s_on;
}

bool ps2Vif1AsyncOnWorker()
{
    return vif1async::t_onWorker;
}

void ps2Vif1AsyncSetNotify(void (*fn)())
{
    vif1async::g_notify = fn;
}

// So a thread do VIF1: o EE espera ela esvaziar (o que ela mandou para a fila do GIF ja esta na fila, na ordem).
void ps2Vif1AsyncFenceVifOnly()
{
    using namespace vif1async;
    if (t_onWorker || gifasync::t_onWorker || g_inFlight.load(std::memory_order_acquire) == 0u)
        return;
    State &s = state();
    const auto t0 = std::chrono::steady_clock::now();
    {
        std::unique_lock<std::mutex> lock(s.m);
        s.idle.wait(lock, [&] { return s.inFlight == 0u; });
    }
    g_fenceNs.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                  std::chrono::steady_clock::now() - t0).count()),
                        std::memory_order_relaxed);
    g_fenceCount.fetch_add(1u, std::memory_order_relaxed);
}

// O EE so espera enquanto houver mais de maxInFlight cadeias na thread do VIF1 (na fila + rodando). Usado pelo
// sceGsSyncPath: a cadeia do quadro anterior pode terminar enquanto o EE monta o proximo (os outros pontos que
// precisam da ordem continuam com o fence completo).
void ps2Vif1AsyncFenceDepth(uint32_t maxInFlight)
{
    using namespace vif1async;
    if (t_onWorker || gifasync::t_onWorker || g_inFlight.load(std::memory_order_acquire) == 0u)
        return;
    State &s = state();
    {
        // caso comum: nada a esperar (sem medir tempo)
        std::lock_guard<std::mutex> lock(s.m);
        if (s.inFlight <= maxInFlight && s.copiedSeq == s.lazySeq)
            return;
    }
    const auto t0 = std::chrono::steady_clock::now();
    {
        // a copia das cadeias ja enviadas tambem: depois daqui o jogo pode reescrever a RAM delas
        std::unique_lock<std::mutex> lock(s.m);
        s.idle.wait(lock, [&] { return s.inFlight <= maxInFlight && s.copiedSeq == s.lazySeq; });
    }
    g_fenceNs.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                  std::chrono::steady_clock::now() - t0).count()),
                        std::memory_order_relaxed);
    g_fenceCount.fetch_add(1u, std::memory_order_relaxed);
}

// O EE espera a thread do VIF1 esvaziar e depois a fila do GIF. Nao faz nada nas proprias threads nem com elas paradas.
void ps2Vif1AsyncFence()
{
    using namespace vif1async;
    if (t_onWorker || gifasync::t_onWorker)
        return;
    if (g_inFlight.load(std::memory_order_acquire) == 0u)
    {
        ps2GifAsyncDrain();
        return;
    }
    State &s = state();
    const auto t0 = std::chrono::steady_clock::now();
    {
        std::unique_lock<std::mutex> lock(s.m);
        s.idle.wait(lock, [&] { return s.inFlight == 0u; });
    }
    g_fenceNs.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                  std::chrono::steady_clock::now() - t0).count()),
                        std::memory_order_relaxed);
    g_fenceCount.fetch_add(1u, std::memory_order_relaxed);
    ps2GifAsyncDrain();
}

// Na thread do EE: aplica as conclusoes das cadeias que a thread terminou (CHCR.STR=0, bit 1 do D_STAT, causa do
// DMAC na fila para o handler do jogo). Devolve quantas aplicou.
uint32_t ps2Vif1AsyncApply(PS2Memory &mem)
{
    using namespace vif1async;
    if (t_onWorker || g_completed.load(std::memory_order_acquire) == 0u)
        return 0u;
    const uint32_t n = g_completed.exchange(0u, std::memory_order_acq_rel);
    for (uint32_t i = 0; i < n; ++i)
    {
        mem.m_ioRegisters[0x10009020u] = 0u; // QWC
        mem.completeDmacChannel(0x10009000u, 1u);
    }
    if (n && g_inFlight.load(std::memory_order_acquire) != 0u)
        mem.m_ioRegisters[0x10009000u] |= 0x100u; // outra cadeia ainda rodando
    // estatistica a cada ~5 s
    static auto s_last = std::chrono::steady_clock::now();
    static uint64_t s_chains = 0;
    s_chains += n;
    const auto now = std::chrono::steady_clock::now();
    const double secs = std::chrono::duration<double>(now - s_last).count();
    if (secs >= 5.0)
    {
        std::fprintf(stderr, "[VIF1 async] %.1f cadeias/s, thread %.0f ms/s, EE esperando %.0f ms/s (%llu esperas) | GIF async: thread %.0f ms/s, "
                             "%.0f mil pacotes/s, espera da fila %.0f ms/s (%llu)\n",
                     s_chains / secs, g_workNs.exchange(0u) / 1e6 / secs, g_fenceNs.exchange(0u) / 1e6 / secs,
                     static_cast<unsigned long long>(g_fenceCount.exchange(0u)), gifasync::g_workNs.exchange(0u) / 1e6 / secs,
                     gifasync::g_pkts.exchange(0u) / 1e3 / secs, gifasync::g_drainNs.exchange(0u) / 1e6 / secs,
                     static_cast<unsigned long long>(gifasync::g_drains.exchange(0u)));
        s_chains = 0;
        s_last = now;
    }
    return n;
}

namespace vif1async
{
    // Na thread do EE: manda uma cadeia para a thread (e devolve ao pool do EE os buffers que ja voltaram).
    inline void startLocked(State &s, PS2Memory *mem)
    {
        if (s.started)
            return;
        s.started = true;
        s.mem = mem;
        std::thread([&s] { workerLoop(s); }).detach();
        std::thread([&s] { copyLoop(s); }).detach();
    }

    template <class Pool>
    void enqueue(PS2Memory *mem, std::vector<uint8_t> &&job, Pool &&returnToPool)
    {
        State &s = state();
        std::vector<std::vector<uint8_t>> back;
        {
            std::lock_guard<std::mutex> lock(s.m);
            startLocked(s, mem);
            back.swap(s.freeBufs);
            ++s.inFlight;
            g_inFlight.store(s.inFlight, std::memory_order_release);
            s.queue.push_back(std::move(job));
            s.queueSeq.push_back(0u);
        }
        s.work.notify_one();
        for (auto &b : back)
            returnToPool(std::move(b));
    }

    // Cadeia cujos dados a thread de copia monta a partir dos trechos (segs volta vazio, com capacidade).
    template <class Pool>
    void enqueueLazy(PS2Memory *mem, std::vector<Seg> &segs, std::vector<uint8_t> &&buf, Pool &&returnToPool)
    {
        State &s = state();
        std::vector<std::vector<uint8_t>> back;
        {
            std::lock_guard<std::mutex> lock(s.m);
            startLocked(s, mem);
            back.swap(s.freeBufs);
            ++s.inFlight;
            g_inFlight.store(s.inFlight, std::memory_order_release);
            const uint64_t seq = ++s.lazySeq;
            s.queue.push_back(std::move(buf));
            s.queueSeq.push_back(seq);
            State::CopyJob cj;
            cj.dst = &s.queue.back();
            cj.seq = seq;
            cj.segs.swap(segs);
            if (!s.segPool.empty())
            {
                segs.swap(s.segPool.back());
                s.segPool.pop_back();
            }
            s.copyQueue.push_back(std::move(cj));
        }
        s.copyWork.notify_one();
        for (auto &b : back)
            returnToPool(std::move(b));
    }
}

// Pacote GIF processado direto, sem copiar para a fila do arbitro, quando a fila esta vazia e o pacote seria drenado
// sozinho logo em seguida (o caso do XGKICK: ~1700 pacotes e ~5 MB por quadro na luta do UN5). ps2_runtime.cpp
// aponta para o GS do runtime; o arbitro tem o mesmo processPacketFn.
GS *g_ps2DirectGifGs = nullptr;
extern int g_un5CurGifPath; // gs_frontend.cpp

namespace
{
    // Buffers das cadeias de DMA reaproveitados (mantem a capacidade): o VIF1 do UN5 manda milhares de tags por
    // quadro e um vector novo a cada cadeia crescia por realocacao (memmove + VirtualFree, ~5% do EE na luta).
    thread_local std::vector<std::vector<uint8_t>> t_chainBufPool;

    // [VIF1 async] trechos da ultima cadeia percorrida pelo EE, ate o processPendingTransfers mandar para a copia
    thread_local std::vector<vif1async::Seg> t_walkSegs;
    thread_local bool t_lazyPending = false;
    constexpr uint32_t kLazyChainMagic = 0xC0B1A5EDu;
    bool lazyCopyOn()
    {
        static const bool s_on = [] { const char *e = std::getenv("PS2_VIF1_LAZYCOPY"); return !(e && e[0] == '0'); }();
        return s_on;
    }

    std::vector<uint8_t> takeChainBuffer()
    {
        if (t_chainBufPool.empty())
            return {};
        std::vector<uint8_t> v = std::move(t_chainBufPool.back());
        t_chainBufPool.pop_back();
        v.clear();
        return v;
    }

    void returnChainBuffer(std::vector<uint8_t> &&v)
    {
        if (v.capacity() != 0u && t_chainBufPool.size() < 8u)
            t_chainBufPool.push_back(std::move(v));
    }

    // Devolve os buffers das transferencias ja processadas e esvazia a lista.
    template <class Transfer>
    void recycleChainBuffers(std::vector<Transfer> &list)
    {
        for (Transfer &p : list)
            if (p.chainData.capacity() != 0u && t_chainBufPool.size() < 8u)
                t_chainBufPool.push_back(std::move(p.chainData));
        list.clear();
    }
    inline void inRange(uint32_t offset, size_t bytes, size_t regionSize, const char *op, uint32_t address)
    {
        if (static_cast<uint64_t>(offset) + static_cast<uint64_t>(bytes) > static_cast<uint64_t>(regionSize))
        {
            throw std::runtime_error(std::string(op) + " out-of-bounds at address: 0x" + std::to_string(address));
        }
    }

    template <typename T>
    inline T loadScalar(const uint8_t *base, uint32_t offset, size_t regionSize, const char *op, uint32_t address)
    {
        inRange(offset, sizeof(T), regionSize, op, address);
        T value{};
        std::memcpy(&value, base + offset, sizeof(T));
        return value;
    }

    template <typename T>
    inline void storeScalar(uint8_t *base, uint32_t offset, size_t regionSize, T value, const char *op, uint32_t address)
    {
        inRange(offset, sizeof(T), regionSize, op, address);
        std::memcpy(base + offset, &value, sizeof(T));
    }

    bool gsDispFenceOn()
    {
        static const bool s_on = [] { const char *e = std::getenv("PS2_GS_DISP_FENCE"); return e && e[0] == '1'; }();
        return s_on;
    }

    inline bool isGsPrivReg(uint32_t addr)
    {
        return Ps2AddressInRange(addr, PS2_GS_PRIV_REG_BASE, PS2_GS_PRIV_REG_SIZE);
    }

    inline bool isIoRegister(uint32_t addr)
    {
        return Ps2AddressInRange(addr, PS2_IO_BASE, PS2_IO_SIZE);
    }

    inline uint64_t *gsRegPtr(GSRegisters &gs, uint32_t addr)
    {
        // Support both 64-bit base offsets and +4 dword aliases.
        uint32_t off = (addr - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        switch (off)
        {
        case 0x0000:
            return &gs.pmode;
        case 0x0010:
            return &gs.smode1;
        case 0x0020:
            return &gs.smode2;
        case 0x0030:
            return &gs.srfsh;
        case 0x0040:
            return &gs.synch1;
        case 0x0050:
            return &gs.synch2;
        case 0x0060:
            return &gs.syncv;
        case 0x0070:
            return &gs.dispfb1;
        case 0x0080:
            return &gs.display1;
        case 0x0090:
            return &gs.dispfb2;
        case 0x00A0:
            return &gs.display2;
        case 0x00B0:
            return &gs.extbuf;
        case 0x00C0:
            return &gs.extdata;
        case 0x00D0:
            return &gs.extwrite;
        case 0x00E0:
            return &gs.bgcolor;
        // CSR (offset 0x1000) is intentionally not handled here: it is
        // std::atomic<uint64_t> and no longer converts to uint64_t*. Callers must
        // check for offset 0x1000 themselves and go through writeCsrHalf/
        // writeCsrFull/gs.csr.load() instead of gsRegPtr().
        case 0x1010:
            return &gs.imr;
        case 0x1040:
            return &gs.busdir;
        case 0x1080:
            return &gs.siglblid;
        default:
            return nullptr;
        }
    }

    constexpr uint32_t kGsCsrRegOffset = 0x1000u;

    // Atomically apply a 32-bit write to one half (off=0 low dword, off=4 high
    // dword) of the GS CSR register. Bits 0..1 of the low dword (SIGNAL/FINISH) are
    // write-one-to-clear; everything else is a plain merge. Uses compare_exchange
    // so the whole read-modify-write is a single atomic step -- this register is
    // also touched by the vsync worker (FIELD bit) and the GIF (SIGNAL/FINISH) on
    // other threads, so a load-then-store here would race with them.
    inline void writeCsrHalf(std::atomic<uint64_t> &csr, uint32_t off, uint32_t value)
    {
        constexpr uint32_t kW1cMask = 0x3u;
        uint64_t expected = csr.load();
        uint64_t desired;
        do
        {
            if (off == 0u)
            {
                uint32_t oldLow = static_cast<uint32_t>(expected & 0xFFFFFFFFull);
                uint32_t mergedLow = (oldLow & kW1cMask) | (value & ~kW1cMask);
                desired = (expected & 0xFFFFFFFF00000000ull) | static_cast<uint64_t>(mergedLow);
                desired &= ~static_cast<uint64_t>(value & kW1cMask);
            }
            else
            {
                uint64_t mask = 0xFFFFFFFFull << (off * 8u);
                desired = (expected & ~mask) | (static_cast<uint64_t>(value) << (off * 8u));
            }
        } while (!csr.compare_exchange_weak(expected, desired));
    }

    // Same as writeCsrHalf but for a full 64-bit CSR write (bits 0..1 are still
    // write-one-to-clear against the current value).
    inline void writeCsrFull(std::atomic<uint64_t> &csr, uint64_t value)
    {
        constexpr uint64_t kW1cMask = 0x3ull;
        uint64_t expected = csr.load();
        uint64_t desired;
        do
        {
            desired = (expected & kW1cMask) | (value & ~kW1cMask);
            desired &= ~(value & kW1cMask);
        } while (!csr.compare_exchange_weak(expected, desired));
    }

    constexpr std::array<uint32_t, 4> kEeTimerBases = {
        0x10000000u,
        0x10000800u,
        0x10001000u,
        0x10001800u,
    };
    constexpr uint32_t kEeTimerCountOffset = 0x00u;
    constexpr uint32_t kEeTimerModeOffset = 0x10u;
    constexpr uint32_t kEeTimerCompareOffset = 0x20u;
    constexpr uint32_t kEeTimerHoldOffset = 0x30u;
    constexpr uint32_t kEeTimerModeClksMask = 0x3u;
    constexpr uint32_t kEeTimerModeConfigMask = 0x3FFu;
    constexpr uint32_t kEeTimerModeStatusMask = 0xC00u;
    constexpr uint32_t kEeTimerModeZret = 1u << 6;
    constexpr uint32_t kEeTimerModeCue = 1u << 7;
    constexpr uint32_t kEeTimerModeCmpe = 1u << 8;
    constexpr uint32_t kEeTimerModeOvfe = 1u << 9;
    constexpr uint32_t kEeTimerModeEquf = 1u << 10;
    constexpr uint32_t kEeTimerModeOvff = 1u << 11;
    constexpr uint64_t kEeClockHz = 294912000ull;
    constexpr std::array<uint64_t, 4> kEeTimerClockHz = {
        147456000ull,
        9216000ull,
        576000ull,
        15734ull,
    };

    inline bool decodeEeTimerRegister(uint32_t address, size_t &timerIndex, uint32_t &offset)
    {
        for (size_t index = 0; index < kEeTimerBases.size(); ++index)
        {
            const uint32_t candidateOffset = address - kEeTimerBases[index];
            if (candidateOffset == kEeTimerCountOffset ||
                candidateOffset == kEeTimerModeOffset ||
                candidateOffset == kEeTimerCompareOffset ||
                (index < 2u && candidateOffset == kEeTimerHoldOffset))
            {
                timerIndex = index;
                offset = candidateOffset;
                return true;
            }
        }
        return false;
    }

    constexpr uint64_t ticksUntilMatch(uint32_t count, uint32_t target)
    {
        const uint32_t distance = (target - count) & 0xFFFFu;
        return distance == 0u ? 0x10000ull : static_cast<uint64_t>(distance);
    }

    struct DmaTagView
    {
        uint16_t qwc = 0;
        uint8_t id = 0;
        bool irq = false;
        uint32_t addr = 0;
        uint32_t upper = 0;
    };

    inline DmaTagView decodeDmaTag(uint64_t tag)
    {
        DmaTagView out{};
        out.qwc = static_cast<uint16_t>(tag & 0xFFFFu);
        out.id = static_cast<uint8_t>((tag >> 28u) & 0x7u);
        out.irq = ((tag >> 31u) & 0x1ull) != 0ull;
        out.addr = static_cast<uint32_t>((tag >> 32u) & 0x7FFFFFFFu);
        out.upper = static_cast<uint32_t>((tag >> 16u) & 0xFFFFu);
        return out;
    }

    inline uint32_t gifTagNloop(uint64_t tagLo)
    {
        return static_cast<uint32_t>(tagLo & 0x7FFFu);
    }

    inline uint8_t gifTagFlg(uint64_t tagLo)
    {
        return static_cast<uint8_t>((tagLo >> 58u) & 0x3u);
    }

    inline uint32_t gifTagNreg(uint64_t tagLo)
    {
        uint32_t nreg = static_cast<uint32_t>((tagLo >> 60u) & 0xFu);
        return nreg == 0u ? 16u : nreg;
    }

}

// Helpers for GS VRAM addressing (PSMCT32 path).
static inline uint32_t gs_vram_offset(uint32_t basePage, uint32_t x, uint32_t y, uint32_t fbw)
{
    // basePage is in 2048-byte units; fbw is in blocks of 64 pixels.
    uint32_t strideBytes = fbw * 64 * 4;
    return basePage * 2048 + y * strideBytes + x * 4;
}

PS2Memory::PS2Memory()
    : m_rdram(nullptr), m_scratchpad(nullptr), iop_ram(nullptr), m_seenGifCopy(false), m_gsVRAM(nullptr)
{
    ps2SetScratchpadHostPtr(nullptr);
}

PS2Memory::~PS2Memory()
{
    if (m_rdram)
    {
        delete[] m_rdram;
        m_rdram = nullptr;
    }

    if (m_scratchpad)
    {
        ps2SetScratchpadHostPtr(nullptr);
        delete[] m_scratchpad;
        m_scratchpad = nullptr;
    }

    if (m_gsVRAM)
    {
        delete[] m_gsVRAM;
        m_gsVRAM = nullptr;
    }

    if (m_vu1Code)
    {
        delete[] m_vu1Code;
        m_vu1Code = nullptr;
    }
    if (m_vu1Data)
    {
        delete[] m_vu1Data;
        m_vu1Data = nullptr;
    }
    if (m_vu0Code)
    {
        delete[] m_vu0Code;
        m_vu0Code = nullptr;
    }
    if (m_vu0Data)
    {
        delete[] m_vu0Data;
        m_vu0Data = nullptr;
    }

    if (iop_ram)
    {
        delete[] iop_ram;
        iop_ram = nullptr;
    }
}

static std::atomic<uint32_t> g_dmacCausesPending{0}; // ver consumeCompletedDmacCauses

bool PS2Memory::initialize(size_t ramSize)
{
    auto cleanup = [this]()
    {
        delete[] m_rdram;
        delete[] m_scratchpad;
        delete[] iop_ram;
        delete[] m_gsVRAM;
        delete[] m_vu0Code;
        delete[] m_vu0Data;
        delete[] m_vu1Code;
        delete[] m_vu1Data;
        m_rdram = nullptr;
        m_scratchpad = nullptr;
        ps2SetScratchpadHostPtr(nullptr);
        iop_ram = nullptr;
        m_gsVRAM = nullptr;
        m_vu0Code = nullptr;
        m_vu0Data = nullptr;
        m_vu1Code = nullptr;
        m_vu1Data = nullptr;
    };

    cleanup();
    m_seenGifCopy = false;
    m_dmaStartCount.store(0, std::memory_order_relaxed);
    m_gifCopyCount.store(0, std::memory_order_relaxed);
    m_gsWriteCount.store(0, std::memory_order_relaxed);
    m_vifWriteCount.store(0, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lock(m_completedDmacMutex);
        m_completedDmacCauses.clear();
        g_dmacCausesPending.store(0u, std::memory_order_relaxed);
    }
    m_codeRegions.clear();
    m_path3Masked = false;
    m_path3MaskedFifo.clear();
    m_vif1PendingPath2ImageQwc = 0u;
    m_vif1PendingPath2DirectHl = false;
    resetEeTimers();

    try
    {
        // Allocate main RAM
        m_rdram = new uint8_t[ramSize];
        std::memset(m_rdram, 0, ramSize);

        // Allocate scratchpad
        m_scratchpad = new uint8_t[PS2_SCRATCHPAD_SIZE];
        std::memset(m_scratchpad, 0, PS2_SCRATCHPAD_SIZE);
        ps2SetScratchpadHostPtr(m_scratchpad);

        // Initialize EE TLB entries (R5900 has 48 entries).
        m_tlbEntries.assign(48, TLBEntry{0, 0, 0, false});

        // Allocate IOP RAM
        iop_ram = new uint8_t[2 * 1024 * 1024]; // 2MB

        // Initialize IOP RAM with zeros
        std::memset(iop_ram, 0, 2 * 1024 * 1024);

        // Initialize I/O registers
        m_ioRegisters.clear();

        // Initialize GS registers
        memset(&gs_regs, 0, sizeof(gs_regs));
        // memset zero-fills std::atomic<uint64_t>::csr's bytes, which is not itself
        // a guaranteed-valid atomic store; make the zero-initialization explicit.
        gs_regs.csr.store(0);
        gs_regs.dispfb1 = (0ULL << 0) | (10ULL << 9) | (0ULL << 15) | (0ULL << 32) | (0ULL << 43);
        gs_regs.display1 = (0ULL << 0) | (0ULL << 12) | (0ULL << 23) | (0ULL << 27) | (639ULL << 32) | (447ULL << 44);
        gs_regs.dispfb2 = gs_regs.dispfb1;
        gs_regs.display2 = gs_regs.display1;

        // Allocate GS VRAM (4MB)
        m_gsVRAM = new uint8_t[PS2_GS_VRAM_SIZE];
        std::memset(m_gsVRAM, 0, PS2_GS_VRAM_SIZE);

        m_vu0Code = new uint8_t[PS2_VU0_CODE_SIZE];
        m_vu0Data = new uint8_t[PS2_VU0_DATA_SIZE];
        std::memset(m_vu0Code, 0, PS2_VU0_CODE_SIZE);
        std::memset(m_vu0Data, 0, PS2_VU0_DATA_SIZE);

        m_vu1Code = new uint8_t[PS2_VU1_CODE_SIZE];
        m_vu1Data = new uint8_t[PS2_VU1_DATA_SIZE];
        std::memset(m_vu1Code, 0, PS2_VU1_CODE_SIZE);
        std::memset(m_vu1Data, 0, PS2_VU1_DATA_SIZE);
        markVU0CodeModified();
        markVU1CodeModified();

        // Initialize VIF registers
        memset(&vif0_regs, 0, sizeof(vif0_regs));
        memset(&vif1_regs, 0, sizeof(vif1_regs));

        // Initialize DMA registers
        memset(dma_regs, 0, sizeof(dma_regs));

        return true;
    }
    catch (const std::exception &e)
    {
        std::cerr << "Error initializing PS2 memory: " << e.what() << std::endl;
        cleanup();
        return false;
    }
}

// O escalonador chama advanceEeTimers a cada ~32 ciclos do EE (milhoes de vezes por segundo; ~5% da GameThread
// na luta a 60 fps). Os ciclos ficam acumulados ate o proximo evento de timer possivel (no maximo kEeTimerMaxBatch)
// e o avanco de verdade roda uma vez so. Leitura/escrita de registrador de timer aplica o pendente antes.
// PS2_EE_TIMER_BATCH=0 volta ao avanco a cada chamada. So a GameThread mexe nos timers.
// Sem namespace anonimo: o EeScheduler::accountCycles faz o caso comum (so acumular) sem chamar advanceEeTimers.
bool g_ps2EeTimerBatch = [] { const char *e = std::getenv("PS2_EE_TIMER_BATCH"); return !(e && e[0] == '0'); }();
uint64_t g_ps2EeTimerPending = 0u; // ciclos ainda nao aplicados aos timers
uint64_t g_ps2EeTimerBudget = 0u;  // aplica quando o pendente chega aqui (0 = recalcula)
uint32_t g_ps2EeTimerIrq = 0u;     // interrupcoes de um flush fora do escalonador, entregues na proxima chamada
bool g_ps2EeTimerForce = false;
namespace
{
    constexpr uint64_t kEeTimerMaxBatch = 2048u;

    void flushEeTimers(PS2Memory &memory) noexcept
    {
        if (g_ps2EeTimerPending == 0u)
            return;
        g_ps2EeTimerForce = true;
        g_ps2EeTimerIrq |= memory.advanceEeTimers(0u);
        g_ps2EeTimerForce = false;
    }
}

void PS2Memory::resetEeTimers() noexcept
{
    m_eeTimers = {};
    g_ps2EeTimerPending = 0u;
    g_ps2EeTimerBudget = 0u;
    g_ps2EeTimerIrq = 0u;
}

uint32_t PS2Memory::advanceEeTimers(uint64_t eeCycles) noexcept
{
    uint32_t carried = 0u;
    if (g_ps2EeTimerBatch)
    {
        if (g_ps2EeTimerBudget == 0u) // pendente zerado: distancia ate o proximo evento a partir de agora
            g_ps2EeTimerBudget = std::min<uint64_t>(kEeTimerMaxBatch, cyclesUntilNextEeTimerInterrupt());
        g_ps2EeTimerPending += eeCycles;
        carried = g_ps2EeTimerIrq;
        g_ps2EeTimerIrq = 0u;
        if (!g_ps2EeTimerForce && g_ps2EeTimerPending < g_ps2EeTimerBudget)
            return carried;
        eeCycles = g_ps2EeTimerPending;
        g_ps2EeTimerPending = 0u;
        g_ps2EeTimerBudget = 0u;
    }
    if (eeCycles == 0u)
    {
        return carried;
    }

    constexpr uint32_t kGifStat = 0x10003020u;
    constexpr uint32_t kGifFqcMask = 0x1F000000u;
    auto gifStatIt = m_ioRegisters.find(kGifStat);
    if (gifStatIt != m_ioRegisters.end())
        gifStatIt->second &= ~kGifFqcMask;

    uint32_t interruptMask = 0u;
    for (size_t index = 0; index < m_eeTimers.size(); ++index)
    {
        EeTimer &timer = m_eeTimers[index];
        if ((timer.mode & kEeTimerModeCue) == 0u)
        {
            continue;
        }

        const uint64_t clockHz = kEeTimerClockHz[timer.mode & kEeTimerModeClksMask];
        const uint64_t wholeSeconds = eeCycles / kEeClockHz;
        const uint64_t remainingCycles = eeCycles % kEeClockHz;
        const uint64_t scaled = remainingCycles * clockHz + timer.clockRemainder;
        const uint64_t ticks = wholeSeconds * clockHz + scaled / kEeClockHz;
        timer.clockRemainder = scaled % kEeClockHz;
        if (ticks == 0u)
        {
            continue;
        }

        const uint32_t oldCount = timer.count & 0xFFFFu;
        const uint32_t compare = timer.compare & 0xFFFFu;
        const uint64_t compareDistance = ticksUntilMatch(oldCount, compare);
        const uint64_t overflowDistance = 0x10000ull - oldCount;
        const bool zeroReturn = (timer.mode & kEeTimerModeZret) != 0u;
        const bool compareReached = ticks >= compareDistance;
        bool overflowReached = false;

        if (zeroReturn)
        {
            overflowReached = ticks >= overflowDistance && overflowDistance <= compareDistance;
            if (compareReached)
            {
                const uint64_t remaining = ticks - compareDistance;
                timer.count = compare == 0u
                                  ? static_cast<uint32_t>(remaining & 0xFFFFu)
                                  : static_cast<uint32_t>(remaining % compare);
            }
            else
            {
                timer.count = static_cast<uint32_t>((oldCount + ticks) & 0xFFFFu);
            }
        }
        else
        {
            overflowReached = ticks >= overflowDistance;
            timer.count = static_cast<uint32_t>((oldCount + ticks) & 0xFFFFu);
        }

        if (compareReached && (timer.mode & kEeTimerModeCmpe) != 0u && (timer.mode & kEeTimerModeEquf) == 0u)
        {
            timer.mode |= kEeTimerModeEquf;
            interruptMask |= 1u << index;
        }
        if (overflowReached && (timer.mode & kEeTimerModeOvfe) != 0u && (timer.mode & kEeTimerModeOvff) == 0u)
        {
            timer.mode |= kEeTimerModeOvff;
            interruptMask |= 1u << index;
        }
    }
    return interruptMask | carried;
}

uint64_t PS2Memory::cyclesUntilNextEeTimerInterrupt() const noexcept
{
    uint64_t nearest = std::numeric_limits<uint64_t>::max();
    for (const EeTimer &timer : m_eeTimers)
    {
        if ((timer.mode & kEeTimerModeCue) == 0u)
        {
            continue;
        }

        const uint32_t count = timer.count & 0xFFFFu;
        const uint32_t compare = timer.compare & 0xFFFFu;
        const uint64_t compareDistance = ticksUntilMatch(count, compare);
        const uint64_t overflowDistance = 0x10000ull - count;
        uint64_t eventTicks = std::numeric_limits<uint64_t>::max();

        if ((timer.mode & kEeTimerModeCmpe) != 0u &&
            (timer.mode & kEeTimerModeEquf) == 0u)
        {
            eventTicks = compareDistance;
        }
        const bool overflowCanOccur = (timer.mode & kEeTimerModeZret) == 0u ||
                                      overflowDistance <= compareDistance;
        if (overflowCanOccur &&
            (timer.mode & kEeTimerModeOvfe) != 0u &&
            (timer.mode & kEeTimerModeOvff) == 0u)
        {
            eventTicks = std::min(eventTicks, overflowDistance);
        }
        if (eventTicks == std::numeric_limits<uint64_t>::max())
        {
            continue;
        }

        const uint64_t clockHz = kEeTimerClockHz[timer.mode & kEeTimerModeClksMask];
        const uint64_t numerator = eventTicks * kEeClockHz - timer.clockRemainder;
        const uint64_t cycles = (numerator + clockHz - 1u) / clockHz;
        nearest = std::min(nearest, std::max<uint64_t>(1u, cycles));
    }
    if (nearest != std::numeric_limits<uint64_t>::max()) // ciclos acumulados ainda nao aplicados (advanceEeTimers)
        nearest = nearest > g_ps2EeTimerPending ? nearest - g_ps2EeTimerPending : 1u;
    return nearest;
}

bool PS2Memory::isScratchpad(uint32_t address) const
{
    return ps2IsScratchpadAddress(address);
}

uint8_t *PS2Memory::mapVuMemory(uint32_t physAddr, uint32_t size, uint32_t &offset, uint32_t &limit)
{
    return const_cast<uint8_t *>(static_cast<const PS2Memory *>(this)->mapVuMemory(physAddr, size, offset, limit));
}

const uint8_t *PS2Memory::mapVuMemory(uint32_t physAddr, uint32_t size, uint32_t &offset, uint32_t &limit) const
{
    if (physAddr >= 0x11008000u && physAddr < 0x11010000u)
        ps2Vif1AsyncFence();
    auto mapRange = [&](uint32_t base, uint32_t rangeSize, const uint8_t *ptr) -> const uint8_t *
    {
        if (!ptr || physAddr < base)
        {
            return nullptr;
        }
        const uint32_t local = physAddr - base;
        if (local >= rangeSize || size > (rangeSize - local))
        {
            return nullptr;
        }
        offset = local;
        limit = rangeSize;
        return ptr;
    };

    if (const uint8_t *ptr = mapRange(PS2_VU0_CODE_BASE, PS2_VU0_CODE_SIZE, m_vu0Code))
    {
        return ptr;
    }
    if (const uint8_t *ptr = mapRange(PS2_VU0_DATA_BASE, PS2_VU0_DATA_SIZE, m_vu0Data))
    {
        return ptr;
    }
    if (const uint8_t *ptr = mapRange(PS2_VU1_CODE_BASE, PS2_VU1_CODE_SIZE, m_vu1Code))
    {
        return ptr;
    }
    return mapRange(PS2_VU1_DATA_BASE, PS2_VU1_DATA_SIZE, m_vu1Data);
}

uint32_t PS2Memory::translateAddress(uint32_t virtualAddress)
{
    if (isScratchpad(virtualAddress))
    {
        return ps2ScratchpadOffset(virtualAddress);
    }

    // EE uncached aliases of main RAM (per PS2 memory map):
    //   0x20000000-0x3FFFFFFF -> 32MB mirror of RDRAM
    // This includes the accelerated window rooted at 0x30100000.
    if (Ps2IsUncachedRamMirrorAddress(virtualAddress))
    {
        return virtualAddress & PS2_RAM_MASK;
    }

    // KSEG0/KSEG1 direct-mapped window.
    if (Ps2IsKseg01Address(virtualAddress))
    {
        return Ps2DirectMappedPhysicalAddress(virtualAddress);
    }

    // In this runtime, low segments are treated as physical-style addresses already.
    if (virtualAddress < 0x80000000)
    {
        return virtualAddress;
    }

    // KSEG2/KSEG3 are TLB mapped.
    if (Ps2IsKseg23Address(virtualAddress))
    {
        for (const auto &entry : m_tlbEntries)
        {
            if (entry.valid)
            {
                // PageMask uses bits [24:13]. Build an address-level mask (plus 4KB base page bits).
                const uint32_t mask = entry.mask & 0x01FFE000u;
                const uint32_t compareMask = ~(mask | 0xFFFu);
                if ((virtualAddress & compareMask) == (entry.vpn & compareMask))
                {
                    // TLB hit
                    const uint32_t pageOffsetMask = mask | 0xFFFu;
                    const uint32_t physBase = entry.pfn << 12;
                    return physBase | (virtualAddress & pageOffsetMask);
                }
            }
        }
        throw std::runtime_error("TLB miss for address: 0x" + std::to_string(virtualAddress));
    }

    return virtualAddress;
}

bool PS2Memory::tlbRead(uint32_t index, uint32_t &vpn, uint32_t &pfn, uint32_t &mask, bool &valid) const
{
    if (index >= m_tlbEntries.size())
    {
        return false;
    }

    const TLBEntry &entry = m_tlbEntries[index];
    vpn = entry.vpn;
    pfn = entry.pfn;
    mask = entry.mask;
    valid = entry.valid;
    return true;
}

bool PS2Memory::tlbWrite(uint32_t index, uint32_t vpn, uint32_t pfn, uint32_t mask, bool valid)
{
    if (index >= m_tlbEntries.size())
    {
        return false;
    }

    TLBEntry &entry = m_tlbEntries[index];
    entry.vpn = vpn & 0xFFFFF000u;
    entry.pfn = pfn & 0x000FFFFFu;
    entry.mask = mask & 0x01FFE000u;
    entry.valid = valid;
    return true;
}

int32_t PS2Memory::tlbProbe(uint32_t vpn) const
{
    const uint32_t normalizedVpn = vpn & 0xFFFFF000u;
    for (uint32_t i = 0; i < static_cast<uint32_t>(m_tlbEntries.size()); ++i)
    {
        const TLBEntry &entry = m_tlbEntries[i];
        if (!entry.valid)
        {
            continue;
        }

        const uint32_t mask = entry.mask & 0x01FFE000u;
        const uint32_t compareMask = ~(mask | 0xFFFu);
        if ((normalizedVpn & compareMask) == (entry.vpn & compareMask))
        {
            return static_cast<int32_t>(i);
        }
    }

    return -1;
}

uint8_t PS2Memory::read8(uint32_t address)
{
    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        return m_scratchpad[physAddr];
    }
    if (physAddr < PS2_RAM_SIZE)
    {
        return m_rdram[physAddr];
    }
    uint32_t vuOffset = 0;
    uint32_t vuLimit = 0;
    if (const uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint8_t), vuOffset, vuLimit))
    {
        (void)vuLimit;
        return vuMem[vuOffset];
    }
    else if (isIoRegister(physAddr))
    {
        uint32_t regAddr = physAddr & ~0x3;
        uint32_t value = readIORegister(regAddr);
        uint32_t shift = (physAddr & 3) * 8;
        return static_cast<uint8_t>((value >> shift) & 0xFF);
    }

    return 0;
}

uint16_t PS2Memory::read16(uint32_t address)
{
    if (address & 1)
    {
        throw std::runtime_error("Unaligned 16-bit read at address: 0x" + std::to_string(address));
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        return loadScalar<uint16_t>(m_scratchpad, physAddr, PS2_SCRATCHPAD_SIZE, "read16 scratchpad", address);
    }
    if (physAddr < PS2_RAM_SIZE)
    {
        return loadScalar<uint16_t>(m_rdram, physAddr, PS2_RAM_SIZE, "read16 rdram", address);
    }
    uint32_t vuOffset = 0;
    uint32_t vuLimit = 0;
    if (const uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint16_t), vuOffset, vuLimit))
    {
        return loadScalar<uint16_t>(vuMem, vuOffset, vuLimit, "read16 vu", address);
    }
    else if (isIoRegister(physAddr))
    {
        uint32_t regAddr = physAddr & ~0x3;
        uint32_t value = readIORegister(regAddr);
        uint32_t shift = (physAddr & 2) * 8;
        return static_cast<uint16_t>((value >> shift) & 0xFFFF);
    }

    return 0;
}

void ps2FenceStatPriv(uint32_t address, uint64_t ns, uint32_t pc, uint32_t ra); // abaixo (PS2_FENCE_STATS)
uint32_t g_ps2GsCsrNoFencePc[4] = {}; // pcs de ld do CSR que nao precisam do fence (override do jogo)
extern R5900Context *volatile g_ps2WatchCtx;                                      // ee_watchpoint.cpp
namespace
{
    // Leitura de registrador privilegiado da GS (CSR...): espera VIF1 + fila do GIF. Com PS2_FENCE_STATS=1 entra no
    // [fence leitura] com o pc/ra do jogo.
    void privReadFence(uint32_t address)
    {
        // leitura que o jogo so usa pelo FIELD (UN5 Disp_WaitVSync, un5_fps.cpp): nao espera nada
        if (g_ps2GsCsrNoFencePc[0] != 0u)
        {
            if (R5900Context *c = g_ps2WatchCtx)
                for (uint32_t pc : g_ps2GsCsrNoFencePc)
                    if (pc != 0u && c->pc == pc)
                        return;
        }
        static const bool s_stats = [] { const char *e = std::getenv("PS2_FENCE_STATS"); return e && e[0] == '1'; }();
        if (!s_stats)
        {
            ps2Vif1AsyncFence();
            return;
        }
        const auto t0 = std::chrono::steady_clock::now();
        ps2Vif1AsyncFence();
        const uint64_t ns = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
        R5900Context *c = g_ps2WatchCtx;
        ps2FenceStatPriv(address, ns, c ? c->pc : 0u, c ? static_cast<uint32_t>(_mm_cvtsi128_si32(c->r[31])) : 0u);
    }
}

uint32_t PS2Memory::read32(uint32_t address)
{
    if (address & 3)
    {
        throw std::runtime_error("Unaligned 32-bit read at address: 0x" + std::to_string(address));
    }

    if (isGsPrivReg(address))
    {
        privReadFence(address);
        uint32_t off = address & 7;
        const uint32_t regOff = (address - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        if (regOff == kGsCsrRegOffset)
        {
            uint64_t val = gs_regs.csr.load();
            return (uint32_t)(val >> (off * 8));
        }
        uint64_t *reg = gsRegPtr(gs_regs, address);
        if (!reg)
            return 0;
        uint64_t val = *reg;
        return (uint32_t)(val >> (off * 8));
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        return loadScalar<uint32_t>(m_scratchpad, physAddr, PS2_SCRATCHPAD_SIZE, "read32 scratchpad", address);
    }
    if (physAddr < PS2_RAM_SIZE)
    {
        return loadScalar<uint32_t>(m_rdram, physAddr, PS2_RAM_SIZE, "read32 rdram", address);
    }
    uint32_t vuOffset = 0;
    uint32_t vuLimit = 0;
    if (const uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint32_t), vuOffset, vuLimit))
    {
        return loadScalar<uint32_t>(vuMem, vuOffset, vuLimit, "read32 vu", address);
    }
    else if (isIoRegister(physAddr))
    {
        return readIORegister(physAddr);
    }

    return 0;
}

uint64_t PS2Memory::read64(uint32_t address)
{
    if (address & 7)
    {
        throw std::runtime_error("Unaligned 64-bit read at address: 0x" + std::to_string(address));
    }

    if (isGsPrivReg(address))
    {
        privReadFence(address);
        const uint32_t regOff = (address - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        if (regOff == kGsCsrRegOffset)
        {
            return gs_regs.csr.load();
        }
        uint64_t *reg = gsRegPtr(gs_regs, address);
        return reg ? *reg : 0;
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        return loadScalar<uint64_t>(m_scratchpad, physAddr, PS2_SCRATCHPAD_SIZE, "read64 scratchpad", address);
    }
    if (physAddr < PS2_RAM_SIZE)
    {
        return loadScalar<uint64_t>(m_rdram, physAddr, PS2_RAM_SIZE, "read64 rdram", address);
    }
    uint32_t vuOffset = 0;
    uint32_t vuLimit = 0;
    if (const uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint64_t), vuOffset, vuLimit))
    {
        return loadScalar<uint64_t>(vuMem, vuOffset, vuLimit, "read64 vu", address);
    }

    // 64-bit IO read: compose from the two adjacent 32-bit IO register slots
    // to avoid any side-effects from read32 handlers.
    if (isIoRegister(address))
    {
        uint32_t lo = m_ioRegisters.count(address) ? m_ioRegisters[address] : 0u;
        uint32_t hi = m_ioRegisters.count(address + 4) ? m_ioRegisters[address + 4] : 0u;
        return static_cast<uint64_t>(lo) | (static_cast<uint64_t>(hi) << 32);
    }
    return (uint64_t)read32(address) | ((uint64_t)read32(address + 4) << 32);
}

__m128i PS2Memory::read128(uint32_t address)
{
    if (address & 15)
    {
        throw std::runtime_error("Unaligned 128-bit read at address: 0x" + std::to_string(address));
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        inRange(physAddr, sizeof(__m128i), PS2_SCRATCHPAD_SIZE, "read128 scratchpad", address);
        return _mm_loadu_si128(reinterpret_cast<__m128i *>(&m_scratchpad[physAddr]));
    }
    if (physAddr < PS2_RAM_SIZE)
    {
        inRange(physAddr, sizeof(__m128i), PS2_RAM_SIZE, "read128 rdram", address);
        return _mm_loadu_si128(reinterpret_cast<__m128i *>(&m_rdram[physAddr]));
    }
    uint32_t vuOffset = 0;
    uint32_t vuLimit = 0;
    if (const uint8_t *vuMem = mapVuMemory(physAddr, sizeof(__m128i), vuOffset, vuLimit))
    {
        inRange(vuOffset, sizeof(__m128i), vuLimit, "read128 vu", address);
        return _mm_loadu_si128(reinterpret_cast<const __m128i *>(vuMem + vuOffset));
    }

    // 128-bit reads are primarily for quad-word loads in the EE, which are only valid for RAM areas
    // Return zeroes for unsupported areas
    return _mm_setzero_si128();
}

void PS2Memory::write8(uint32_t address, uint8_t value)
{
    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        m_scratchpad[physAddr] = value;
    }
    else if (physAddr < PS2_RAM_SIZE)
    {
        m_rdram[physAddr] = value;
    }
    else
    {
        uint32_t vuOffset = 0;
        uint32_t vuLimit = 0;
        if (uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint8_t), vuOffset, vuLimit))
        {
            (void)vuLimit;
            vuMem[vuOffset] = value;
            if (vuMem == m_vu0Code)
                markVU0CodeModified();
            else if (vuMem == m_vu1Code)
                markVU1CodeModified();
            return;
        }
    }
    if (isIoRegister(physAddr))
    {
        // IO registers - handle byte writes by modifying the appropriate byte in the word
        uint32_t regAddr = physAddr & ~0x3;
        uint32_t shift = (physAddr & 3) * 8;
        uint32_t mask = ~(0xFF << shift);
        uint32_t newValue = (m_ioRegisters[regAddr] & mask) | ((uint32_t)value << shift);
        writeIORegister(regAddr, newValue);
    }
}

void PS2Memory::write16(uint32_t address, uint16_t value)
{
    if (address & 1)
    {
        throw std::runtime_error("Unaligned 16-bit write at address: 0x" + std::to_string(address));
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        storeScalar<uint16_t>(m_scratchpad, physAddr, PS2_SCRATCHPAD_SIZE, value, "write16 scratchpad", address);
    }
    else if (physAddr < PS2_RAM_SIZE)
    {
        storeScalar<uint16_t>(m_rdram, physAddr, PS2_RAM_SIZE, value, "write16 rdram", address);
    }
    else
    {
        uint32_t vuOffset = 0;
        uint32_t vuLimit = 0;
        if (uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint16_t), vuOffset, vuLimit))
        {
            storeScalar<uint16_t>(vuMem, vuOffset, vuLimit, value, "write16 vu", address);
            if (vuMem == m_vu0Code)
                markVU0CodeModified();
            else if (vuMem == m_vu1Code)
                markVU1CodeModified();
            return;
        }
    }
    if (isIoRegister(physAddr))
    {
        uint32_t regAddr = physAddr & ~0x3;
        uint32_t shift = (physAddr & 2) * 8;
        uint32_t mask = ~(0xFFFF << shift);
        uint32_t newValue = (m_ioRegisters[regAddr] & mask) | ((uint32_t)value << shift);
        writeIORegister(regAddr, newValue);
    }
}

void PS2Memory::write32(uint32_t address, uint32_t value)
{
    if (address & 3)
    {
        throw std::runtime_error("Unaligned 32-bit write at address: 0x" + std::to_string(address));
    }

    if (isGsPrivReg(address))
    {
        uint32_t off = address & 7;
        const uint32_t regOff = (address - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        if (regOff >= 0x1000u || gsDispFenceOn()) // tela: ver write64
            ps2Vif1AsyncFence();
        if (regOff == kGsCsrRegOffset)
        {
            // CSR: bits 0..1 of the low dword are write-one-to-clear status bits.
            // Done as a single atomic RMW -- see writeCsrHalf's comment.
            writeCsrHalf(gs_regs.csr, off, value);
        }
        else if (uint64_t *reg = gsRegPtr(gs_regs, address))
        {
            uint64_t mask = 0xFFFFFFFFULL << (off * 8);
            uint64_t newVal = (*reg & ~mask) | ((uint64_t)value << (off * 8));
            *reg = newVal;
        }
        return;
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        storeScalar<uint32_t>(m_scratchpad, physAddr, PS2_SCRATCHPAD_SIZE, value, "write32 scratchpad", address);
    }
    else if (physAddr < PS2_RAM_SIZE)
    {
        // Check if this might be code modification
        markModified(address, 4);

        storeScalar<uint32_t>(m_rdram, physAddr, PS2_RAM_SIZE, value, "write32 rdram", address);
    }
    else
    {
        uint32_t vuOffset = 0;
        uint32_t vuLimit = 0;
        if (uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint32_t), vuOffset, vuLimit))
        {
            storeScalar<uint32_t>(vuMem, vuOffset, vuLimit, value, "write32 vu", address);
            if (vuMem == m_vu0Code)
                markVU0CodeModified();
            else if (vuMem == m_vu1Code)
                markVU1CodeModified();
            return;
        }
    }
    if (isIoRegister(physAddr))
    {
        writeIORegister(physAddr, value);
    }
}

void PS2Memory::write64(uint32_t address, uint64_t value)
{
    if (address & 7)
    {
        throw std::runtime_error("Unaligned 64-bit write at address: 0x" + std::to_string(address));
    }

    if (isGsPrivReg(address))
    {
        const uint32_t regOff = (address - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        // Registradores de tela (PMODE..BGCOLOR, < 0x1000) so sao lidos no present, que copia os valores na thread do
        // EE: nao precisam esperar a fila do GIF (com a GS a 3x a fila enche e o EE ficava ~7% parado aqui).
        // CSR/IMR/SIGLBLID a thread do GIF tambem mexe: esses continuam com o fence. PS2_GS_DISP_FENCE=1 volta.
        if (regOff >= 0x1000u || gsDispFenceOn())
            ps2Vif1AsyncFence();
        if (regOff == kGsCsrRegOffset)
        {
            // CSR: bits 0..1 are write-one-to-clear status bits. Done as a single
            // atomic RMW -- see writeCsrFull's comment.
            writeCsrFull(gs_regs.csr, value);
        }
        else if (uint64_t *reg = gsRegPtr(gs_regs, address))
        {
            *reg = value;
        }
        return;
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        storeScalar<uint64_t>(m_scratchpad, physAddr, PS2_SCRATCHPAD_SIZE, value, "write64 scratchpad", address);
    }
    else if (physAddr < PS2_RAM_SIZE)
    {
        markModified(address, 8);
        storeScalar<uint64_t>(m_rdram, physAddr, PS2_RAM_SIZE, value, "write64 rdram", address);
    }
    else
    {
        uint32_t vuOffset = 0;
        uint32_t vuLimit = 0;
        if (uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint64_t), vuOffset, vuLimit))
        {
            storeScalar<uint64_t>(vuMem, vuOffset, vuLimit, value, "write64 vu", address);
            if (vuMem == m_vu0Code)
                markVU0CodeModified();
            else if (vuMem == m_vu1Code)
                markVU1CodeModified();
            return;
        }
    }
    if (isIoRegister(physAddr))
    {
        write32(address, (uint32_t)value);
        write32(address + 4, (uint32_t)(value >> 32));
    }
}

void PS2Memory::write128(uint32_t address, __m128i value)
{
    if (address & 15)
    {
        throw std::runtime_error("Unaligned 128-bit write at address: 0x" + std::to_string(address));
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (!scratch && physAddr == 0x10004000u) // VIF0_FIFO
    {
        alignas(16) uint8_t fifoData[16];
        _mm_storeu_si128(reinterpret_cast<__m128i *>(fifoData), value);
        processVIF0Data(fifoData, sizeof(fifoData));
        return;
    }
    if (!scratch && physAddr == 0x10005000u) // VIF1_FIFO
    {
        ps2Vif1AsyncFence();
        alignas(16) uint8_t fifoData[16];
        _mm_storeu_si128(reinterpret_cast<__m128i *>(fifoData), value);
        processVIF1Data(fifoData, sizeof(fifoData));
        return;
    }

    if (scratch)
    {
        inRange(physAddr, sizeof(__m128i), PS2_SCRATCHPAD_SIZE, "write128 scratchpad", address);
        _mm_storeu_si128(reinterpret_cast<__m128i *>(&m_scratchpad[physAddr]), value);
    }
    else if (physAddr < PS2_RAM_SIZE)
    {
        markModified(address, 16);
        inRange(physAddr, sizeof(__m128i), PS2_RAM_SIZE, "write128 rdram", address);
        _mm_storeu_si128(reinterpret_cast<__m128i *>(&m_rdram[physAddr]), value);
    }
    else
    {
        uint32_t vuOffset = 0;
        uint32_t vuLimit = 0;
        if (uint8_t *vuMem = mapVuMemory(physAddr, sizeof(__m128i), vuOffset, vuLimit))
        {
            inRange(vuOffset, sizeof(__m128i), vuLimit, "write128 vu", address);
            _mm_storeu_si128(reinterpret_cast<__m128i *>(vuMem + vuOffset), value);
            if (vuMem == m_vu0Code)
                markVU0CodeModified();
            else if (vuMem == m_vu1Code)
                markVU1CodeModified();
            return;
        }
    }
    if (isIoRegister(physAddr))
    {
        // Non-RAM 128-bit stores are modeled as two 64-bit stores.
        uint64_t lo = _mm_extract_epi64(value, 0);
        uint64_t hi = _mm_extract_epi64(value, 1);

        write64(address, lo);
        write64(address + 8, hi);
    }
}

bool PS2Memory::writeIORegister(uint32_t address, uint32_t value)
{
    if (vif1async::g_inFlight.load(std::memory_order_relaxed) != 0u || vif1async::g_completed.load(std::memory_order_relaxed) != 0u)
    {
        if ((address >= 0x10003000u && address < 0x10003800u) || (address >= 0x10003C00u && address < 0x10004000u) ||
            (address >= 0x10005000u && address < 0x10007000u))
            ps2Vif1AsyncFence();
        if (address >= 0x10008000u && address < 0x1000F000u)
            ps2Vif1AsyncApply(*this);
    }
    size_t timerIndex = 0u;
    uint32_t timerOffset = 0u;
    if (decodeEeTimerRegister(address, timerIndex, timerOffset))
    {
        flushEeTimers(*this);
        EeTimer &timer = m_eeTimers[timerIndex];
        switch (timerOffset)
        {
        case kEeTimerCountOffset:
            timer.count = value & 0xFFFFu;
            timer.clockRemainder = 0u;
            break;
        case kEeTimerModeOffset:
        {
            const uint32_t previousMode = timer.mode;
            const uint32_t status = (previousMode & kEeTimerModeStatusMask) & ~(value & kEeTimerModeStatusMask);
            timer.mode = (value & kEeTimerModeConfigMask) | status;
            if (((previousMode ^ timer.mode) & (kEeTimerModeClksMask | kEeTimerModeCue)) != 0u)
            {
                timer.clockRemainder = 0u;
            }
            break;
        }
        case kEeTimerCompareOffset:
            timer.compare = value & 0xFFFFu;
            break;
        case kEeTimerHoldOffset:
            timer.hold = value & 0xFFFFu;
            break;
        default:
            return false;
        }
        return true;
    }

    if (isGsPrivReg(address))
    {
        // NB: unreachable from write8/16/32/64 today since those all funnel IO
        // register writes through addresses in PS2_IO_BASE's range, which is
        // disjoint from PS2_GS_PRIV_REG_BASE; kept correct for direct callers.
        m_ioRegisters[address] = value;
        const uint32_t off = address & 7u;
        const uint32_t regOff = (address - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        if (regOff == kGsCsrRegOffset)
        {
            writeCsrHalf(gs_regs.csr, off, value);
        }
        else if (uint64_t *reg = gsRegPtr(gs_regs, address))
        {
            const uint64_t mask = 0xFFFFFFFFull << (off * 8u);
            *reg = (*reg & ~mask) | (static_cast<uint64_t>(value) << (off * 8u));
        }
        m_gsWriteCount.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    if (address >= 0x10002000 && address <= 0x10002030)
    {
        if (address == 0x10002010)
        {
            m_ioRegisters[address] = value & ~(1u << 31);
            if (value & (1u << 30))
            {
                m_ioRegisters[0x10002000] = 0;
                m_ioRegisters[0x10002020] = 0;
                m_ioRegisters[0x10002030] = 0;
            }
        }
        else
        {
            m_ioRegisters[address] = value;
        }
        return true;
    }

    if (address == 0x1000E010u)
    {
        const uint32_t current = m_ioRegisters.count(address) ? m_ioRegisters[address] : 0u;
        uint32_t status = current & 0x3FFu;
        uint32_t mask = (current >> 16) & 0x3FFu;

        // D_STAT low bits are W1C status, high bits [16..25] toggle masks on write-one.
        status &= ~(value & 0x3FFu);
        mask ^= ((value >> 16) & 0x3FFu);

        uint32_t next = (current & ~((0x3FFu) | (0x3FFu << 16) | (1u << 31)));
        next |= status | (mask << 16);
        if ((status & mask) != 0u)
            next |= (1u << 31);
        m_ioRegisters[address] = next;
        return true;
    }

    m_ioRegisters[address] = value;

    if (address >= 0x10003C00u && address < 0x10003E00u)
    {
        m_vifWriteCount.fetch_add(1, std::memory_order_relaxed);

        switch (address)
        {
        case 0x10003C10u:     // VIF1_FBRST
            if (value & 0x1u) // RST
            {
                const bool wasPath3Masked = m_path3Masked;
                std::memset(&vif1_regs, 0, sizeof(vif1_regs));
                m_vif1PendingPath2ImageQwc = 0u;
                m_vif1PendingPath2DirectHl = false;
                m_path3Masked = false;
                if (wasPath3Masked)
                    flushMaskedPath3Packets();
            }
            if (value & 0x8u) // STC
            {
                vif1_regs.stat &= ~((1u << 8) | (1u << 9) | (1u << 10) | (1u << 11) | (1u << 12) | (1u << 13));
            }
            break;
        case 0x10003C30u:
            vif1_regs.mark = value & 0xFFFFu;
            vif1_regs.stat &= ~(1u << 6); // clear MRK flag on CPU write
            break;
        case 0x10003C40u:
            vif1_regs.cycle = value & 0xFFFFu;
            break;
        case 0x10003C50u:
            vif1_regs.mode = value & 0x3u;
            break;
        case 0x10003C60u:
            vif1_regs.num = value & 0xFFu;
            break;
        case 0x10003C70u:
            vif1_regs.mask = value;
            break;
        case 0x10003C80u:
            vif1_regs.code = value;
            break;
        case 0x10003C90u:
            vif1_regs.itops = value & 0x3FFu;
            break;
        case 0x10003CA0u:
            vif1_regs.base = value & 0x3FFu;
            break;
        case 0x10003CB0u:
            vif1_regs.ofst = value & 0x3FFu;
            break;
        case 0x10003CC0u:
            vif1_regs.tops = value & 0x3FFu;
            break;
        case 0x10003CD0u:
            vif1_regs.itop = value & 0x3FFu;
            break;
        case 0x10003CE0u:
            vif1_regs.top = value & 0x3FFu;
            break;
        default:
            break;
        }

        return true;
    }

    if (address >= 0x10003800u && address < 0x10003A00u)
    {
        m_vifWriteCount.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    if (address >= 0x10008000 && address < 0x1000F000)
    {
        if ((address & 0xFF) == 0x00 && (value & 0x100))
        {
            const auto dctrlIt = m_ioRegisters.find(0x1000E000u);
            const bool dmacEnabled = (dctrlIt == m_ioRegisters.end()) || ((dctrlIt->second & 0x1u) != 0u);
            if (!dmacEnabled)
            {
                return true;
            }

            const uint32_t channelBase = address & 0xFFFFFF00;
            const uint32_t madr = m_ioRegisters[channelBase + 0x10];
            const uint32_t qwc = m_ioRegisters[channelBase + 0x20];
            m_dmaStartCount.fetch_add(1, std::memory_order_relaxed);

            // [UN5 diag] Quem dispara DMA: conta por canal e mostra os primeiros de cada um.
            {
                static unsigned long long s_un5Kicks[8] = {};
                static unsigned long long s_un5KickTotal = 0;
                uint32_t chIdx = 7u; // 0 VIF0,1 VIF1,2 GIF,3 IPU_FROM,4 IPU_TO,5 SIF0-2,6 SPR
                switch (channelBase) { case 0x10008000u: chIdx = 0u; break; case 0x10009000u: chIdx = 1u; break; case 0x1000A000u: chIdx = 2u; break; case 0x1000B000u: chIdx = 3u; break; case 0x1000B400u: chIdx = 4u; break; case 0x1000C000u: case 0x1000C400u: case 0x1000C800u: chIdx = 5u; break; case 0x1000D000u: case 0x1000D400u: chIdx = 6u; break; default: break; }
                const unsigned long long n = ++s_un5Kicks[chIdx];
                ++s_un5KickTotal;
                if ((chIdx != 5u && n <= 12) || (n % 2000) == 0)
                {
                    std::fprintf(stderr, "[UN5 dma] ch=0x%08x #%llu chcr=0x%08x mode=%u madr=0x%08x qwc=0x%x tadr=0x%08x\n",
                                 channelBase, n, value, (value >> 2) & 3u, madr, qwc,
                                 m_ioRegisters[channelBase + 0x30]);
                }
                if ((s_un5KickTotal % 3000) == 0)
                {
                    std::fprintf(stderr, "[UN5 dma] totais VIF0=%llu VIF1=%llu GIF=%llu IPU_FROM=%llu IPU_TO=%llu SIF=%llu SPR=%llu outro=%llu\n",
                                 s_un5Kicks[0], s_un5Kicks[1], s_un5Kicks[2], s_un5Kicks[3], s_un5Kicks[4], s_un5Kicks[5], s_un5Kicks[6], s_un5Kicks[7]);
                }
            }

            if (tryProcessScratchpadDma(channelBase, value))
            {
                return true;
            }

            if ((channelBase == 0x1000A000u || channelBase == 0x10009000u || channelBase == 0x10008000u) && (m_gsVRAM || channelBase == 0x10008000u))
            {
                auto enqueueTransfer = [&](uint32_t srcAddr, uint32_t qwCount)
                {
                    if (qwCount == 0)
                        return;
                    const bool scratch = isScratchpad(srcAddr);
                    PendingTransfer pt;
                    pt.fromScratchpad = scratch;
                    pt.srcAddr = srcAddr;
                    pt.qwc = qwCount;
                    if (channelBase == 0x1000A000u)
                        m_pendingGifTransfers.push_back(pt);
                    else if (channelBase == 0x10009000u)
                        m_pendingVif1Transfers.push_back(pt);
                    else if (channelBase == 0x10008000u)
                        m_pendingVif0Transfers.push_back(pt);
                };

                uint32_t chcr = value;
                uint32_t mode = (chcr >> 2) & 0x3;

                if (mode == 0 && qwc > 0)
                {
                    enqueueTransfer(madr, qwc);
                }
                else if (mode == 1)
                {
                    uint32_t tagAddr = m_ioRegisters[channelBase + 0x30];
                    uint32_t asr0 = m_ioRegisters[channelBase + 0x40];
                    uint32_t asr1 = m_ioRegisters[channelBase + 0x50];
                    uint32_t asp = (chcr >> 4) & 0x3u;
                    const bool tieEnabled = (chcr & (1u << 7)) != 0u;
                    // So uma protecao contra cadeia em laco: o hardware nao tem limite. Com 4096 o menu do
                    // UN5 (mais de 4096 tags por quadro no VIF1) perdia o fim da lista (titulo e botoes).
                    const int kMaxChainTags = 65536;
                    const uint32_t traceStartTadr = tagAddr;
                    bool traceChainEnded = false;
                    std::vector<uint8_t> chainBuf = takeChainBuffer();
                    // [VIF1 async] so anota os trechos; a thread de copia monta o buffer (a copia era ~7% do EE
                    // na luta a 120 fps). Trechos no scratchpad: copia aqui mesmo (o EE reusa o scratchpad logo).
                    const bool lazy = channelBase == 0x10009000u && lazyCopyOn() && ps2Vif1AsyncEnabled() &&
                                      !vif1async::t_onWorker && !GsTrace::on() && !t_lazyPending;
                    bool lazyScratch = false;
                    size_t lazyBytes = 0u;
                    if (lazy)
                        t_walkSegs.clear();
                    auto addBytes = [&](const uint8_t *p, uint32_t n, bool scratch)
                    {
                        if (lazy)
                        {
                            t_walkSegs.push_back({p, n});
                            lazyBytes += n;
                            lazyScratch |= scratch;
                        }
                        else
                            chainBuf.insert(chainBuf.end(), p, p + n);
                    };

                    auto appendData = [&](uint32_t srcAddr, uint32_t qwCount)
                    {
                        const uint64_t bytes64 = static_cast<uint64_t>(qwCount) * 16ull;
                        uint32_t bytes = (bytes64 > 0xFFFFFFFFull) ? 0xFFFFFFFFu : static_cast<uint32_t>(bytes64);
                        const bool scratch = isScratchpad(srcAddr);
                        uint32_t src = 0;
                        src = translateAddress(srcAddr);
                        const uint8_t *base2;
                        uint32_t maxSz2;
                        if (scratch)
                        {
                            base2 = m_scratchpad;
                            maxSz2 = PS2_SCRATCHPAD_SIZE;
                        }
                        else
                        {
                            base2 = m_rdram;
                            maxSz2 = PS2_RAM_SIZE;
                        }

                        while (bytes > 0)
                        {
                            if (src >= maxSz2)
                                src = 0;
                            uint32_t chunk = bytes;
                            if (src + chunk > maxSz2)
                                chunk = maxSz2 - src;
                            if (chunk == 0)
                                break;
                            addBytes(base2 + src, chunk, scratch);
                            bytes -= chunk;
                            src += chunk;
                        }
                    };

                    auto appendVifTagData = [&](uint32_t localTagAddr)
                    {
                        uint32_t tagPhys = 0u;
                        const bool tagScratch = isScratchpad(localTagAddr);
                        tagPhys = translateAddress(localTagAddr);

                        const uint8_t *localBase = tagScratch ? m_scratchpad : m_rdram;
                        const uint32_t localMax = tagScratch ? PS2_SCRATCHPAD_SIZE : PS2_RAM_SIZE;
                        if (tagPhys + 16u > localMax)
                            return;

                        // CHCR.TTE sends the DMAtag's upper 64 bits to the channel before
                        // the tag payload. VIF chains use those bytes for two VIFcodes.
                        addBytes(localBase + tagPhys + 8u, 8u, tagScratch);
                    };

                    const bool isVifChannel =
                        channelBase == 0x10009000u || channelBase == 0x10008000u;
                    const bool transferTagData = isVifChannel && (chcr & 0x40u) != 0u;

                    int tagsProcessed = 0;
                    uint32_t lastTagUpper = (chcr >> 16) & 0xFFFFu;
                    // MADR no fim da cadeia = fim dos dados da ultima tag (como no hardware).
                    // O handler DMAC do UN5 (0x108d10) usa MADR-0x10 para achar o pacote da tag END.
                    uint32_t lastMadr = m_ioRegisters[channelBase + 0x10];

                    while (tagsProcessed < kMaxChainTags)
                    {
                        const uint32_t currentTagAddr = tagAddr;
                        const bool tagInSPR = isScratchpad(tagAddr);
                        uint32_t physTag = 0;
                        try
                        {
                            physTag = translateAddress(tagAddr);
                        }
                        catch (...)
                        {
                            break;
                        }
                        const uint8_t *tagBase;
                        uint32_t tagMax;
                        if (tagInSPR)
                        {
                            tagBase = m_scratchpad;
                            tagMax = PS2_SCRATCHPAD_SIZE;
                        }
                        else
                        {
                            tagBase = m_rdram;
                            tagMax = PS2_RAM_SIZE;
                        }
                        if (physTag + 16 > tagMax)
                            break;

                        const uint8_t *tp = tagBase + physTag;
                        uint64_t tag = loadScalar<uint64_t>(tp, 0, 16, "dma chain tag", tagAddr);
                        uint16_t tagQwc = static_cast<uint16_t>(tag & 0xFFFF);
                        uint32_t id = static_cast<uint32_t>((tag >> 28) & 0x7);
                        const bool irq = ((tag >> 31) & 0x1ull) != 0ull;
                        uint32_t addr = static_cast<uint32_t>((tag >> 32) & 0x7FFFFFFF);
                        lastTagUpper = static_cast<uint32_t>((tag >> 16) & 0xFFFFu);
                        ++tagsProcessed;

                        uint32_t dataAddr = 0;
                        bool hasPayload = (tagQwc > 0);
                        bool endChain = false;

                        switch (id)
                        {
                        case 0:
                            dataAddr = addr;
                            tagAddr = tagAddr + 16;
                            endChain = true;
                            break;
                        case 1:
                            dataAddr = tagAddr + 16;
                            tagAddr = dataAddr + static_cast<uint32_t>(tagQwc) * 16u;
                            break;
                        case 2:
                            dataAddr = tagAddr + 16;
                            tagAddr = addr;
                            break;
                        case 3:
                        case 4:
                            dataAddr = addr;
                            tagAddr = tagAddr + 16;
                            break;
                        case 5:
                            dataAddr = tagAddr + 16;
                            {
                                const uint32_t retAddr = dataAddr + static_cast<uint32_t>(tagQwc) * 16u;
                                if (asp == 0u)
                                {
                                    asr0 = retAddr;
                                    asp = 1u;
                                }
                                else if (asp == 1u)
                                {
                                    asr1 = retAddr;
                                    asp = 2u;
                                }
                            }
                            tagAddr = addr;
                            break;
                        case 6:
                            dataAddr = tagAddr + 16;
                            if (asp == 2u)
                            {
                                tagAddr = asr1;
                                asp = 1u;
                            }
                            else if (asp == 1u)
                            {
                                tagAddr = asr0;
                                asp = 0u;
                            }
                            else
                            {
                                endChain = true;
                            }
                            break;
                        case 7:
                            dataAddr = tagAddr + 16;
                            endChain = true;
                            break;
                        default:
                            hasPayload = false;
                            endChain = true;
                            break;
                        }

                        if (transferTagData)
                            appendVifTagData(currentTagAddr);

                        if (hasPayload)
                            appendData(dataAddr, tagQwc);
                        if (id <= 7u)
                            lastMadr = dataAddr + static_cast<uint32_t>(tagQwc) * 16u;
                        if (irq && tieEnabled)
                            endChain = true;
                        if (endChain)
                        {
                            traceChainEnded = true;
                            break;
                        }
                    }
                    bool lazyQueued = false;
                    if (lazy && !t_walkSegs.empty())
                    {
                        if (lazyScratch)
                        {
                            for (const vif1async::Seg &g : t_walkSegs)
                                chainBuf.insert(chainBuf.end(), g.p, g.p + g.n);
                            t_walkSegs.clear();
                        }
                        else
                            lazyQueued = true;
                    }
                    (void)lazyBytes;
                    if (GsTrace::on())
                        GsTrace::dmaChain(channelBase, traceStartTadr, tagAddr, static_cast<uint32_t>(tagsProcessed),
                                          static_cast<uint32_t>(chainBuf.size()), traceChainEnded);

                    m_ioRegisters[channelBase + 0x10] = lastMadr;
                    m_ioRegisters[channelBase + 0x20] = 0u;
                    m_ioRegisters[channelBase + 0x30] = tagAddr;
                    m_ioRegisters[channelBase + 0x40] = asr0;
                    m_ioRegisters[channelBase + 0x50] = asr1;
                    chcr = (chcr & ~(0x3u << 4)) | ((asp & 0x3u) << 4);
                    chcr = (chcr & 0x0000FFFFu) | (lastTagUpper << 16);
                    m_ioRegisters[channelBase + 0x00] = chcr;

                    if (lazyQueued)
                    {
                        PendingTransfer pt;
                        pt.fromScratchpad = false;
                        pt.srcAddr = kLazyChainMagic; // dados nos trechos de t_walkSegs
                        pt.qwc = 0;
                        pt.chainData = std::move(chainBuf);
                        t_lazyPending = true;
                        m_pendingVif1Transfers.push_back(std::move(pt));
                    }
                    else if (!chainBuf.empty())
                    {
                        PendingTransfer pt;
                        pt.fromScratchpad = false;
                        pt.srcAddr = 0;
                        pt.qwc = 0;
                        pt.chainData = std::move(chainBuf);
                        if (channelBase == 0x1000A000)
                        {
                            m_pendingGifTransfers.push_back(std::move(pt));
                        }
                        else if (channelBase == 0x10009000u)
                        {
                            m_pendingVif1Transfers.push_back(std::move(pt));
                        }
                        else if (channelBase == 0x10008000u)
                        {
                            m_pendingVif0Transfers.push_back(std::move(pt));
                        }
                    }
                    // else if (channelBase == 0x10009000u)
                    // {

                    // }
                }
                else if (qwc > 0)
                {
                    enqueueTransfer(madr, qwc);
                }

                const bool autoProcessTransfers =
                    (channelBase == 0x1000A000u) ? (m_gifPacketCallback || m_gifArbiter != nullptr) : true;
                if (autoProcessTransfers)
                {
                    processPendingTransfers();
                }
            }
        }
        return true;
    }

    if (address >= 0x10000000 && address < 0x10010000)
    {
        if (address >= 0x10000200 && address < 0x10000300)
        {
            return true;
        }
        if (address >= 0x10000000 && address < 0x10000100)
        {
            return true;
        }
    }

    return false;
}

bool PS2Memory::tryProcessScratchpadDma(uint32_t channelBase, uint32_t chcr)
{
    static constexpr uint32_t kSprFromChannel = 0x1000D000u;
    static constexpr uint32_t kSprToChannel = 0x1000D400u;
    if (channelBase != kSprFromChannel && channelBase != kSprToChannel)
        return false;

    const uint32_t mode = (chcr >> 2u) & 0x3u;
    if (mode != 0u)
        return false;

    const uint32_t qwc = m_ioRegisters[channelBase + 0x20u] & 0xFFFFu;
    const uint32_t byteCount = qwc * 16u;
    const uint32_t originalMadr = m_ioRegisters[channelBase + 0x10u] & 0x7FFFFFF0u;
    const uint32_t originalSadr = m_ioRegisters[channelBase + 0x80u] & 0x3FF0u;

    uint32_t mainOffset = 0u;
    try
    {
        mainOffset = translateAddress(originalMadr);
    }
    catch (const std::exception &)
    {
        return false;
    }

    if (mainOffset > PS2_RAM_SIZE || byteCount > PS2_RAM_SIZE - mainOffset)
        return false;

    const bool fromScratchpad = channelBase == kSprFromChannel;
    uint32_t scratchOffset = originalSadr;
    uint32_t bytesLeft = byteCount;
    uint32_t copied = 0u;
    while (bytesLeft != 0u)
    {
        const uint32_t scratchChunk = PS2_SCRATCHPAD_SIZE - scratchOffset;
        const uint32_t chunk = std::min(bytesLeft, scratchChunk);
        if (fromScratchpad)
        {
            std::memcpy(m_rdram + mainOffset + copied, m_scratchpad + scratchOffset, chunk);
            markModified(mainOffset + copied, chunk);
        }
        else
        {
            std::memcpy(m_scratchpad + scratchOffset, m_rdram + mainOffset + copied, chunk);
        }

        copied += chunk;
        bytesLeft -= chunk;
        scratchOffset = (scratchOffset + chunk) & (PS2_SCRATCHPAD_SIZE - 1u);
    }

    m_ioRegisters[channelBase + 0x10u] = (originalMadr + byteCount) & 0x7FFFFFF0u;
    m_ioRegisters[channelBase + 0x20u] = 0u;
    m_ioRegisters[channelBase + 0x80u] = (originalSadr + byteCount) & 0x3FF0u;
    completeDmacChannel(channelBase, fromScratchpad ? 8u : 9u);
    return true;
}

void PS2Memory::completeDmacChannel(uint32_t channelBase, uint32_t cause)
{
    static constexpr uint32_t kDStat = 0x1000E010u;
    m_ioRegisters[channelBase] &= ~0x100u;

    uint32_t dstat = m_ioRegisters.count(kDStat) ? m_ioRegisters[kDStat] : 0u;
    dstat |= 1u << cause;
    const uint32_t status = dstat & 0x3FFu;
    const uint32_t mask = (dstat >> 16u) & 0x3FFu;
    if ((status & mask) != 0u)
        dstat |= 1u << 31u;
    else
        dstat &= ~(1u << 31u);
    m_ioRegisters[kDStat] = dstat;
    queueCompletedDmacCause(cause);
}

void PS2Memory::processPendingTransfers()
{
    const bool vif1Async = ps2Vif1AsyncEnabled() && !vif1async::t_onWorker;
    if (vif1Async && (!m_pendingGifTransfers.empty() || !m_pendingVif0Transfers.empty()))
        ps2Vif1AsyncFence();
    bool vif1Queued = false;
    const bool hadGif = !m_pendingGifTransfers.empty();
    uint32_t observedGifQwc = 0u;
    for (const auto &transfer : m_pendingGifTransfers)
    {
        const uint64_t transferQwc = !transfer.chainData.empty()
                                         ? (transfer.chainData.size() / 16u)
                                         : transfer.qwc;
        observedGifQwc = static_cast<uint32_t>(std::min<uint64_t>(16u, static_cast<uint64_t>(observedGifQwc) + transferQwc));
    }
    if (observedGifQwc != 0u)
    {
        constexpr uint32_t kGifStat = 0x10003020u;
        constexpr uint32_t kGifFqcMask = 0x1F000000u;
        uint32_t &gifStat = m_ioRegisters[kGifStat];
        gifStat = (gifStat & ~kGifFqcMask) | (observedGifQwc << 24u);
    }

    for (size_t idx = 0; idx < m_pendingGifTransfers.size(); ++idx)
    {
        auto &p = m_pendingGifTransfers[idx];
        if (!p.chainData.empty())
        {
            m_seenGifCopy = true;
            m_gifCopyCount.fetch_add(1, std::memory_order_relaxed);
            submitGifPacket(GifPathId::Path3, p.chainData.data(), static_cast<uint32_t>(p.chainData.size()), false);
        }
        else if (p.qwc > 0)
        {
            const uint64_t bytes64 = static_cast<uint64_t>(p.qwc) * 16ull;
            uint32_t sizeBytes = (bytes64 > 0xFFFFFFFFull) ? 0xFFFFFFFFu : static_cast<uint32_t>(bytes64);
            uint32_t srcPhys = 0;
            try
            {
                srcPhys = translateAddress(p.srcAddr);
            }
            catch (const std::exception &)
            {
                continue;
            }
            if (p.fromScratchpad)
            {
                uint32_t bytesLeft = sizeBytes;
                while (bytesLeft >= 16)
                {
                    if (srcPhys >= PS2_SCRATCHPAD_SIZE)
                        srcPhys = 0;
                    uint32_t chunk = bytesLeft;
                    if (srcPhys + chunk > PS2_SCRATCHPAD_SIZE)
                        chunk = PS2_SCRATCHPAD_SIZE - srcPhys;
                    if (chunk == 0)
                        break;
                    m_seenGifCopy = true;
                    m_gifCopyCount.fetch_add(1, std::memory_order_relaxed);
                    submitGifPacket(GifPathId::Path3, m_scratchpad + srcPhys, chunk, false);
                    bytesLeft -= chunk;
                    srcPhys += chunk;
                }
            }
            else
            {
                uint32_t bytesLeft = sizeBytes;
                while (bytesLeft >= 16)
                {
                    if (srcPhys >= PS2_RAM_SIZE)
                        srcPhys = 0;
                    uint32_t chunk = bytesLeft;
                    if (srcPhys + chunk > PS2_RAM_SIZE)
                        chunk = PS2_RAM_SIZE - srcPhys;
                    if (chunk == 0)
                        break;
                    m_seenGifCopy = true;
                    m_gifCopyCount.fetch_add(1, std::memory_order_relaxed);
                    submitGifPacket(GifPathId::Path3, m_rdram + srcPhys, chunk, false);
                    bytesLeft -= chunk;
                    srcPhys += chunk;
                }
            }
        }
    }
    recycleChainBuffers(m_pendingGifTransfers);

    const bool hadVif0 = !m_pendingVif0Transfers.empty();
    for (auto &p : m_pendingVif0Transfers)
    {
        if (!p.chainData.empty())
        {
            processVIF0Data(p.chainData.data(), static_cast<uint32_t>(p.chainData.size()));
        }
        else if (p.qwc > 0)
        {
            uint32_t srcPhys = 0;
            const uint64_t bytes64 = static_cast<uint64_t>(p.qwc) * 16ull;
            uint32_t sizeBytes = (bytes64 > 0xFFFFFFFFull) ? 0xFFFFFFFFu : static_cast<uint32_t>(bytes64);
            try
            {
                srcPhys = translateAddress(p.srcAddr);
            }
            catch (const std::exception &)
            {
                continue;
            }
            if (p.fromScratchpad)
            {
                uint32_t bytesLeft = sizeBytes;
                while (bytesLeft > 0)
                {
                    if (srcPhys >= PS2_SCRATCHPAD_SIZE)
                        srcPhys = 0;
                    uint32_t chunk = bytesLeft;
                    if (srcPhys + chunk > PS2_SCRATCHPAD_SIZE)
                        chunk = PS2_SCRATCHPAD_SIZE - srcPhys;
                    if (chunk == 0)
                        break;
                    processVIF0Data(m_scratchpad + srcPhys, chunk);
                    bytesLeft -= chunk;
                    srcPhys += chunk;
                }
            }
            else
            {
                uint32_t bytesLeft = sizeBytes;
                while (bytesLeft > 0)
                {
                    if (srcPhys >= PS2_RAM_SIZE)
                        srcPhys = 0;
                    uint32_t chunk = bytesLeft;
                    if (srcPhys + chunk > PS2_RAM_SIZE)
                        chunk = PS2_RAM_SIZE - srcPhys;
                    if (chunk == 0)
                        break;
                    processVIF0Data(srcPhys, chunk);
                    bytesLeft -= chunk;
                    srcPhys += chunk;
                }
            }
        }
    }
    recycleChainBuffers(m_pendingVif0Transfers);

    bool hadVif1 = !m_pendingVif1Transfers.empty();
    if (vif1Async && hadVif1)
    {
        // O que o GIF/VIF0 deste kick deixou no arbitro sai agora: depois disso a thread do VIF1 usa o arbitro.
        if (m_gifArbiter)
            m_gifArbiter->drain();
        uint32_t queued = 0u;
        for (auto &p : m_pendingVif1Transfers)
        {
            if (p.srcAddr == kLazyChainMagic && p.qwc == 0u && t_lazyPending)
            {
                t_lazyPending = false;
                vif1async::enqueueLazy(this, t_walkSegs, std::move(p.chainData), [](std::vector<uint8_t> &&b) { returnChainBuffer(std::move(b)); });
                ++queued;
                continue;
            }
            std::vector<uint8_t> job;
            if (!p.chainData.empty())
                job.swap(p.chainData);
            else if (p.qwc > 0)
            {
                // modo normal: copia agora, o EE pode reescrever a RAM depois do kick
                job = takeChainBuffer();
                uint32_t srcPhys = 0;
                try
                {
                    srcPhys = translateAddress(p.srcAddr);
                }
                catch (const std::exception &)
                {
                    continue;
                }
                const uint8_t *base = p.fromScratchpad ? m_scratchpad : m_rdram;
                const uint32_t limit = p.fromScratchpad ? PS2_SCRATCHPAD_SIZE : PS2_RAM_SIZE;
                uint64_t bytesLeft = static_cast<uint64_t>(p.qwc) * 16ull;
                while (bytesLeft > 0u)
                {
                    if (srcPhys >= limit)
                        srcPhys = 0;
                    const uint32_t chunk = static_cast<uint32_t>(std::min<uint64_t>(bytesLeft, limit - srcPhys));
                    job.insert(job.end(), base + srcPhys, base + srcPhys + chunk);
                    bytesLeft -= chunk;
                    srcPhys += chunk;
                }
            }
            if (job.empty())
                continue;
            vif1async::enqueue(this, std::move(job), [](std::vector<uint8_t> &&b) { returnChainBuffer(std::move(b)); });
            ++queued;
        }
        // Com cadeia na thread, a conclusao (STR, D_STAT, handler) vem do ps2Vif1AsyncApply quando ela terminar.
        vif1Queued = queued != 0u;
        hadVif1 = !vif1Queued;
    }
    else
    for (auto &p : m_pendingVif1Transfers)
    {
        if (!p.chainData.empty())
        {
            processVIF1Data(p.chainData.data(), static_cast<uint32_t>(p.chainData.size()));
        }
        else if (p.qwc > 0)
        {
            uint32_t srcPhys = 0;
            const uint64_t bytes64 = static_cast<uint64_t>(p.qwc) * 16ull;
            uint32_t sizeBytes = (bytes64 > 0xFFFFFFFFull) ? 0xFFFFFFFFu : static_cast<uint32_t>(bytes64);
            try
            {
                srcPhys = translateAddress(p.srcAddr);
            }
            catch (const std::exception &)
            {
                continue;
            }
            if (p.fromScratchpad)
            {
                uint32_t bytesLeft = sizeBytes;
                while (bytesLeft > 0)
                {
                    if (srcPhys >= PS2_SCRATCHPAD_SIZE)
                        srcPhys = 0;
                    uint32_t chunk = bytesLeft;
                    if (srcPhys + chunk > PS2_SCRATCHPAD_SIZE)
                        chunk = PS2_SCRATCHPAD_SIZE - srcPhys;
                    if (chunk == 0)
                        break;
                    processVIF1Data(m_scratchpad + srcPhys, chunk);
                    bytesLeft -= chunk;
                    srcPhys += chunk;
                }
            }
            else
            {
                uint32_t bytesLeft = sizeBytes;
                while (bytesLeft > 0)
                {
                    if (srcPhys >= PS2_RAM_SIZE)
                        srcPhys = 0;
                    uint32_t chunk = bytesLeft;
                    if (srcPhys + chunk > PS2_RAM_SIZE)
                        chunk = PS2_RAM_SIZE - srcPhys;
                    if (chunk == 0)
                        break;
                    processVIF1Data(srcPhys, chunk);
                    bytesLeft -= chunk;
                    srcPhys += chunk;
                }
            }
        }
    }
    recycleChainBuffers(m_pendingVif1Transfers);

    if (m_gifArbiter && !vif1Queued)
        m_gifArbiter->drain();

    static constexpr uint32_t GIF_CHANNEL = 0x1000A000;
    static constexpr uint32_t VIF0_CHANNEL = 0x10008000;
    static constexpr uint32_t VIF1_CHANNEL = 0x10009000;
    static constexpr uint32_t D_STAT = 0x1000E010u;

    auto raiseDStatChannel = [&](uint32_t channelBit)
    {
        uint32_t dstat = m_ioRegisters.count(D_STAT) ? m_ioRegisters[D_STAT] : 0u;
        dstat |= (1u << channelBit);

        const uint32_t status = dstat & 0x3FFu;
        const uint32_t mask = (dstat >> 16) & 0x3FFu;
        if ((status & mask) != 0u)
            dstat |= (1u << 31);
        else
            dstat &= ~(1u << 31);

        m_ioRegisters[D_STAT] = dstat;
    };

    if (hadGif)
    {
        raiseDStatChannel(2u); // GIF channel
        queueCompletedDmacCause(2u);
        m_ioRegisters[GIF_CHANNEL + 0x00] &= ~0x100u;
        m_ioRegisters[GIF_CHANNEL + 0x20] = 0;
    }
    if (hadVif0)
    {
        raiseDStatChannel(0u); // VIF0 channel
        queueCompletedDmacCause(0u);
        m_ioRegisters[VIF0_CHANNEL + 0x00] &= ~0x100u;
        m_ioRegisters[VIF0_CHANNEL + 0x20] = 0;
    }
    if (hadVif1)
    {
        raiseDStatChannel(1u); // VIF1 channel
        queueCompletedDmacCause(1u);
        m_ioRegisters[VIF1_CHANNEL + 0x00] &= ~0x100u;
        m_ioRegisters[VIF1_CHANNEL + 0x20] = 0;
    }
}

// Quantas causas de DMAC esperam: o EE passa por consumeCompletedDmacCauses a cada Store/Load de I/O e quase sempre nao
// ha nada; sem isto cada passada pegava o m_completedDmacMutex (disputado com a thread do VIF1, ~9% de espera do EE na
// luta a 1x).

void PS2Memory::queueCompletedDmacCause(uint32_t cause)
{
    std::lock_guard<std::mutex> lock(m_completedDmacMutex);
    m_completedDmacCauses.push_back(cause);
    g_dmacCausesPending.store(static_cast<uint32_t>(m_completedDmacCauses.size()), std::memory_order_release);
}

std::vector<uint32_t> PS2Memory::consumeCompletedDmacCauses()
{
    if (g_dmacCausesPending.load(std::memory_order_acquire) == 0u)
        return {};
    std::lock_guard<std::mutex> lock(m_completedDmacMutex);
    g_dmacCausesPending.store(0u, std::memory_order_relaxed);
    std::vector<uint32_t> causes;
    causes.swap(m_completedDmacCauses);
    return causes;
}

void PS2Memory::flushMaskedPath3Packets(bool drainImmediately)
{
    if (m_path3Masked || m_path3MaskedFifo.empty())
        return;

    auto emit = [&](const uint8_t *packetData, uint32_t packetSize)
    {
        if (m_gifArbiter)
            m_gifArbiter->submit(GifPathId::Path3, packetData, packetSize, false);
        else if (m_gifPacketCallback)
            m_gifPacketCallback(packetData, packetSize);
    };

    for (const auto &packet : m_path3MaskedFifo)
    {
        if (packet.size() >= 16u)
            emit(packet.data(), static_cast<uint32_t>(packet.size()));
    }
    m_path3MaskedFifo.clear();

    if (m_gifArbiter && drainImmediately)
        m_gifArbiter->drain();
}

void PS2Memory::submitGifPacket(GifPathId pathId, const uint8_t *data, uint32_t sizeBytes, bool drainImmediately, bool path2DirectHl)
{
    if (!data || sizeBytes < 16)
        return;
    if (!vif1async::t_onWorker)
        ps2Vif1AsyncFenceVifOnly(); // o arbitro e da thread do VIF1 enquanto ela roda (a fila do GIF guarda a ordem)

    // [UN5 diag] De onde vem cada pacote GIF (PATH1=VU1 XGKICK, PATH2=VIF1 DIRECT, PATH3=DMA GIF).
    {
        static uint64_t s_total = 0;
        static uint64_t s_perPath[4] = {};
        static uint32_t s_dumped[4] = {};
        const uint32_t pathIdx = static_cast<uint32_t>(pathId) & 3u;
        ++s_total;
        ++s_perPath[pathIdx];
        static const bool s_diag = [] { const char *e = std::getenv("PS2_UN5_DIAG"); return e && e[0] == '1'; }(); // PS2_UN5_DIAG=1 liga
        if (s_diag && (s_total % 2000u) == 0u)
        {
            std::fprintf(stderr, "[UN5 gifsrc] total=%llu path1(VU1)=%llu path2(VIF1)=%llu path3(GIF)=%llu\n",
                         static_cast<unsigned long long>(s_total),
                         static_cast<unsigned long long>(s_perPath[1]),
                         static_cast<unsigned long long>(s_perPath[2]),
                         static_cast<unsigned long long>(s_perPath[3]));
        }
        // Pacote com GIF tag PACKED de varios registradores mas REGS (64 bits altos) = 0:
        // todos viram escrita em PRIM. Nenhum jogo faz isso de proposito.
        {
            uint64_t tlo = 0, thi = 0;
            std::memcpy(&tlo, data, 8);
            std::memcpy(&thi, data + 8, 8);
            const uint32_t tflg = static_cast<uint32_t>((tlo >> 58) & 3u);
            const uint32_t tnreg = static_cast<uint32_t>((tlo >> 60) & 15u);
            static uint32_t s_badRegsDumps = 0;
            if (tflg == 0u && tnreg >= 2u && thi == 0u && s_badRegsDumps < 8u)
            {
                ++s_badRegsDumps;
                std::fprintf(stderr, "[UN5 gifsrc] TAG SEM REGS path%u size=%u:", pathIdx, sizeBytes);
                for (uint32_t off = 0; off + 16u <= sizeBytes && off < 16u * 10u; off += 16u)
                {
                    uint64_t lo = 0, hi = 0;
                    std::memcpy(&lo, data + off, 8);
                    std::memcpy(&hi, data + off + 8, 8);
                    std::fprintf(stderr, " %016llx_%016llx", static_cast<unsigned long long>(hi), static_cast<unsigned long long>(lo));
                }
                std::fprintf(stderr, "\n");
            }
        }
        if (false && s_total > 3000u && s_dumped[pathIdx] < 6u)
        {
            ++s_dumped[pathIdx];
            std::fprintf(stderr, "[UN5 gifsrc] amostra path%u size=%u:", pathIdx, sizeBytes);
            for (uint32_t off = 0; off + 16u <= sizeBytes && off < 16u * 10u; off += 16u)
            {
                uint64_t lo = 0, hi = 0;
                std::memcpy(&lo, data + off, 8);
                std::memcpy(&hi, data + off + 8, 8);
                std::fprintf(stderr, " %016llx_%016llx", static_cast<unsigned long long>(hi), static_cast<unsigned long long>(lo));
            }
            std::fprintf(stderr, "\n");
        }
    }

    if (pathId == GifPathId::Path3)
    {
        if (m_path3Masked)
        {
            if (GsTrace::on())
                GsTrace::path3Masked(sizeBytes);
            m_path3MaskedFifo.emplace_back(data, data + sizeBytes);
            return;
        }
        flushMaskedPath3Packets(false);
    }

    if (m_gifArbiter && drainImmediately && g_ps2DirectGifGs && m_gifArbiter->empty() && !GsTrace::on())
    {
        if (ps2GifAsyncEnabled())
        {
            ps2GifAsyncSubmit(*g_ps2DirectGifGs, data, sizeBytes, static_cast<int>(pathId));
            return;
        }
        g_un5CurGifPath = static_cast<int>(pathId);
        g_ps2DirectGifGs->processGIFPacket(data, sizeBytes);
        g_un5CurGifPath = -1;
        return;
    }

    if (m_gifArbiter)
        m_gifArbiter->submit(pathId, data, sizeBytes, path2DirectHl);
    else if (m_gifPacketCallback)
        m_gifPacketCallback(data, sizeBytes);

    if (m_gifArbiter && drainImmediately)
        m_gifArbiter->drain();
}

void PS2Memory::processGIFPacket(uint32_t srcPhysAddr, uint32_t qwCount)
{
    if (!m_rdram || qwCount == 0)
        return;
    const uint64_t bytes64 = static_cast<uint64_t>(qwCount) * 16ull;
    uint32_t sizeBytes = (bytes64 > 0xFFFFFFFFull) ? 0xFFFFFFFFu : static_cast<uint32_t>(bytes64);
    uint32_t bytesLeft = sizeBytes;
    while (bytesLeft >= 16)
    {
        if (srcPhysAddr >= PS2_RAM_SIZE)
            srcPhysAddr = 0;
        uint32_t chunk = bytesLeft;
        if (srcPhysAddr + chunk > PS2_RAM_SIZE)
            chunk = PS2_RAM_SIZE - srcPhysAddr;
        if (chunk == 0)
            break;

        m_seenGifCopy = true;
        m_gifCopyCount.fetch_add(1, std::memory_order_relaxed);
        submitGifPacket(GifPathId::Path3, m_rdram + srcPhysAddr, chunk);

        bytesLeft -= chunk;
        srcPhysAddr += chunk;
    }
}

void PS2Memory::processGIFPacket(const uint8_t *data, uint32_t sizeBytes)
{
    if (m_gifArbiter)
        submitGifPacket(GifPathId::Path3, data, sizeBytes);
    else if (m_gifPacketCallback && data && sizeBytes >= 16)
        m_gifPacketCallback(data, sizeBytes);
}

bool PS2Memory::tryProcessNativeGifImageUploadChain(GS &gs, uint32_t tadr, uint32_t chcr)
{
    ps2GifAsyncDrain(); // escreve direto na GS: depois do que ja esta na fila do GIF
    static constexpr uint32_t GIF_CHANNEL = 0x1000A000u;
    static constexpr uint32_t D_STAT = 0x1000E010u;
    static constexpr uint32_t D_CTRL = 0x1000E000u;

    if (!m_rdram || !m_gsVRAM || m_path3Masked)
        return false;
    if (m_gifArbiter && !m_gifArbiter->empty())
        return false;
    if ((chcr & 0x100u) == 0u || ((chcr >> 2u) & 0x3u) != 1u)
        return false;
    if ((chcr & (1u << 7u)) != 0u || ((chcr >> 4u) & 0x3u) != 0u)
        return false;

    const auto dctrlIt = m_ioRegisters.find(D_CTRL);
    if (dctrlIt != m_ioRegisters.end() && ((dctrlIt->second & 0x1u) == 0u))
        return false;

    auto resolveContiguous = [&](uint32_t guestAddr, uint32_t bytes, const uint8_t *&out) -> bool
    {
        try
        {
            const bool scratch = isScratchpad(guestAddr);
            const uint32_t phys = translateAddress(guestAddr);
            const uint8_t *base = scratch ? m_scratchpad : m_rdram;
            const uint32_t limit = scratch ? PS2_SCRATCHPAD_SIZE : PS2_RAM_SIZE;
            if (!base || phys > limit || bytes > limit - phys)
                return false;
            out = base + phys;
            return true;
        }
        catch (const std::exception &)
        {
            return false;
        }
    };

    auto loadDmaTagAt = [&](uint32_t guestAddr, DmaTagView &out) -> bool
    {
        const uint8_t *ptr = nullptr;
        if (!resolveContiguous(guestAddr, 16u, ptr))
            return false;
        out = decodeDmaTag(loadScalar<uint64_t>(ptr, 0u, 16u, "native gif dma tag", guestAddr));
        return true;
    };

    auto decodeSetupPayload = [&](const uint8_t *payload, uint64_t (&regs)[4]) -> bool
    {
        const uint64_t tagLo = loadScalar<uint64_t>(payload, 0u, 80u, "native gif setup tag", 0u);
        const uint64_t tagHi = loadScalar<uint64_t>(payload, 8u, 80u, "native gif setup regs", 0u);
        if (gifTagNloop(tagLo) != 4u ||
            gifTagFlg(tagLo) != GIF_FMT_PACKED ||
            gifTagNreg(tagLo) != 1u ||
            (tagHi & 0xFull) != 0x0Eull)
        {
            return false;
        }

        static constexpr uint8_t kExpectedRegs[4] = {
            GS_REG_BITBLTBUF,
            GS_REG_TRXPOS,
            GS_REG_TRXREG,
            GS_REG_TRXDIR,
        };

        uint32_t offset = 16u;
        for (uint32_t i = 0; i < 4u; ++i)
        {
            regs[i] = loadScalar<uint64_t>(payload, offset, 80u, "native gif setup value", 0u);
            const uint64_t reg = loadScalar<uint64_t>(payload, offset + 8u, 80u, "native gif setup register", 0u);
            if ((reg & 0xFFu) != kExpectedRegs[i])
                return false;
            offset += 16u;
        }

        const uint32_t trxdirMode = static_cast<uint32_t>(regs[3] & 0x3ull);
        const uint32_t rrw = static_cast<uint32_t>(regs[2] & 0xFFFull);
        const uint32_t rrh = static_cast<uint32_t>((regs[2] >> 32u) & 0xFFFull);
        return trxdirMode == 0u && rrw != 0u && rrh != 0u;
    };

    DmaTagView setupTag{};
    if (!loadDmaTagAt(tadr, setupTag) ||
        setupTag.id != 1u ||
        setupTag.qwc != 5u ||
        setupTag.irq)
    {
        return false;
    }

    const uint8_t *setupPayload = nullptr;
    const uint32_t setupPayloadAddr = tadr + 16u;
    if (!resolveContiguous(setupPayloadAddr, 5u * 16u, setupPayload))
        return false;

    uint64_t setupRegs[4] = {};
    if (!decodeSetupPayload(setupPayload, setupRegs))
        return false;

    uint32_t imageTagDmaAddr = setupPayloadAddr + 5u * 16u;
    DmaTagView imageTagDma{};
    if (!loadDmaTagAt(imageTagDmaAddr, imageTagDma) ||
        imageTagDma.id != 1u ||
        imageTagDma.qwc != 1u ||
        imageTagDma.irq)
    {
        return false;
    }

    const uint8_t *imageGifTag = nullptr;
    if (!resolveContiguous(imageTagDmaAddr + 16u, 16u, imageGifTag))
        return false;

    const uint64_t imageTagLo = loadScalar<uint64_t>(imageGifTag, 0u, 16u, "native gif image tag", imageTagDmaAddr + 16u);
    if (gifTagFlg(imageTagLo) != GIF_FMT_IMAGE)
        return false;

    const uint32_t imageQwc = gifTagNloop(imageTagLo);
    if (imageQwc == 0u)
        return false;

    const uint64_t imageBytes64 = static_cast<uint64_t>(imageQwc) * 16ull;
    if (imageBytes64 > 0xFFFFFFFFull)
        return false;
    const uint32_t imageBytes = static_cast<uint32_t>(imageBytes64);

    const uint32_t payloadTagAddr = imageTagDmaAddr + 32u;
    DmaTagView payloadTag{};
    if (!loadDmaTagAt(payloadTagAddr, payloadTag) ||
        payloadTag.qwc != imageQwc ||
        payloadTag.irq)
    {
        return false;
    }

    uint32_t imageDataAddr = 0u;
    uint32_t finalTadr = payloadTagAddr;
    uint32_t lastTagUpper = payloadTag.upper;
    if (payloadTag.id == 3u || payloadTag.id == 4u)
    {
        imageDataAddr = payloadTag.addr;
        const uint32_t terminalTagAddr = payloadTagAddr + 16u;
        DmaTagView terminalTag{};
        if (!loadDmaTagAt(terminalTagAddr, terminalTag) ||
            terminalTag.qwc != 0u ||
            terminalTag.irq ||
            (terminalTag.id != 0u && terminalTag.id != 7u))
        {
            return false;
        }
        finalTadr = (terminalTag.id == 0u) ? (terminalTagAddr + 16u) : terminalTagAddr;
        lastTagUpper = terminalTag.upper;
    }
    else if (payloadTag.id == 7u)
    {
        imageDataAddr = payloadTagAddr + 16u;
        finalTadr = payloadTagAddr;
    }
    else
    {
        return false;
    }

    const uint8_t *imageData = nullptr;
    if (!resolveContiguous(imageDataAddr, imageBytes, imageData))
        return false;

    m_dmaStartCount.fetch_add(1, std::memory_order_relaxed);
    m_seenGifCopy = true;
    m_gifCopyCount.fetch_add(1, std::memory_order_relaxed);
    gs.uploadImageNative(setupRegs[0], setupRegs[1], setupRegs[2], setupRegs[3], imageData, imageBytes);

    m_ioRegisters[GIF_CHANNEL + 0x30u] = finalTadr;
    m_ioRegisters[GIF_CHANNEL + 0x40u] = 0u;
    m_ioRegisters[GIF_CHANNEL + 0x50u] = 0u;
    m_ioRegisters[GIF_CHANNEL + 0x00u] = ((chcr & 0x0000FFFFu) | (lastTagUpper << 16u)) & ~0x100u;
    m_ioRegisters[GIF_CHANNEL + 0x20u] = 0u;

    uint32_t dstat = m_ioRegisters.count(D_STAT) ? m_ioRegisters[D_STAT] : 0u;
    dstat |= (1u << 2u);
    const uint32_t status = dstat & 0x3FFu;
    const uint32_t mask = (dstat >> 16u) & 0x3FFu;
    if ((status & mask) != 0u)
        dstat |= (1u << 31u);
    else
        dstat &= ~(1u << 31u);
    m_ioRegisters[D_STAT] = dstat;
    queueCompletedDmacCause(2u);
    return true;
}

bool PS2Memory::tryProcessNativeGifPackedChain(GS &gs, uint32_t tadr, uint32_t chcr)
{
    static constexpr uint32_t GIF_CHANNEL = 0x1000A000u;
    static constexpr uint32_t D_STAT = 0x1000E010u;
    static constexpr uint32_t D_CTRL = 0x1000E000u;

    if (!m_rdram || !m_gsVRAM || m_path3Masked)
        return false;
    if (m_gifArbiter && !m_gifArbiter->empty())
        return false;
    if ((chcr & 0x100u) == 0u || ((chcr >> 2u) & 0x3u) != 1u)
        return false;
    if ((chcr & (1u << 7u)) != 0u || ((chcr >> 4u) & 0x3u) != 0u)
        return false;

    const auto dctrlIt = m_ioRegisters.find(D_CTRL);
    if (dctrlIt != m_ioRegisters.end() && ((dctrlIt->second & 0x1u) == 0u))
        return false;

    auto resolveContiguous = [&](uint32_t guestAddr, uint32_t bytes, const uint8_t *&out) -> bool
    {
        try
        {
            const bool scratch = isScratchpad(guestAddr);
            const uint32_t phys = translateAddress(guestAddr);
            const uint8_t *base = scratch ? m_scratchpad : m_rdram;
            const uint32_t limit = scratch ? PS2_SCRATCHPAD_SIZE : PS2_RAM_SIZE;
            if (!base || phys > limit || bytes > limit - phys)
                return false;
            out = base + phys;
            return true;
        }
        catch (const std::exception &)
        {
            return false;
        }
    };

    const uint8_t *tagPtr = nullptr;
    if (!resolveContiguous(tadr, 16u, tagPtr))
        return false;

    const DmaTagView tag = decodeDmaTag(loadScalar<uint64_t>(tagPtr, 0u, 16u, "native packed gif dma tag", tadr));
    if (tag.id != 7u || tag.qwc == 0u || tag.irq)
        return false;

    const uint64_t payloadBytes64 = static_cast<uint64_t>(tag.qwc) * 16ull;
    if (payloadBytes64 > 0xFFFFFFFFull)
        return false;
    const uint32_t payloadBytes = static_cast<uint32_t>(payloadBytes64);

    const uint8_t *payload = nullptr;
    if (!resolveContiguous(tadr + 16u, payloadBytes, payload))
        return false;
    if (!gs.processNativePackedGIFPacket(payload, payloadBytes))
        return false;

    m_dmaStartCount.fetch_add(1, std::memory_order_relaxed);
    m_seenGifCopy = true;
    m_gifCopyCount.fetch_add(1, std::memory_order_relaxed);

    m_ioRegisters[GIF_CHANNEL + 0x30u] = tadr;
    m_ioRegisters[GIF_CHANNEL + 0x40u] = 0u;
    m_ioRegisters[GIF_CHANNEL + 0x50u] = 0u;
    m_ioRegisters[GIF_CHANNEL + 0x00u] = ((chcr & 0x0000FFFFu) | (tag.upper << 16u)) & ~0x100u;
    m_ioRegisters[GIF_CHANNEL + 0x20u] = 0u;

    uint32_t dstat = m_ioRegisters.count(D_STAT) ? m_ioRegisters[D_STAT] : 0u;
    dstat |= (1u << 2u);
    const uint32_t status = dstat & 0x3FFu;
    const uint32_t mask = (dstat >> 16u) & 0x3FFu;
    if ((status & mask) != 0u)
        dstat |= (1u << 31u);
    else
        dstat &= ~(1u << 31u);
    m_ioRegisters[D_STAT] = dstat;
    queueCompletedDmacCause(2u);
    return true;
}

int PS2Memory::pollDmaRegisters()
{
    return 0;
}

uint32_t g_ps2FenceReadPc = 0u, g_ps2FenceReadRa = 0u; // PS2Runtime::Load32: pc/ra do ultimo lw em 0x10003xxx

// PS2_FENCE_STATS=1: [fence leitura] a cada ~5 s, quais registradores lidos pelo EE o fizeram esperar o VIF1/GIF.
namespace
{
    const bool s_fenceStats = [] { const char *e = std::getenv("PS2_FENCE_STATS"); return e && e[0] == '1'; }();
    struct FenceStat
    {
        uint32_t addr;
        uint32_t count;
        uint64_t ns;
        uint32_t pc, ra;
    };
    FenceStat s_fenceStat[16];

    void fenceStatAdd(uint32_t address, uint64_t ns)
    {
        for (FenceStat &f : s_fenceStat)
        {
            if (f.count == 0u || (f.addr == address && f.pc == g_ps2FenceReadPc && f.ra == g_ps2FenceReadRa))
            {
                f.addr = address;
                f.pc = g_ps2FenceReadPc;
                f.ra = g_ps2FenceReadRa;
                ++f.count;
                f.ns += ns;
                break;
            }
        }
        static auto s_last = std::chrono::steady_clock::now();
        const auto now = std::chrono::steady_clock::now();
        const double secs = std::chrono::duration<double>(now - s_last).count();
        if (secs < 5.0)
            return;
        s_last = now;
        std::fprintf(stderr, "[fence leitura] por s:");
        for (FenceStat &f : s_fenceStat)
        {
            if (f.count)
                std::fprintf(stderr, " 0x%08x(pc %x ra %x)=%.0fx/%.1fms", f.addr, f.pc, f.ra, f.count / secs, f.ns / 1e6 / secs);
            f = {};
        }
        std::fprintf(stderr, "\n");
    }
}

void ps2FenceStatPriv(uint32_t address, uint64_t ns, uint32_t pc, uint32_t ra)
{
    g_ps2FenceReadPc = pc;
    g_ps2FenceReadRa = ra;
    fenceStatAdd(address, ns);
}

uint32_t PS2Memory::readIORegister(uint32_t address)
{
    if (vif1async::g_inFlight.load(std::memory_order_relaxed) != 0u || vif1async::g_completed.load(std::memory_order_relaxed) != 0u)
    {
        if ((address >= 0x10003000u && address < 0x10003800u) || (address >= 0x10003C00u && address < 0x10004000u) ||
            (address >= 0x10005000u && address < 0x10007000u))
        {
            // Registradores do VIF1 (STAT, FIFO...) so dependem da thread do VIF1; o GIF_STAT mostra estado escrito por ela
            // (M3P). Esvaziar tambem a fila do GIF aqui custava ~370 ms/s do EE no sceGsSyncPath em 120 fps.
            // GIF_STAT/CTRL/MODE tambem: o frontend so le o que a thread do EE/VIF1 escreve (m_ioRegisters, M3P).
            // PS2_FENCE_FULL=1 volta a esvaziar a fila do GIF (A/B).
            static const bool s_fenceFull = [] { const char *e = std::getenv("PS2_FENCE_FULL"); return e && e[0] == '1'; }();
            auto fence = [&]
            {
                if (s_fenceFull)
                    ps2Vif1AsyncFence();
                else
                    ps2Vif1AsyncFenceVifOnly();
            };
            if (s_fenceStats)
            {
                const auto t0 = std::chrono::steady_clock::now();
                fence();
                fenceStatAdd(address, static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count()));
            }
            else
                fence();
        }
        if (address >= 0x10008000u && address < 0x1000F000u)
            ps2Vif1AsyncApply(*this);
    }
    size_t timerIndex = 0u;
    uint32_t timerOffset = 0u;
    if (decodeEeTimerRegister(address, timerIndex, timerOffset))
    {
        flushEeTimers(*this);
        const EeTimer &timer = m_eeTimers[timerIndex];
        switch (timerOffset)
        {
        case kEeTimerCountOffset:
            return timer.count & 0xFFFFu;
        case kEeTimerModeOffset:
            return timer.mode & (kEeTimerModeConfigMask | kEeTimerModeStatusMask);
        case kEeTimerCompareOffset:
            return timer.compare & 0xFFFFu;
        case kEeTimerHoldOffset:
            return timer.hold & 0xFFFFu;
        default:
            return 0u;
        }
    }

    if (isGsPrivReg(address))
    {
        // NB: unreachable from read8/16/32/64 today, same reasoning as the write
        // path above; kept correct for direct callers.
        const uint32_t off = address & 7u;
        const uint32_t regOff = (address - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        if (regOff == kGsCsrRegOffset)
        {
            return static_cast<uint32_t>((gs_regs.csr.load() >> (off * 8u)) & 0xFFFFFFFFull);
        }
        if (uint64_t *reg = gsRegPtr(gs_regs, address))
        {
            return static_cast<uint32_t>((*reg >> (off * 8u)) & 0xFFFFFFFFull);
        }
        return 0u;
    }

    if (address >= 0x10002000 && address <= 0x10002030)
    {
        uint32_t val = 0;
        switch (address)
        {
        case 0x10002000:
            val = m_ioRegisters[address];
            break;
        case 0x10002010:
            val = m_ioRegisters[address] & ~(1u << 31);
            break;
        case 0x10002020:
        case 0x10002030:
            val = m_ioRegisters[address];
            break;
        default:
            val = 0;
            break;
        }
        return val;
    }

    if (address == 0x10003020u) // GIF_STAT
    {
        uint32_t stat = m_ioRegisters.count(address) ? m_ioRegisters[address] : 0u;
        const uint32_t mode = m_ioRegisters.count(0x10003010u) ? m_ioRegisters[0x10003010u] : 0u;
        const uint32_t ctrl = m_ioRegisters.count(0x10003000u) ? m_ioRegisters[0x10003000u] : 0u;

        // M3R and IMT mirror GIF_MODE, PSE mirrors GIF_CTRL, and M3P is the
        // effective PATH3 mask controlled by the VIF1 MSKPATH3 command.
        stat = (stat & ~0xFu) |
               (mode & 0x1u) |
               (m_path3Masked ? 0x2u : 0u) |
               (mode & 0x4u) |
               (ctrl & 0x8u);
        return stat;
    }

    if (address >= 0x10000000 && address < 0x10010000)
    {
        if (address >= 0x10008000 && address < 0x1000F000)
        {
            if ((address & 0xFF) == 0x00)
            {
                uint32_t channelStatus = m_ioRegisters[address] & ~0x100u;
                m_ioRegisters[address] = channelStatus;
                return channelStatus;
            }
        }

        if (address >= 0x10000200 && address < 0x10000300)
        {
            return 0;
        }

        if (address >= 0x1000F200 && address <= 0x1000F260)
        {
            if (address == 0x1000F230)
            {
                return 0x60000;
            }
            if (address == 0x1000F240)
            {
                return 0xF0000002;
            }
            return 0;
        }
    }

    auto it = m_ioRegisters.find(address);
    if (it != m_ioRegisters.end())
    {
        return it->second;
    }

    return 0;
}

void PS2Memory::registerCodeRegion(uint32_t start, uint32_t end)
{
    if (end <= start)
    {
        std::cerr << "Ignoring invalid code region: start=0x" << std::hex << start
                  << " end=0x" << end << std::dec << std::endl;
        return;
    }

    if ((end - start) > PS2_RAM_SIZE)
    {
        std::cerr << "Ignoring oversized code region: start=0x" << std::hex << start
                  << " end=0x" << end << std::dec << std::endl;
        return;
    }

    for (const auto &existing : m_codeRegions)
    {
        if (existing.start == start && existing.end == end)
        {
            return;
        }
    }

    CodeRegion region;
    region.start = start;
    region.end = end;

    size_t sizeInWords = (end - start + 3u) / 4u;
    region.modified.resize(sizeInWords, false);

    m_codeRegions.push_back(region);
    RUNTIME_LOG("Registered code region: " << std::hex << start << " - " << end << std::dec);
}

bool PS2Memory::isAddressInRegion(uint32_t address, const CodeRegion &region)
{
    return (address >= region.start && address < region.end);
}

bool PS2Memory::isCodeAddress(uint32_t address) const
{
    for (const auto &region : m_codeRegions)
    {
        if (address >= region.start && address < region.end)
        {
            return true;
        }
    }
    return false;
}

void PS2Memory::markModified(uint32_t address, uint32_t size)
{
    if (size == 0)
    {
        return;
    }

    const uint64_t writeEnd = static_cast<uint64_t>(address) + static_cast<uint64_t>(size);
    for (auto &region : m_codeRegions)
    {
        const uint64_t regionStart = region.start;
        const uint64_t regionEnd = region.end;
        if (writeEnd <= regionStart || static_cast<uint64_t>(address) >= regionEnd)
        {
            continue;
        }

        uint32_t overlapStart = static_cast<uint32_t>(std::max<uint64_t>(address, regionStart));
        uint32_t overlapEnd = static_cast<uint32_t>(std::min<uint64_t>(writeEnd, regionEnd));

        for (uint32_t addr = overlapStart; addr < overlapEnd; addr += 4)
        {
            size_t bitIndex = (addr - region.start) / 4;
            if (bitIndex < region.modified.size())
            {
                region.modified[bitIndex] = true;
                RUNTIME_LOG("Marked code at " << std::hex << addr << std::dec << " as modified");
            }
        }
    }
}

bool PS2Memory::isCodeModified(uint32_t address, uint32_t size)
{
    if (size == 0)
    {
        return false;
    }

    const uint64_t writeEnd = static_cast<uint64_t>(address) + static_cast<uint64_t>(size);
    for (const auto &region : m_codeRegions)
    {
        const uint64_t regionStart = region.start;
        const uint64_t regionEnd = region.end;
        if (writeEnd <= regionStart || static_cast<uint64_t>(address) >= regionEnd)
        {
            continue;
        }

        uint32_t overlapStart = static_cast<uint32_t>(std::max<uint64_t>(address, regionStart));
        uint32_t overlapEnd = static_cast<uint32_t>(std::min<uint64_t>(writeEnd, regionEnd));

        for (uint32_t addr = overlapStart; addr < overlapEnd; addr += 4)
        {
            size_t bitIndex = (addr - region.start) / 4;
            if (bitIndex < region.modified.size() && region.modified[bitIndex])
            {
                return true; // Found modified code
            }
        }
    }

    return false; // No modifications found
}

void PS2Memory::clearModifiedFlag(uint32_t address, uint32_t size)
{
    if (size == 0)
    {
        return;
    }

    const uint64_t writeEnd = static_cast<uint64_t>(address) + static_cast<uint64_t>(size);
    for (auto &region : m_codeRegions)
    {
        const uint64_t regionStart = region.start;
        const uint64_t regionEnd = region.end;
        if (writeEnd <= regionStart || static_cast<uint64_t>(address) >= regionEnd)
        {
            continue;
        }

        uint32_t overlapStart = static_cast<uint32_t>(std::max<uint64_t>(address, regionStart));
        uint32_t overlapEnd = static_cast<uint32_t>(std::min<uint64_t>(writeEnd, regionEnd));

        for (uint32_t addr = overlapStart; addr < overlapEnd; addr += 4)
        {
            size_t bitIndex = (addr - region.start) / 4;
            if (bitIndex < region.modified.size())
            {
                region.modified[bitIndex] = false;
            }
        }
    }
}

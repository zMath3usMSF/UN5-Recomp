#pragma once

#include "runtime/gs/gs_backend.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

// Roda outro backend (o GSCpuBackend) numa thread propria, como o GsThread do BT3-Recomp: quem
// chama (o GameThread, no XGKICK da VU1 e nos pacotes GIF) so enfileira primitivas, uploads e
// transfers e volta para o EE/VU1 enquanto a thread do GS rasteriza.
//
// A ordem dos comandos e a mesma da chamada. Tudo que le resultado do GS (ReadVram, download
// local->host, Present, snapshot) espera a fila chegar naquele ponto e roda na thread do GS,
// entao ve exatamente a VRAM que veria sem a thread. PS2_GS_ASYNC=0 desliga.
class GSThreadedBackend final : public GSRasterBackend
{
public:
    explicit GSThreadedBackend(std::unique_ptr<GSRasterBackend> inner);
    ~GSThreadedBackend() override;

    void Initialize(uint8_t *vram, uint32_t vramSize) override;
    void Reset() override;

    void Submit(const GSPrimitiveBatch &batch) override;
    void LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut) override;

    void BeginTransfer(const GSTransferCommand &command) override;
    void UploadImage(const uint8_t *data, uint32_t sizeBytes) override;

    void Flush() override;
    void TextureFlush() override;
    void Sync(GSSyncReason reason) override;
    PresentationFrame Present(const GSPresentationRequest &request) override;

    bool ClearFramebuffer(const GSContext &context, uint32_t rgba) override;
    uint32_t ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes) override;

    uint32_t ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const override;
    void WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value) override;
    void SnapshotVram(std::vector<uint8_t> &out) const override;
    GSTransferSnapshot GetTransferSnapshot() const override;

    // Liga a thread do GS? (PS2_GS_ASYNC, padrao ligado)
    static bool EnabledByEnvironment();

    // Present no vsync do PS2, chamado pelo EE (na ordem dos comandos, como a tela do console mostraria). Com isso
    // o Present do host so leva o ultimo quadro pronto, sem pedir nem esperar. false: desligado (PS2_GS_PRESENT_SYNC=1).
    bool QueueVsyncPresent(const GSPresentationRequest &request);

private:
    enum class Op : uint8_t
    {
        Submit,
        LoadClut,
        BeginTransfer,
        Upload,
        Flush,
        TextureFlush,
        Sync,
        Clear,
        Call,
        Present,
        Stop
    };

    struct Cmd
    {
        Op op;
        GSSyncReason reason;
        uint32_t index; // posicao no vetor do tipo do comando (ou offset em bytes no Upload)
        uint32_t size;  // Upload: tamanho; Clear: rgba
    };

    struct Block
    {
        std::vector<Cmd> cmds;
        std::vector<GSPrimitiveBatch> batches;
        std::vector<GSTex0Reg> clutTex0;
        std::vector<GSTexClutReg> clutReg;
        std::vector<GSTransferCommand> transfers;
        std::vector<GSContext> contexts;
        std::vector<uint8_t> bytes;
        std::vector<void *> calls; // GSThreadedBackendCallSlot*
        std::vector<GSPresentationRequest> presents; // Present do vsync (Cmd.size == 1)

        void clear();
        bool empty() const { return cmds.empty(); }
    };

    void workerLoop();
    Block &pendingUnlocked();
    void pushUnlocked(Op op, uint32_t index = 0, uint32_t size = 0, GSSyncReason reason = GSSyncReason::Finish);
    void publishPendingUnlocked();
    // Publica sem esperar: com a fila cheia o bloco fica para o proximo comando de quem desenha.
    void tryPublishPendingUnlocked();
    void enqueuePendingLocked();
    bool onPresentThread() const;
    // Roda fn na thread do GS depois de tudo que ja foi enfileirado, e espera.
    void call(const std::function<void()> &fn) const;

    std::unique_ptr<GSRasterBackend> m_inner;

    // So a thread do GS mexe nestes. Present repetido sem nada desenhado desde o ultimo (o host
    // apresenta a cada vsync, o jogo desenha menos quadros) devolve o quadro anterior.
    bool m_dirty = true;
    bool m_hasLastFrame = false;
    GSPresentationRequest m_lastRequest{};
    PresentationFrame m_lastFrame{};
    PresentationFrame presentOnWorker(const GSPresentationRequest &request);

    // Present sem esperar a fila (PS2_GS_PRESENT_SYNC=1 volta a esperar): o host poe o pedido na fila e leva o ultimo
    // quadro que a thread do GS terminou. Antes a janela parava ate a fila inteira andar (ate 128 blocos) e perdia
    // atualizacoes do monitor: o UN5 a 25 fps parecia pular quadros.
    std::mutex m_presentMutex;
    std::condition_variable m_presentCv;
    GSPresentationRequest m_presentRequest{};
    PresentationFrame m_presentedFrame{};
    bool m_presentQueued = false;
    bool m_hasPresented = false;
    uint64_t m_presentReqSerial = 0;  // pedidos do host
    uint64_t m_presentDoneSerial = 0; // ultimo pedido que a thread do GS atendeu
    std::atomic<std::thread::id> m_presentThread{};
    std::atomic<bool> m_vsyncPresents{false}; // o EE ja pede o present no vsync

    // Bloco sendo preenchido por quem chama (protegido por m_pendingMutex).
    mutable std::mutex m_pendingMutex;
    std::unique_ptr<Block> m_pending;

    // Fila para a thread do GS.
    mutable std::mutex m_queueMutex;
    mutable std::condition_variable m_queueCv;   // tem bloco novo
    mutable std::condition_variable m_spaceCv;   // fila abaixo do limite
    mutable std::condition_variable m_doneCv;    // uma chamada terminou
    std::deque<std::unique_ptr<Block>> m_queue;
    std::vector<std::unique_ptr<Block>> m_free;
    std::atomic<bool> m_workerIdle{true};

    std::thread m_worker;
};

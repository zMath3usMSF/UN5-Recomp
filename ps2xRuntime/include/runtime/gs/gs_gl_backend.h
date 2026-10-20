#pragma once

// Backend da GS que desenha com OpenGL 3.3 (padrao; PS2_GS_RENDERER=cpu volta para o rasterizador de CPU).
//
// A VRAM continua na CPU, dentro de um GSCpuBackend: transferencias, CLUT, leituras da VRAM e a montagem
// da imagem do Present usam o codigo de sempre. So as primitivas vao para a GPU. Cada FRAME/ZBUF vira uma
// textura de GPU; ela so e copiada para a VRAM quando alguem precisa ler aquela memoria (Present, textura
// em formato que a GPU nao le direto, transferencia por cima). Texturas lidas da VRAM sao decodificadas pelo
// proprio GSCpuBackend (mesmo resultado do rasterizador de CPU) e guardadas num cache por conteudo.
//
// O contexto OpenGL e criado na primeira chamada, na thread que usa o backend (a thread da GS do
// GSThreadedBackend), numa janela invisivel propria. Se nao der, tudo vai para o GSCpuBackend.

#include "runtime/gs/gs_backend.h"

#include <memory>

class GSCpuBackend;

class GSGLBackend final : public GSRasterBackend
{
public:
    explicit GSGLBackend(std::unique_ptr<GSCpuBackend> memory);
    ~GSGLBackend() override;

    // Ligado por padrao; PS2_GS_RENDERER=cpu (ou sw) desliga.
    static bool EnabledByEnvironment();

    void Initialize(uint8_t *vram, uint32_t vramSize) override;
    void Reset() override;

    void Submit(const GSPrimitiveBatch &batch) override;
    void SubmitMany(const GSPrimitiveBatch *batches, size_t count) override;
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

    struct Impl;

private:
    std::unique_ptr<GSCpuBackend> m_memory;
    std::unique_ptr<Impl> m_impl;
};

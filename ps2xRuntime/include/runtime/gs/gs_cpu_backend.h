#pragma once

#include "runtime/gs/gs_backend.h"
#include "runtime/gs/gs_texture_page_cache.h"

#include <array>
#include <mutex>
#include <vector>

// Estado de amostragem de textura decodificado uma vez por primitiva (ver PrepareSampler).
struct GSTexSampler
{
    int texW = 1;
    int texH = 1;
    float texWf = 1.0f;
    float texHf = 1.0f;
    uint8_t wrapU = 0;
    uint8_t wrapV = 0;
    uint16_t minU = 0;
    uint16_t maxU = 0;
    uint16_t minV = 0;
    uint16_t maxV = 0;
    uint8_t psm = 0;
    uint8_t kind = 0;
    uint32_t tbp = 0;
    uint32_t tbw = 0;
    bool fst = false;
    bool linear = false;
    GSTexaReg texa{};
    const uint32_t *palette = nullptr;
    const uint16_t *indexTable = nullptr;
};

// Estado de escrita de pixel (scissor, fog, fb/Z, testes, blend) decodificado uma vez por
// primitiva (ver PreparePixelPipe), em vez de em cada pixel.
struct GSPixelPipe
{
    int scissorX0 = 0;
    int scissorX1 = 0;
    int scissorY0 = 0;
    int scissorY1 = 0;
    uint32_t fbp = 0;
    uint32_t fbw = 1;
    uint32_t fpsm = 0;
    uint32_t zbp = 0;
    uint32_t zpsm = 0;
    uint32_t fbmsk = 0;
    uint64_t test = 0;
    bool fge = false;
    bool fb16 = false;
    bool fb32 = false;
    bool z32 = false;
    bool zTestEnabled = false;
    bool dateNeedsRead = false;
    bool abe = false;
    bool pabe = false;
    bool fbaOr = false;
    bool zmask = false;
    uint8_t ztestMethod = 1;
    uint8_t asel = 0;
    uint8_t bsel = 0;
    uint8_t csel = 0;
    uint8_t dsel = 0;
    uint8_t fix = 0;
    uint8_t fogR = 0;
    uint8_t fogG = 0;
    uint8_t fogB = 0;
};

class GSCpuBackend final : public GSRasterBackend
{
public:
    GSCpuBackend();

    void Initialize(uint8_t *vram, uint32_t vramSize) override;
    void Reset() override;

    void Submit(const GSPrimitiveBatch &batch) override;
    // Varias primitivas seguidas: desenhadas por faixas de linhas em todas as threads do pool.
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

    // Ligado quando so uma thread usa o backend (GSThreadedBackend): o Present converte direto
    // da VRAM em vez de tirar uma copia de 4 MB para nao segurar o lock de quem desenha.
    void SetPresentInPlace(bool inPlace) { m_presentInPlace = inPlace; }

    // Para o backend OpenGL (gs_gl_backend.cpp): a VRAM continua aqui e a GPU so desenha.
    // Textura inteira (w x h texels a partir de 0,0, sem wrap) em RGBA8888, como o rasterizador a le.
    void DecodeTextureRgba(const GSDrawState &state, uint32_t w, uint32_t h, uint32_t *out);
    // Retangulo da VRAM no formato psm (valores crus, como ReadVram/WriteVram), com um lock so.
    void ReadVramRect(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x0, uint32_t y0, uint32_t w, uint32_t h, uint32_t *out) const;
    void WriteVramRect(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x0, uint32_t y0, uint32_t w, uint32_t h, const uint32_t *in);
    // CLUT carregada (512 entradas de 16 bits, como no buffer da GS).
    const std::array<uint16_t, 512> &ClutBuffer() const { return m_clut; }

private:
    bool m_presentInPlace = false;
    uint64_t m_paletteEpoch = 0; // muda quando a CLUT e recarregada (cache de paleta por thread)
    uint64_t m_workSerial = 0; // muda a cada desenho/upload/copia (ver [GS fps] no Present)
    void ResetUnlocked();
    void LoadClutUnlocked(const GSTex0Reg &tex0, const GSTexClutReg &texclut);
    uint32_t ReadVramUnlocked(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const;
    uint32_t ReadTextureVramUnlocked(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y);
    void WriteVramUnlocked(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value);

    void DrawPrimitive(const GSPrimitiveBatch &batch);
    void DrawSprite(const GSPrimitiveBatch &batch);
    void DrawTriangle(const GSPrimitiveBatch &batch);
    void DrawLine(const GSPrimitiveBatch &batch);
    void WritePixel(const GSDrawState &state, int x, int y, int z, uint8_t r, uint8_t g, uint8_t b, uint8_t a, uint8_t fog);
    void PreparePixelPipe(const GSDrawState &state, GSPixelPipe &out) const;
    bool EarlyZPass(const GSPixelPipe &pipe, int x, int y, uint32_t z) const;
    void WritePixel(const GSPixelPipe &pipe, int x, int y, int z, uint8_t r, uint8_t g, uint8_t b, uint8_t a, uint8_t fog);
    void PrepareSampler(const GSDrawState &state, GSTexSampler &out);
    uint32_t SampleTexture(const GSTexSampler &sampler, float s, float t, float q, uint16_t u, uint16_t v);
    uint32_t SamplePoint(const GSTexSampler &sampler, int u, int v);
    uint32_t ReadIndexedTexel(const GSTexSampler &sampler, uint32_t u, uint32_t v) const;
    uint32_t LookupCLUT(const GSDrawState &state, uint8_t index, uint8_t cpsm, uint8_t csm, uint8_t csa, uint8_t sourcePsm);

    void PerformLocalToLocalTransfer();
    void PerformLocalToHostTransfer();
    PresentationFrame PresentFromLocalMemory(const GSPresentationRequest &request);
    bool CopyFrameToHostRgba(const GSFrameReg &frame,
                             uint32_t width,
                             uint32_t height,
                             std::vector<uint8_t> &outPixels,
                             bool preserveAlpha,
                             bool useLocalMemoryLayout,
                             bool frameBaseIsPages,
                             uint32_t sourceOriginX,
                             uint32_t sourceOriginY) const;

    using WriteVramFunc = void (*)(uint8_t *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
    using ReadVramFunc = uint32_t (*)(uint8_t *, uint32_t, uint32_t, uint32_t, uint32_t);

    static constexpr size_t kPsmHandlerCount = 1u << 6u;
    mutable std::mutex m_mutex;
    uint8_t *m_vram = nullptr;
    uint32_t m_vramSize = 0;
    std::array<ReadVramFunc, kPsmHandlerCount> m_readVramFuncs{};
    std::array<WriteVramFunc, kPsmHandlerCount> m_writeVramFuncs{};
    std::array<uint16_t, 512> m_clut{};
    std::array<uint32_t, 2> m_clutCbp{};
    GSMem::TexturePageCache m_texturePageCache;
    // Paleta (CLUT ja convertida para RGBA8888 com TEXA) da ultima primitiva indexada.
    // Valida enquanto m_paletteKey bater e a CLUT nao for recarregada.
    std::array<uint32_t, 256> m_palette{};
    uint64_t m_paletteKey = 0;
    bool m_paletteValid = false;

    GSTransferCommand m_transfer{};
    GSTransferSnapshot m_transferState{};
    std::vector<uint8_t> m_localToHostBuffer;
    size_t m_localToHostReadPos = 0;
};

#pragma once
// Backend da GS pelo parallel-gs (Vulkan), portado do branch feature/performance-patch-1 do ran-j.
// Fica em src/lib e nao em include/runtime/gs: os headers de la entram no PCH do jogo e qualquer
// mudanca neles recompila as 763 unidades. Por isso o fluxo cru do GIF e o quadro na GPU passam
// por aqui e nao por novos virtuais no GSRasterBackend/PresentationFrame.

#include "runtime/gs/gs_backend.h"

#include <cstdint>
#include <memory>
#include <vector>

struct GSRegisters;

// O parallel-gs decodifica o GIF sozinho: o frontend so repassa os bytes e os registradores.
class GSRawSink
{
public:
    virtual ~GSRawSink() = default;
    virtual void ProcessGIF(uint32_t path, const uint8_t *data, uint32_t sizeBytes) = 0;
    virtual void WriteRegisterRaw(uint8_t addr, uint64_t value) = 0;
    // Estado de FRAME/SCISSOR/FBA do contexto (o frontend nao acompanha os registradores nesse modo).
    virtual GSContext ContextState(int index) const = 0;
    virtual int ActiveContext() const = 0;
};

// PS2_GS_RENDERER=parallel (ou vulkan) escolhe este backend. Sem PS2X_GS_PARALLEL na build, sempre false.
bool ParallelGSRequested();

// Precisa do contexto OpenGL da janela (chamar depois do InitWindow, na thread da janela).
std::unique_ptr<GSRasterBackend> CreateParallelGSBackend(GSRegisters &registers);

// Quadro da ultima apresentacao, ja lido de volta para a CPU (RGBA8).
struct ParallelGSFrame
{
    std::vector<uint8_t> pixels;
    uint32_t width = 0;
    uint32_t height = 0;
    float aspectRatio = 0.0f;
};
// Entrega o quadro novo se mudou desde `serial` (que e atualizado).
bool ParallelGSTakeFrame(ParallelGSFrame &out, uint64_t &serial);
// Solta o quadro guardado (antes de destruir o backend e o contexto GL).
void ParallelGSDropFrame();

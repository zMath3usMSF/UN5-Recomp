#pragma once

// Rastreio da renderizacao (GIF -> GS e VU1), para achar o que o menu desenha e o que nao e tratado.
//
//   PS2_GS_TRACE=1            liga: resumo por quadro em gs_trace/quadros.txt, linha por segundo no stderr,
//                             lista do que nao e tratado (gs_trace/nao_tratado.txt) e grupos de desenho que
//                             somem/voltam entre quadros (gs_trace/piscadas.txt).
//   F11 (Windows)             grava a imagem da tela (gs_trace/captura_<n>.png) e os proximos
//                             PS2_GS_TRACE_FRAMES quadros (padrao 4) completos em
//                             gs_trace/captura_<n>.txt: pacotes, tags, registradores, primitivas, transferencias
//                             e execucoes do VU1, na ordem em que a GS recebe.
//   PS2_GS_TRACE_AT=80,95.5   o mesmo que o F11, nesses segundos desde o inicio (para o autotest).
//   PS2_GS_TRACE_DIR=<pasta>  muda a pasta de saida (padrao gs_trace).
//
// Desligado custa uma leitura atomica por gancho.

#include <atomic>
#include <string>
#include <cstdint>

struct GSPrimitiveBatch;
struct GSTransferCommand;
struct GSTex0Reg;
struct GSRegisters;

namespace GsTrace
{
    extern std::atomic<int> g_level; // 0 = desligado, 1 = completo, 2 = leve (PS2_GS_TRACE=lite: so durante uma captura)
    extern std::atomic<bool> g_liteBusy; // modo leve: captura pedida ou em curso

    inline bool on()
    {
        const int l = g_level.load(std::memory_order_relaxed);
        return l == 1 || (l == 2 && g_liteBusy.load(std::memory_order_relaxed));
    }

    // Modo leve: olha o F11 (barato, no maximo a cada 50 ms). Chamado pelo frontend a cada pacote.
    void litePoll();
    inline void liteTick()
    {
        if (g_level.load(std::memory_order_relaxed) == 2 && !g_liteBusy.load(std::memory_order_relaxed))
            litePoll();
    }

    // Caminho do pacote: 1 = PATH1 (VU1 XGKICK), 2 = PATH2 (VIF1 DIRECT), 3 = PATH3 (DMA GIF),
    // 4 = PATH3 "nativo" (ps2_memory processa a cadeia direto, sem passar pelo arbitro), -1 = desconhecido.
    constexpr int kPathNative = 4;

    void packetBegin(int path, const uint8_t *data, uint32_t sizeBytes, const GSRegisters *priv);
    void packetEnd();
    void gifTag(uint32_t offset, uint64_t tagLo, uint64_t tagHi);
    void packetTruncated(uint32_t offset, uint32_t sizeBytes, const char *where);
    void reg(uint8_t addr, uint64_t value);
    void unknownReg(uint8_t addr, uint64_t value);
    void prim(const GSPrimitiveBatch &batch);
    void transfer(const GSTransferCommand &command);
    void imageData(uint32_t sizeBytes, const uint8_t *data = nullptr);
    void clutLoad(const GSTex0Reg &tex0);
    void texFlush();

    // Arbitro GIF: o drain mudou a ordem em que os pacotes chegaram (prioridade de caminho).
    void arbiterReordered(uint32_t packets, uint32_t moved);
    void path3Masked(uint32_t sizeBytes);

    // Cadeia de DMA (modo chain) lida de uma vez quando o canal comeca. ended=false: parou no limite de
    // tags do runtime (o resto da lista nao e enviado).
    void dmaChain(uint32_t channelBase, uint32_t startTadr, uint32_t endTadr, uint32_t tags, uint32_t bytes, bool ended);

    // O EE ficou parado esperando a fila da thread da GS esvaziar (a GS nao da conta).
    void gsQueueWait(uint64_t ns);

    // Inicio de uma execucao do VU1 (para separar o tempo do microcodigo do tempo dos pacotes do XGKICK).
    void vu1Begin();

    // Fim de uma execucao do VU1. how: "fim", "ciclos", "parou", "pcfora". jit: 1 = recompilado,
    // 0 = interpretado. ns = tempo de parede (inclui os pacotes do XGKICK processados dentro).
    void vu1Run(uint32_t startPc, uint32_t endPc, uint64_t cycles, uint32_t xgkicks, const char *how,
                int jit, uint64_t hash, uint64_t ns, uint32_t top, uint32_t itop);

    // Algo que a emulacao nao trata (ou trata pela metade). Agregado por chave; a primeira vez vai ao stderr.
    void note(const char *key, const char *fmt, ...);

    // Uma captura acabou de comecar (F11 ou PS2_GS_TRACE_AT): devolve o caminho da imagem da tela que vai junto
    // (gs_trace/captura_N.png) uma vez; quem mostra o quadro grava.
    bool takeShot(std::string &path);
}

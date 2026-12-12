#pragma once
// OSD de estatisticas (F3 / F1 > Video > Mostrar estatisticas), no estilo do PCSX2: ps2_osd.cpp desenha; o backend
// GL (gs_gl_backend.cpp) e o flip do jogo (ps2_runtime.cpp) alimentam os contadores daqui. Header local: so esses
// arquivos o incluem.
#include <atomic>
#include <cstdint>

class PS2Runtime;

// itens do OSD (os mesmos do PCSX2 que fazem sentido no recomp); gravados como osd_<nome> no .ini
enum Ps2OsdItem
{
    kOsdSpeed,      // velocidade (VPS em relacao ao modo de video)
    kOsdFps,        // quadros do jogo por segundo
    kOsdVps,        // vsyncs por segundo (e a media)
    kOsdResolution, // resolucao interna e modo de video
    kOsdGsStats,    // desenhos, vertices, subidas... por quadro e tempos de quadro
    kOsdCpu,        // uso de CPU por thread (EE, GS, VU1, GIF, janela)
    kOsdGpu,        // uso da GPU (consultas de tempo do OpenGL)
    kOsdIndicators, // pausa
    kOsdGpuDebug,   // memoria de texturas/alvos da GS
    kOsdGpuPipe,    // invocacoes de vertex/pixel shader
    kOsdShaders,    // aviso de compilacao de shaders
    kOsdHardware,   // nome da CPU e da GPU
    kOsdVersion,    // versao do recomp
    kOsdSettings,   // linha de configuracoes (canto de baixo)
    kOsdFixes,      // patches ativos do jogo
    kOsdInputs,     // botoes apertados
    kOsdTexReplace, // texturas HD
    kOsdItemCount
};

extern std::atomic<bool> g_ps2ShowFps;                // chave geral (F3), gravada como show_fps
extern std::atomic<bool> g_ps2OsdItems[kOsdItemCount]; // ps2_osd.cpp
const char *ps2OsdItemKey(int item);                   // nome no .ini (sem o osd_)
const char *ps2OsdItemLabel(int item);                 // texto da caixa no F1

// contadores somados desde o inicio (o OSD tira a diferenca a cada meio segundo)
struct Ps2OsdGsCounters
{
    std::atomic<uint64_t> presents{0}, batches{0}, draws{0}, verts{0}, uploads{0}, uploadBytes{0}, newTex{0},
        downloads{0}, copies{0}, shaderCompiles{0};
    std::atomic<uint64_t> gpuNs{0}, gpuFrames{0}, pipeFrames{0}, vsInv{0}, psInv{0};
    std::atomic<uint64_t> texBytes{0}, targetBytes{0}, texCount{0}, targetCount{0};
    std::atomic<bool> gpuTiming{false}, pipeStats{false}; // o backend conseguiu medir
};
Ps2OsdGsCounters &ps2OsdGs();
bool ps2OsdWantGpu();  // o OSD mostra GPU ou pipeline: o backend abre as consultas
bool ps2OsdWantPipe();

// thread da GS vai esperar por trabalho: o backend GL fecha a consulta de tempo aberta (senao a espera conta como GPU
// ocupada); o backend registra a funcao em g_ps2OsdGsIdleFn
extern std::atomic<void (*)()> g_ps2OsdGsIdleFn;
void ps2OsdGsIdle();
void ps2OsdNoteFrame(); // flip do jogo: tempos de quadro (min/med/max)
void ps2OsdDraw(PS2Runtime *rt, int presentW, int presentH, bool paused);

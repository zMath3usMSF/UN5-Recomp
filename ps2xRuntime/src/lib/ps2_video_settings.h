#pragma once

// Configuracoes de video do host: janela "Configuracoes" no F1 (ps2_debug_panel.cpp), gravadas em
// <pasta do ELF>/ps2recomp_settings.ini (ps2_runtime.cpp). Tudo vale na hora: a apresentacao na janela le
// aspect/linearFilter a cada quadro e o backend OpenGL confere renderScale a cada present.

#include <atomic>

enum Ps2DisplayAspect : int
{
    kPs2Aspect4x3 = 0,   // como numa TV: a imagem do PS2 em 4:3, com faixas pretas
    kPs2Aspect16x9 = 1,  // esticada para 16:9
    kPs2AspectStretch = 2 // preenche a janela inteira
};

constexpr int kPs2MaxRenderScale = 12;

struct Ps2VideoSettings
{
    std::atomic<int> aspect{kPs2Aspect4x3};
    std::atomic<bool> linearFilter{true}; // filtro bilinear ao ampliar a imagem na janela
    std::atomic<int> renderScale{1};      // resolucao interna do backend OpenGL (1 = nativa, ate kPs2MaxRenderScale)
    // escrito pelo backend OpenGL: a escala em uso e a maior que esta maquina aceita (1 sem contexto compartilhado)
    std::atomic<int> activeScale{1};
    std::atomic<int> maxScale{kPs2MaxRenderScale};
    // ritmo de quadros no jogo (30, 60 ou 120), so no modo NTSC (src/runner/un5_fps.cpp); activeFps = o que vale agora
    // (25 nos Ultimate Jutsu, 60 nos menus)
    std::atomic<int> fps{30};
    std::atomic<int> activeFps{0};
    // Ultimate Jutsu no ritmo escolhido com o stream interpolado (un5_fps.cpp); desligado = 25 fps como no PAL.
    // Vale a partir do proximo UJ.
    std::atomic<bool> ujInterp{true};
};

// EeScheduler.cpp: 2 = NTSC forcado (PS2_VIDEO_MODE=NTSC), 3 = PAL, 0 = o que o jogo pedir.
uint32_t ps2ForcedVideoMode();

// Carrega o arquivo na primeira chamada.
Ps2VideoSettings &ps2VideoSettings();
// Grava o arquivo; devolve o caminho (vazio se falhou).
const char *ps2VideoSettingsSave();

// Resolucao interna maior que a nativa: o quadro vai do backend OpenGL (thread da GS) direto para a janela, numa
// textura de um contexto que divide os objetos com o do raylib (gs_gl_backend.cpp).
// Thread principal, logo depois do InitWindow: cria o contexto da GS dividido com o da janela.
void ps2GpuPresentInitHost();
// Thread principal, antes de desenhar: o ultimo quadro da GPU (textura OpenGL e tamanho); false = usa a imagem da CPU.
// Frame pacing (ps2_host_win.cpp). The GS thread notes each finished vsync picture; the window waits for a new one.
struct Ps2PaceStat // intervals in ms, printed every 5 s with PS2_PACELOG=1
{
    void note(double ms, double want);
    void print(const char *name);
    int n = 0, late = 0; // late: more than a quarter of the wanted interval off
    double sum = 0.0, sum2 = 0.0, max = 0.0;
};
void ps2PictureDone();                                      // GS thread
unsigned long long ps2WaitPicture(unsigned long long last, double timeoutMs, double *ageMs); // newest picture's number
// Fullscreen: puts the monitor in a refresh rate that is a multiple of the game's (60 fps shown at 100 Hz stays 1 or 2
// refreshes, unevenly). hwnd = null gives the desktop's mode back. Returns the refresh rate in use.
int ps2MatchRefresh(void *hwnd, int gameHz, bool change);
bool ps2GpuPresentAcquire(unsigned &tex, int &width, int &height);
// Thread principal, depois do EndDrawing, se o Acquire deu certo.
void ps2GpuPresentRelease();

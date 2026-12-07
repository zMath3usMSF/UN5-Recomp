#pragma once

// Texturas HD no formato do PCSX2 (GSTextureReplacements): os mesmos nomes de arquivo
// (<hash>[-<hash da CLUT>][-r<L>x<A>]-<bits>.png/.dds) e o mesmo hash XXH3 dos blocos da VRAM, para os pacotes
// feitos para o PCSX2 servirem sem conversao. Pasta: <pasta do ELF>/textures/<serial>/ (replacements/ e dumps/),
// ou PS2_TEXTURES_DIR=<raiz com as pastas por serial>; o serial sai do nome do ELF (SLES_556.05 -> SLES-55605).
// So o backend OpenGL usa (gs_gl_backend.cpp, decodedTextureSlow); ligado na janela do F1.

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

struct Ps2TexReplaceSettings
{
    std::atomic<bool> replace{true}; // usa as texturas da pasta replacements
    std::atomic<bool> dump{false};   // grava as texturas originais em dumps/ com o nome do PCSX2
    std::atomic<uint32_t> gen{0};    // muda quando algo acima muda ou o pacote e relido: o backend refaz o cache
};
Ps2TexReplaceSettings &ps2TexReplaceSettings();

namespace ps2texrep
{
    // Uma textura decodificada nova do backend OpenGL (nada que veio de um alvo de desenho, como no PCSX2).
    struct Request
    {
        const uint8_t *vram = nullptr;   // 4 MB da GS
        const uint16_t *clut = nullptr;  // 512 entradas (metade baixa em [i], alta em [i + 256]), como o m_clut do PCSX2
        uint32_t tbp0 = 0, tbw = 0, psm = 0, tw = 0, th = 0; // TEX0 (tw/th em log2)
        uint32_t cpsm = 0, csa = 0;
        uint32_t ta0 = 0, ta1 = 0;
        bool aem = false;
        uint64_t clamp = 0, tex1 = 0, miptbp1 = 0, miptbp2 = 0;
        const uint32_t *rgba = nullptr;  // a textura original decodificada (RGBA8), w x h
        uint32_t w = 0, h = 0;
        bool movie = false;              // filme tocando: sem dump (cada quadro seria uma textura nova), como no PCSX2
    };

    // Pronta para subir: w x h = (largura da GS x scale) x (altura x scale).
    struct Ready
    {
        std::vector<uint32_t> px;
        uint32_t w = 0, h = 0;
        int scale = 1;
    };

    // Vale a pena calcular hashes: substituicao ligada com algo no pacote, ou dump ligado.
    bool active();
    // Chaveia o cache do backend tambem pela regiao do CLAMP (o nome do PCSX2 depende dela).
    uint64_t regionKey(uint64_t clamp, uint32_t tw, uint32_t th);
    // Procura a substituicao (e grava o dump). 0 = nenhuma; senao um trabalho que fica pronto numa thread.
    uint64_t submit(const Request &r);
    // 0 = ainda carregando, 1 = pronta (out preenchido, trabalho encerrado), -1 = falhou (encerrado).
    int poll(uint64_t job, Ready &out);
    void cancel(uint64_t job);

    // Janela do F1.
    void rescan();
    size_t indexedCount();
    std::string packDir();
    std::string serial();
    uint64_t replacedCount();
    uint64_t dumpedCount();
}

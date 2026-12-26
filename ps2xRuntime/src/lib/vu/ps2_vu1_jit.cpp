// Recompilador estatico da VU1 (estilo BT3-Recomp): roda os microprogramas compilados por
// tools/gen_vu1.py (vu1_jit_gen.inc) em vez do interpretador, quando a imagem da memoria de
// codigo bate com uma compilada. Ver vu1_jit_ops.h para o modelo (o que difere do interpretador).
//
//   PS2X_VUJIT=0        desliga (tudo no interpretador)
//   PS2X_VUMICRO=1      grava as imagens sem programa compilado em ./vumicro (ou PS2X_VUMICRO=<dir>)
//                       como vumicro_<hash>.bin + .txt (PCs de entrada), entrada do gen_vu1.py
#include "runtime/ps2_vu1.h"
#include "../vif1_lane.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/ps2_memory.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
#include <xmmintrin.h>

#include "vu1_jit_ops.h"

namespace vu1jit
{
    // [diag] PS2X_VU_EXACT_CHECK=1: flags MAC do caminho rapido do exactMac contra as do calculo em double.
    void exactCheckReport(int fast, uint32_t exact)
    {
        static std::atomic<uint64_t> s_n{0}, s_bad{0};
        const uint64_t n = ++s_n;
        if (static_cast<uint32_t>(fast) != exact && ++s_bad <= 20u)
            std::fprintf(stderr, "[vu exato] diferente: rapido 0x%x exato 0x%x\n", static_cast<uint32_t>(fast), exact);
        if ((n & ((1ull << 24) - 1u)) == 0u)
            std::fprintf(stderr, "[vu exato] %llu conferidas, %llu diferentes\n", static_cast<unsigned long long>(n),
                         static_cast<unsigned long long>(s_bad.load()));
    }
}

namespace
{
    struct VU1JitProgram
    {
        uint64_t hash;
        int (*fn)(VU1JitCtx &, uint32_t);
    };

#if __has_include("vu1_jit_gen.inc")
#include "vu1_jit_gen.inc"
#else
    // vu1_jit_gen.inc is generated from the user's own game files (games/un5/vu1_programs.py) and is not
    // committed: without it the program tables are empty and the VU interpreter runs everything.
    static const VU1JitProgram kVu1JitPrograms[] = {{0, nullptr}};
    static const VU1JitProgram kVu0JitPrograms[] = {{0, nullptr}};
#endif

    uint64_t vu1JitHash(const uint8_t *code, uint32_t size)
    {
        // mesmo hash do tools/gen_vu1.py (image_hash)
        uint64_t h = 0xCBF29CE484222325ull;
        for (uint32_t i = 0; i + 8u <= size; i += 8u)
        {
            uint64_t w;
            std::memcpy(&w, code + i, 8);
            h ^= w;
            h *= 0x100000001B3ull;
        }
        h ^= h >> 32;
        return h;
    }

    using VuJitFn = int (*)(VU1JitCtx &, uint32_t);
    // PS2X_VUJIT_ALLOW=<arquivo>: so os hashes listados no arquivo (hex, um por linha) usam o JIT; o resto vai para o
    // interpretador. Para isolar um programa compilado errado sem perder a velocidade dos outros.
    std::unordered_map<uint64_t, VuJitFn> vuJitTable(const VU1JitProgram *programs)
    {
        static const std::unordered_set<uint64_t> s_allow = []
        {
            std::unordered_set<uint64_t> allow;
            if (const char *path = std::getenv("PS2X_VUJIT_ALLOW"))
            {
                std::ifstream in(path);
                std::string line;
                while (std::getline(in, line))
                    if (!line.empty())
                        allow.insert(std::strtoull(line.c_str(), nullptr, 16));
                std::fprintf(stderr, "[vu1jit] PS2X_VUJIT_ALLOW: %zu programas no JIT, o resto no interpretador\n", allow.size());
            }
            return allow;
        }();
        std::unordered_map<uint64_t, VuJitFn> t;
        for (const VU1JitProgram *p = programs; p->fn; ++p)
            if (s_allow.empty() || s_allow.count(p->hash))
                t.emplace(p->hash, p->fn);
        return t;
    }

    // vu0: microprogramas da VU0 (VCALLMS), imagem de 4 KB, tabela separada.
    VuJitFn vu1JitLookup(uint64_t hash, bool vu0)
    {
        static const std::unordered_map<uint64_t, VuJitFn> s_vu1 = vuJitTable(kVu1JitPrograms);
        static const std::unordered_map<uint64_t, VuJitFn> s_vu0 = vuJitTable(kVu0JitPrograms);
        const auto &table = vu0 ? s_vu0 : s_vu1;
        const auto it = table.find(hash);
        return it == table.end() ? nullptr : it->second;
    }

}

// PS2X_VU0CHECK: o executeVU0Microprogram roda o interpretador para comparar com o JIT.
thread_local bool g_vuJitForceOff = false;
// [diag] VU1 todo no interpretador enquanto ligado, de qualquer thread (PS2_UN5_UJ_AB=jit no EeScheduler.cpp: os UJs
// pares do UN5 rodam sem o JIT para comparar as imagens com os impares).
std::atomic<bool> g_vu1JitAbOff{false};

namespace
{
    bool vu1JitEnabled()
    {
        static const bool s_enabled = []
        {
            const char *e = std::getenv("PS2X_VUJIT");
            return !(e && e[0] == '0');
        }();
        return s_enabled;
    }

    const std::string &vu1MicroDir()
    {
        static const std::string s_dir = []
        {
            const char *e = std::getenv("PS2X_VUMICRO");
            if (!e || !e[0] || e[0] == '0')
                return std::string();
            return std::string((e[0] == '1' && e[1] == 0) ? "vumicro" : e);
        }();
        return s_dir;
    }

    std::atomic<uint64_t> g_jitRuns{0};
    std::atomic<uint64_t> g_interpRuns{0};

    void vu1JitNoteMiss(const uint8_t *code, uint32_t size, uint64_t hash, uint32_t pc, bool vu0)
    {
        static std::mutex s_mutex;
        static std::set<std::pair<uint64_t, uint32_t>> s_seen;
        static std::set<uint64_t> s_images;
        std::lock_guard<std::mutex> lock(s_mutex);
        if (!s_seen.insert({hash, pc}).second)
            return;
        const std::string &dir = vu1MicroDir();
        if (s_images.insert(hash).second)
            std::fprintf(stderr, "[vu1jit] programa da %s nao compilado %016llx (pc 0x%x)%s\n", vu0 ? "VU0" : "VU1",
                         static_cast<unsigned long long>(hash), pc, dir.empty() ? "" : ", gravando dump");
        if (dir.empty())
            return;
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        char name[64];
        std::snprintf(name, sizeof(name), vu0 ? "/vu0micro_%016llx" : "/vumicro_%016llx", static_cast<unsigned long long>(hash));
        const std::string base = dir + name;
        if (!std::filesystem::exists(base + ".bin", ec))
        {
            if (std::FILE *f = std::fopen((base + ".bin").c_str(), "wb"))
            {
                std::fwrite(code, 1, size, f);
                std::fclose(f);
            }
        }
        if (std::FILE *f = std::fopen((base + ".txt").c_str(), "a"))
        {
            std::fprintf(f, "%x\n", pc);
            std::fclose(f);
        }
    }

    void vu1JitNoteEntry(uint64_t hash, uint32_t pc, bool vu0)
    {
        static std::mutex s_mutex;
        static std::set<std::pair<uint64_t, uint32_t>> s_seen;
        std::lock_guard<std::mutex> lock(s_mutex);
        if (!s_seen.insert({hash, pc}).second)
            return;
        const std::string &dir = vu1MicroDir();
        std::fprintf(stderr, "[vu1jit] entrada nova 0x%x no programa %016llx da %s: interpretador%s\n", pc,
                     static_cast<unsigned long long>(hash), vu0 ? "VU0" : "VU1", dir.empty() ? "" : " (anotada no .txt, regenerar)");
        if (dir.empty())
            return;
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        char name[64];
        std::snprintf(name, sizeof(name), vu0 ? "/vu0micro_%016llx.txt" : "/vumicro_%016llx.txt", static_cast<unsigned long long>(hash));
        if (std::FILE *f = std::fopen((dir + name).c_str(), "a"))
        {
            std::fprintf(f, "%x\n", pc);
            std::fclose(f);
        }
    }

    constexpr uint8_t laneBit(uint32_t component) { return static_cast<uint8_t>(8u >> component); }
}

// XGKICK do JIT no ritmo do PATH1. O hardware le o pacote da memoria da VU enquanto o programa continua (~1 qword a
// cada 2 ciclos, como o progressXgkick do interpretador): o que o programa grava logo depois do XGKICK entra no pacote.
// O programa dos volumes de sombra do UN5 (2bef6b122ab7aac0) da XGKICK nas tampas e so depois grava os A+D do pacote;
// copiando tudo na hora iam os restos do pacote anterior (vertices lidos como A+D: XYOFFSET_1/DISPFB com lixo, quadro
// so com o cenario no UJ). O codigo gerado passa o ciclo (g_vu1JitXgCyc): antes de cada escrita na memoria com um
// XGKICK em curso sai o que o PATH1 ja teria lido (kXgkickCatchUp); o resto, no proximo XGKICK (o hardware espera o
// anterior) ou no fim do programa (kXgkickFinish). Copia por tag em bloco; as tags passam pelo progressXgkick.
thread_local uint64_t g_vu1JitXgCyc = 0;
thread_local bool g_vu1JitXgActive = false;
thread_local uint32_t g_vu1JitXgLo = 0;
thread_local uint32_t g_vu1JitXgHi = 0;
namespace
{
    thread_local uint64_t s_vu1XgIssueCyc = 0; // ciclo do XGKICK em curso (so a thread da VU1 usa)

    // PS2X_XGKICK_MODE=0: pacote copiado inteiro no XGKICK (como antes); 1 (padrao): no ritmo do PATH1.
    int xgkickMode()
    {
        static const int s_mode = [] { const char *e = std::getenv("PS2X_XGKICK_MODE"); return e ? std::atoi(e) : 1; }();
        return s_mode;
    }

    // Programas com o XGKICK no ritmo do PATH1. Padrao: so o dos volumes de sombra (2bef6b122ab7aac0, grava os A+D do
    // pacote depois do XGKICK: sem o ritmo, quadros so com o cenario no UJ da Kyuubi). Nos outros o pacote sai inteiro
    // na hora: com o ritmo em todos, as particulas (chakra, poeira de corrida) ficavam erradas mesmo com os pacotes
    // iguais aos da memoria do XGKICK (PS2X_XGKICK_CHECK=1). PS2X_XGKICK_PACED=all (todos) ou lista de hashes.
    // Imagens com a rotina dos volumes de sombra (0x700-0xa00 iguais as de 2bef6b122ab7aac0): o UN5 tem dezenas, a
    // mesma imagem com patches de efeito em outras faixas (UJ da Hinata: 158b4a02480727fe). Sem o ritmo, as sobras de
    // vertices do pacote saiam como A+D e uma caiu no PABE (cenario preto e efeitos brancos ate reiniciar).
    std::mutex s_shadowMutex;
    std::unordered_set<uint64_t> s_shadowFamily;
    void noteShadowFamily(const uint8_t *code, uint32_t codeSize, uint64_t hash)
    {
        if (!code || codeSize < 0xA00u)
            return;
        uint64_t h = 0xcbf29ce484222325ull;
        for (uint32_t i = 0x700u; i < 0xA00u; ++i)
            h = (h ^ code[i]) * 0x100000001b3ull;
        if (h != 0x6993611d00c6dc9bull)
            return;
        std::lock_guard<std::mutex> lock(s_shadowMutex);
        if (s_shadowFamily.insert(hash).second && hash != 0x2bef6b122ab7aac0ull)
            std::fprintf(stderr, "[vu1jit] %016llx tem a rotina da sombra: XGKICK no ritmo do PATH1\n", static_cast<unsigned long long>(hash));
    }

    bool xgkickPaced(uint64_t hash)
    {
        static const std::vector<uint64_t> s_list = []
        {
            std::vector<uint64_t> v;
            const char *e = std::getenv("PS2X_XGKICK_PACED");
            if (!e)
                return std::vector<uint64_t>{0x2bef6b122ab7aac0ull, ~1ull}; // ~1 = familia da sombra
            if (std::strcmp(e, "all") == 0)
                return std::vector<uint64_t>{~0ull};
            for (const char *p = e; *p;)
            {
                v.push_back(std::strtoull(p, nullptr, 16));
                const char *c = std::strchr(p, ',');
                if (!c)
                    break;
                p = c + 1;
            }
            return v;
        }();
        for (uint64_t h : s_list)
        {
            if (h == hash || h == ~0ull)
                return true;
            if (h == ~1ull)
            {
                std::lock_guard<std::mutex> lock(s_shadowMutex);
                if (s_shadowFamily.count(hash))
                    return true;
            }
        }
        return false;
    }

    // PS2X_XGKICK_CPQ=N: ciclos do PATH1 por qword (padrao 1).
    uint64_t xgkickCyclesPerQword()
    {
        static const uint64_t s_cpq = []
        {
            const char *e = std::getenv("PS2X_XGKICK_CPQ");
            const int v = e ? std::atoi(e) : 1;
            std::fprintf(stderr, "[vu1jit] XGKICK no ritmo do PATH1: modo %d, %d ciclo(s) por qword\n", xgkickMode(), v < 1 ? 1 : v);
            return static_cast<uint64_t>(v < 1 ? 1 : v);
        }();
        return s_cpq;
    }

    // [diag] PS2X_XGKICK_CHECK=1: guarda a memoria da VU no XGKICK e compara com o que o ritmo do PATH1 copia depois;
    // na diferenca, programa, endereco do XGKICK, deslocamento e ciclos (o que mudou o pacote sem passar pelo storeMem).
    bool xgCheckOn()
    {
        static const bool s_on = [] { const char *e = std::getenv("PS2X_XGKICK_CHECK"); return e && e[0] == '1'; }();
        return s_on;
    }
    // [diag] Pacote copiado inteiro no XGKICK com A+D para registrador inexistente (sobras de vertices: o programa grava
    // o pacote depois do XGKICK e precisa do ritmo do PATH1, PS2X_XGKICK_PACED). Hash e endereco no stderr, poucas vezes
    // por programa. No UN5 um A+D desses caiu no PABE (0x49) e deixou o cenario preto depois de um UJ.
    void checkKickedPacket(const uint8_t *vu, uint32_t size, uint32_t addr, uint64_t hash)
    {
        if (size == 0u || (size & 15u) != 0u)
            return;
        static thread_local std::unordered_map<uint64_t, uint32_t> s_logged;
        auto qw = [&](uint32_t a, uint64_t &lo, uint64_t &hi)
        {
            const uint32_t o = a % size;
            std::memcpy(&lo, vu + o, 8);
            std::memcpy(&hi, vu + o + 8, 8);
        };
        uint32_t a = addr;
        for (uint32_t tags = 0; tags < 64u; ++tags)
        {
            uint64_t lo = 0, hi = 0;
            qw(a, lo, hi);
            const uint32_t nloop = static_cast<uint32_t>(lo & 0x7FFFu);
            const bool eop = ((lo >> 15) & 1u) != 0u;
            const uint32_t flg = static_cast<uint32_t>((lo >> 58) & 3u);
            uint32_t nreg = static_cast<uint32_t>((lo >> 60) & 0xFu);
            if (nreg == 0u)
                nreg = 16u;
            a += 16u;
            if (flg == 0u)
            {
                for (uint32_t i = 0; i < nloop * nreg && i < 4096u; ++i, a += 16u)
                {
                    if (((hi >> ((i % nreg) * 4u)) & 0xFu) != 0xEu)
                        continue;
                    uint64_t dlo = 0, dhi = 0;
                    qw(a, dlo, dhi);
                    const uint32_t reg = static_cast<uint32_t>(dhi & 0xFFu);
                    if (reg > 0x63u && reg != 0x7Fu)
                    {
                        uint32_t &n = s_logged[hash];
                        if (n < 3u)
                        {
                            ++n;
                            std::fprintf(stderr, "[vu1jit] XGKICK de %016llx em %u (qword) com A+D para o registrador inexistente 0x%02x no "
                                                 "qword %u: o programa grava o pacote depois do XGKICK? (PS2X_XGKICK_PACED)\n",
                                         static_cast<unsigned long long>(hash), addr / 16u, reg, (a - addr) / 16u);
                        }
                        return;
                    }
                }
            }
            else if (flg == 1u)
                a += ((nloop * nreg + 1u) / 2u) * 16u;
            else
                a += nloop * 16u;
            if (eop)
                return;
        }
    }

    std::vector<uint8_t> s_xgSnap;
    uint32_t s_xgSnapSrc = 0;
    bool s_xgSnapValid = false;
    uint64_t s_xgSnapHash = 0;
    uint32_t s_xgDiffs = 0;
    std::unordered_map<uint64_t, uint32_t> s_xgDiffByProg;
    std::chrono::steady_clock::time_point s_xgDiffT0 = std::chrono::steady_clock::now();

    // [diag] escritas do programa no que o PATH1 ainda nao leu do pacote em curso, por programa, a cada 5 s no stderr
    // (os programas que dependem do ritmo do XGKICK).
    thread_local std::unordered_map<uint64_t, uint32_t> s_xgHits;
    thread_local std::chrono::steady_clock::time_point s_xgHitsT0 = std::chrono::steady_clock::now();
    void noteXgHit(uint64_t hash)
    {
        ++s_xgHits[hash];
        const auto now = std::chrono::steady_clock::now();
        if (std::chrono::duration<double>(now - s_xgHitsT0).count() < 5.0)
            return;
        std::vector<std::pair<uint32_t, uint64_t>> v;
        for (const auto &kv : s_xgHits)
            v.emplace_back(kv.second, kv.first);
        std::sort(v.rbegin(), v.rend());
        std::fprintf(stderr, "[vu1jit] escritas em pacote do XGKICK em curso (5 s):");
        for (size_t i = 0; i < v.size() && i < 8u; ++i)
            std::fprintf(stderr, " %016llx=%u", static_cast<unsigned long long>(v[i].second), v[i].first);
        std::fprintf(stderr, "\n");
        s_xgHits.clear();
        s_xgHitsT0 = now;
    }
}

void VU1Interpreter::jitXgkick(uint32_t qwordAddress)
{
    const uint32_t size = m_activeVuDataSize;
    // copia ate limit bytes do pacote (ou ate o fim dele)
    auto copyUpTo = [&](uint32_t limit)
    {
        for (uint32_t guard = 0; m_xgkick.active && m_xgkick.copiedBytes < limit && guard < 0x40000u; ++guard)
        {
            if (m_xgkick.currentTagEnd == 0u || size == 0u || (size & 15u) != 0u)
            {
                // um qword (a tag, ou tudo se a memoria for estranha) pelo caminho do interpretador
                m_xgkick.cycleCredit = 1u;
                progressXgkick();
                continue;
            }
            const uint32_t end = std::min(limit, m_xgkick.currentTagEnd);
            uint32_t bytes = end > m_xgkick.copiedBytes ? end - m_xgkick.copiedBytes : 0u;
            uint32_t src = (m_xgkick.sourceAddress + m_xgkick.copiedBytes) % size;
            uint8_t *dst = m_xgkick.packet.data() + m_xgkick.copiedBytes;
            if (xgCheckOn() && s_xgSnapValid && s_xgSnap.size() == size)
            {
                for (uint32_t i = 0; i < bytes; i += 16u)
                {
                    const uint32_t a = (src + i) % size;
                    if (std::memcmp(s_xgSnap.data() + a, m_activeVuData + a, std::min<uint32_t>(16u, bytes - i)) != 0)
                    {
                        ++s_xgDiffByProg[s_xgSnapHash];
                        if (s_xgDiffs++ < 40u)
                            std::fprintf(stderr, "[vu1jit] XGKICK %016llx em 0x%x: qword +%u (0x%x) mudou depois do XGKICK, copia no ciclo %llu (XGKICK %llu)\n",
                                         static_cast<unsigned long long>(s_xgSnapHash), s_xgSnapSrc / 16u,
                                         (m_xgkick.copiedBytes + i) / 16u, a / 16u, static_cast<unsigned long long>(g_vu1JitXgCyc),
                                         static_cast<unsigned long long>(s_vu1XgIssueCyc));
                        break;
                    }
                }
                const auto now = std::chrono::steady_clock::now();
                if (std::chrono::duration<double>(now - s_xgDiffT0).count() >= 5.0 && !s_xgDiffByProg.empty())
                {
                    std::fprintf(stderr, "[vu1jit] pacotes do XGKICK diferentes da memoria do XGKICK (5 s):");
                    for (const auto &kv : s_xgDiffByProg)
                        std::fprintf(stderr, " %016llx=%u", static_cast<unsigned long long>(kv.first), kv.second);
                    std::fprintf(stderr, "\n");
                    s_xgDiffByProg.clear();
                    s_xgDiffT0 = now;
                }
            }
            while (bytes)
            {
                const uint32_t chunk = std::min(bytes, size - src);
                std::memcpy(dst, m_activeVuData + src, chunk);
                dst += chunk;
                bytes -= chunk;
                src = 0u;
            }
            m_xgkick.copiedBytes = std::max(m_xgkick.copiedBytes, end);
            if (m_xgkick.copiedBytes >= m_xgkick.currentTagEnd)
            {
                if (m_xgkick.currentTagEop)
                    finishXgkick();
                else
                {
                    m_xgkick.currentTagEnd = 0u;
                    m_xgkick.currentTagEop = false;
                }
            }
        }
    };

    // Faixa (bytes da memoria de dados) que o PATH1 ainda vai ler: do que ja foi copiado ate o fim do pacote, achado
    // pelas tags que estao na memoria agora (refeito a cada acompanhamento: uma escrita numa tag la dentro muda o fim).
    // So escritas nela chamam o acompanhamento (antes toda escrita com um XGKICK em curso: ~+30% no microcodigo).
    auto publish = [&]()
    {
        g_vu1JitXgActive = m_xgkick.active;
        g_vu1JitXgLo = g_vu1JitXgHi = 0u;
        if (!m_xgkick.active || size < 16u || (size & 15u) != 0u)
        {
            if (m_xgkick.active)
                g_vu1JitXgHi = size; // memoria estranha: qualquer escrita acompanha
            return;
        }
        uint32_t end = m_xgkick.copiedBytes;
        if (m_xgkick.currentTagEnd != 0u)
            end = m_xgkick.currentTagEnd; // o resto da tag em curso
        if (!(m_xgkick.currentTagEnd != 0u && m_xgkick.currentTagEop))
        {
            for (uint32_t guard = 0; guard < 4096u && end + 16u <= XgkickPipeline::kBufferSize; ++guard)
            {
                uint64_t tagLo = 0;
                std::memcpy(&tagLo, m_activeVuData + (m_xgkick.sourceAddress + end) % size, sizeof(tagLo));
                const uint32_t nloop = static_cast<uint32_t>(tagLo & 0x7FFFu);
                const uint32_t format = static_cast<uint32_t>((tagLo >> 58) & 0x3u);
                uint32_t nreg = static_cast<uint32_t>((tagLo >> 60) & 0xFu);
                if (nreg == 0u)
                    nreg = 16u;
                uint64_t tagBytes = 16u;
                if (format == 0u)
                    tagBytes += static_cast<uint64_t>(nloop) * nreg * 16u;
                else if (format == 1u)
                    tagBytes += ((static_cast<uint64_t>(nloop) * nreg + 1u) & ~1ull) * 8u;
                else
                    tagBytes += static_cast<uint64_t>(nloop) * 16u;
                end = static_cast<uint32_t>(std::min<uint64_t>(end + tagBytes, XgkickPipeline::kBufferSize));
                if (((tagLo >> 15) & 1u) != 0u)
                    break;
            }
        }
        const uint32_t lo = m_xgkick.sourceAddress + m_xgkick.copiedBytes;
        const uint32_t hi = m_xgkick.sourceAddress + end;
        if (hi > size || lo >= size)
        {
            g_vu1JitXgLo = 0u; // da a volta no fim da memoria: tudo
            g_vu1JitXgHi = size;
        }
        else
        {
            g_vu1JitXgLo = lo;
            g_vu1JitXgHi = hi;
        }
    };

    if (qwordAddress == vu1jit::kXgkickCatchUp)
    {
        // o k-esimo qword e lido no ciclo do XGKICK + 1 + k (1 qword por ciclo, o barramento de 128 bits da GIF). Com
        // 2 ciclos por qword (o progressXgkick do interpretador) os programas de particulas do UN5 que gravam o tag e
        // os primeiros qwords do pacote seguinte no mesmo buffer 7-10 pares depois do XGKICK (ISW/SQ vi1+6/+7)
        // entravam no pacote em curso: poeira de corrida e chakra em blocos. A sombra (SQ no qword 2 um par depois)
        // continua entrando.
        const uint64_t c = g_vu1JitXgCyc;
        if (m_xgkick.active)
            noteXgHit(m_jitHash);
        if (m_xgkick.active && c > s_vu1XgIssueCyc)
        {
            // k-esimo qword lido no ciclo do XGKICK + 1 + k*cpq
            const uint64_t qwords = (c - s_vu1XgIssueCyc - 1u) / xgkickCyclesPerQword() + 1u;
            copyUpTo(static_cast<uint32_t>(std::min<uint64_t>(qwords * 16u, XgkickPipeline::kBufferSize)));
        }
        publish();
        return;
    }
    // o anterior sai inteiro (no hardware o XGKICK seguinte espera por ele)
    copyUpTo(~0u);
    if (qwordAddress != vu1jit::kXgkickFinish)
    {
        startXgkick(qwordAddress);
        s_vu1XgIssueCyc = g_vu1JitXgCyc;
        if (xgCheckOn() && size >= 16u)
        {
            s_xgSnap.assign(m_activeVuData, m_activeVuData + size);
            s_xgSnapSrc = m_xgkick.sourceAddress;
            s_xgSnapHash = m_jitHash;
            s_xgSnapValid = true;
        }
        if (xgkickMode() == 0 || xgkickCyclesPerQword() == 0u || !xgkickPaced(m_jitHash))
        {
            if (xgCheckOn()) // percorre o pacote inteiro: ~6% da thread do VIF1 na luta do UN5
                checkKickedPacket(m_activeVuData, size, m_xgkick.sourceAddress, m_jitHash);
            copyUpTo(~0u); // o pacote inteiro agora (modo antigo, ou programa fora da lista do ritmo)
        }
    }
    publish();
}

void VU1Interpreter::jitSlowPair(uint32_t upper, uint32_t lower, uint32_t pc, uint32_t &workClip)
{
    // um XGKICK do JIT em curso termina antes (o par lento pode dar outro XGKICK pelo interpretador)
    if (m_xgkick.active)
        jitXgkick(vu1jit::kXgkickFinish);
    m_state.pc = pc;
    m_workingClip = workClip;
    if ((upper >> 31) & 1u)
    {
        execUpper(upper);
        float immediate;
        std::memcpy(&immediate, &lower, 4);
        m_state.i = normalizeOperand(immediate);
    }
    else
    {
        // O lower ve os valores antigos; o upper ganha se os dois escrevem o mesmo VF.
        const InstructionUsage usage = decodeUpperUsage(upper);
        const uint8_t reg = usage.vfWrite.reg;
        float oldVf[4]{}, newVf[4]{};
        if (reg != 0u)
            std::memcpy(oldVf, m_state.vf[reg], sizeof(oldVf));
        execUpper(upper);
        if (reg != 0u)
        {
            std::memcpy(newVf, m_state.vf[reg], sizeof(newVf));
            std::memcpy(m_state.vf[reg], oldVf, sizeof(oldVf));
        }
        execLower(lower, m_activeVuData, m_activeVuDataSize, *m_activeGs, m_activeMemory, upper);
        if (reg != 0u)
        {
            for (uint32_t c = 0; c < 4u; ++c)
                if (usage.vfWrite.lanes & laneBit(c))
                    m_state.vf[reg][c] = newVf[c];
        }
    }
    // Tudo que o par enfileirou (flags, stores, Q, P, clip, XGKICK) vale ja.
    m_cycle += 128u;
    m_state.cycles = m_cycle;
    commitReadyPipelines();
    for (uint32_t guard = 0; m_xgkick.active && guard < 0x20000u; ++guard)
        progressXgkick();
    workClip = m_workingClip;
    m_state.vf[0][0] = 0.0f;
    m_state.vf[0][1] = 0.0f;
    m_state.vf[0][2] = 0.0f;
    m_state.vf[0][3] = 1.0f;
    m_state.vi[0] = 0;
}

// [UN5 diag] ultimo programa da VU1 posto para rodar (hash da imagem, PC de inicio): os pacotes do XGKICK
// estranhos no frontend da GS dizem de onde vieram (gs_frontend.cpp).
uint64_t g_un5Vu1LastHash = 0;
uint32_t g_un5Vu1LastPc = 0;

namespace
{
    // [diag] PS2X_VU1_REC=<file>,<first run>,<count>: the input of compiled VU1 runs (program, budget, registers, data
    // memory), to time and compare generated code outside the game.
    void vu1Record(uint64_t hash, uint64_t budget, const VU1State &st, uint32_t clip, const uint8_t *data, uint32_t size)
    {
        static std::FILE *s_file = nullptr;
        static uint64_t s_from = 0, s_left = 0;
        static const bool s_on = []
        {
            const char *e = std::getenv("PS2X_VU1_REC");
            if (!e || !*e)
                return false;
            std::string path(e);
            unsigned long long from = 0, count = 5000;
            if (const size_t c = path.find(','); c != std::string::npos)
            {
                std::sscanf(path.c_str() + c, ",%llu,%llu", &from, &count);
                path.resize(c);
            }
            s_from = from;
            s_left = count;
            s_file = std::fopen(path.c_str(), "wb");
            return s_file != nullptr;
        }();
        if (!s_on || s_left == 0u || size != 0x4000u)
            return;
        if (s_from != 0u)
        {
            --s_from;
            return;
        }
        const uint32_t pc = st.pc & 0x3FF8u;
        std::fwrite(&hash, 8, 1, s_file);
        std::fwrite(&budget, 8, 1, s_file);
        std::fwrite(&pc, 4, 1, s_file);
        std::fwrite(&clip, 4, 1, s_file);
        std::fwrite(&st, sizeof(st), 1, s_file);
        std::fwrite(data, 1, size, s_file);
        if (--s_left == 0u)
            std::fclose(s_file);
    }
}

int VU1Interpreter::jitTryRun(const uint8_t *vuCode, uint32_t codeSize, uint8_t *vuData, uint32_t dataSize,
                              PS2Memory *memory, uint64_t budgetEnd)
{
    // VU1: 16 KB de microcodigo; VU0 (VCALLMS): 4 KB, programas na tabela kVu0JitPrograms.
    const bool vu0 = m_unit == Unit::VU0;
    if (!vu1JitEnabled() || g_vuJitForceOff || (!vu0 && g_vu1JitAbOff.load(std::memory_order_relaxed)) || !vuCode ||
        codeSize != (vu0 ? 0x1000u : 0x4000u) || !vuData ||
        dataSize < 16u || (dataSize & (dataSize - 1u)) != 0u || m_state.branchPending || m_state.ebit ||
        m_state.haltAfterDelaySlot || m_xgkick.active || m_cycle >= budgetEnd)
        return -1;

    const Vif1Lane *const lane = vu0 ? nullptr : t_vif1Lane; // the second VU1 has a code memory of its own
    const bool tracked = lane ? vuCode == lane->code : memory != nullptr && vuCode == (vu0 ? memory->getVU0Code() : memory->getVU1Code());
    const uint64_t generation = lane && tracked ? lane->codeGen : tracked ? (vu0 ? memory->getVU0CodeGeneration() : memory->getVU1CodeGeneration()) : ~0ull;
    if (!tracked || !m_jitHashValid || m_jitCode != vuCode || m_jitGeneration != generation)
    {
        m_jitHash = vu1JitHash(vuCode, codeSize);
        m_jitFn = vu1JitLookup(m_jitHash, vu0);
        if (!vu0)
            noteShadowFamily(vuCode, codeSize, m_jitHash);
        m_jitCode = vuCode;
        m_jitGeneration = generation;
        m_jitHashValid = tracked;
    }
    if (!vu0 && !lane)
    {
        g_un5Vu1LastHash = m_jitHash;
        g_un5Vu1LastPc = m_state.pc;
    }
    if (!m_jitFn)
    {
        vu1JitNoteMiss(vuCode, codeSize, m_jitHash, m_state.pc, vu0);
        ++g_interpRuns;
        return -1;
    }

    VU1JitCtx J{*this, m_state, vuData, dataSize - 1u, 0u, budgetEnd - m_cycle,
                false, 0.0f, 0u, false, 0.0f, 0u, false, 0u, 0u, m_workingClip, -1, 0};
    if (!vu0)
        vu1Record(m_jitHash, budgetEnd - m_cycle, m_state, m_workingClip, vuData, dataSize);
    // Arredondamento para zero + FTZ/DAZ, como o FMAC da VU.
    const unsigned int savedCsr = _mm_getcsr();
    _mm_setcsr((savedCsr & ~0x6000u) | 0x6000u | 0x8040u);
    int result = m_jitFn(J, m_state.pc & (vu0 ? 0xFF8u : 0x3FF8u));
    _mm_setcsr(savedCsr);
    if (result == vu1jit::kNoEntry)
    {
        // entrada que o gerador nao conhecia: o interpretador continua, e o PC vai para o .txt (regenerar)
        vu1JitNoteEntry(m_jitHash, m_state.pc & (vu0 ? 0xFF8u : 0x3FF8u), vu0);
        result = vu1jit::kBail;
    }
    // XGKICK ainda em curso: o resto do pacote sai agora (se o interpretador continua, segue no ritmo dele)
    if (m_xgkick.active && result != vu1jit::kBail)
        jitXgkick(vu1jit::kXgkickFinish);

    m_workingClip = J.workClip;
    m_cycle += J.cyc;
    m_state.cycles = m_cycle;
    m_state.vf[0][0] = 0.0f;
    m_state.vf[0][1] = 0.0f;
    m_state.vf[0][2] = 0.0f;
    m_state.vf[0][3] = 1.0f;
    m_state.vi[0] = 0;

    const uint64_t runs = ++g_jitRuns;
    if ((runs % 20000u) == 0u)
        std::fprintf(stderr, "[vu1jit] execucoes compiladas=%llu interpretadas=%llu\n",
                     static_cast<unsigned long long>(runs),
                     static_cast<unsigned long long>(g_interpRuns.load()));
    return result;
}

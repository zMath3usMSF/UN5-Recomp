// Recompilador estatico da VU1 (estilo BT3-Recomp): roda os microprogramas compilados por
// tools/gen_vu1.py (vu1_jit_gen.inc) em vez do interpretador, quando a imagem da memoria de
// codigo bate com uma compilada. Ver vu1_jit_ops.h para o modelo (o que difere do interpretador).
//
//   PS2X_VUJIT=0        desliga (tudo no interpretador)
//   PS2X_VUMICRO=1      grava as imagens sem programa compilado em ./vumicro (ou PS2X_VUMICRO=<dir>)
//                       como vumicro_<hash>.bin + .txt (PCs de entrada), entrada do gen_vu1.py
#include "runtime/ps2_vu1.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/ps2_memory.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <xmmintrin.h>

#include "vu1_jit_ops.h"

namespace
{
    struct VU1JitProgram
    {
        uint64_t hash;
        int (*fn)(VU1JitCtx &, uint32_t);
    };

#include "vu1_jit_gen.inc"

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

    int (*vu1JitLookup(uint64_t hash))(VU1JitCtx &, uint32_t)
    {
        static const std::unordered_map<uint64_t, int (*)(VU1JitCtx &, uint32_t)> s_table = []
        {
            std::unordered_map<uint64_t, int (*)(VU1JitCtx &, uint32_t)> t;
            for (const VU1JitProgram *p = kVu1JitPrograms; p->fn; ++p)
                t.emplace(p->hash, p->fn);
            return t;
        }();
        const auto it = s_table.find(hash);
        return it == s_table.end() ? nullptr : it->second;
    }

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

    void vu1JitNoteMiss(const uint8_t *code, uint32_t size, uint64_t hash, uint32_t pc)
    {
        static std::mutex s_mutex;
        static std::set<std::pair<uint64_t, uint32_t>> s_seen;
        static std::set<uint64_t> s_images;
        std::lock_guard<std::mutex> lock(s_mutex);
        if (!s_seen.insert({hash, pc}).second)
            return;
        const std::string &dir = vu1MicroDir();
        if (s_images.insert(hash).second)
            std::fprintf(stderr, "[vu1jit] programa nao compilado %016llx (pc 0x%x)%s\n",
                         static_cast<unsigned long long>(hash), pc, dir.empty() ? "" : ", gravando dump");
        if (dir.empty())
            return;
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        char name[64];
        std::snprintf(name, sizeof(name), "/vumicro_%016llx", static_cast<unsigned long long>(hash));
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

    constexpr uint8_t laneBit(uint32_t component) { return static_cast<uint8_t>(8u >> component); }
}

void VU1Interpreter::jitXgkick(uint32_t qwordAddress)
{
    // Pacote inteiro na hora (o interpretador copia 1 qword a cada 2 ciclos).
    startXgkick(qwordAddress);
    for (uint32_t guard = 0; m_xgkick.active && guard < 0x20000u; ++guard)
        progressXgkick();
}

void VU1Interpreter::jitSlowPair(uint32_t upper, uint32_t lower, uint32_t pc, uint32_t &workClip)
{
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

int VU1Interpreter::jitTryRun(const uint8_t *vuCode, uint32_t codeSize, uint8_t *vuData, uint32_t dataSize,
                              PS2Memory *memory, uint64_t budgetEnd)
{
    if (!vu1JitEnabled() || m_unit != Unit::VU1 || !vuCode || codeSize != 0x4000u || !vuData ||
        dataSize < 16u || (dataSize & (dataSize - 1u)) != 0u || m_state.branchPending || m_state.ebit ||
        m_state.haltAfterDelaySlot || m_xgkick.active || m_cycle >= budgetEnd)
        return -1;

    const bool tracked = memory != nullptr && vuCode == memory->getVU1Code();
    const uint64_t generation = tracked ? memory->getVU1CodeGeneration() : ~0ull;
    if (!tracked || !m_jitHashValid || m_jitCode != vuCode || m_jitGeneration != generation)
    {
        m_jitHash = vu1JitHash(vuCode, codeSize);
        m_jitFn = vu1JitLookup(m_jitHash);
        m_jitCode = vuCode;
        m_jitGeneration = generation;
        m_jitHashValid = tracked;
    }
    if (!m_jitFn)
    {
        vu1JitNoteMiss(vuCode, codeSize, m_jitHash, m_state.pc);
        ++g_interpRuns;
        return -1;
    }

    VU1JitCtx J{*this, m_state, vuData, dataSize - 1u, 0u, budgetEnd - m_cycle,
                false, 0.0f, 0u, false, 0.0f, 0u, false, 0u, 0u, m_workingClip, -1, 0};
    // Arredondamento para zero + FTZ/DAZ, como o FMAC da VU.
    const unsigned int savedCsr = _mm_getcsr();
    _mm_setcsr((savedCsr & ~0x6000u) | 0x6000u | 0x8040u);
    const int result = m_jitFn(J, m_state.pc & 0x3FF8u);
    _mm_setcsr(savedCsr);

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

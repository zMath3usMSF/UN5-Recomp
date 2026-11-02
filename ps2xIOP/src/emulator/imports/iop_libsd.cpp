#include "iop_libsd.h"

#include "../core/iop_cpu.h"
#include "../core/iop_memory.h"
#include "../services/iop_rpc.h"
#include "ps2x/iop/iop_host.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace ps2x::iop::detail
{
    namespace
    {
        constexpr uint32_t kSpuRamSize = 2u * 1024u * 1024u;

        // SPU2 core input block: 256 L samples followed by 256 R samples.
        constexpr uint32_t kBlockBytes = 1024u;
        constexpr uint32_t kBlockFrames = 256u;

        // 36.864 MHz IOP clock / 48 kHz output rate.
        constexpr uint64_t kCyclesPerFrame = 768u;
        constexpr uint64_t kCyclesPerBlock = kCyclesPerFrame * kBlockFrames;

        constexpr uint32_t kMaxBlocksPerService = 4u;


        constexpr uint32_t kTransModeMask = 3u;
        constexpr uint32_t kTransModeWrite = 0u;
        constexpr uint32_t kTransModeRead = 1u;
        constexpr uint32_t kTransModeStop = 2u;
        constexpr uint32_t kTransModeWriteFrom = 3u;
        constexpr uint32_t kBlockLoop = 0x10u;

        // libsd register ids: (entry >> 8) & 0xFF. Core in bit 0, voice in bits 1..5.
        constexpr uint32_t kVpVolL = 0x00u;
        constexpr uint32_t kVpVolR = 0x01u;
        constexpr uint32_t kVpPitch = 0x02u;
        constexpr uint32_t kVpAdsr1 = 0x03u;
        constexpr uint32_t kVpAdsr2 = 0x04u;
        constexpr uint32_t kVpEnvx = 0x05u;
        constexpr uint32_t kVpVolxL = 0x06u;
        constexpr uint32_t kVpVolxR = 0x07u;
        constexpr uint32_t kSKon = 0x15u;
        constexpr uint32_t kSKoff = 0x16u;
        constexpr uint32_t kSEndx = 0x17u;
        constexpr uint32_t kVaSsa = 0x20u;
        constexpr uint32_t kVaLsax = 0x21u;
        constexpr uint32_t kVaNax = 0x22u;

        // sceSdProcBatch commands.
        constexpr uint32_t kBatchSetParam = 0x01u;
        constexpr uint32_t kBatchSetSwitch = 0x02u;
        constexpr uint32_t kBatchSetAddr = 0x03u;
        constexpr uint32_t kBatchSetCore = 0x04u;
        constexpr uint32_t kBatchWriteIop = 0x05u;
        constexpr uint32_t kBatchGetParam = 0x10u;
        constexpr uint32_t kBatchGetSwitch = 0x12u;
        constexpr uint32_t kBatchGetAddr = 0x13u;
        constexpr uint32_t kBatchGetCore = 0x14u;

        uint32_t regId(uint32_t entry) { return (entry >> 8) & 0xFFu; }

        // Fixed-mode voice volume: 15-bit signed value in bits 0..14.
        int32_t fixedVolume(uint16_t reg) { return static_cast<int16_t>(static_cast<uint16_t>(reg << 1)); }
    }

    IopLibSd::IopLibSd(IopHost &host, IopMemory &memory)
        : m_host(host),
          m_memory(memory),
          m_spuRam(kSpuRamSize, 0u),
          m_scratch(kBlockFrames * 2u, 0)
    {
    }

    void IopLibSd::reset()
    {
        m_block = {};
        m_transHandler = {};
        m_voiceTransPending = {};
        m_blocksPlayed = {};
        m_peak = {};
        m_minQueued = {SIZE_MAX, SIZE_MAX};
        m_params.clear();
        m_switches.clear();
        m_addrs.clear();
        m_coreAttrs.clear();
        m_voices = {};
        m_endx[0] = m_endx[1] = 0u;
        m_voicesStarted = false;
        m_voiceNextCycle = 0u;
        m_keyOnCount = 0u;
        std::fill(m_spuRam.begin(), m_spuRam.end(), uint8_t{0});
        m_logCount = 0u;
    }

    bool IopLibSd::dispatchImport(uint16_t ordinal, IopCpuState &cpu, uint64_t currentCycle)
    {
        const uint32_t a0 = cpu.gpr[4];
        const uint32_t a1 = cpu.gpr[5];
        const uint32_t a2 = cpu.gpr[6];
        const uint32_t a3 = cpu.gpr[7];
        const uint32_t core = a0 & 1u;
        auto setV0 = [&](uint32_t value)
        {
            cpu.gpr[2] = value;
        };

        switch (ordinal)
        {
        case 2: // sceSdQuit
        case 4: // sceSdInit
            m_block = {};
            m_voiceTransPending = {};
            m_voices = {};
            m_endx[0] = m_endx[1] = 0u;
            setV0(0u);
            return true;
        case 5: // sceSdSetParam(entry, value)
            setV0(setParam(a0 & 0xFFFFu, a1 & 0xFFFFu));
            return true;
        case 6: // sceSdGetParam(entry)
            setV0(getParam(a0 & 0xFFFFu));
            return true;
        case 7: // sceSdSetSwitch(entry, value)
            setV0(setSwitch(a0 & 0xFFFFu, a1));
            return true;
        case 8: // sceSdGetSwitch(entry)
            setV0(getSwitch(a0 & 0xFFFFu));
            return true;
        case 9: // sceSdSetAddr(entry, value)
            setV0(setAddr(a0 & 0xFFFFu, a1));
            return true;
        case 10: // sceSdGetAddr(entry)
            setV0(getAddr(a0 & 0xFFFFu));
            return true;
        case 11: // sceSdSetCoreAttr(entry, value)
            m_coreAttrs[a0 & 0xFFFFu] = a1 & 0xFFFFu;
            setV0(0u);
            return true;
        case 12: // sceSdGetCoreAttr(entry)
        {
            const auto it = m_coreAttrs.find(a0 & 0xFFFFu);
            setV0(it != m_coreAttrs.end() ? it->second : 0u);
            return true;
        }
        case 13: // sceSdNote2Pitch(center_note, center_fine, note, fine): fine in 1/128 semitone
        {
            const double semitones = static_cast<double>(static_cast<int32_t>(a2 & 0xFFFFu) - static_cast<int32_t>(a0 & 0xFFFFu)) +
                                     static_cast<double>(static_cast<int16_t>(a3 & 0xFFFFu) + static_cast<int32_t>(a1 & 0xFFFFu)) / 128.0;
            const double pitch = 4096.0 * std::pow(2.0, semitones / 12.0);
            setV0(static_cast<uint32_t>(std::clamp(pitch + 0.5, 0.0, 65535.0)));
            return true;
        }
        case 14: // sceSdPitch2Note(center_note, center_fine, pitch) -> (note << 8) | fine
        {
            const uint32_t pitch = std::max(a2 & 0xFFFFu, 1u);
            const double semitones = 12.0 * std::log2(static_cast<double>(pitch) / 4096.0) +
                                     static_cast<double>(a0 & 0xFFFFu) + static_cast<double>(a1 & 0xFFFFu) / 128.0;
            const double clamped = std::clamp(semitones, 0.0, 127.99);
            const uint32_t note = static_cast<uint32_t>(clamped);
            const uint32_t fine = static_cast<uint32_t>((clamped - note) * 128.0);
            setV0((note << 8) | fine);
            return true;
        }
        case 15: // sceSdProcBatch(batch, returns, num)
            setV0(procBatch(a0, a1, a2, 0u, false));
            return true;
        case 16: // sceSdProcBatchEx(batch, returns, num, voice)
            setV0(procBatch(a0, a1, a2, a3, true));
            return true;
        case 17: // sceSdVoiceTrans(chan, mode, iopaddr, spuaddr, size)
        {
            // O DMA da SPU2 anda em blocos de 64 bytes e a libsd real devolve o tamanho arredondado;
            // o sceHSyn_VoiceTrans do modhsyn compara com esse valor (senao "sceHSyn_VoisTrans Error"
            // no SNDBASE ao carregar o SNDDATA.BIN da luta).
            const uint32_t size = (m_memory.read32(cpu.gpr[29] + 16u) + 63u) & ~63u;
            const uint32_t spuAddr = std::min(a3, kSpuRamSize);
            const uint32_t length = std::min(size, kSpuRamSize - spuAddr);
            const uint32_t mode = a1 & kTransModeMask;
            if (mode == kTransModeWrite)
                (void)m_memory.readRam(a2, m_spuRam.data() + spuAddr, length);
            else if (mode == kTransModeRead)
                (void)m_memory.writeRam(a2, m_spuRam.data() + spuAddr, length);
            m_voiceTransPending[core] = true;
            setV0(size);
            return true;
        }
        case 18: // sceSdBlockTrans(chan, mode, iopaddr, size, [startaddr])
        {
            BlockTransfer &block = m_block[core];
            const uint32_t mode = a1 & kTransModeMask;
            if (mode == kTransModeStop)
            {
                // [diag] inicio/parada da transferencia por blocos (musica ADX e vozes AHX passam por ela)
                if (m_blockEvents++ < 200u)
                {
                    char text[160];
                    std::snprintf(text, sizeof(text), "[libsd] BlockTrans core=%u PARA (estava %s, pos=0x%x)", core, block.active ? "tocando" : "parada",
                                  block.position);
                    m_host.log(LogLevel::Info, text);
                }
                block.active = false;
                setV0(0u);
                return true;
            }
            block.active = a3 >= kBlockBytes;
            block.loop = (a1 & kBlockLoop) != 0u;
            block.base = a2;
            block.size = a3 & ~(kBlockBytes - 1u);
            block.position = 0u;
            if (mode == kTransModeWriteFrom && block.size != 0u)
            {
                const uint32_t start = m_memory.read32(cpu.gpr[29] + 16u);
                if (start >= block.base && start < block.base + block.size)
                    block.position = (start - block.base) & ~(kBlockBytes - 1u);
            }
            block.nextCycle = currentCycle;
            if (m_logCount++ < 16u || m_blockEvents++ < 200u)
            {
                char text[160];
                std::snprintf(text, sizeof(text),
                              "[libsd] BlockTrans core=%u mode=0x%x addr=0x%x size=0x%x pos=0x%x",
                              core, a1, a2, a3, block.position);
                m_host.log(LogLevel::Info, text);
            }
            setV0(0u);
            return true;
        }
        case 19: // sceSdVoiceTransStatus(chan, flag)
            setV0(1u);
            return true;
        case 20: // sceSdBlockTransStatus(chan, flag)
        {
            const BlockTransfer &block = m_block[core];
            if (!block.active)
            {
                setV0(0u);
                return true;
            }
            const uint32_t half = block.position >= block.size / 2u ? 1u : 0u;
            setV0((half << 24) | ((block.base + block.position) & 0x00FFFFFFu));
            return true;
        }
        case 21: // sceSdSetTransCallback
        case 22: // sceSdSetIRQCallback
        case 27: // sceSdSetSpu2IntrHandler
            setV0(0u);
            return true;
        case 26: // sceSdSetTransIntrHandler(chan, handler, arg)
        {
            Handler &handler = m_transHandler[core];
            const uint32_t previous = handler.function;
            handler = {a1, a2, cpu.gpr[28]};
            setV0(previous);
            return true;
        }
        case 28: // sceSdGetTransIntrHandlerArgument(chan)
            setV0(m_transHandler[core].argument);
            return true;
        case 29: // sceSdGetSpu2IntrHandlerArgument
            setV0(0u);
            return true;
        case 30: // sceSdStopTrans(chan)
            m_block[core].active = false;
            setV0(0u);
            return true;
        case 23: // sceSdSetEffectAttr
        case 24: // sceSdGetEffectAttr
        case 25: // sceSdClearEffectWorkArea
        case 31: // sceSdCleanEffectWorkArea
        case 32: // sceSdSetEffectMode
        case 33: // sceSdSetEffectModeParams
            setV0(0u);
            return true;
        default:
            return false;
        }
    }

    uint32_t IopLibSd::setParam(uint32_t entry, uint32_t value)
    {
        const uint32_t id = regId(entry);
        if (id > kVpVolxR)
        {
            m_params[entry] = value;
            return 0u;
        }
        Voice &voice = voiceFor(entry);
        switch (id)
        {
        case kVpVolL: voice.volL = static_cast<uint16_t>(value); break;
        case kVpVolR: voice.volR = static_cast<uint16_t>(value); break;
        case kVpPitch: voice.pitch = static_cast<uint16_t>(value); break;
        case kVpAdsr1: voice.adsr1 = static_cast<uint16_t>(value); break;
        case kVpAdsr2: voice.adsr2 = static_cast<uint16_t>(value); break;
        case kVpEnvx: voice.envelope = static_cast<int32_t>(value & 0x7FFFu); break;
        default: break;
        }
        return 0u;
    }

    uint32_t IopLibSd::getParam(uint32_t entry)
    {
        const uint32_t id = regId(entry);
        if (id > kVpVolxR)
        {
            const auto it = m_params.find(entry);
            return it != m_params.end() ? it->second : 0u;
        }
        const Voice &voice = voiceFor(entry);
        switch (id)
        {
        case kVpVolL: return voice.volL;
        case kVpVolR: return voice.volR;
        case kVpPitch: return voice.pitch;
        case kVpAdsr1: return voice.adsr1;
        case kVpAdsr2: return voice.adsr2;
        case kVpEnvx: return static_cast<uint32_t>(voice.envelope);
        case kVpVolxL: return static_cast<uint32_t>(fixedVolume(voice.volL) >> 1) & 0xFFFFu;
        case kVpVolxR: return static_cast<uint32_t>(fixedVolume(voice.volR) >> 1) & 0xFFFFu;
        default: return 0u;
        }
    }

    uint32_t IopLibSd::setSwitch(uint32_t entry, uint32_t value)
    {
        const uint32_t core = entry & 1u;
        switch (regId(entry))
        {
        case kSKon:
            for (uint32_t v = 0; v < 24u; ++v)
                if (value & (1u << v))
                    keyOn(core * 24u + v);
            return 0u;
        case kSKoff:
            for (uint32_t v = 0; v < 24u; ++v)
                if (value & (1u << v))
                    keyOff(core * 24u + v);
            return 0u;
        case kSEndx:
            m_endx[core] &= ~value;
            return 0u;
        default:
            m_switches[entry] = value;
            return 0u;
        }
    }

    uint32_t IopLibSd::getSwitch(uint32_t entry)
    {
        switch (regId(entry))
        {
        case kSKon:
        case kSKoff:
            return 0u;
        case kSEndx:
            return m_endx[entry & 1u] & 0x00FFFFFFu;
        default:
        {
            const auto it = m_switches.find(entry);
            return it != m_switches.end() ? it->second : 0u;
        }
        }
    }

    uint32_t IopLibSd::setAddr(uint32_t entry, uint32_t value)
    {
        const uint32_t id = regId(entry);
        if (id == kVaSsa || id == kVaLsax || id == kVaNax)
        {
            Voice &voice = voiceFor(entry);
            const uint32_t address = value & (kSpuRamSize - 1u) & ~15u;
            if (id == kVaSsa)
            {
                voice.ssa = address;
            }
            else if (id == kVaLsax)
            {
                voice.lsax = address;
                voice.lsaxWritten = true;
                if (voice.active)
                {
                    voice.loopAddr = address;
                    voice.loopManual = true;
                }
            }
            return 0u;
        }
        m_addrs[entry] = value;
        return 0u;
    }

    uint32_t IopLibSd::getAddr(uint32_t entry)
    {
        const uint32_t id = regId(entry);
        if (id == kVaSsa || id == kVaLsax || id == kVaNax)
        {
            const Voice &voice = voiceFor(entry);
            if (id == kVaSsa)
                return voice.ssa;
            if (id == kVaLsax)
                return voice.active ? voice.loopAddr : voice.lsax;
            return voice.blockAddr;
        }
        const auto it = m_addrs.find(entry);
        return it != m_addrs.end() ? it->second : 0u;
    }

    uint32_t IopLibSd::procBatch(uint32_t batch, uint32_t returns, uint32_t count, uint32_t voiceMask, bool extended)
    {
        // struct sceSdBatch { u16 func; u16 entry; u32 value; }
        uint32_t done = 0u;
        auto run = [&](uint32_t func, uint32_t entry, uint32_t value)
        {
            uint32_t result = 0u;
            switch (func)
            {
            case kBatchSetParam: result = setParam(entry, value & 0xFFFFu); break;
            case kBatchSetSwitch: result = setSwitch(entry, value); break;
            case kBatchSetAddr: result = setAddr(entry, value); break;
            case kBatchSetCore: m_coreAttrs[entry] = value & 0xFFFFu; break;
            case kBatchWriteIop: m_memory.write32(value, entry); break;
            case kBatchGetParam: result = getParam(entry); break;
            case kBatchGetSwitch: result = getSwitch(entry); break;
            case kBatchGetAddr: result = getAddr(entry); break;
            case kBatchGetCore:
            {
                const auto it = m_coreAttrs.find(entry);
                result = it != m_coreAttrs.end() ? it->second : 0u;
                break;
            }
            default: break; // EE writes/returns: nothing to do here
            }
            if (returns != 0u)
                m_memory.write32(returns + done * 4u, result);
            ++done;
        };
        for (uint32_t i = 0; i < std::min(count, 0x1000u); ++i)
        {
            const uint32_t word0 = m_memory.read32(batch + i * 8u);
            const uint32_t value = m_memory.read32(batch + i * 8u + 4u);
            const uint32_t func = word0 & 0xFFFFu;
            const uint32_t entry = word0 >> 16;
            const bool perVoice = func == kBatchSetParam || func == kBatchSetAddr || func == kBatchGetParam || func == kBatchGetAddr;
            // ProcBatchEx: voice field 0x1F means "every voice in the mask".
            if (extended && perVoice && (entry & 0x3Eu) == 0x3Eu)
            {
                for (uint32_t v = 0; v < 24u; ++v)
                    if (voiceMask & (1u << v))
                        run(func, (entry & 0xFFC1u) | (v << 1), value);
            }
            else
            {
                run(func, entry, value);
            }
        }
        return done;
    }

    void IopLibSd::keyOn(uint32_t index)
    {
        Voice &voice = m_voices[index];
        voice.active = true;
        voice.phase = Voice::Phase::Attack;
        voice.envelope = 0;
        voice.envCounter = 0u;
        voice.blockAddr = voice.ssa;
        voice.loopManual = voice.lsaxWritten;
        voice.loopAddr = voice.lsaxWritten ? voice.lsax : voice.ssa;
        voice.lsaxWritten = false;
        voice.hist1 = voice.hist2 = 0;
        voice.previous = 0;
        voice.counter = 0u;
        voice.sampleIndex = 0u;
        m_endx[index / 24u] &= ~(1u << (index % 24u));
        decodeBlock(index);
        m_voicesStarted = true;
        if (m_keyOnCount++ < 24u)
        {
            char text[200];
            std::snprintf(text, sizeof(text),
                          "[libsd] KON voz %u core %u ssa=0x%x loop=0x%x pitch=0x%x adsr=%04x/%04x vol=%04x/%04x",
                          index % 24u, index / 24u, voice.ssa, voice.loopAddr, voice.pitch, voice.adsr1, voice.adsr2,
                          voice.volL, voice.volR);
            m_host.log(LogLevel::Info, text);
        }
    }

    void IopLibSd::keyOff(uint32_t index)
    {
        Voice &voice = m_voices[index];
        if (voice.active && voice.phase != Voice::Phase::Off)
        {
            voice.phase = Voice::Phase::Release;
            voice.envCounter = 0u;
        }
    }

    void IopLibSd::decodeBlock(uint32_t index)
    {
        static const int32_t kF0[5] = {0, 60, 115, 98, 122};
        static const int32_t kF1[5] = {0, 0, -52, -55, -60};
        Voice &voice = m_voices[index];
        const uint8_t *block = m_spuRam.data() + (voice.blockAddr & (kSpuRamSize - 1u) & ~15u);
        uint32_t shift = block[0] & 0x0Fu;
        uint32_t filter = (block[0] >> 4) & 0x07u;
        if (shift > 12u)
            shift = 9u;
        if (filter > 4u)
            filter = 4u;
        voice.blockFlags = block[1];
        if ((voice.blockFlags & 4u) && !voice.loopManual)
            voice.loopAddr = voice.blockAddr;
        for (uint32_t i = 0; i < 28u; ++i)
        {
            const uint8_t byte = block[2u + (i >> 1)];
            int32_t nibble = (i & 1u) ? (byte >> 4) : (byte & 0x0F);
            if (nibble > 7)
                nibble -= 16;
            int32_t sample = (nibble << 12) >> shift;
            sample += (voice.hist1 * kF0[filter] + voice.hist2 * kF1[filter]) >> 6;
            sample = std::clamp(sample, -32768, 32767);
            voice.samples[i] = static_cast<int16_t>(sample);
            voice.hist2 = voice.hist1;
            voice.hist1 = sample;
        }
    }

    int32_t IopLibSd::nextVoiceSample(uint32_t index)
    {
        Voice &voice = m_voices[index];
        const int32_t current = voice.samples[voice.sampleIndex];
        const int32_t out = voice.previous + (((current - voice.previous) * static_cast<int32_t>(voice.counter)) >> 12);
        voice.counter += std::min<uint32_t>(voice.pitch, 0x3FFFu);
        while (voice.counter >= 0x1000u && voice.active)
        {
            voice.counter -= 0x1000u;
            voice.previous = voice.samples[voice.sampleIndex];
            if (++voice.sampleIndex < 28u)
                continue;
            voice.sampleIndex = 0u;
            if (voice.blockFlags & 1u) // end of the sample
            {
                m_endx[index / 24u] |= 1u << (index % 24u);
                if (!(voice.blockFlags & 2u)) // no repeat: the voice goes silent
                {
                    voice.active = false;
                    voice.phase = Voice::Phase::Off;
                    voice.envelope = 0;
                    break;
                }
                voice.blockAddr = voice.loopAddr;
            }
            else
            {
                voice.blockAddr = (voice.blockAddr + 16u) & (kSpuRamSize - 1u);
            }
            decodeBlock(index);
        }
        return out;
    }

    void IopLibSd::tickEnvelope(Voice &voice)
    {
        // SPU ADSR (same as the PS1 SPU): a rate is a shift (rate >> 2) and a step (rate & 3).
        bool exponential = false;
        bool decreasing = false;
        int32_t shift = 0;
        int32_t step = 0;
        switch (voice.phase)
        {
        case Voice::Phase::Attack:
            exponential = (voice.adsr1 & 0x8000u) != 0u;
            shift = (voice.adsr1 >> 10) & 0x1F;
            step = 7 - ((voice.adsr1 >> 8) & 3);
            break;
        case Voice::Phase::Decay:
            exponential = true;
            decreasing = true;
            shift = (voice.adsr1 >> 4) & 0x0F;
            step = -8;
            break;
        case Voice::Phase::Sustain:
            exponential = (voice.adsr2 & 0x8000u) != 0u;
            decreasing = (voice.adsr2 & 0x4000u) != 0u;
            shift = (voice.adsr2 >> 8) & 0x1F;
            step = decreasing ? -8 + ((voice.adsr2 >> 6) & 3) : 7 - ((voice.adsr2 >> 6) & 3);
            break;
        case Voice::Phase::Release:
            exponential = (voice.adsr2 & 0x20u) != 0u;
            decreasing = true;
            shift = voice.adsr2 & 0x1F;
            step = -8;
            break;
        default:
            return;
        }
        int32_t thisStep = step << std::max(0, 11 - shift);
        uint32_t increment = 0x8000u >> std::max(0, shift - 11);
        if (exponential && !decreasing && voice.envelope > 0x6000)
        {
            if (shift < 10)
            {
                thisStep >>= 2;
            }
            else if (shift >= 11)
            {
                increment >>= 2;
            }
            else
            {
                thisStep >>= 1;
                increment >>= 1;
            }
        }
        if (exponential && decreasing)
            thisStep = (thisStep * voice.envelope) >> 15;
        voice.envCounter += std::max(increment, 1u);
        if (voice.envCounter >= 0x8000u)
        {
            voice.envCounter = 0u;
            voice.envelope = std::clamp(voice.envelope + thisStep, 0, 0x7FFF);
        }
        switch (voice.phase)
        {
        case Voice::Phase::Attack:
            if (voice.envelope >= 0x7FFF)
            {
                voice.phase = Voice::Phase::Decay;
                voice.envCounter = 0u;
            }
            break;
        case Voice::Phase::Decay:
            if (voice.envelope <= std::min<int32_t>(((voice.adsr1 & 0x0F) + 1) * 0x800, 0x7FFF))
            {
                voice.phase = Voice::Phase::Sustain;
                voice.envCounter = 0u;
            }
            break;
        case Voice::Phase::Release:
            if (voice.envelope <= 0)
            {
                voice.phase = Voice::Phase::Off;
                voice.active = false;
            }
            break;
        default:
            break;
        }
    }

    void IopLibSd::mixVoices(uint32_t frames)
    {
        m_voiceMix.assign(static_cast<size_t>(frames) * 2u, 0);
        for (uint32_t index = 0; index < m_voices.size(); ++index)
        {
            Voice &voice = m_voices[index];
            if (!voice.active)
                continue;
            const int32_t gainL = fixedVolume(voice.volL);
            const int32_t gainR = fixedVolume(voice.volR);
            for (uint32_t f = 0; f < frames && voice.active; ++f)
            {
                const int32_t sample = (nextVoiceSample(index) * voice.envelope) >> 15;
                tickEnvelope(voice);
                const int32_t left = m_voiceMix[f * 2u] + ((sample * gainL) >> 15);
                const int32_t right = m_voiceMix[f * 2u + 1u] + ((sample * gainR) >> 15);
                m_voiceMix[f * 2u] = static_cast<int16_t>(std::clamp(left, -32768, 32767));
                m_voiceMix[f * 2u + 1u] = static_cast<int16_t>(std::clamp(right, -32768, 32767));
            }
        }
        m_host.audioVoicePcm(m_voiceMix.data(), frames);
    }

    bool IopLibSd::consumeBlock(uint32_t core)
    {
        BlockTransfer &block = m_block[core];
        uint8_t raw[kBlockBytes];
        if (!m_memory.readRam(block.base + block.position, raw, sizeof(raw)))
            std::fill(std::begin(raw), std::end(raw), uint8_t{0});
        for (uint32_t i = 0; i < kBlockFrames; ++i)
        {
            m_scratch[i * 2u] = static_cast<int16_t>(raw[i * 2u] | (raw[i * 2u + 1u] << 8));
            m_scratch[i * 2u + 1u] = static_cast<int16_t>(raw[512u + i * 2u] | (raw[512u + i * 2u + 1u] << 8));
        }
        m_host.audioCorePcm(core, m_scratch.data(), kBlockFrames);

        int peak = 0;
        for (const int16_t sample : m_scratch)
            peak = std::max(peak, sample < 0 ? -static_cast<int>(sample) : static_cast<int>(sample));
        m_peak[core] = std::max(m_peak[core], peak);
        // ~10 s of core input per line.
        if ((++m_blocksPlayed[core] % 1875u) == 0u)
        {
            char text[160];
            std::snprintf(text, sizeof(text), "[libsd] core %u input: %u blocks, peak %d, host queue min %u frames, blocos pulados %u",
                          core, m_blocksPlayed[core], m_peak[core], static_cast<unsigned>(m_minQueued[core]), m_skippedBlocks[core]);
            m_skippedBlocks[core] = 0u;
            m_host.log(LogLevel::Info, text);
            m_peak[core] = 0;
            m_minQueued[core] = SIZE_MAX;
        }

        const uint32_t half = block.size / 2u;
        const uint32_t before = block.position;
        block.position += kBlockBytes;
        bool interrupt = false;
        if (before < half && block.position >= half)
            interrupt = true;
        if (block.position >= block.size)
        {
            interrupt = true;
            block.position = 0u;
            if (!block.loop)
                block.active = false;
        }
        return interrupt;
    }

    void IopLibSd::fireTransferInterrupt(uint32_t core, IopGuestExecutor &executor)
    {
        const Handler handler = m_transHandler[core];
        if (handler.function != 0u)
            (void)executor.executeGuestFunctionWithBudget(handler.function, core, handler.argument, 0u, 0u, handler.gp, 100000u);
    }

    bool IopLibSd::service(uint64_t currentCycle, IopGuestExecutor &executor)
    {
        bool fired = false;
        for (uint32_t core = 0; core < 2u; ++core)
        {
            if (m_voiceTransPending[core])
            {
                m_voiceTransPending[core] = false;
                fireTransferInterrupt(core, executor);
                fired = true;
            }

            // The SPU2 drains the buffer at exactly 48 kHz of IOP time. The ring is
            // tiny (a few ms per half) and the driver refills it from data the EE
            // sends once per frame, so reading ahead of that clock would only pick up
            // halves the driver has not written yet. Jitter is absorbed by the host.
            for (uint32_t n = 0; n < kMaxBlocksPerService && m_block[core].active; ++n)
            {
                BlockTransfer &block = m_block[core];
                if (currentCycle < block.nextCycle)
                    break;
                const uint64_t catchUp = kCyclesPerBlock * kMaxBlocksPerService;
                const uint64_t floorCycle = currentCycle > catchUp ? currentCycle - catchUp : 0u;
                if (block.nextCycle + kCyclesPerBlock < floorCycle)
                    m_skippedBlocks[core] += static_cast<uint32_t>((floorCycle - block.nextCycle) / kCyclesPerBlock);
                block.nextCycle = std::max(block.nextCycle + kCyclesPerBlock, floorCycle);
                size_t queued = 0u;
                if (m_host.audioCoreQueuedFrames(core, queued))
                    m_minQueued[core] = std::min(m_minQueued[core], queued);
                if (consumeBlock(core))
                {
                    fireTransferInterrupt(core, executor);
                    fired = true;
                    // Let the driver refill the half it was just handed.
                    break;
                }
            }
        }
        // Voices: mixed in 256-frame steps of the same 48 kHz IOP clock once anything has
        // been keyed on (silence included from then on, so the host stream stays steady).
        if (m_voicesStarted)
        {
            if (m_voiceNextCycle == 0u)
                m_voiceNextCycle = currentCycle;
            for (uint32_t n = 0; n < kMaxBlocksPerService && currentCycle >= m_voiceNextCycle; ++n)
            {
                const uint64_t catchUp = kCyclesPerBlock * kMaxBlocksPerService;
                const uint64_t floorCycle = currentCycle > catchUp ? currentCycle - catchUp : 0u;
                m_voiceNextCycle = std::max(m_voiceNextCycle + kCyclesPerBlock, floorCycle);
                mixVoices(kBlockFrames);
            }
        }
        return fired;
    }

    uint64_t IopLibSd::nextEventCycle(uint64_t fallback) const noexcept
    {
        uint64_t next = fallback;
        for (const BlockTransfer &block : m_block)
        {
            if (block.active)
                next = std::min(next, block.nextCycle);
        }
        if (m_voicesStarted && m_voiceNextCycle != 0u)
            next = std::min(next, m_voiceNextCycle);
        return next;
    }
}

#include "runtime/ps2_audio.h"
#include "runtime/ps2_memory.h"
#include "ps2_host_backend.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <array>
#include <cstring>
#include <cmath>
#include <vector>

extern std::atomic<bool> g_ps2Paused; // ps2_runtime.cpp: jogo pausado (P na janela)

namespace
{
    std::vector<uint8_t> buildWavFromPcm(const int16_t *pcm, size_t sampleCount, uint32_t sampleRate)
    {
        const uint32_t dataSize = static_cast<uint32_t>(sampleCount * 2);
        const uint32_t fileSize = 36 + dataSize;
        std::vector<uint8_t> wav(8 + fileSize);

        uint8_t *p = wav.data();
        p[0] = 'R';
        p[1] = 'I';
        p[2] = 'F';
        p[3] = 'F';
        p[4] = static_cast<uint8_t>(fileSize);
        p[5] = static_cast<uint8_t>(fileSize >> 8);
        p[6] = static_cast<uint8_t>(fileSize >> 16);
        p[7] = static_cast<uint8_t>(fileSize >> 24);
        p[8] = 'W';
        p[9] = 'A';
        p[10] = 'V';
        p[11] = 'E';
        p[12] = 'f';
        p[13] = 'm';
        p[14] = 't';
        p[15] = ' ';
        p[16] = 16;
        p[17] = 0;
        p[18] = 0;
        p[19] = 0;
        p[20] = 1;
        p[21] = 0;
        p[22] = 1;
        p[23] = 0;
        p[24] = static_cast<uint8_t>(sampleRate);
        p[25] = static_cast<uint8_t>(sampleRate >> 8);
        p[26] = static_cast<uint8_t>(sampleRate >> 16);
        p[27] = static_cast<uint8_t>(sampleRate >> 24);
        const uint32_t byteRate = sampleRate * 2;
        p[28] = static_cast<uint8_t>(byteRate);
        p[29] = static_cast<uint8_t>(byteRate >> 8);
        p[30] = static_cast<uint8_t>(byteRate >> 16);
        p[31] = static_cast<uint8_t>(byteRate >> 24);
        p[32] = 2;
        p[33] = 0;
        p[34] = 16;
        p[35] = 0;
        p[36] = 'd';
        p[37] = 'a';
        p[38] = 't';
        p[39] = 'a';
        p[40] = static_cast<uint8_t>(dataSize);
        p[41] = static_cast<uint8_t>(dataSize >> 8);
        p[42] = static_cast<uint8_t>(dataSize >> 16);
        p[43] = static_cast<uint8_t>(dataSize >> 24);
        std::memcpy(p + 44, pcm, dataSize);
        return wav;
    }
}

namespace ps2_vag
{
    bool decode(const uint8_t *data, uint32_t sizeBytes,
                std::vector<int16_t> &outPcm, uint32_t &outSampleRate);
}

namespace
{
    // One raylib stream per SPU2 core input, plus index 2 for the mixed SPU2 voices
    // (libsd HLE: sound effects from HD/BD banks). raylib callbacks carry no user pointer,
    // so the rings are static and each stream gets its own callback.
    struct CoreInputStream
    {
        static constexpr size_t kCapacity = 48000u * 2u; // 1 s of stereo samples
        std::mutex mutex;
        std::vector<int16_t> ring = std::vector<int16_t>(kCapacity);
        size_t readPos = 0u;
        size_t count = 0u; // samples (L and R count separately)
        bool buffering = true; // waiting for enough audio before (re)starting playback
        double frac = 0.0;      // posicao fracionaria de leitura (quadros) entre callbacks
        double avgCount = -1.0; // fila media (amostras), para a velocidade de reproducao
        bool ready = false;
#if !defined(PLATFORM_VITA)
        AudioStream stream{};
#endif
    };
    constexpr uint32_t kCoreInputStreams = 3u;
    std::array<CoreInputStream, kCoreInputStreams> g_coreInput;

    // [audio] diagnostico: falta de amostra no callback, amostras descartadas pelo limite de
    // latencia e, com PS2_AUDIO_DUMP=1, o PCM que entra (audio_core0_in.raw) e o que sai
    // para o dispositivo (audio_core0_out.raw), 48 kHz estereo s16.
    std::atomic<uint64_t> g_audioUnderruns{0}, g_audioUnderrunSamples{0}, g_audioLatencyDrops{0};
    std::atomic<int32_t> g_audioRatePpm{0}; // velocidade atual do core 0, em partes por milhao
    std::FILE *audioDumpFile(const char *name)
    {
        static const bool s_on = []
        {
            const char *e = std::getenv("PS2_AUDIO_DUMP");
            return e && e[0] == '1';
        }();
        if (!s_on)
            return nullptr;
        return std::fopen(name, "wb");
    }
    std::FILE *g_dumpIn = audioDumpFile("audio_core0_in.raw");
    std::FILE *g_dumpOut = audioDumpFile("audio_core0_out.raw");
    std::FILE *g_dumpVoices = audioDumpFile("audio_voices.raw"); // vozes do SPU2 (efeitos HD/BD)

    void coreInputCallback(CoreInputStream &in, void *buffer, unsigned int frames)
    {
        if (g_ps2Paused.load(std::memory_order_relaxed)) // pausa (ps2_runtime.cpp): mudo, a fila fica para depois
        {
            std::memset(buffer, 0, static_cast<size_t>(frames) * 2u * sizeof(int16_t));
            return;
        }
        // The guest produces at its own pace (48 kHz of IOP time), in bursts when a heavy
        // frame holds the EE: keep ~150 ms in hand (60 ms ran dry in the UN5 3D intro and
        // played gaps). Start, and restart after running dry, only once that much is queued.
        constexpr size_t kStartSamples = 48000u * 2u * 15u / 100u;
        constexpr size_t kCap = CoreInputStream::kCapacity;
        int16_t *out = static_cast<int16_t *>(buffer);
        const size_t want = static_cast<size_t>(frames) * 2u;
        size_t got = 0u;
        {
            std::lock_guard<std::mutex> lock(in.mutex);
            if (in.buffering && in.count >= (std::max)(kStartSamples, want))
                in.buffering = false;
            if (!in.buffering)
            {
                // O relogio do IOP e o da placa de som nao batem (o guest produzia ~0,2% a mais:
                // a fila crescia ate o limite de 400 ms e dai era cortada a cada bloco = engasgo
                // e audio atrasado). Toca um pouco mais rapido ou mais devagar (ate 0,5%, inaudivel)
                // conforme a fila media fica acima ou abaixo dos 150 ms, com interpolacao linear.
                const double target = static_cast<double>(kStartSamples);
                in.avgCount = in.avgCount < 0.0 ? static_cast<double>(in.count) : in.avgCount * 0.95 + static_cast<double>(in.count) * 0.05;
                const double ratio = 1.0 + (std::max)(-0.005, (std::min)(0.005, (in.avgCount - target) / target * 0.01));
                if (&in == &g_coreInput[0])
                    g_audioRatePpm.store(static_cast<int32_t>((ratio - 1.0) * 1e6), std::memory_order_relaxed);
                const size_t avail = in.count / 2u;
                double pos = in.frac;
                size_t outFrames = 0u;
                for (; outFrames < frames; ++outFrames)
                {
                    const size_t i0 = static_cast<size_t>(pos);
                    if (i0 + 1u >= avail)
                        break;
                    const double t = pos - static_cast<double>(i0);
                    const size_t s0 = (in.readPos + i0 * 2u) % kCap;
                    const size_t s1 = (in.readPos + i0 * 2u + 2u) % kCap;
                    for (size_t c = 0; c < 2u; ++c)
                    {
                        const double v = in.ring[(s0 + c) % kCap] * (1.0 - t) + in.ring[(s1 + c) % kCap] * t;
                        out[outFrames * 2u + c] = static_cast<int16_t>(std::lrint(v));
                    }
                    pos += ratio;
                }
                const size_t consumed = (std::min)(static_cast<size_t>(pos), avail);
                in.readPos = (in.readPos + consumed * 2u) % kCap;
                in.count -= consumed * 2u;
                in.frac = pos - static_cast<double>(consumed);
                got = outFrames * 2u;
                if (got < want)
                {
                    in.buffering = true;
                    in.frac = 0.0;
                    ++g_audioUnderruns;
                }
            }
            if (got < want && in.ready)
                g_audioUnderrunSamples += want - got;
        }
        for (size_t i = got; i < want; ++i)
            out[i] = 0;
        if (g_dumpOut && &in == &g_coreInput[0])
            std::fwrite(out, sizeof(int16_t), want, g_dumpOut);
    }

    void coreInputCallback0(void *buffer, unsigned int frames) { coreInputCallback(g_coreInput[0], buffer, frames); }
    void coreInputCallback1(void *buffer, unsigned int frames) { coreInputCallback(g_coreInput[1], buffer, frames); }
    void coreInputCallback2(void *buffer, unsigned int frames) { coreInputCallback(g_coreInput[2], buffer, frames); }

    bool ensureCoreInputStream(uint32_t core)
    {
#if defined(PLATFORM_VITA)
        (void)core;
        return false;
#else
        CoreInputStream &in = g_coreInput[core % kCoreInputStreams];
        if (in.ready)
            return true;
        if (!IsAudioDeviceReady())
            return false;
        in.stream = LoadAudioStream(48000u, 16u, 2u);
        if (!IsAudioStreamValid(in.stream))
            return false;
        static void (*const kCallbacks[kCoreInputStreams])(void *, unsigned int) = {&coreInputCallback0, &coreInputCallback1, &coreInputCallback2};
        SetAudioStreamCallback(in.stream, kCallbacks[core % kCoreInputStreams]);
        PlayAudioStream(in.stream);
        in.ready = true;
        return true;
#endif
    }
}

struct PS2AudioBackend::Impl
{
    struct TrackedSound
    {
        Sound snd;
        uint32_t sampleKey;
    };
    std::vector<TrackedSound> activeSounds;
};

PS2AudioBackend::PS2AudioBackend() : m_impl(std::make_unique<Impl>())
{
}

PS2AudioBackend::~PS2AudioBackend()
{
    if (m_impl)
        stopAll();
}

void PS2AudioBackend::onVagTransfer(const uint8_t *rdram, uint32_t srcAddr, uint32_t sizeBytes)
{
    if (!rdram || sizeBytes < 48)
        return;

    const uint32_t physAddr = srcAddr & PS2_RAM_MASK;
    if (physAddr + sizeBytes > PS2_RAM_SIZE)
        return;

    std::vector<int16_t> pcm;
    uint32_t sampleRate = 44100;
    if (!ps2_vag::decode(rdram + physAddr, sizeBytes, pcm, sampleRate))
        return;

    std::lock_guard<std::mutex> lock(m_mutex);
    DecodedSample sample;
    sample.pcm = std::move(pcm);
    sample.sampleRate = sampleRate;
    m_sampleBank[physAddr] = std::move(sample);
    m_mostRecentSampleKey = physAddr;
}

void PS2AudioBackend::onVagTransferFromBuffer(const uint8_t *data, uint32_t sizeBytes, uint32_t keyAddr)
{
    if (!data || sizeBytes < 48)
        return;

    std::vector<int16_t> pcm;
    uint32_t sampleRate = 44100;
    if (!ps2_vag::decode(data, sizeBytes, pcm, sampleRate))
        return;

    const uint32_t physAddr = keyAddr & PS2_RAM_MASK;
    std::lock_guard<std::mutex> lock(m_mutex);
    DecodedSample sample;
    sample.pcm = std::move(pcm);
    sample.sampleRate = sampleRate;
    m_sampleBank[physAddr] = sample;
    m_mostRecentSampleKey = physAddr;
    m_loadOrderSamples.push_back(std::move(sample));
    m_loadOrderSampleKeys.push_back(physAddr);
    constexpr size_t kMaxLoadOrderSamples = 32;
    if (m_loadOrderSamples.size() > kMaxLoadOrderSamples)
    {
        m_loadOrderSamples.erase(m_loadOrderSamples.begin());
        m_loadOrderSampleKeys.erase(m_loadOrderSampleKeys.begin());
    }
}

namespace
{
    constexpr uint32_t LIBSD_CMD_SET_VOICE = 0x8010u;
}

void PS2AudioBackend::onSoundCommand(uint32_t sid, uint32_t rpcNum,
                                     const uint8_t *sendBuf, uint32_t sendSize,
                                     uint8_t *recvBuf, uint32_t recvSize)
{
    if (sid != 0x80000701u)
        return;

    if ((rpcNum == LIBSD_CMD_SET_VOICE || (rpcNum & 0xFF00u) == 0x8100u) &&
        sendBuf && sendSize >= 20)
    {
        uint32_t sampleAddr = 0;
        uint32_t voiceIndex = 0xFFFFFFFFu;
        for (int vo = 4; vo >= 0 && voiceIndex == 0xFFFFFFFFu; vo -= 4)
        {
            if (vo < static_cast<int>(sendSize))
            {
                uint32_t v = 0;
                std::memcpy(&v, sendBuf + vo, sizeof(v));
                if (v < 24u)
                    voiceIndex = v;
            }
        }

        constexpr uint32_t kMinPlausibleAddr = 0x1000u;
        for (int off = 12; off <= 24 && sampleAddr == 0; off += 4)
        {
            if (sendSize >= static_cast<uint32_t>(off + 4))
            {
                uint32_t cand = 0;
                std::memcpy(&cand, sendBuf + off, sizeof(cand));
                if (cand >= kMinPlausibleAddr && (cand <= PS2_RAM_MASK || (cand & ~PS2_RAM_MASK) == 0))
                    sampleAddr = cand;
            }
        }
        if (sampleAddr == 0)
            sampleAddr = m_mostRecentSampleKey;

        float pitch = 1.0f;
        if (sendSize >= 12)
        {
            uint16_t pitchHalf = 0;
            std::memcpy(&pitchHalf, sendBuf + 8, sizeof(pitchHalf));
            if (pitchHalf != 0)
                pitch = 4096.0f / static_cast<float>(pitchHalf);
        }
        play(sampleAddr, pitch, 1.0f, voiceIndex);
    }
}

void PS2AudioBackend::play(uint32_t sampleAddr, float pitch, float volume, uint32_t voiceIndex)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    DecodedSample *sampleToPlay = nullptr;
    uint32_t sampleKey = 0;

    auto it = m_sampleBank.find(sampleAddr & PS2_RAM_MASK);
    if (it != m_sampleBank.end())
    {
        sampleToPlay = &it->second;
        sampleKey = it->first;
    }
    else if (voiceIndex != 0xFFFFFFFFu &&
             voiceIndex < m_loadOrderSamples.size() &&
             voiceIndex < m_loadOrderSampleKeys.size())
    {
        sampleToPlay = &m_loadOrderSamples[voiceIndex];
        sampleKey = m_loadOrderSampleKeys[voiceIndex];
    }
    else
    {
        it = m_sampleBank.find(m_mostRecentSampleKey);
        if (it == m_sampleBank.end())
            return;
        sampleToPlay = &it->second;
        sampleKey = it->first;
    }
    if (!sampleToPlay || sampleToPlay->pcm.empty())
        return;

    const bool isBgm = (sampleToPlay->pcm.size() > static_cast<size_t>(sampleToPlay->sampleRate * 5));
    playDecodedSample(sampleKey, *sampleToPlay, pitch, volume, isBgm);
}

void PS2AudioBackend::pruneFinishedSounds()
{
#if defined(PLATFORM_VITA)
    return;
#else
    auto &sounds = m_impl->activeSounds;
    auto it = sounds.begin();
    while (it != sounds.end())
    {
        if (!IsSoundPlaying(it->snd))
        {
            UnloadSound(it->snd);
            it = sounds.erase(it);
        }
        else
        {
            ++it;
        }
    }
#endif
}

void PS2AudioBackend::playDecodedSample(uint32_t sampleKey, DecodedSample &sample, float pitch, float volume,
                                        bool isBgm)
{
#if defined(PLATFORM_VITA)
    (void)sampleKey;
    (void)sample;
    (void)pitch;
    (void)volume;
    (void)isBgm;
    return;
#else
    if (!m_audioReady || sample.pcm.empty())
        return;

    pruneFinishedSounds();

    for (const auto &t : m_impl->activeSounds)
    {
        if (t.sampleKey == sampleKey && IsSoundPlaying(t.snd))
            return;
    }

    auto &sounds = m_impl->activeSounds;
    if (isBgm)
    {
        for (auto it = sounds.begin(); it != sounds.end();)
        {
            if (IsSoundPlaying(it->snd))
            {
                StopSound(it->snd);
                UnloadSound(it->snd);
                it = sounds.erase(it);
            }
            else
                ++it;
        }
    }

    constexpr int kMaxConcurrentSounds = 4;
    while (static_cast<int>(sounds.size()) >= kMaxConcurrentSounds)
    {
        StopSound(sounds.front().snd);
        UnloadSound(sounds.front().snd);
        sounds.erase(sounds.begin());
    }

    std::vector<uint8_t> wav = buildWavFromPcm(sample.pcm.data(), sample.pcm.size(), sample.sampleRate);
    Wave wave = LoadWaveFromMemory(".wav", wav.data(), static_cast<int>(wav.size()));
    if (wave.frameCount <= 0)
        return;
    Sound snd = LoadSoundFromWave(wave);
    UnloadWave(wave);
    SetSoundPitch(snd, pitch);
    SetSoundVolume(snd, volume);
    m_impl->activeSounds.push_back({snd, sampleKey});
    PlaySound(snd);
#endif
}

void PS2AudioBackend::pushCorePcm(uint32_t core, const int16_t *frames, size_t frameCount)
{
    if (!m_audioReady || !frames || !ensureCoreInputStream(core))
        return;
    CoreInputStream &in = g_coreInput[core % kCoreInputStreams];
    std::lock_guard<std::mutex> lock(in.mutex);
    // Protecao para rajadas: a velocidade de reproducao (coreInputCallback) mantem ~150 ms;
    // passou de ~600 ms, o excesso mais antigo e descartado (sempre em quadros inteiros).
    constexpr size_t kMaxSamples = 48000u * 2u * 6u / 10u;
    if (g_dumpIn && core == 0u)
        std::fwrite(frames, sizeof(int16_t), frameCount * 2u, g_dumpIn);
    if (g_dumpVoices && core == 2u)
        std::fwrite(frames, sizeof(int16_t), frameCount * 2u, g_dumpVoices);
    if (in.count > kMaxSamples)
    {
        const size_t drop = in.count - kMaxSamples;
        g_audioLatencyDrops += drop;
        in.readPos = (in.readPos + drop) % CoreInputStream::kCapacity;
        in.count -= drop;
    }
    for (size_t i = 0; i < frameCount * 2u; ++i)
    {
        if (in.count == CoreInputStream::kCapacity) // full: drop the oldest sample
        {
            in.readPos = (in.readPos + 1u) % CoreInputStream::kCapacity;
            --in.count;
        }
        in.ring[(in.readPos + in.count) % CoreInputStream::kCapacity] = frames[i];
        ++in.count;
    }
}

bool PS2AudioBackend::coreQueuedFrames(uint32_t core, size_t &frames)
{
    frames = 0u;
    if (!m_audioReady || !ensureCoreInputStream(core))
        return false;
    CoreInputStream &in = g_coreInput[core % kCoreInputStreams];
    std::lock_guard<std::mutex> lock(in.mutex);
    frames = in.count / 2u;
    static auto s_last = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    if (core == 0u && now - s_last >= std::chrono::seconds(5))
    {
        s_last = now;
        std::fprintf(stderr, "[audio] core0: fila=%zu quadros, velocidade=%+.3f%%, faltas=%llu (%llu amostras de silencio), descartadas por latencia=%llu\n",
                     frames, g_audioRatePpm.load(std::memory_order_relaxed) / 10000.0, static_cast<unsigned long long>(g_audioUnderruns.exchange(0)),
                     static_cast<unsigned long long>(g_audioUnderrunSamples.exchange(0)),
                     static_cast<unsigned long long>(g_audioLatencyDrops.exchange(0)));
    }
    return true;
}

void PS2AudioBackend::stop(uint32_t voiceId)
{
    (void)voiceId;
}

void PS2AudioBackend::stopAll()
{
    std::lock_guard<std::mutex> lock(m_mutex);
#if defined(PLATFORM_VITA)
    return;
#else
    for (auto &t : m_impl->activeSounds)
    {
        StopSound(t.snd);
        UnloadSound(t.snd);
    }
    m_impl->activeSounds.clear();
#endif
}

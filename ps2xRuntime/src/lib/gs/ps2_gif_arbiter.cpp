#include "runtime/gs/ps2_gif_arbiter.h"
#include "runtime/gs/gs_trace.h"
#include <algorithm>
#include <cstring>

extern int g_un5CurGifPath; // [UN5 diag] definido em gs_frontend.cpp

namespace
{
    // Buffers dos pacotes reaproveitados entre submit e drain: na luta do UN5 o XGKICK manda ~1200 pacotes
    // por quadro e cada um alocava e liberava um vector.
    thread_local std::vector<std::vector<uint8_t>> t_packetPool;
}

GifArbiter::GifArbiter(ProcessPacketFn processFn)
    : m_processFn(std::move(processFn))
{
}

bool GifArbiter::isImagePacket(const uint8_t *data, uint32_t sizeBytes)
{
    if (!data || sizeBytes < 16u)
        return false;

    uint64_t tagLo = 0;
    std::memcpy(&tagLo, data, sizeof(tagLo));
    const uint8_t flg = static_cast<uint8_t>((tagLo >> 58) & 0x3u);
    return flg == 2u;
}

void GifArbiter::submit(GifPathId pathId, const uint8_t *data, uint32_t sizeBytes, bool path2DirectHl)
{
    if (!data || sizeBytes < 16 || !m_processFn)
        return;

    GifArbiterPacket pkt;
    pkt.pathId = pathId;
    pkt.path2DirectHl = (pathId == GifPathId::Path2) && path2DirectHl;
    pkt.path3Image = (pathId == GifPathId::Path3) && isImagePacket(data, sizeBytes);
    pkt.seq = static_cast<uint32_t>(m_queue.size());
    if (!t_packetPool.empty())
    {
        pkt.data = std::move(t_packetPool.back());
        t_packetPool.pop_back();
    }
    pkt.data.assign(data, data + sizeBytes);
    m_queue.push_back(std::move(pkt));
}

void GifArbiter::drain()
{
    if (!m_processFn)
        return;

    const auto order = [](const GifArbiterPacket &a, const GifArbiterPacket &b)
    {
        // DIRECTHL cannot preempt PATH3 IMAGE transfers.
        if (a.path2DirectHl != b.path2DirectHl || a.path3Image != b.path3Image)
        {
            if (a.path3Image && b.path2DirectHl)
                return true;
            if (a.path2DirectHl && b.path3Image)
                return false;
        }
        return pathPriority(a.pathId) < pathPriority(b.pathId);
    };
    // Quase sempre 1 pacote ou ja em ordem: o stable_sort alocava um buffer temporario a cada drain (EE na luta).
    if (m_queue.size() > 1u && !std::is_sorted(m_queue.begin(), m_queue.end(), order))
        std::stable_sort(m_queue.begin(), m_queue.end(), order);
    if (GsTrace::on())
    {
        uint32_t moved = 0;
        for (size_t i = 0; i < m_queue.size(); ++i)
            moved += (m_queue[i].seq != i) ? 1u : 0u;
        if (moved)
            GsTrace::arbiterReordered(static_cast<uint32_t>(m_queue.size()), moved);
    }

    for (size_t i = 0; i < m_queue.size(); ++i)
    {
        auto &pkt = m_queue[i];
        if (!pkt.data.empty())
        {
            g_un5CurGifPath = static_cast<int>(pkt.pathId);
            m_processFn(pkt.data.data(), static_cast<uint32_t>(pkt.data.size()));
            g_un5CurGifPath = -1;
        }
    }
    for (auto &pkt : m_queue)
    {
        if (t_packetPool.size() < 64u && pkt.data.capacity() <= (1u << 20))
        {
            pkt.data.clear();
            t_packetPool.push_back(std::move(pkt.data));
        }
    }
    m_queue.clear();
}

uint8_t GifArbiter::pathPriority(GifPathId id)
{
    return static_cast<uint8_t>(id);
}

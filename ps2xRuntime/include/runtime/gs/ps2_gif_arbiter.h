#ifndef PS2_GIF_ARBITER_H
#define PS2_GIF_ARBITER_H

#include <cstdint>
#include "ps2x/iop/state_archive.h"
#include <functional>
#include <vector>

enum class GifPathId : uint8_t
{
    Path1 = 1,
    Path2 = 2,
    Path3 = 3,
};

struct GifArbiterPacket
{
    GifPathId pathId;
    bool path2DirectHl = false;
    bool path3Image = false;
    void state(ps2x::StateArchive &a)
    {
        a(pathId, path2DirectHl, path3Image, data);
        if (pathId < GifPathId::Path1 || pathId > GifPathId::Path3 || data.size() % 16u)
            throw std::runtime_error("Invalid GIF packet");
    }

    std::vector<uint8_t> data;
};

class GifArbiter
{
public:
    using ProcessPacketFn = std::function<void(const uint8_t *, uint32_t)>;

    GifArbiter() = default;
    explicit GifArbiter(ProcessPacketFn processFn);

    void setProcessPacketFn(ProcessPacketFn fn) { m_processFn = std::move(fn); }

    void submit(GifPathId pathId, const uint8_t *data, uint32_t sizeBytes, bool path2DirectHl = false);

    void drain();
    // A packet that would be alone in the queue needs no copy.
    void processNow(const uint8_t *data, uint32_t sizeBytes)
    {
        if (m_processFn)
            m_processFn(data, sizeBytes);
    }
    void state(ps2x::StateArchive &a) { a(m_queue); }
    bool empty() const { return m_queue.empty(); }

private:
    ProcessPacketFn m_processFn;
    std::vector<GifArbiterPacket> m_queue;

    static bool isImagePacket(const uint8_t *data, uint32_t sizeBytes);
    static uint8_t pathPriority(GifPathId id);
};

#endif

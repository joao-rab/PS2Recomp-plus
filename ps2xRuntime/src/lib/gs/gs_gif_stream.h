#pragma once

#include <cstdint>
#include <cstring>
#include <span>

namespace gs_gif
{
    inline uint64_t load64(const uint8_t *bytes)
    {
        uint64_t value;
        std::memcpy(&value, bytes, sizeof(value));
        return value;
    }

    // Each arbiter submission starts at a GIF tag. Only invoke the visitor for complete register entries.
    template <typename Visitor>
    void visitRegisters(std::span<const uint8_t> packet, Visitor &&visit)
    {
        while (packet.size() >= 16u)
        {
            const uint64_t tag = load64(packet.data());
            const uint64_t registers = load64(packet.data() + 8u);
            packet = packet.subspan(16u);
            const uint32_t format = static_cast<uint32_t>((tag >> 58u) & 3u);
            const uint32_t loops = static_cast<uint32_t>(tag & 0x7FFFu);
            const uint32_t nreg = static_cast<uint32_t>(tag >> 60u);
            const uint32_t registerCount = nreg ? nreg : 16u;
            const uint32_t values = loops * registerCount;
            const uint32_t payload = format == 0 ? values * 16u :
                                     format == 1 ? ((values + 1u) & ~1u) * 8u : loops * 16u;
            if (format == 0 && ((tag >> 46u) & 1u) != 0u)
                visit(0u, (tag >> 47u) & 0x7FFu);
            const uint32_t stride = format == 0 ? 16u : 8u;
            for (uint32_t i = 0; format < 2u && i < values && (i + 1u) * stride <= packet.size(); ++i)
            {
                const auto address = static_cast<uint8_t>((registers >> (4u * (i % registerCount))) & 0xFu);
                const uint8_t *value = packet.data() + i * stride;
                const uint64_t lo = load64(value);
                if (format == 0 && address == 0xEu)
                    visit(static_cast<uint8_t>(load64(value + 8u)), lo);
                else if (address == 0xFu || address == 0xEu)
                    continue;
                else if (format == 0 && address == 0x03u)
                    visit(address, (lo & 0x3FFFu) | (((lo >> 32u) & 0x3FFFu) << 16u));
                else if (format == 0 && address == 0x01u)
                {
                    const uint64_t hi = load64(value + 8u);
                    visit(address, (lo & 0xFFu) | (((lo >> 32u) & 0xFFu) << 8u) |
                          ((hi & 0xFFu) << 16u) | (((hi >> 32u) & 0xFFu) << 24u));
                }
                else
                    visit(address, lo);
            }
            if (payload > packet.size())
                break;
            packet = packet.subspan(payload);
        }
    }
}

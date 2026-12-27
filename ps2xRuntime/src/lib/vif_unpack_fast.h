#pragma once
#include <cstdint>
#include <cstring>

namespace ps2x::vif
{
    // N components of SZ bytes each. A single component goes to all four; otherwise the others keep their value.
    template <int N, int SZ, bool Zero>
    inline void unpackLoop(uint8_t *vu, const uint8_t *src, uint32_t address, uint32_t count, uint32_t cl, uint32_t wl)
    {
        uint32_t base = address, inBlock = 0u;
        for (uint32_t i = 0; i < count; ++i)
        {
            uint32_t v[4];
            for (int c = 0; c < N; ++c)
            {
                if constexpr (SZ == 4)
                    std::memcpy(&v[c], src + c * 4, 4);
                else if constexpr (SZ == 2)
                {
                    uint16_t raw;
                    std::memcpy(&raw, src + c * 2, 2);
                    v[c] = Zero ? raw : static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(raw)));
                }
                else
                    v[c] = Zero ? src[c] : static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(src[c])));
            }
            src += N * SZ;
            uint8_t *dest = vu + ((base + inBlock) & 0x3FFu) * 16u;
            if constexpr (N == 1)
            {
                v[1] = v[2] = v[3] = v[0];
                std::memcpy(dest, v, 16);
            }
            else
                std::memcpy(dest, v, N * 4);
            if (++inBlock == wl)
            {
                inBlock = 0u;
                base += cl;
            }
        }
    }

    // false: not one of the formats handled here. The VU data memory has 1024 vectors; cl >= wl.
    inline bool unpackFast(uint8_t *vu, const uint8_t *src, uint32_t address, uint32_t count, uint32_t cl, uint32_t wl,
                           uint32_t vn, uint32_t vl, bool zero)
    {
#define PS2X_VIF_UNPACK(n, sz) (zero ? unpackLoop<n, sz, true> : unpackLoop<n, sz, false>)(vu, src, address, count, cl, wl); return true
        switch (vn * 4u + vl)
        {
        case 0: PS2X_VIF_UNPACK(1, 4);
        case 1: PS2X_VIF_UNPACK(1, 2);
        case 2: PS2X_VIF_UNPACK(1, 1);
        case 4: PS2X_VIF_UNPACK(2, 4);
        case 5: PS2X_VIF_UNPACK(2, 2);
        case 6: PS2X_VIF_UNPACK(2, 1);
        case 8: PS2X_VIF_UNPACK(3, 4);
        case 9: PS2X_VIF_UNPACK(3, 2);
        case 10: PS2X_VIF_UNPACK(3, 1);
        case 12: PS2X_VIF_UNPACK(4, 4);
        case 13: PS2X_VIF_UNPACK(4, 2);
        case 14: PS2X_VIF_UNPACK(4, 1);
        default: return false;
        }
#undef PS2X_VIF_UNPACK
    }
}

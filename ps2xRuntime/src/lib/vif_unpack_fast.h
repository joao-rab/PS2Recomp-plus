#pragma once
#include <cstdint>
#include <cstring>
#include "runtime/ps2_memory.h"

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

    // The same with the write mask and the ROW addition (mode 1 adds it, mode 2 also keeps the sum), a vector at a
    // time. Each 2-bit field of the mask picks the data, ROW, COL or no write; one byte of it per write in a block,
    // the last for the fourth and later ones. mask 0 is no mask.
    template <int N, int SZ, bool Zero>
    inline __m128i unpackVector(const uint8_t *src, __m128i old)
    {
        __m128i v;
        if constexpr (N * SZ == 16)
            v = _mm_loadu_si128(reinterpret_cast<const __m128i *>(src));
        else if constexpr (N * SZ == 12)
        {
            uint64_t low;
            int32_t high;
            std::memcpy(&low, src, 8);
            std::memcpy(&high, src + 8, 4);
            v = _mm_insert_epi32(_mm_cvtsi64_si128(static_cast<int64_t>(low)), high, 2);
        }
        else
        {
            uint64_t bits = 0;
            std::memcpy(&bits, src, N * SZ);
            v = _mm_cvtsi64_si128(static_cast<int64_t>(bits));
            if constexpr (SZ == 2)
                v = Zero ? _mm_cvtepu16_epi32(v) : _mm_cvtepi16_epi32(v);
            else if constexpr (SZ == 1)
                v = Zero ? _mm_cvtepu8_epi32(v) : _mm_cvtepi8_epi32(v);
        }
        if constexpr (N == 1)
            return _mm_shuffle_epi32(v, 0);
        else if constexpr (N == 2)
            return _mm_blend_epi16(v, old, 0xF0);
        else if constexpr (N == 3)
            return _mm_blend_epi16(v, old, 0xC0);
        else
            return v;
    }

    template <int N, int SZ, bool Zero>
    inline void unpackMaskedLoop(uint8_t *vu, const uint8_t *src, uint32_t address, uint32_t count, uint32_t cl, uint32_t wl,
                                 uint32_t mask, uint32_t mode, uint32_t (&rowValues)[4], const uint32_t (&colValues)[4])
    {
        struct Cycle
        {
            __m128i data, row, col, keep;
        } cycles[4];
        const uint32_t used = wl < 4u ? wl : 4u;
        for (uint32_t c = 0; c < used; ++c)
        {
            alignas(16) uint32_t pick[4][4];
            for (uint32_t f = 0; f < 4u; ++f)
                for (uint32_t kind = 0; kind < 4u; ++kind)
                    pick[kind][f] = ((mask >> ((c * 4u + f) * 2u)) & 3u) == kind ? 0xFFFFFFFFu : 0u;
            cycles[c].data = _mm_load_si128(reinterpret_cast<const __m128i *>(pick[0]));
            cycles[c].row = _mm_load_si128(reinterpret_cast<const __m128i *>(pick[1]));
            cycles[c].col = _mm_and_si128(_mm_load_si128(reinterpret_cast<const __m128i *>(pick[2])),
                                          _mm_set1_epi32(static_cast<int32_t>(colValues[c])));
            cycles[c].keep = _mm_load_si128(reinterpret_cast<const __m128i *>(pick[3]));
        }
        __m128i row = _mm_loadu_si128(reinterpret_cast<const __m128i *>(rowValues));
        const bool add = mode == 1u || mode == 2u;
        uint32_t base = address, inBlock = 0u;
        for (uint32_t i = 0; i < count; ++i)
        {
            const Cycle &cycle = cycles[inBlock < 3u ? inBlock : 3u];
            auto *dest = reinterpret_cast<__m128i *>(vu + ((base + inBlock) & 0x3FFu) * 16u);
            const __m128i old = _mm_loadu_si128(dest);
            __m128i data = unpackVector<N, SZ, Zero>(src, old);
            src += N * SZ;
            if (add)
                data = _mm_add_epi32(data, row);
            const __m128i kept = _mm_or_si128(_mm_and_si128(row, cycle.row), _mm_or_si128(cycle.col, _mm_and_si128(old, cycle.keep)));
            _mm_storeu_si128(dest, _mm_or_si128(_mm_and_si128(data, cycle.data), kept));
            if (mode == 2u)
                row = _mm_blendv_epi8(row, data, cycle.data);
            if (++inBlock == wl)
            {
                inBlock = 0u;
                base += cl;
            }
        }
        _mm_storeu_si128(reinterpret_cast<__m128i *>(rowValues), row);
    }

    // false: not one of the formats handled here. cl >= wl.
    inline bool unpackMasked(uint8_t *vu, const uint8_t *src, uint32_t address, uint32_t count, uint32_t cl, uint32_t wl,
                             uint32_t vn, uint32_t vl, bool zero, uint32_t mask, uint32_t mode,
                             uint32_t (&row)[4], const uint32_t (&col)[4])
    {
#define PS2X_VIF_UNPACK(n, sz) \
    (zero ? unpackMaskedLoop<n, sz, true> : unpackMaskedLoop<n, sz, false>)(vu, src, address, count, cl, wl, mask, mode, row, col); \
    return true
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

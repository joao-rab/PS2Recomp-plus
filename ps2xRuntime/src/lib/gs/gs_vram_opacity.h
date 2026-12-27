#pragma once

#include "gs_interface.hpp"
#include "gs_util.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <span>
#include <unordered_map>
#include <vector>

// A conservative CPU view of texel and CLUT bytes for the renderer's opacity proof.
class GSVramOpacity final : public ParallelGS::TextureWatch
{
public:
    explicit GSVramOpacity(std::span<const uint8_t> initial)
        : m_vram(initial.begin(), initial.end()), m_known(kVramBytes, 0xFFu)
    {
        m_pageKnown.fill(true);
    }

    void invalidate()
    {
        std::fill(m_known.begin(), m_known.end(), 0u);
        m_pageKnown.fill(false);
        m_paletteKnown.fill(false);
        ++m_paletteVersion;
        for (auto &version : m_pageVersion) ++version;
        m_cache.clear();
    }

    void upload(const void *source, uint32_t base, uint32_t stride, uint32_t psm,
                uint32_t x, uint32_t y, uint32_t width, uint32_t height) override
    {
        using namespace ParallelGS;
        const uint32_t bits = transferBits(psm);
        if (!source || !bits)
        {
            invalidate();
            return;
        }
        const auto *input = static_cast<const uint8_t *>(source);
        std::array<bool, kPages> touched{};
        size_t pixel = 0;
        for (uint32_t row = 0; row < height; ++row)
            for (uint32_t col = 0; col < width; ++col, ++pixel)
            {
                const uint32_t offset = pixelOffset(psm, base, stride, x + col, y + row);
                if (bits == 4u)
                {
                    const size_t inShift = (pixel & 1u) * 4u;
                    const uint8_t value = (input[pixel >> 1u] >> inShift) & 0x0Fu;
                    const uint32_t outShift = psm == PSMT4HH ? 4u : psm == PSMT4 ? (offset & 1u) * 4u : 0u;
                    const uint32_t address = psm == PSMT4 ? offset >> 1u : offset;
                    const uint8_t mask = static_cast<uint8_t>(0x0Fu << outShift);
                    m_vram[address] = static_cast<uint8_t>((m_vram[address] & ~mask) | (value << outShift));
                    m_known[address] |= mask;
                    touched[address / kPageBytes] = true;
                }
                else
                {
                    const uint32_t bytes = bits / 8u;
                    std::memcpy(m_vram.data() + offset, input + pixel * bytes, bytes);
                    std::memset(m_known.data() + offset, 0xFFu, bytes);
                    touched[offset / kPageBytes] = true;
                }
            }
        for (size_t page = 0; page < kPages; ++page)
            if (touched[page])
            {
                m_pageKnown[page] = true;
                ++m_pageVersion[page];
            }
    }

    void local_copy(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t,
                    uint32_t base, uint32_t stride, uint32_t psm, uint32_t x, uint32_t y,
                    uint32_t width, uint32_t height) override
    {
        // Direction, overlap, supersampling and format aliases make a host-side copy unsafe as evidence.
        if (transferBits(psm))
            gpu_write(ParallelGS::compute_page_rect(base, x, y, width, height, stride, psm));
        else
            invalidate();
    }

    void gpu_write(const ParallelGS::PageRect &rect) override
    {
        for (uint32_t y = 0; y < std::min(rect.page_height, kPages); ++y)
            for (uint32_t x = 0; x < std::min(rect.page_width, kPages); ++x)
            {
                const uint32_t page = (rect.base_page + y * rect.page_stride + x) & (kPages - 1u);
                if (!m_pageKnown[page])
                    continue;
                m_pageKnown[page] = false;
                ++m_pageVersion[page];
                std::memset(m_known.data() + page * kPageBytes, 0u, kPageBytes);
            }
    }

    void clut_load(uint64_t tex0, uint64_t) override
    {
        using namespace ParallelGS;
        const uint32_t count = paletteSize((tex0 >> 20u) & 63u);
        if (!count)
            return;
        ++m_paletteVersion;
        if (((tex0 >> 51u) & 15u) != PSMCT32 || (tex0 & (1ull << 55u)) ||
            (count == 256u && ((tex0 >> 56u) & 15u)))
        {
            m_paletteKnown.fill(false);
            return;
        }

        const uint32_t base = (tex0 >> 37u) & 0x3FFFu;
        const uint32_t bank = ((tex0 >> 56u) & 15u) * 16u;
        for (uint32_t i = 0; i < count; ++i)
        {
            const uint32_t j = count == 16u ? i :
                (i & 0xE7u) | ((i & 0x08u) << 1u) | ((i & 0x10u) >> 1u);
            const uint32_t rowWidth = count == 16u ? 8u : 16u;
            const uint32_t offset = pixelOffset(PSMCT32, base, 1u, j % rowWidth, j / rowWidth) + 3u;
            const uint32_t entry = (bank + i) & 255u;
            m_palette[entry] = m_vram[offset];
            m_paletteKnown[entry] = m_known[offset] == 0xFFu;
        }
    }

    std::shared_ptr<const ParallelGS::TextureOpacity> opacity(uint64_t tex0, const Vulkan::Image *replacement) override
    {
        using namespace ParallelGS;
        if (replacement)
            return nullptr;

        const uint32_t psm = (tex0 >> 20u) & 63u;
        const uint32_t entries = paletteSize(psm);
        const uint32_t tw = (tex0 >> 26u) & 15u, th = (tex0 >> 30u) & 15u;
        if (tw > 10u || th > 10u || (psm != PSMCT32 && (!entries || ((tex0 >> 51u) & 15u) != PSMCT32)))
            return nullptr;

        if (m_cache.size() >= 512u)
            m_cache.clear();
        auto &entry = m_cache[tex0];
        if (entry.valid && (!entries || entry.paletteVersion == m_paletteVersion) &&
            std::all_of(entry.pages.begin(), entry.pages.end(), [&](const auto &page)
                        { return page.second == m_pageVersion[page.first]; }))
            return entry.opacity;

        entry = {};
        entry.valid = true;
        entry.paletteVersion = m_paletteVersion;
        entry.opacity = measure(tex0, 1u << tw, 1u << th, entries != 0u, entry.pages);
        return entry.opacity;
    }

private:
    static constexpr uint32_t kVramBytes = 4u * 1024u * 1024u;
    static constexpr uint32_t kPageBytes = 8192u;
    static constexpr uint32_t kPages = kVramBytes / kPageBytes;
    using Pages = std::vector<std::pair<uint32_t, uint64_t>>;

    struct CacheEntry
    {
        bool valid = false;
        uint64_t paletteVersion = 0u;
        Pages pages;
        std::shared_ptr<const ParallelGS::TextureOpacity> opacity;
    };

    static uint32_t paletteSize(uint32_t psm)
    {
        using namespace ParallelGS;
        switch (psm)
        {
        case PSMT8: case PSMT8H: return 256u;
        case PSMT4: case PSMT4HL: case PSMT4HH: return 16u;
        default: return 0u;
        }
    }

    static uint32_t transferBits(uint32_t psm)
    {
        using namespace ParallelGS;
        switch (psm)
        {
        case PSMCT32: case PSMZ32: return 32u;
        case PSMCT24: case PSMZ24: return 24u;
        case PSMCT16: case PSMCT16S: case PSMZ16: case PSMZ16S: return 16u;
        case PSMT8: case PSMT8H: return 8u;
        case PSMT4: case PSMT4HL: case PSMT4HH: return 4u;
        default: return 0u;
        }
    }

    static uint32_t pixelOffset(uint32_t psm, uint32_t base, uint32_t stride, uint32_t x, uint32_t y)
    {
        using namespace ParallelGS;
        const uint32_t address = swizzle_PS2(x & 2047u, y & 2047u, base, stride, psm, kVramBytes - 1u);
        switch (psm)
        {
        case PSMT4: case PSMT8: return address;
        case PSMT8H: case PSMT4HL: case PSMT4HH: return address * 4u + 3u;
        case PSMCT16: case PSMCT16S: case PSMZ16: case PSMZ16S: return address * 2u;
        default: return address * 4u;
        }
    }

    std::shared_ptr<const ParallelGS::TextureOpacity> measure(uint64_t tex0, uint32_t width, uint32_t height,
                                                              bool paletted, Pages &pages) const
    {
        using namespace ParallelGS;
        const uint32_t psm = (tex0 >> 20u) & 63u;
        const uint32_t base = tex0 & 0x3FFFu, stride = (tex0 >> 14u) & 63u;
        const uint32_t bank = (tex0 >> 56u) & 15u;

        const uint32_t cols = std::clamp(width / 4u, 1u, 64u), rows = std::clamp(height / 4u, 1u, 64u);
        auto result = std::make_shared<TextureOpacity>();
        result->cols = cols;
        result->rows = rows;
        result->lo.assign(size_t(cols) * rows, 0xFFu);
        result->hi.assign(size_t(cols) * rows, 0u);
        std::array<bool, kPages> seen{};
        for (uint32_t y = 0; y < height; ++y)
            for (uint32_t x = 0; x < width; ++x)
            {
                uint32_t at = pixelOffset(psm, base, stride, x, y);
                uint32_t shift = 0;
                uint8_t mask = 0xFFu;
                if (psm == PSMT4 || psm == PSMT4HL || psm == PSMT4HH)
                {
                    shift = psm == PSMT4HH ? 4u : psm == PSMT4 ? (at & 1u) * 4u : 0u;
                    if (psm == PSMT4)
                        at >>= 1u;
                    mask = static_cast<uint8_t>(0x0Fu << shift);
                }
                else if (!paletted)
                    at += 3u;

                const uint32_t page = at / kPageBytes;
                if (!seen[page])
                {
                    seen[page] = true;
                    pages.emplace_back(page, m_pageVersion[page]);
                }
                if ((m_known[at] & mask) != mask)
                    return nullptr;

                uint8_t alpha = static_cast<uint8_t>((m_vram[at] & mask) >> shift);
                if (paletted)
                {
                    const uint32_t index = std::min(bank + alpha / 16u, 15u) * 16u + (alpha & 15u);
                    if (!m_paletteKnown[index])
                        return nullptr;
                    alpha = m_palette[index];
                }
                const size_t cell = size_t(y * rows / height) * cols + (x * cols / width);
                result->lo[cell] = std::min(result->lo[cell], alpha);
                result->hi[cell] = std::max(result->hi[cell], alpha);
            }
        result->sum();
        return result;
    }

    std::vector<uint8_t> m_vram, m_known;
    std::array<bool, kPages> m_pageKnown{};
    std::array<uint64_t, kPages> m_pageVersion{};
    std::array<uint8_t, 256> m_palette{};
    std::array<bool, 256> m_paletteKnown{};
    uint64_t m_paletteVersion = 0u;
    std::unordered_map<uint64_t, CacheEntry> m_cache;
};

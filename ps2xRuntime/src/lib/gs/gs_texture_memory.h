#pragma once

#include "gs_interface.hpp"
#include "gs_util.hpp"
#define XXH_INLINE_ALL
#include "xxhash.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <emmintrin.h>
#include <optional>
#include <span>
#include <unordered_map>
#include <vector>

// The bytes observed by the host are shared by texture naming and the optional opacity proof.
class GSTextureMemory final : public ParallelGS::TextureWatch
{
public:
    static constexpr uint32_t VramBytes = 4u * 1024u * 1024u;
    static constexpr uint32_t PageBytes = 8192u;
    static constexpr uint32_t Pages = VramBytes / PageBytes;
    static constexpr uint32_t BlockBytes = 256u;

    explicit GSTextureMemory(std::span<const uint8_t> initial, bool proveOpacity)
        : m_vram(VramBytes), m_known(VramBytes), m_proveOpacity(proveOpacity)
    {
        if (initial.size() == VramBytes)
        {
            std::copy(initial.begin(), initial.end(), m_vram.begin());
            std::fill(m_known.begin(), m_known.end(), 0xFFu);
            m_blockLanes.fill(AllLanes);
            m_pageKnown.fill(true);
        }
    }

    void invalidate()
    {
        std::fill(m_known.begin(), m_known.end(), 0u);
        m_blockLanes.fill(0u);
        m_pageKnown.fill(false);
        invalidate_clut();
        for (auto &version : m_pageVersion)
            ++version;
        m_opacity.clear();
        m_byContent.clear();
        m_pageHash.fill({});
    }

    void invalidate_clut() override
    {
        m_paletteKnown.fill(false);
        hashPalette();
    }

    bool pageKnown(uint32_t page) const { return m_pageKnown[page]; }

    // Which parts of a replacement image are opaque, measured from its RGBA pixels, so draws that use it can be
    // proven opaque as well.
    void setImageOpacity(const Vulkan::Image *image, const uint32_t *pixels, uint32_t width, uint32_t height)
    {
        if (!m_proveOpacity || !image || !pixels || !width || !height)
            return;
        auto result = std::make_shared<ParallelGS::TextureOpacity>();
        result->cols = std::clamp(width / 4u, 1u, 64u);
        result->rows = std::clamp(height / 4u, 1u, 64u);
        result->lo.assign(size_t(result->cols) * result->rows, 0xFFu);
        result->hi.assign(size_t(result->cols) * result->rows, 0u);
        for (uint32_t y = 0; y < height; ++y)
            for (uint32_t x = 0; x < width; ++x)
            {
                const auto alpha = static_cast<uint8_t>(pixels[size_t(y) * width + x] >> 24u);
                const size_t cell = size_t(uint64_t(y) * result->rows / height) * result->cols +
                                    size_t(uint64_t(x) * result->cols / width);
                result->lo[cell] = std::min(result->lo[cell], alpha);
                result->hi[cell] = std::max(result->hi[cell], alpha);
            }
        result->sum();
        m_imageOpacity[image] = std::move(result);
    }

    const std::vector<uint8_t> &knownBytes() const { return m_known; }
    const std::array<bool, 512> &knownPalette() const { return m_paletteKnown; }

    void restoreKnownState(std::span<const uint8_t> vram, std::span<const uint8_t> known,
                           const std::array<bool, 512> &paletteKnown, const uint8_t *palette)
    {
        invalidate();
        if (vram.size() != VramBytes || known.size() != VramBytes)
            return;
        std::copy(vram.begin(), vram.end(), m_vram.begin());
        std::copy(known.begin(), known.end(), m_known.begin());
        for (uint32_t page = 0; page < Pages; ++page)
        {
            const auto first = m_known.begin() + page * PageBytes;
            m_pageKnown[page] = std::any_of(first, first + PageBytes, [](uint8_t mask) { return mask != 0; });
        }
        m_paletteKnown = paletteKnown;
        std::memcpy(m_palette.data(), palette, sizeof(m_palette));
        hashPalette();
    }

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

    static uint32_t expandColor(uint32_t psm, uint32_t value, uint64_t texa)
    {
        using namespace ParallelGS;
        const uint32_t ta0 = texa & 0xFFu, ta1 = (texa >> 32u) & 0xFFu;
        const bool aem = (texa >> 15u) & 1u;
        if (psm == PSMCT24 || psm == PSMZ24)
            return value | ((aem && !value ? 0u : ta0) << 24u);
        if (transferBits(psm) == 16u)
        {
            const uint32_t rgb = value & 0x7FFFu;
            const uint32_t alpha = (value & 0x8000u) ? ta1 : (aem && !rgb) ? 0u : ta0;
            return ((rgb & 31u) << 3u) | ((rgb & 0x3E0u) << 6u) | ((rgb & 0x7C00u) << 9u) | (alpha << 24u);
        }
        return value;
    }

    class Address
    {
    public:
        Address(uint32_t psm, uint32_t base, uint32_t stride)
            : m_psm(psm), m_base(base), m_stride(stride)
        {
            using namespace ParallelGS;
            switch (psm)
            {
            case PSMCT32: case PSMCT24: case PSMT8H: case PSMT4HL: case PSMT4HH:
                useTable<PSMCT32, 6, 5, 64>(); break;
            case PSMCT16: useTable<PSMCT16, 6, 6, 128>(); break;
            case PSMCT16S: useTable<PSMCT16S, 6, 6, 128>(); break;
            case PSMT8: useTable<PSMT8, 7, 6, 256>(); break;
            case PSMT4: useTable<PSMT4, 7, 7, 512>(); break;
            default: break;
            }
        }

        uint32_t units(uint32_t x, uint32_t y) const
        {
            x &= 2047u;
            y &= 2047u;
            if (!m_table)
                return ParallelGS::swizzle_PS2(x, y, m_base, m_stride, m_psm, VramBytes - 1u);
            const uint32_t page = (y >> m_heightBits) * m_rowPages + (x >> m_widthBits);
            const uint32_t offset = ((y & ((1u << m_heightBits) - 1u)) << m_widthBits) |
                                    (x & ((1u << m_widthBits) - 1u));
            return (m_base * m_blockUnits + page * m_blockUnits * 32u + m_table[offset]) & m_unitMask;
        }

        uint32_t psm() const { return m_psm; }
        bool tabled() const { return m_table != nullptr; }

        // units() over a rectangle, row by row: put(address, index of the pixel).
        template <typename Put>
        void forEach(uint32_t x, uint32_t y, uint32_t width, uint32_t height, Put put) const
        {
            const uint32_t perPage = m_blockUnits * 32u;
            const uint32_t xMask = (1u << m_widthBits) - 1u, yMask = (1u << m_heightBits) - 1u;
            size_t index = 0;
            for (uint32_t row = 0; row < height; ++row)
            {
                const uint32_t py = (y + row) & 2047u;
                const uint16_t *line = m_table + ((py & yMask) << m_widthBits);
                const uint32_t rowStart = m_base * m_blockUnits + (py >> m_heightBits) * m_rowPages * perPage;
                for (uint32_t col = 0; col < width; ++col, ++index)
                {
                    const uint32_t px = (x + col) & 2047u;
                    put((rowStart + (px >> m_widthBits) * perPage + line[px & xMask]) & m_unitMask, index);
                }
            }
        }

    private:
        template <uint32_t Psm, uint32_t WidthBits, uint32_t HeightBits, uint32_t BlockUnits>
        void useTable()
        {
            static const auto table = []
            {
                std::array<uint16_t, 1u << (WidthBits + HeightBits)> result{};
                for (uint32_t y = 0; y < (1u << HeightBits); ++y)
                    for (uint32_t x = 0; x < (1u << WidthBits); ++x)
                        result[(y << WidthBits) | x] = static_cast<uint16_t>(
                            ParallelGS::swizzle_PS2(x, y, 0, 1, Psm, VramBytes - 1u));
                return result;
            }();
            m_table = table.data();
            m_widthBits = WidthBits;
            m_heightBits = HeightBits;
            m_blockUnits = BlockUnits;
            m_unitMask = VramBytes / BlockBytes * BlockUnits - 1u;
            m_rowPages = BlockUnits >= 256u ? m_stride >> 1u : m_stride;
        }

        const uint16_t *m_table = nullptr;
        uint32_t m_psm, m_base, m_stride;
        uint32_t m_widthBits = 0, m_heightBits = 0, m_blockUnits = 0, m_unitMask = 0, m_rowPages = 0;
    };

    // The formats whose pixels fill their blocks, so that a whole block can be moved at once.
    static bool blockSize(uint32_t psm, uint32_t &width, uint32_t &height)
    {
        using namespace ParallelGS;
        switch (psm)
        {
        case PSMCT32: case PSMT8H: width = 8u; height = 8u; return true;
        case PSMCT16: case PSMCT16S: width = 16u; height = 8u; return true;
        case PSMT8: width = 16u; height = 16u; return true;
        case PSMT4: width = 32u; height = 16u; return true;
        default: return false;
        }
    }

    std::optional<uint32_t> texel(const Address &address, uint32_t x, uint32_t y) const
    {
        return read(location(address, x, y));
    }

    std::span<const uint8_t> block(uint32_t address) const
    {
        if (!allKnown(address, BlockBytes))
            return {};
        return std::span<const uint8_t>(m_vram).subspan(address, BlockBytes);
    }

    uint64_t pageVersion(uint32_t page) const { return m_pageVersion[page]; }

    // What a page holds (and which of it is known), worked out once per upload.
    uint64_t pageHash(uint32_t page)
    {
        auto &cached = m_pageHash[page];
        if (!cached.valid || cached.version != m_pageVersion[page])
        {
            static const uint64_t whole = []
            {
                const std::vector<uint8_t> bytes(PageBytes, 0xFFu);
                return XXH3_64bits(bytes.data(), PageBytes);
            }();
            const auto lanes = m_blockLanes.begin() + page * PageBlocks;
            const uint64_t known = std::all_of(lanes, lanes + PageBlocks, [](uint8_t l) { return l == AllLanes; })
                                       ? whole
                                       : XXH3_64bits(m_known.data() + size_t(page) * PageBytes, PageBytes);
            cached = {true, m_pageVersion[page],
                      XXH3_64bits_withSeed(m_vram.data() + size_t(page) * PageBytes, PageBytes, known)};
        }
        return cached.hash;
    }

    std::optional<uint32_t> paletteColor(uint64_t tex0, uint64_t texa, uint32_t index) const
    {
        using namespace ParallelGS;
        const uint32_t psm = (tex0 >> 51u) & 15u;
        const bool wide = psm == PSMCT32 || psm == PSMCT24;
        if (!wide && psm != PSMCT16 && psm != PSMCT16S)
            return std::nullopt;
        const uint32_t bank = (tex0 >> 56u) & (wide ? 15u : 31u);
        const uint32_t at = std::min(bank + index / 16u, wide ? 15u : 31u) * 16u + (index & 15u);
        if (!m_paletteKnown[at] || (wide && !m_paletteKnown[at + 256u]))
            return std::nullopt;
        return wide ? uint32_t(m_palette[at]) | (uint32_t(m_palette[at + 256u]) << 16u)
                    : expandColor(psm, m_palette[at], texa);
    }

    void upload(const void *source, uint32_t base, uint32_t stride, uint32_t psm,
                uint32_t x, uint32_t y, uint32_t width, uint32_t height) override
    {
        const uint32_t bits = transferBits(psm);
        if (!source || !bits)
        {
            invalidate();
            return;
        }
        const auto *input = static_cast<const uint8_t *>(source);
        const Address address(psm, base, stride);
        PageSet touched{};
        if (address.tabled())
            uploadRect(input, address, x, y, width, height, touched);
        else
        {
            size_t pixel = 0;
            for (uint32_t row = 0; row < height; ++row)
                for (uint32_t col = 0; col < width; ++col, ++pixel)
                {
                    const auto at = location(address, x + col, y + row);
                    uint32_t value = 0;
                    std::memcpy(&value, input + pixel * (bits / 8u), bits / 8u); // the 4-bit formats are all tabled
                    store(at, value);
                    touched[at.byte / PageBytes] = true;
                }
        }
        markUpdated(touched);
    }

    void local_copy(uint32_t sbp, uint32_t sbw, uint32_t spsm, uint32_t sx, uint32_t sy,
                    uint32_t dbp, uint32_t dbw, uint32_t dpsm, uint32_t dx, uint32_t dy,
                    uint32_t width, uint32_t height) override
    {
        using namespace ParallelGS;
        if (!width || !height)
            return;
        if (!transferBits(dpsm))
        {
            invalidate();
            return;
        }

        const auto dest = compute_page_rect(dbp, dx, dy, width, height, dbw, dpsm);
        if (dx + width > 2048u || dy + height > 2048u)
        {
            invalidate();
            return;
        }
        if (spsm != dpsm || sx + width > 2048u || sy + height > 2048u)
        {
            gpu_write(dest);
            return;
        }

        PageSet sourcePages{};
        visitPages(compute_page_rect(sbp, sx, sy, width, height, sbw, spsm),
                   [&](uint32_t page) { sourcePages[page] = true; });
        bool overlap = false;
        visitPages(dest, [&](uint32_t page) { overlap |= sourcePages[page]; });
        if (overlap)
        {
            gpu_write(dest);
            return;
        }

        const Address source(spsm, sbp, sbw), target(dpsm, dbp, dbw);
        PageSet touched{};
        if (copyBlocks(source, sx, sy, target, dx, dy, width, height, touched))
        {
            markUpdated(touched);
            return;
        }
        touched = {};
        if (source.tabled())
        {
            if (!readRect(source, sx, sy, width, height))
            {
                gpu_write(dest);
                return;
            }
            uploadRect(m_copy.data(), target, dx, dy, width, height, touched);
            markUpdated(touched);
            return;
        }
        for (uint32_t y = 0; y < height; ++y)
            for (uint32_t x = 0; x < width; ++x)
            {
                const auto from = texel(source, sx + x, sy + y);
                if (!from)
                {
                    gpu_write(dest);
                    return;
                }
                const auto to = location(target, dx + x, dy + y);
                // Mark immediately so conservative invalidation also covers writes before an unknown texel.
                m_pageKnown[to.byte / PageBytes] = true;
                store(to, *from);
                touched[to.byte / PageBytes] = true;
            }
        markUpdated(touched);
    }

    void gpu_write(const ParallelGS::PageRect &rect) override
    {
        visitPages(rect, [&](uint32_t page)
        {
            if (!m_pageKnown[page])
                return;
            m_pageKnown[page] = false;
            ++m_pageVersion[page];
            std::memset(m_known.data() + page * PageBytes, 0u, PageBytes);
            std::memset(m_blockLanes.data() + page * PageBlocks, 0u, PageBlocks);
        });
    }

    void clut_load(uint64_t tex0, uint64_t texclut) override
    {
        using namespace ParallelGS;
        const uint32_t count = paletteSize((tex0 >> 20u) & 63u);
        if (!count)
            return;
        uint32_t psm = (tex0 >> 51u) & 15u;
        if (psm == PSMCT24)
            psm = PSMCT32;
        if (psm != PSMCT32 && psm != PSMCT16 && psm != PSMCT16S)
        {
            invalidate_clut();
            return;
        }

        const bool wide = psm == PSMCT32;
        const bool linear = tex0 & (1ull << 55u);
        const uint32_t limit = wide ? 256u : 512u;
        const uint32_t start = ((tex0 >> 56u) & (wide ? 15u : 31u)) * 16u;
        // Nonzero offsets for 256-color CSM2 palettes can write across the CLUT banks.
        if (linear && count == 256u && start)
        {
            invalidate_clut();
            return;
        }

        const uint32_t base = (tex0 >> 37u) & 0x3FFFu;
        if (!linear)
        {
            loadPalette(psm, base, start, count == 256u ? start : 0u, std::min(count, limit - start));
            hashPalette();
            return;
        }
        const Address address(psm, base, uint32_t(texclut & 63u));
        for (uint32_t i = 0; i < std::min(count, limit - start); ++i)
        {
            const uint32_t column = uint32_t((texclut >> 6u) & 63u) * 16u + i;
            const uint32_t row = uint32_t((texclut >> 12u) & 1023u);
            const uint32_t at = start + i;
            const auto color = texel(address, column, row);
            m_paletteKnown[at] = color.has_value();
            if (color)
                m_palette[at] = static_cast<uint16_t>(*color);
            if (wide)
            {
                m_paletteKnown[at + 256u] = color.has_value();
                if (color)
                    m_palette[at + 256u] = static_cast<uint16_t>(*color >> 16u);
            }
        }
        hashPalette();
    }

    std::shared_ptr<const ParallelGS::TextureOpacity> opacity(uint64_t tex0, const Vulkan::Image *replacement) override
    {
        using namespace ParallelGS;
        if (!m_proveOpacity)
            return nullptr;
        if (replacement)
        {
            const auto found = m_imageOpacity.find(replacement);
            return found == m_imageOpacity.end() ? nullptr : found->second;
        }

        const uint32_t psm = (tex0 >> 20u) & 63u;
        const uint32_t entries = paletteSize(psm);
        const uint32_t tw = (tex0 >> 26u) & 15u, th = (tex0 >> 30u) & 15u;
        if (tw > 10u || th > 10u || (psm != PSMCT32 && (!entries || ((tex0 >> 51u) & 15u) != PSMCT32)))
            return nullptr;

        if (m_opacity.size() >= 4096u)
            m_opacity.clear();
        auto &entry = m_opacity[tex0];
        if (entry.valid && (!entries || entry.paletteVersion == m_paletteVersion) &&
            std::all_of(entry.pages.begin(), entry.pages.end(),
                        [&](const auto &page) { return page.second == pageVersion(page.first); }))
            return entry.result;
        entry = {};
        entry.valid = true;
        entry.paletteVersion = m_paletteVersion;
        // Games upload the same textures again and again, and every upload moves the page version. Reading the
        // texels costs far more than hashing their pages, so a result is kept by what the texture holds.
        const auto rect = compute_page_rect(tex0 & 0x3FFFu, 0, 0, 1u << tw, 1u << th, (tex0 >> 14u) & 63u, psm);
        // A texture over pages nothing is known about, such as one the GPU drew, cannot be proven.
        bool unknown = false;
        visitPages(rect, [&](uint32_t page)
        {
            if (!m_pageKnown[page])
            {
                unknown = true;
                entry.pages.emplace_back(page, pageVersion(page));
            }
        });
        if (unknown)
            return nullptr;
        m_key.clear();
        m_key.push_back(tex0 & 0x3FFFFFFFFull);
        visitPages(rect, [&](uint32_t page)
        {
            m_key.push_back(pageHash(page));
            entry.pages.emplace_back(page, pageVersion(page));
        });
        for (uint32_t i = 0; i < entries; ++i)
        {
            const auto color = paletteColor(tex0, 0, i);
            m_key.push_back(color ? *color >> 24u : 256u);
        }
        const uint64_t key = XXH3_64bits(m_key.data(), m_key.size() * sizeof(uint64_t));
        if (const auto found = m_byContent.find(key); found != m_byContent.end())
            return entry.result = found->second;
        entry.result = measure(tex0, 1u << tw, 1u << th, entries != 0u);
        if (m_byContent.size() >= 8192u)
            m_byContent.clear();
        m_byContent.emplace(key, entry.result);
        return entry.result;
    }

    template <typename Visitor>
    static void visitPages(const ParallelGS::PageRect &rect, Visitor visit)
    {
        for (uint32_t y = 0; y < std::min(rect.page_height, Pages); ++y)
            for (uint32_t x = 0; x < std::min(rect.page_width, Pages); ++x)
                visit((rect.base_page + y * rect.page_stride + x) & (Pages - 1u));
    }

private:
    using PageSet = std::array<bool, Pages>;
    static constexpr uint32_t PageBlocks = PageBytes / BlockBytes;
    static constexpr uint8_t AllLanes = 15u, TopLane = 8u;
    using Versions = std::vector<std::pair<uint32_t, uint64_t>>;

    // The palette is told apart by what it holds: games load the same one again before nearly every draw.
    void hashPalette()
    {
        const uint64_t known = XXH3_64bits(m_paletteKnown.data(), sizeof(m_paletteKnown));
        m_paletteVersion = XXH3_64bits_withSeed(m_palette.data(), sizeof(m_palette), known);
    }

    struct CacheEntry
    {
        bool valid = false;
        uint64_t paletteVersion = 0;
        Versions pages;
        std::shared_ptr<const ParallelGS::TextureOpacity> result;
    };

    struct Location
    {
        uint32_t byte, size, shift;
        uint8_t mask;
    };

    static Location location(const Address &address, uint32_t x, uint32_t y)
    {
        using namespace ParallelGS;
        const uint32_t units = address.units(x, y);
        switch (address.psm())
        {
        case PSMT4:
            return {units / 2u, 1u, (units & 1u) * 4u, static_cast<uint8_t>(units & 1u ? 0xF0u : 0x0Fu)};
        case PSMT4HL: return {units * 4u + 3u, 1u, 0u, 0x0Fu};
        case PSMT4HH: return {units * 4u + 3u, 1u, 4u, 0xF0u};
        case PSMT8H: return {units * 4u + 3u, 1u, 0u, 0xFFu};
        case PSMT8: return {units, 1u, 0u, 0xFFu};
        case PSMCT16: case PSMCT16S: case PSMZ16: case PSMZ16S:
            return {units * 2u, 2u, 0u, 0xFFu};
        case PSMCT24: case PSMZ24: return {units * 4u, 3u, 0u, 0xFFu};
        default: return {units * 4u, 4u, 0u, 0xFFu};
        }
    }

    std::optional<uint32_t> read(const Location &at) const
    {
        for (uint32_t i = 0; i < at.size; ++i)
            if ((m_known[at.byte + i] & at.mask) != at.mask)
                return std::nullopt;
        uint32_t pixel = 0;
        std::memcpy(&pixel, m_vram.data() + at.byte, at.size);
        return at.size == 1u ? (pixel & at.mask) >> at.shift : pixel;
    }

    void store(const Location &at, uint32_t pixel)
    {
        if (at.mask != 0xFFu)
            m_vram[at.byte] = static_cast<uint8_t>((m_vram[at.byte] & ~at.mask) | ((pixel << at.shift) & at.mask));
        else
            std::memcpy(m_vram.data() + at.byte, &pixel, at.size);
        for (uint32_t i = 0; i < at.size; ++i)
            m_known[at.byte + i] |= at.mask;
    }

    bool allKnown(uint32_t address, uint32_t size) const
    {
        if (size == BlockBytes && m_blockLanes[address / BlockBytes] == AllLanes)
            return true;
        const uint8_t *known = m_known.data() + address;
        __m128i all = _mm_set1_epi8(-1);
        for (uint32_t i = 0; i < size; i += 16u)
            all = _mm_and_si128(all, _mm_loadu_si128(reinterpret_cast<const __m128i *>(known + i)));
        return _mm_movemask_epi8(_mm_cmpeq_epi8(all, _mm_set1_epi8(-1))) == 0xFFFF;
    }

    // Where the pixels of a block come from, in the order the block holds them: y * Width + x.
    template <uint32_t Psm, uint32_t Width, uint32_t Height>
    static const std::array<uint16_t, Width * Height> &blockOrder()
    {
        static const auto order = []
        {
            std::array<uint16_t, Width * Height> result{};
            for (uint32_t y = 0; y < Height; ++y)
                for (uint32_t x = 0; x < Width; ++x)
                    result[ParallelGS::swizzle_PS2(x, y, 0, 1, Psm, VramBytes - 1u)] =
                        static_cast<uint16_t>(y * Width + x);
            return result;
        }();
        return order;
    }

    template <uint32_t Psm>
    static void blockOf16(uint8_t *out, const uint8_t *input, size_t pitch)
    {
        uint8_t rows[256];
        for (uint32_t y = 0; y < 8u; ++y)
            std::memcpy(rows + y * 32u, input + y * pitch, 32u);
        const auto &order = blockOrder<Psm, 16, 8>();
        for (uint32_t i = 0; i < 128u; ++i)
            std::memcpy(out + i * 2u, rows + order[i] * 2u, 2u);
    }

    // Textures and screens are sent in whole blocks, or nearly: the rows that fill blocks go block by block, and
    // the rest pixel by pixel.
    void uploadRect(const uint8_t *input, const Address &address, uint32_t x, uint32_t y, uint32_t width,
                    uint32_t height, PageSet &touched)
    {
        uint32_t bw = 0, bh = 0;
        const uint32_t first = blockSize(address.psm(), bw, bh) ? (bh - (y & (bh - 1u))) & (bh - 1u) : height;
        if (!bw || ((x | width) & (bw - 1u)) || x + width > 2048u || y + height > 2048u || first + bh > height)
        {
            uploadTabled(input, address, x, y, width, height, touched);
            return;
        }
        const uint32_t middle = (height - first) & ~(bh - 1u), last = height - first - middle;
        const size_t pitch = size_t(width) * transferBits(address.psm()) / 8u;
        if (first)
            uploadTabled(input, address, x, y, width, first, touched);
        uploadBlocks(input + first * pitch, address, x, y + first, width, middle, touched);
        if (last)
            uploadTabled(input + (first + middle) * pitch, address, x, y + first + middle, width, last, touched);
    }

    void uploadBlocks(const uint8_t *input, const Address &address, uint32_t x, uint32_t y, uint32_t width,
                      uint32_t height, PageSet &touched)
    {
        using namespace ParallelGS;
        uint32_t bw = 0, bh = 0;
        blockSize(address.psm(), bw, bh);
        const uint32_t psm = address.psm();
        const size_t pitch = size_t(width) * transferBits(psm) / 8u, across = size_t(bw) * transferBits(psm) / 8u;
        for (uint32_t row = 0; row < height; row += bh)
            for (uint32_t col = 0, n = 0; col < width; col += bw, ++n)
            {
                const uint32_t at = location(address, x + col, y + row).byte & ~(BlockBytes - 1u);
                const uint8_t *from = input + row * pitch + n * across;
                uint8_t *out = m_vram.data() + at, *known = m_known.data() + at;
                touched[at / PageBytes] = true;
                uint8_t &lanes = m_blockLanes[at / BlockBytes];
                if (psm == PSMT8H)
                {
                    blockT8H(out, from, pitch);
                    if (!(lanes & TopLane))
                        for (uint32_t i = 3; i < BlockBytes; i += 4u)
                            known[i] = 0xFFu;
                    lanes |= TopLane;
                    continue;
                }
                if (lanes != AllLanes)
                    std::memset(known, 0xFF, BlockBytes);
                lanes = AllLanes;
                switch (psm)
                {
                case PSMCT32: blockOf32(out, from, pitch); break;
                case PSMCT16: blockOf16<PSMCT16>(out, from, pitch); break;
                case PSMCT16S: blockOf16<PSMCT16S>(out, from, pitch); break;
                case PSMT8:
                {
                    uint8_t rows[256];
                    for (uint32_t i = 0; i < 16u; ++i)
                        std::memcpy(rows + i * 16u, from + i * pitch, 16u);
                    const auto &order = blockOrder<PSMT8, 16, 16>();
                    for (uint32_t i = 0; i < 256u; ++i)
                        out[i] = rows[order[i]];
                    break;
                }
                default: // PSMT4
                {
                    uint8_t rows[512];
                    const __m128i low = _mm_set1_epi8(15);
                    for (uint32_t i = 0; i < 16u; ++i)
                    {
                        const __m128i line = _mm_loadu_si128(reinterpret_cast<const __m128i *>(from + i * pitch));
                        const __m128i even = _mm_and_si128(line, low), odd = _mm_and_si128(_mm_srli_epi16(line, 4), low);
                        _mm_storeu_si128(reinterpret_cast<__m128i *>(rows + i * 32u), _mm_unpacklo_epi8(even, odd));
                        _mm_storeu_si128(reinterpret_cast<__m128i *>(rows + i * 32u + 16u), _mm_unpackhi_epi8(even, odd));
                    }
                    const auto &order = blockOrder<PSMT4, 32, 16>();
                    for (uint32_t i = 0; i < 256u; ++i)
                        out[i] = static_cast<uint8_t>(rows[order[i * 2u]] | (rows[order[i * 2u + 1u]] << 4u));
                    break;
                }
                }
            }
    }

    // Two rows of a 32-bit block lie interleaved, two pixels of one and two of the other.
    static void blockOf32(uint8_t *out, const uint8_t *input, size_t pitch)
    {
        auto *to = reinterpret_cast<__m128i *>(out);
        for (uint32_t row = 0; row < 8u; row += 2u, to += 4)
        {
            const auto *a = reinterpret_cast<const __m128i *>(input + row * pitch);
            const auto *b = reinterpret_cast<const __m128i *>(input + (row + 1u) * pitch);
            const __m128i a0 = _mm_loadu_si128(a), a1 = _mm_loadu_si128(a + 1);
            const __m128i b0 = _mm_loadu_si128(b), b1 = _mm_loadu_si128(b + 1);
            _mm_storeu_si128(to, _mm_unpacklo_epi64(a0, b0));
            _mm_storeu_si128(to + 1, _mm_unpackhi_epi64(a0, b0));
            _mm_storeu_si128(to + 2, _mm_unpacklo_epi64(a1, b1));
            _mm_storeu_si128(to + 3, _mm_unpackhi_epi64(a1, b1));
        }
    }

    // The same order, with each pixel in the top byte of a word whose other bytes stay.
    static void blockT8H(uint8_t *out, const uint8_t *input, size_t pitch)
    {
        const __m128i zero = _mm_setzero_si128(), top = _mm_set1_epi32(int(0xFF000000u));
        for (uint32_t row = 0; row < 8u; row += 2u)
        {
            const __m128i a = _mm_loadl_epi64(reinterpret_cast<const __m128i *>(input + row * pitch));
            const __m128i b = _mm_loadl_epi64(reinterpret_cast<const __m128i *>(input + (row + 1u) * pitch));
            const __m128i pixels = _mm_unpacklo_epi16(a, b);
            const __m128i low = _mm_unpacklo_epi8(zero, pixels), high = _mm_unpackhi_epi8(zero, pixels);
            const __m128i words[4] = {_mm_unpacklo_epi16(zero, low), _mm_unpackhi_epi16(zero, low),
                                      _mm_unpacklo_epi16(zero, high), _mm_unpackhi_epi16(zero, high)};
            for (const __m128i &word : words)
            {
                auto *to = reinterpret_cast<__m128i *>(out);
                _mm_storeu_si128(to, _mm_or_si128(_mm_andnot_si128(top, _mm_loadu_si128(to)), word));
                out += 16;
            }
        }
    }

    // False when the copy is not one of whole blocks, or when part of the source is unknown.
    bool copyBlocks(const Address &source, uint32_t sx, uint32_t sy, const Address &target, uint32_t dx, uint32_t dy,
                    uint32_t width, uint32_t height, PageSet &touched)
    {
        uint32_t bw = 0, bh = 0;
        if (source.psm() == ParallelGS::PSMT8H || !blockSize(source.psm(), bw, bh) ||
            ((sx | dx | width) & (bw - 1u)) || ((sy | dy | height) & (bh - 1u)))
            return false;
        for (uint32_t y = 0; y < height; y += bh)
            for (uint32_t x = 0; x < width; x += bw)
            {
                const uint32_t from = location(source, sx + x, sy + y).byte & ~(BlockBytes - 1u);
                const uint32_t to = location(target, dx + x, dy + y).byte & ~(BlockBytes - 1u);
                if (!allKnown(from, BlockBytes))
                    return false;
                m_pageKnown[to / PageBytes] = true; // as in the loop per pixel
                std::memcpy(m_vram.data() + to, m_vram.data() + from, BlockBytes);
                std::memset(m_known.data() + to, 0xFF, BlockBytes);
                m_blockLanes[to / BlockBytes] = AllLanes;
                touched[to / PageBytes] = true;
            }
        return true;
    }

    // A rectangle as a transfer would send it, in m_copy. False when part of it is unknown.
    bool readRect(const Address &address, uint32_t x, uint32_t y, uint32_t width, uint32_t height)
    {
        using namespace ParallelGS;
        const uint32_t bits = transferBits(address.psm());
        m_copy.assign((size_t(width) * height * bits + 7u) / 8u, 0u);
        uint8_t *out = m_copy.data();
        const uint8_t *vram = m_vram.data(), *known = m_known.data();
        uint32_t missing = 0;
        const auto whole = [&](uint32_t unitBytes, auto bytes)
        {
            address.forEach(x, y, width, height, [&](uint32_t unit, size_t i)
            {
                const size_t at = size_t(unit) * unitBytes;
                uint32_t mask = 0;
                std::memcpy(&mask, known + at, bytes);
                missing |= mask ^ uint32_t((1ull << (bytes * 8u)) - 1u);
                std::memcpy(out + i * bytes, vram + at, bytes);
            });
        };
        const auto nibble = [&](size_t i, uint32_t value) { out[i / 2u] |= uint8_t(value << ((i & 1u) * 4u)); };
        const auto top = [&](uint32_t shift)
        {
            address.forEach(x, y, width, height, [&](uint32_t unit, size_t i)
            {
                const size_t at = size_t(unit) * 4u + 3u;
                missing |= ~(uint32_t(known[at]) >> shift) & 15u;
                nibble(i, (vram[at] >> shift) & 15u);
            });
        };
        switch (address.psm())
        {
        case PSMCT32: whole(4u, std::integral_constant<size_t, 4>{}); break;
        case PSMCT24: whole(4u, std::integral_constant<size_t, 3>{}); break;
        case PSMCT16: case PSMCT16S: whole(2u, std::integral_constant<size_t, 2>{}); break;
        case PSMT8: whole(1u, std::integral_constant<size_t, 1>{}); break;
        case PSMT8H:
            address.forEach(x, y, width, height, [&](uint32_t unit, size_t i)
            {
                const size_t at = size_t(unit) * 4u + 3u;
                missing |= known[at] ^ 0xFFu;
                out[i] = vram[at];
            });
            break;
        case PSMT4HL: top(0u); break;
        case PSMT4HH: top(4u); break;
        default: // PSMT4
            address.forEach(x, y, width, height, [&](uint32_t unit, size_t i)
            {
                const uint32_t shift = (unit & 1u) * 4u;
                missing |= ~(uint32_t(known[unit / 2u]) >> shift) & 15u;
                nibble(i, (vram[unit / 2u] >> shift) & 15u);
            });
            break;
        }
        return !missing;
    }

    // A palette in the arrangement nearly all games use (CSM1): the places of its colors never change.
    template <uint32_t Psm>
    static const std::array<uint16_t, 512> &paletteOrder()
    {
        static const auto order = []
        {
            std::array<uint16_t, 512> result{};
            const Address address(Psm, 0, 1);
            for (uint32_t i = 0; i < 512u; ++i)
                result[i] = static_cast<uint16_t>(
                    address.units((i & 7u) | ((i & 16u) >> 1u), ((i >> 3u) & 1u) | ((i >> 4u) & 14u)));
            return result;
        }();
        return order;
    }

    void loadPalette(uint32_t psm, uint32_t base, uint32_t start, uint32_t first, uint32_t count)
    {
        using namespace ParallelGS;
        const auto load = [&](const std::array<uint16_t, 512> &order, uint32_t bytes)
        {
            const uint32_t block = base * BlockBytes;
            for (uint32_t i = 0; i < count; ++i)
            {
                const uint32_t at = (block + order[first + i] * bytes) & (VramBytes - 1u), to = start + i;
                uint32_t color = 0, known = bytes == 4u ? 0u : 0xFFFF0000u;
                std::memcpy(&color, m_vram.data() + at, bytes);
                std::memcpy(&known, m_known.data() + at, bytes);
                const bool whole = known == 0xFFFFFFFFu;
                m_paletteKnown[to] = whole;
                m_palette[to] = whole ? static_cast<uint16_t>(color) : m_palette[to];
                if (bytes == 4u)
                {
                    m_paletteKnown[to + 256u] = whole;
                    m_palette[to + 256u] = whole ? static_cast<uint16_t>(color >> 16u) : m_palette[to + 256u];
                }
            }
        };
        if (psm == PSMCT32)
            load(paletteOrder<PSMCT32>(), 4u);
        else if (psm == PSMCT16)
            load(paletteOrder<PSMCT16>(), 2u);
        else
            load(paletteOrder<PSMCT16S>(), 2u);
    }

    // Menus send whole screens every frame: one loop per format, nothing decided per pixel.
    void uploadTabled(const uint8_t *input, const Address &address, uint32_t x, uint32_t y, uint32_t width,
                      uint32_t height, PageSet &touched)
    {
        using namespace ParallelGS;
        uint8_t *vram = m_vram.data(), *known = m_known.data();
        const auto whole = [&](uint32_t unit, size_t i, auto bytes)
        {
            const size_t at = size_t(unit) * bytes;
            std::memcpy(vram + at, input + i * bytes, bytes);
            std::memset(known + at, 0xFF, bytes);
            touched[at / PageBytes] = true;
        };
        const auto part = [&](size_t at, uint8_t mask, uint32_t value)
        {
            vram[at] = static_cast<uint8_t>((vram[at] & ~mask) | (value & mask));
            known[at] |= mask;
            touched[at / PageBytes] = true;
        };
        const auto nibble = [&](size_t i) { return uint32_t(input[i / 2u] >> ((i & 1u) * 4u)) & 15u; };
        const auto each = [&](auto put) { address.forEach(x, y, width, height, put); };
        switch (address.psm())
        {
        case PSMCT32:
            each([&](uint32_t a, size_t i) { whole(a, i, std::integral_constant<size_t, 4>{}); });
            break;
        case PSMCT24:
            each([&](uint32_t a, size_t i)
            {
                const size_t at = size_t(a) * 4u;
                std::memcpy(vram + at, input + i * 3u, 3u);
                std::memset(known + at, 0xFF, 3u);
                touched[at / PageBytes] = true;
            });
            break;
        case PSMCT16: case PSMCT16S:
            each([&](uint32_t a, size_t i) { whole(a, i, std::integral_constant<size_t, 2>{}); });
            break;
        case PSMT8:
            each([&](uint32_t a, size_t i) { whole(a, i, std::integral_constant<size_t, 1>{}); });
            break;
        case PSMT4:
            each([&](uint32_t a, size_t i)
            {
                const uint32_t shift = (a & 1u) * 4u;
                part(a / 2u, static_cast<uint8_t>(0x0Fu << shift), nibble(i) << shift);
            });
            break;
        case PSMT8H:
            each([&](uint32_t a, size_t i) { part(size_t(a) * 4u + 3u, 0xFFu, input[i]); });
            break;
        case PSMT4HL:
            each([&](uint32_t a, size_t i) { part(size_t(a) * 4u + 3u, 0x0Fu, nibble(i)); });
            break;
        case PSMT4HH:
            each([&](uint32_t a, size_t i) { part(size_t(a) * 4u + 3u, 0xF0u, nibble(i) << 4u); });
            break;
        default:
            break;
        }
    }

    void markUpdated(const PageSet &touched)
    {
        for (uint32_t page = 0; page < Pages; ++page)
            if (touched[page])
            {
                m_pageKnown[page] = true;
                ++m_pageVersion[page];
            }
    }

    std::shared_ptr<const ParallelGS::TextureOpacity> measure(uint64_t tex0, uint32_t width, uint32_t height,
                                                              bool paletted) const
    {
        const uint32_t psm = (tex0 >> 20u) & 63u;
        const Address address(psm, tex0 & 0x3FFFu, (tex0 >> 14u) & 63u);
        const uint32_t cols = std::clamp(width / 4u, 1u, 64u), rows = std::clamp(height / 4u, 1u, 64u);
        auto result = std::make_shared<ParallelGS::TextureOpacity>();
        result->cols = cols;
        result->rows = rows;
        result->lo.assign(size_t(cols) * rows, 0xFFu);
        result->hi.assign(size_t(cols) * rows, 0u);
        // What each texel stands for: an alpha, or 256 for a palette entry that is not known.
        std::array<uint16_t, 256> alphas;
        for (uint32_t i = 0; i < 256u; ++i)
        {
            const auto color = paletted ? paletteColor(tex0, 0, i) : std::optional<uint32_t>(i << 24u);
            alphas[i] = static_cast<uint16_t>(color ? *color >> 24u : 256u);
        }
        const uint8_t *vram = m_vram.data(), *known = m_known.data();
        const uint32_t perCell = width / cols;
        uint32_t missing = 0, unknown = 0;
        // One loop per format: where the byte of a texel is, and which bits of it.
        const auto run = [&](auto place)
        {
            for (uint32_t y = 0; y < height && !missing && !(unknown & 256u); ++y)
            {
                const size_t cells = size_t(y * rows / height) * cols;
                uint8_t *lo = result->lo.data() + cells, *hi = result->hi.data() + cells;
                uint32_t low = 255u, high = 0u;
                address.forEach(0, y, width, 1u, [&](uint32_t unit, size_t x)
                {
                    const auto [at, shift, mask] = place(unit);
                    missing |= ~(uint32_t(known[at]) >> shift) & mask;
                    const uint32_t alpha = alphas[(vram[at] >> shift) & mask];
                    unknown |= alpha;
                    low = std::min(low, alpha);
                    high = std::max(high, alpha);
                    if ((x + 1u) % perCell == 0u)
                    {
                        const size_t cell = x / perCell;
                        lo[cell] = std::min(lo[cell], static_cast<uint8_t>(low));
                        hi[cell] = std::max(hi[cell], static_cast<uint8_t>(high));
                        low = 255u;
                        high = 0u;
                    }
                });
            }
        };
        struct Place { uint32_t at, shift, mask; };
        switch (psm)
        {
        case ParallelGS::PSMT8: run([](uint32_t u) { return Place{u, 0u, 255u}; }); break;
        case ParallelGS::PSMT4: run([](uint32_t u) { return Place{u / 2u, (u & 1u) * 4u, 15u}; }); break;
        case ParallelGS::PSMT4HL: run([](uint32_t u) { return Place{u * 4u + 3u, 0u, 15u}; }); break;
        case ParallelGS::PSMT4HH: run([](uint32_t u) { return Place{u * 4u + 3u, 4u, 15u}; }); break;
        default: run([](uint32_t u) { return Place{u * 4u + 3u, 0u, 255u}; }); break; // PSMT8H and PSMCT32
        }
        if (missing || (unknown & 256u))
            return nullptr;
        result->sum();
        return result;
    }

    std::vector<uint8_t> m_vram, m_known;
    PageSet m_pageKnown{};
    std::array<uint64_t, Pages> m_pageVersion{};
    std::array<uint16_t, 512> m_palette{};
    std::array<bool, 512> m_paletteKnown{};
    // Blocks whose bytes are all known, one bit for each byte of a 32-bit word. A clear bit says nothing: only
    // transfers of whole blocks set them.
    std::array<uint8_t, VramBytes / BlockBytes> m_blockLanes{};
    std::vector<uint8_t> m_copy;
    uint64_t m_paletteVersion = 0;
    bool m_proveOpacity;
    std::unordered_map<uint64_t, CacheEntry> m_opacity;
    struct PageHash
    {
        bool valid = false;
        uint64_t version = 0, hash = 0;
    };
    std::array<PageHash, Pages> m_pageHash{};
    std::unordered_map<uint64_t, std::shared_ptr<const ParallelGS::TextureOpacity>> m_byContent;
    std::vector<uint64_t> m_key;
    std::unordered_map<const Vulkan::Image *, std::shared_ptr<const ParallelGS::TextureOpacity>> m_imageOpacity;
};

#pragma once

#include "gs_interface.hpp"
#include "gs_util.hpp"
#define XXH_INLINE_ALL
#include "xxhash.h"

#include <algorithm>
#include <array>
#include <cstring>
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
            m_pageKnown.fill(true);
        }
    }

    void invalidate()
    {
        std::fill(m_known.begin(), m_known.end(), 0u);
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

    std::optional<uint32_t> texel(const Address &address, uint32_t x, uint32_t y) const
    {
        return read(location(address, x, y));
    }

    std::span<const uint8_t> block(uint32_t address) const
    {
        const auto known = std::span<const uint8_t>(m_known).subspan(address, BlockBytes);
        if (std::any_of(known.begin(), known.end(), [](uint8_t byte) { return byte != 0xFFu; }))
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
            const uint64_t known = XXH3_64bits(m_known.data() + size_t(page) * PageBytes, PageBytes);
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
            uploadTabled(input, address, x, y, width, height, touched);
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
        const Address address(psm, base, uint32_t(linear ? texclut & 63u : 1u));
        for (uint32_t i = 0; i < std::min(count, limit - start); ++i)
        {
            const uint32_t readIndex = !linear && count == 256u ? i + start : i;
            const uint32_t column = linear ? uint32_t((texclut >> 6u) & 63u) * 16u + i
                                          : (readIndex & 7u) | ((readIndex & 16u) >> 1u);
            const uint32_t row = linear ? uint32_t((texclut >> 12u) & 1023u)
                                       : ((readIndex >> 3u) & 1u) | ((readIndex >> 4u) & 14u);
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
        Versions read;
        entry.result = measure(tex0, 1u << tw, 1u << th, entries != 0u, read);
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
                                                              bool paletted, Versions &versions) const
    {
        const uint32_t psm = (tex0 >> 20u) & 63u;
        const Address address(psm, tex0 & 0x3FFFu, (tex0 >> 14u) & 63u);
        const uint32_t cols = std::clamp(width / 4u, 1u, 64u), rows = std::clamp(height / 4u, 1u, 64u);
        auto result = std::make_shared<ParallelGS::TextureOpacity>();
        result->cols = cols;
        result->rows = rows;
        result->lo.assign(size_t(cols) * rows, 0xFFu);
        result->hi.assign(size_t(cols) * rows, 0u);
        PageSet seen{};
        for (uint32_t y = 0; y < height; ++y)
            for (uint32_t x = 0; x < width; ++x)
            {
                auto at = location(address, x, y);
                if (!paletted)
                {
                    at.byte += 3u;
                    at.size = 1u;
                }
                const uint32_t page = at.byte / PageBytes;
                if (!seen[page])
                {
                    seen[page] = true;
                    versions.emplace_back(page, pageVersion(page));
                }
                auto value = read(at);
                if (!value)
                    return nullptr;
                if (paletted)
                {
                    value = paletteColor(tex0, 0, *value);
                    if (!value)
                        return nullptr;
                    *value >>= 24u;
                }
                const auto alpha = static_cast<uint8_t>(*value);
                const size_t cell = size_t(y * rows / height) * cols + (x * cols / width);
                result->lo[cell] = std::min(result->lo[cell], alpha);
                result->hi[cell] = std::max(result->hi[cell], alpha);
            }
        result->sum();
        return result;
    }

    std::vector<uint8_t> m_vram, m_known;
    PageSet m_pageKnown{};
    std::array<uint64_t, Pages> m_pageVersion{};
    std::array<uint16_t, 512> m_palette{};
    std::array<bool, 512> m_paletteKnown{};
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

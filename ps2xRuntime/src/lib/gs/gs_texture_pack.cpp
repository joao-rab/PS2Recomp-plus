#if defined(PS2X_HAVE_VULKAN_GS)
#include "gs_texture_pack.h"
#include "ThreadNaming.h"

#define XXH_INLINE_ALL
#include "xxhash.h"
#define STBI_ONLY_PNG
#define STBI_NO_STDIO
#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"
#define STBI_WRITE_NO_STDIO
#define STB_IMAGE_WRITE_STATIC
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

#include <atomic>
#include <charconv>
#include <chrono>
#include <cinttypes>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <exception>
#include <fstream>
#include <mutex>
#include <string_view>
#include <thread>
#include <unordered_set>

namespace fs = std::filesystem;

namespace
{
    using namespace ParallelGS;
    constexpr size_t kPreloadBytes = 64u * 1024u * 1024u;
    constexpr size_t kDumpBytes = 64u * 1024u * 1024u;
    constexpr size_t kImageBytes = 256u * 1024u * 1024u;
    constexpr size_t kMaxPixels = 8192u * 8192u;
    constexpr size_t kMaxFileBytes = 128u * 1024u * 1024u;
    constexpr size_t kTextureKeys = 8192;
    constexpr size_t kContentKeys = 65536;
    constexpr size_t kDumpNames = 65536;
    constexpr size_t kDumpJobs = 64;
    constexpr size_t kProvidedImages = 6;
    constexpr uint32_t kOldColorComponentBit = 1u << 14u;

    struct TextureFormat
    {
        uint32_t blockWidth, blockHeight;
        bool wholeBlock;
    };

    TextureFormat textureFormat(uint32_t psm)
    {
        switch (psm)
        {
        case PSMCT32: case PSMZ32: return {8, 8, true};
        case PSMCT16: case PSMCT16S: case PSMZ16: case PSMZ16S: return {16, 8, false};
        case PSMT8: return {16, 16, true};
        case PSMT4: return {32, 16, true};
        default: return {8, 8, false};
        }
    }

    struct Region
    {
        uint32_t start = 0, size = 0;
    };

    Region textureRegion(uint32_t mode, uint32_t low, uint32_t high, uint32_t size)
    {
        if (mode == 2u && high >= low)
        {
            const uint32_t width = high - low + 1u;
            if (width < size || high >= size)
                return {low, width};
        }
        if (mode == 3u && low)
        {
            const uint32_t width = (low | high) - high + 1u;
            if (width < size || (high && width == size))
                return {high, width};
        }
        return {};
    }

    std::string asciiLower(std::string text)
    {
        for (char &c : text)
            if (c >= 'A' && c <= 'Z')
                c = static_cast<char>(c - 'A' + 'a');
        return text;
    }

    std::string textureName(uint64_t textureHash, std::optional<uint64_t> paletteHash,
                            uint32_t xRegion, uint32_t yRegion, uint32_t formatBits)
    {
        char part[40]{};
        std::snprintf(part, sizeof(part), "%" PRIx64, textureHash);
        std::string name(part);
        if (paletteHash)
        {
            std::snprintf(part, sizeof(part), "-%" PRIx64, *paletteHash);
            name += part;
        }
        if (xRegion || yRegion)
        {
            std::snprintf(part, sizeof(part), "-r%ux%u", xRegion, yRegion);
            name += part;
        }
        std::snprintf(part, sizeof(part), "-%08x", formatBits);
        return name + part;
    }

    template <typename T>
    bool parseHex(std::string_view part, T &out)
    {
        const auto [end, error] = std::from_chars(part.data(), part.data() + part.size(), out, 16);
        return error == std::errc{} && end == part.data() + part.size();
    }

    std::string replacementName(const fs::path &path)
    {
        const auto utf8 = path.stem().u8string();
        const std::string stem = asciiLower(std::string(utf8.begin(), utf8.end()));
        const auto first = stem.find('-');
        if (first == std::string::npos)
            return {};
        const auto last = stem.rfind('-');
        const std::string_view key(stem);
        uint64_t textureHash = 0, paletteHash = 0;
        uint32_t format = 0;
        if (!parseHex(key.substr(0, first), textureHash) || !parseHex(key.substr(last + 1), format))
            return {};
        if (first != last && !parseHex(key.substr(first + 1, last - first - 1), paletteHash))
            return {};
        return textureName(textureHash, first != last ? std::optional<uint64_t>(paletteHash) : std::nullopt,
                           0, 0, format & ~kOldColorComponentBit);
    }

    struct Texture
    {
        uint32_t width = 0, height = 0;
        std::vector<uint32_t> pixels;
    };

    Texture decodePng(const fs::path &path)
    {
        std::error_code error;
        const auto size = fs::file_size(path, error);
        if (error || !size || size > kMaxFileBytes)
            return {};
        std::ifstream input(path, std::ios::binary);
        std::vector<uint8_t> encoded(static_cast<size_t>(size));
        if (!input.read(reinterpret_cast<char *>(encoded.data()), static_cast<std::streamsize>(encoded.size())))
            return {};

        int width = 0, height = 0, components = 0;
        const int bytes = static_cast<int>(encoded.size());
        if (!stbi_info_from_memory(encoded.data(), bytes, &width, &height, &components) ||
            width < 1 || height < 1 || width > 8192 || height > 8192 || size_t(width) * height > kMaxPixels)
            return {};

        std::unique_ptr<stbi_uc, decltype(&stbi_image_free)> pixels(
            stbi_load_from_memory(encoded.data(), bytes, &width, &height, &components, 4), stbi_image_free);
        if (!pixels)
            return {};

        Texture texture{static_cast<uint32_t>(width), static_cast<uint32_t>(height), {}};
        texture.pixels.resize(size_t(width) * height);
        const auto *rgba = pixels.get();
        for (size_t i = 0; i < texture.pixels.size(); ++i)
        {
            uint32_t alpha = rgba[i * 4u + 3u];
            if (components == 1 || components == 3)
                alpha = 128u;
            texture.pixels[i] = uint32_t(rgba[i * 4u]) | (uint32_t(rgba[i * 4u + 1u]) << 8u) |
                                (uint32_t(rgba[i * 4u + 2u]) << 16u) | (alpha << 24u);
        }
        return texture;
    }

    Texture downsample(const Texture &previous)
    {
        Texture next{std::max(1u, previous.width / 2u), std::max(1u, previous.height / 2u), {}};
        next.pixels.resize(size_t(next.width) * next.height);
        for (uint32_t y = 0; y < next.height; ++y)
            for (uint32_t x = 0; x < next.width; ++x)
            {
                std::array<uint32_t, 3> weighted{};
                uint32_t alpha = 0;
                for (uint32_t dy = 0; dy < 2u; ++dy)
                    for (uint32_t dx = 0; dx < 2u; ++dx)
                    {
                        const uint32_t sx = std::min(x * 2u + dx, previous.width - 1u);
                        const uint32_t sy = std::min(y * 2u + dy, previous.height - 1u);
                        const uint32_t pixel = previous.pixels[size_t(sy) * previous.width + sx];
                        const uint32_t opacity = pixel >> 24u;
                        alpha += opacity;
                        for (uint32_t channel = 0; channel < 3u; ++channel)
                            weighted[channel] += ((pixel >> (channel * 8u)) & 255u) * opacity;
                    }
                uint32_t result = ((alpha + 2u) / 4u) << 24u;
                if (alpha)
                    for (uint32_t channel = 0; channel < 3u; ++channel)
                        result |= ((weighted[channel] + alpha / 2u) / alpha) << (channel * 8u);
                next.pixels[size_t(y) * next.width + x] = result;
            }
        return next;
    }

    void writePng(const fs::path &path, const Texture &texture)
    {
        std::error_code error;
        const uint64_t serial = static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
        const fs::path scratch = path.parent_path() / (".ps2x-png-" + std::to_string(serial));
        if (!fs::create_directory(scratch, error))
            return;
        const auto temporary = scratch / "image.png";
        const auto append = [](void *context, void *data, int size)
        {
            static_cast<std::ofstream *>(context)->write(static_cast<const char *>(data), size);
        };
        std::ofstream stream(temporary, std::ios::binary);
        const bool encoded = stream &&
            stbi_write_png_to_func(append, &stream, int(texture.width), int(texture.height), 4,
                                   texture.pixels.data(), int(texture.width * 4u));
        stream.close();
        if (encoded && stream)
        {
            fs::create_hard_link(temporary, path, error);
            if (error)
                fs::copy_file(temporary, path, fs::copy_options::none, error);
            if (error && error != std::errc::file_exists)
                std::fprintf(stderr, "[texture-pack] Could not publish a PNG dump\n");
        }
        else
            std::fprintf(stderr, "[texture-pack] Could not write a PNG dump\n");
        fs::remove(temporary, error);
        fs::remove(scratch, error);
    }
}

struct GSTexturePack::Impl
{
    struct Entry
    {
        explicit Entry(fs::path file) : path(std::move(file)) {}
        const fs::path path;
        std::mutex mutex;
        Texture preloaded;
        bool failed = false;
        Vulkan::ImageHandle image;
        uint32_t levels = 0;
        size_t bytes = 0;
        uint64_t used = 0;
    };

    struct Dump
    {
        fs::path path;
        Texture texture;
    };

    struct HashKey
    {
        uint64_t layout, alpha;
        uint32_t x, y, width, height;
        bool operator==(const HashKey &) const = default;
    };

    struct HashKeyHasher
    {
        size_t operator()(const HashKey &key) const
        {
            const std::array<uint64_t, 4> words{key.layout, key.alpha,
                                              uint64_t(key.x) << 32u | key.y,
                                              uint64_t(key.width) << 32u | key.height};
            return static_cast<size_t>(XXH3_64bits(words.data(), sizeof(words)));
        }
    };

    struct HashEntry
    {
        using Versions = std::vector<std::pair<uint32_t, uint64_t>>;
        Versions pages;
        std::optional<uint64_t> value;
    };

    Impl(fs::path directory, GSTextureMemory &shadow) : root(std::move(directory)), memory(shadow) {}

    ~Impl()
    {
        if (worker.joinable())
        {
            {
                std::lock_guard lock(queueMutex);
                closing = true;
            }
            wake.notify_one();
            worker.join();
        }
    }

    void index()
    {
        const auto directory = root / "replacements";
        std::error_code error;
        std::vector<fs::path> paths;
        for (fs::recursive_directory_iterator it(directory, fs::directory_options::skip_permission_denied, error), end;
             !error && it != end; it.increment(error))
        {
            std::error_code statusError;
            if (fs::is_regular_file(it->symlink_status(statusError)) &&
                (it->path().extension() == ".png" ||
                 asciiLower(it->path().extension().generic_string()) == ".png"))
                paths.push_back(it->path());
        }
        std::sort(paths.begin(), paths.end());
        std::deque<Entry *> ready;
        for (const auto &path : paths)
        {
            auto key = replacementName(path);
            if (key.empty() || files.contains(key))
                continue;
            auto entry = std::make_unique<Entry>(path);
            ready.push_back(entry.get());
            files.emplace(std::move(key), std::move(entry));
        }
        {
            std::lock_guard lock(queueMutex);
            preloads = std::move(ready);
        }
        std::fprintf(stderr, "[texture-pack] Indexed %zu PNG replacements\n", files.size());
        indexed = true;
    }

    bool setModes(bool load, bool write)
    {
        replaceEnabled = load;
        dumpEnabled = write;
        if (load && !indexed)
            index();
        if (write)
        {
            std::error_code error;
            fs::create_directories(root / "dumps", error);
            if (error)
            {
                std::fprintf(stderr, "[texture-pack] Could not create the dumps directory\n");
                dumpEnabled = false;
            }
        }
        if ((replaceEnabled || dumpEnabled) && !worker.joinable())
            worker = std::thread([this] { run(); });
        {
            std::lock_guard lock(queueMutex);
            preloadEnabled = replaceEnabled;
        }
        wake.notify_one();
        return !write || dumpEnabled;
    }

    void run()
    {
        ThreadNaming::SetCurrentThreadName("Texture files");
        for (;;)
        {
            Entry *entry = nullptr;
            Dump dump;
            {
                std::unique_lock lock(queueMutex);
                wake.wait(lock, [&] { return closing || !dumps.empty() ||
                                             (preloadEnabled && !preloads.empty() && preloadBytes.load() < kPreloadBytes); });
                if (!dumps.empty())
                {
                    dump = std::move(dumps.front());
                    dumps.pop_front();
                }
                else if (closing)
                    return;
                else
                {
                    entry = preloads.front();
                    preloads.pop_front();
                }
            }
            try
            {
                if (entry)
                    preload(*entry);
                else
                    writePng(dump.path, dump.texture);
            }
            catch (const std::exception &error)
            {
                std::fprintf(stderr, "[texture-pack] File job failed: %s\n", error.what());
            }
            if (!entry)
            {
                std::lock_guard lock(queueMutex);
                queuedDumpBytes -= dump.texture.pixels.size() * 4u;
            }
        }
    }

    void preload(Entry &entry)
    {
        std::lock_guard lock(entry.mutex);
        if (entry.failed || entry.image || !entry.preloaded.pixels.empty())
            return;

        auto texture = decodePng(entry.path);
        const size_t size = texture.pixels.size() * 4u;
        if (size && size <= kPreloadBytes - preloadBytes.load())
        {
            entry.preloaded = std::move(texture);
            preloadBytes.fetch_add(size);
        }
    }

    std::optional<uint64_t> contentHash(const HashKey &key, const GSTextureMemory::Address &address,
                                        const TextureFormat &format, bool hasPalette, bool hasXRegion)
    {
        if (const auto hit = hashes.find(key); hit != hashes.end() &&
            std::all_of(hit->second.pages.begin(), hit->second.pages.end(),
                        [&](const auto &page) { return memory.pageVersion(page.first) == page.second; }))
            return hit->second.value;
        if (hashes.size() >= kTextureKeys)
            hashes.clear();
        auto &entry = hashes[key];
        entry = {};

        // Menus upload the same textures again every frame, which moves the page versions. The same layout over
        // pages that hold the same bytes is the same texture: no need to read it again.
        const uint32_t tex0 = static_cast<uint32_t>(key.layout);
        const auto rect = compute_page_rect(tex0 & 0x3FFFu, key.x, key.y, key.width, key.height,
                                            (tex0 >> 14u) & 63u, address.psm());
        contentKey.assign({key.layout, key.alpha, uint64_t(key.x) << 32u | key.y,
                           uint64_t(key.width) << 32u | key.height, uint64_t(hasXRegion)});
        HashEntry::Versions covered;
        bool unknown = false;
        GSTextureMemory::visitPages(rect, [&](uint32_t page)
        {
            unknown |= !memory.pageKnown(page);
            contentKey.push_back(memory.pageHash(page));
            covered.emplace_back(page, memory.pageVersion(page));
        });
        // Nothing is known of a page the GPU drew, so there is nothing to name.
        if (unknown)
        {
            entry.pages = std::move(covered);
            return std::nullopt;
        }
        const uint64_t content = XXH3_64bits(contentKey.data(), contentKey.size() * sizeof(uint64_t));
        if (const auto known = byContent.find(content); known != byContent.end())
        {
            entry.pages = std::move(covered);
            entry.value = known->second;
            return entry.value;
        }
        std::array<bool, GSTextureMemory::Pages> seen{};
        const auto observe = [&](uint32_t offset)
        {
            const uint32_t page = offset / GSTextureMemory::PageBytes;
            if (!seen[page])
            {
                seen[page] = true;
                entry.pages.emplace_back(page, memory.pageVersion(page));
            }
        };

        XXH3_state_t state;
        XXH3_64bits_reset(&state);
        if (key.width < format.blockWidth || key.height < format.blockHeight ||
            !format.wholeBlock || hasXRegion || key.y)
        {
            const uint32_t units = GSTextureMemory::transferBits(address.psm());
            const bool upper = address.psm() == PSMT8H || address.psm() == PSMT4HL || address.psm() == PSMT4HH;
            const uint32_t storageBits = upper || units == 24u ? 32u : units;
            std::vector<uint8_t> row(size_t(key.width) * (hasPalette ? 1u : 4u));
            for (uint32_t y = key.y; y < key.y + key.height; ++y)
            {
                for (uint32_t x = 0; x < key.width; ++x)
                {
                    const uint32_t at = address.units(key.x + x, y);
                    observe(at * storageBits / 8u);
                    const auto pixel = memory.texel(address, key.x + x, y);
                    if (!pixel)
                        return std::nullopt;
                    if (hasPalette)
                        row[x] = static_cast<uint8_t>(*pixel);
                    else
                    {
                        const uint32_t rgba = GSTextureMemory::expandColor(address.psm(), *pixel, key.alpha);
                        std::memcpy(row.data() + x * 4u, &rgba, sizeof(rgba));
                    }
                }
                XXH3_64bits_update(&state, row.data(), row.size());
            }
        }
        else
        {
            const uint32_t blockPixels = format.blockWidth * format.blockHeight;
            for (uint32_t y = key.y; y < key.y + key.height; y += format.blockHeight)
                for (uint32_t x = key.x; x < key.x + key.width; x += format.blockWidth)
                {
                    const uint32_t at = address.units(x, y) / blockPixels * GSTextureMemory::BlockBytes;
                    observe(at);
                    const auto bytes = memory.block(at);
                    if (bytes.empty())
                        return std::nullopt;
                    XXH3_64bits_update(&state, bytes.data(), bytes.size());
                }
        }
        entry.value = XXH3_64bits_digest(&state);
        if (byContent.size() >= kContentKeys)
            byContent.clear();
        byContent.emplace(content, *entry.value);
        return entry.value;
    }

    void dump(const std::string &name, const HashKey &key, const GSTextureMemory::Address &address,
              std::span<const uint32_t> palette)
    {
        if (dumped.contains(name))
            return;
        const auto path = root / "dumps" / (name + ".png");
        std::error_code error;
        if (fs::exists(path, error))
        {
            rememberDump(name);
            return;
        }

        const size_t size = size_t(key.width) * key.height * 4u;
        {
            std::lock_guard lock(queueMutex);
            if (dumps.size() >= kDumpJobs || queuedDumpBytes + size > kDumpBytes)
                return;
        }
        Texture texture{key.width, key.height, {}};
        texture.pixels.reserve(size / 4u);
        for (uint32_t y = key.y; y < key.y + key.height; ++y)
            for (uint32_t x = key.x; x < key.x + key.width; ++x)
            {
                const auto pixel = memory.texel(address, x, y);
                if (!pixel)
                    return;
                texture.pixels.push_back(palette.empty() ? GSTextureMemory::expandColor(address.psm(), *pixel, key.alpha)
                                                         : palette[*pixel]);
            }
        {
            std::lock_guard lock(queueMutex);
            dumps.push_back({path, std::move(texture)});
            queuedDumpBytes += size;
        }
        rememberDump(name);
        wake.notify_one();
    }

    void rememberDump(const std::string &name)
    {
        if (dumped.size() >= kDumpNames)
            dumped.clear();
        dumped.insert(name);
    }

    Vulkan::ImageHandle replacement(Entry &entry, uint32_t levels, Vulkan::Device &device)
    {
        std::unique_lock lock(entry.mutex);
        if (entry.failed)
            return entry.image;
        entry.used = ++imageUse;
        if (entry.image && entry.levels >= levels)
            return entry.image;

        Texture base = std::move(entry.preloaded);
        if (!base.pixels.empty())
        {
            {
                std::lock_guard queueLock(queueMutex);
                preloadBytes.fetch_sub(base.pixels.size() * 4u);
            }
            wake.notify_one();
        }
        else
            base = decodePng(entry.path);
        const uint32_t maxSize = device.get_gpu_properties().limits.maxImageDimension2D;
        if (base.pixels.empty() || base.width > maxSize || base.height > maxSize)
        {
            entry.failed = true;
            std::fprintf(stderr, "[texture-pack] Invalid or unsupported replacement PNG\n");
            return entry.image;
        }

        std::vector<Texture> mipmaps;
        mipmaps.push_back(std::move(base));
        while (mipmaps.size() < levels && (mipmaps.back().width > 1u || mipmaps.back().height > 1u))
            mipmaps.push_back(downsample(mipmaps.back()));
        std::vector<Vulkan::ImageInitialData> initial;
        size_t bytes = 0;
        for (const auto &mip : mipmaps)
        {
            initial.push_back({mip.pixels.data(), 0, 0});
            bytes += mip.pixels.size() * 4u;
        }
        const auto &mip = mipmaps.front();
        auto info = Vulkan::ImageCreateInfo::immutable_2d_image(mip.width, mip.height, VK_FORMAT_R8G8B8A8_UNORM);
        info.levels = static_cast<uint32_t>(mipmaps.size());
        if (bytes > kImageBytes)
        {
            entry.failed = true;
            return entry.image;
        }

        while (imageBytes - entry.bytes + bytes > kImageBytes)
        {
            Entry *oldest = nullptr;
            for (auto &[name, candidate] : files)
                if (candidate.get() != &entry && candidate->bytes && (!oldest || candidate->used < oldest->used))
                    oldest = candidate.get();
            if (!oldest)
                break;
            std::lock_guard evictLock(oldest->mutex);
            imageBytes -= oldest->bytes;
            oldest->image.reset();
            oldest->levels = 0;
            oldest->bytes = 0;
        }

        auto image = device.create_image(info, initial.data());
        if (!image)
        {
            entry.failed = true;
            return entry.image;
        }
        memory.setImageOpacity(image.get(), mipmaps.front().pixels.data(), mip.width, mip.height);
        imageBytes -= entry.bytes;
        entry.image = std::move(image);
        entry.bytes = bytes;
        entry.levels = levels;
        imageBytes += entry.bytes;
        return entry.image;
    }

    // The game's own textures (see GSTextureProvider), the last few kept.
    Vulkan::ImageHandle provided(const GSTextureSource &source, const GSTextureMemory::Address &address,
                                 uint32_t levels, Vulkan::Device &device)
    {
        const uint64_t revision = provider->revision();
        for (const auto &kept : made)
            if (kept.hash == source.hash && kept.palette == source.paletteHash && kept.revision == revision)
                return kept.image;
        std::vector<uint8_t> indices(size_t(source.width) * source.height);
        for (uint32_t y = 0; y < source.height; ++y)
            for (uint32_t x = 0; x < source.width; ++x)
            {
                const auto pixel = memory.texel(address, x, y);
                if (!pixel)
                    return {};
                indices[size_t(y) * source.width + x] = static_cast<uint8_t>(*pixel);
            }
        GSGameImage out;
        const uint32_t maxSize = device.get_gpu_properties().limits.maxImageDimension2D;
        if (!provider->make(source, indices, out) || !out.width || !out.height || out.width > maxSize ||
            out.height > maxSize || out.rgba.size() != size_t(out.width) * out.height * 4u)
            return {};
        std::vector<Texture> mipmaps;
        mipmaps.push_back({out.width, out.height, std::vector<uint32_t>(size_t(out.width) * out.height)});
        std::memcpy(mipmaps.back().pixels.data(), out.rgba.data(), out.rgba.size());
        while (mipmaps.size() < levels && (mipmaps.back().width > 1u || mipmaps.back().height > 1u))
            mipmaps.push_back(downsample(mipmaps.back()));
        std::vector<Vulkan::ImageInitialData> initial;
        for (const auto &mip : mipmaps)
            initial.push_back({mip.pixels.data(), 0, 0});
        auto info = Vulkan::ImageCreateInfo::immutable_2d_image(out.width, out.height, VK_FORMAT_R8G8B8A8_UNORM);
        info.levels = static_cast<uint32_t>(mipmaps.size());
        auto image = device.create_image(info, initial.data());
        if (!image)
            return {};
        memory.setImageOpacity(image.get(), mipmaps.front().pixels.data(), out.width, out.height);
        if (made.size() >= kProvidedImages)
            made.pop_front();
        made.push_back({source.hash, source.paletteHash, revision, image});
        return image;
    }

    struct Provided
    {
        uint64_t hash, palette, revision;
        Vulkan::ImageHandle image;
    };
    std::shared_ptr<GSTextureProvider> provider;
    std::deque<Provided> made;

    const fs::path root;
    GSTextureMemory &memory;
    bool indexed = false, replaceEnabled = false, dumpEnabled = false;
    std::unordered_map<std::string, std::unique_ptr<Entry>> files;
    std::unordered_map<HashKey, HashEntry, HashKeyHasher> hashes;
    std::unordered_map<uint64_t, uint64_t> byContent;
    std::vector<uint64_t> contentKey;
    std::unordered_set<std::string> dumped;
    size_t imageBytes = 0;
    uint64_t imageUse = 0;

    std::mutex queueMutex;
    std::condition_variable wake;
    std::deque<Entry *> preloads;
    std::deque<Dump> dumps;
    std::atomic<size_t> preloadBytes{0};
    size_t queuedDumpBytes = 0;
    bool closing = false;
    bool preloadEnabled = false;
    std::thread worker;
};

GSTexturePack::GSTexturePack(fs::path root, GSTextureMemory &memory, std::shared_ptr<GSTextureProvider> provider)
    : m_impl(std::make_unique<Impl>(std::move(root), memory))
{
    m_impl->provider = std::move(provider);
}
GSTexturePack::~GSTexturePack() = default;
bool GSTexturePack::setModes(bool replace, bool dump) { return m_impl->setModes(replace, dump); }

bool GSTexturePack::active() const
{
    return m_impl->dumpEnabled || (m_impl->replaceEnabled && (!m_impl->files.empty() || m_impl->provider));
}

Vulkan::ImageHandle GSTexturePack::replace(const ParallelGS::TextureDescriptor &desc, uint64_t tex0,
                                          uint64_t, uint64_t texa, uint64_t clamp, Vulkan::Device &device)
{
    if (!active())
        return {};
    const uint32_t psm = (tex0 >> 20u) & 63u;
    const uint32_t bits = GSTextureMemory::transferBits(psm);
    if (!bits)
        return {};

    const uint32_t tw = (tex0 >> 26u) & 15u, th = (tex0 >> 30u) & 15u;
    const auto x = textureRegion(clamp & 3u, (clamp >> 4u) & 1023u, (clamp >> 14u) & 1023u, 1u << tw);
    const auto y = textureRegion((clamp >> 2u) & 3u, (clamp >> 24u) & 1023u, (clamp >> 34u) & 1023u, 1u << th);
    const uint32_t width = x.size ? x.size : 1u << tw;
    const uint32_t height = y.size ? y.size : 1u << th;
    if (width > 1024u || height > 1024u || ((x.size || y.size) && !m_impl->dumpEnabled))
        return {};

    const size_t paletteSize = GSTextureMemory::paletteSize(psm);
    std::array<uint32_t, 256> palette{};
    std::optional<uint64_t> paletteHash;
    if (paletteSize)
    {
        for (uint32_t i = 0; i < paletteSize; ++i)
        {
            const auto color = m_impl->memory.paletteColor(tex0, texa, i);
            if (!color)
                return {};
            palette[i] = *color;
        }
        paletteHash = XXH3_64bits(palette.data(), paletteSize * sizeof(uint32_t));
    }

    // With no file to look up and nothing to dump, only a texture the game makes itself needs its hash.
    if (m_impl->files.empty() && !m_impl->dumpEnabled)
    {
        if (!m_impl->provider || !m_impl->replaceEnabled || !paletteHash || x.size || y.size ||
            !m_impl->provider->claims({0, *paletteHash, width, height,
                                       std::span<const uint32_t>(palette).first(paletteSize), m_impl->root}))
            return {};
    }

    const auto format = textureFormat(psm);
    const Impl::HashKey key{tex0 & 0x3FFFFFFFFull, !paletteSize && !format.wholeBlock ? texa : 0u,
                            x.start, y.start, width, height};
    const GSTextureMemory::Address address(psm, tex0 & 0x3FFFu, (tex0 >> 14u) & 63u);
    const auto hash = m_impl->contentHash(key, address, format, paletteSize != 0u, x.size != 0u);
    if (!hash)
        return {};

    uint32_t formatBits = psm | (tw << 6u) | (th << 10u);
    if (key.alpha)
        formatBits |= ((texa & 255u) << 15u) | (((texa >> 15u) & 1u) << 23u) | (((texa >> 32u) & 255u) << 24u);
    const auto name = textureName(*hash, paletteHash, x.size, y.size, formatBits);
    // A file with this name wins; otherwise the game's profile may make the texture, and dumps it its own way.
    if (m_impl->provider && paletteHash && !x.size && !y.size && !m_impl->files.contains(name))
    {
        const GSTextureSource source{*hash, *paletteHash, width, height,
                                     std::span<const uint32_t>(palette).first(paletteSize), m_impl->root,
                                     m_impl->dumpEnabled};
        if (m_impl->provider->claims(source))
        {
            if (!m_impl->replaceEnabled && !m_impl->dumpEnabled)
                return {};
            try
            {
                auto image = m_impl->provided(source, address, desc.rect.levels, device);
                return m_impl->replaceEnabled ? image : Vulkan::ImageHandle{};
            }
            catch (const std::exception &error)
            {
                std::fprintf(stderr, "[texture-pack] Game texture failed: %s\n", error.what());
                return {};
            }
        }
    }
    if (m_impl->dumpEnabled)
        m_impl->dump(name, key, address, std::span<const uint32_t>(palette).first(paletteSize));

    if (!m_impl->replaceEnabled || x.size || y.size)
        return {};
    const auto found = m_impl->files.find(name);
    if (found == m_impl->files.end())
        return {};
    try
    {
        return m_impl->replacement(*found->second, desc.rect.levels, device);
    }
    catch (const std::exception &error)
    {
        std::fprintf(stderr, "[texture-pack] Replacement failed: %s\n", error.what());
        return {};
    }
}

bool loadGamePng(const std::filesystem::path &path, GSGameImage &out)
{
    const Texture texture = decodePng(path);
    if (texture.pixels.empty())
        return false;
    out.width = texture.width;
    out.height = texture.height;
    out.rgba.resize(texture.pixels.size() * 4u);
    std::memcpy(out.rgba.data(), texture.pixels.data(), out.rgba.size());
    return true;
}

bool saveGamePng(const std::filesystem::path &path, const GSGameImage &image)
{
    if (!image.width || !image.height || image.rgba.size() != size_t(image.width) * image.height * 4u)
        return false;
    Texture texture{image.width, image.height, std::vector<uint32_t>(size_t(image.width) * image.height)};
    std::memcpy(texture.pixels.data(), image.rgba.data(), image.rgba.size());
    std::error_code error;
    std::filesystem::create_directories(path.parent_path(), error);
    std::filesystem::remove(path, error);
    writePng(path, texture);
    return std::filesystem::exists(path, error);
}

uint64_t gameTextureHash(std::span<const uint8_t> bytes) { return XXH3_64bits(bytes.data(), bytes.size()); }
#else
#include "runtime/ps2_game_extensions.h"

// Without the Vulkan renderer no provider is ever called.
bool loadGamePng(const std::filesystem::path &, GSGameImage &) { return false; }
bool saveGamePng(const std::filesystem::path &, const GSGameImage &) { return false; }
uint64_t gameTextureHash(std::span<const uint8_t>) { return 0; }
#endif

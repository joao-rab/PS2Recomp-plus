#include "gs_vulkan.h"
#include "ps2x/iop/state_archive.h"

#include <utility>

#if defined(PS2X_HAVE_VULKAN_GS)
#include "gs_gif_stream.h"
#include "gs_texture_memory.h"
#include "gs_texture_pack.h"
#include "gs_interface.hpp"
#include "gs_post_processing.h"
#include "ThreadNaming.h"
#include "context.hpp"
#include "device.hpp"
#include "thread_id.hpp"
#include "runtime/gs/gs_cpu_backend.h"
#include "../host_clock.h"
#include "../ps2_cpu_stats.h"
#include "../session_log.h"

#if defined(PS2X_HAVE_SDL_HOST)
#include "../host/presenter_vulkan.h"
#endif

#include <algorithm>
#include <atomic>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <exception>
#include <functional>
#include <future>
#include <mutex>
#include <stdexcept>
#include <thread>

namespace
{
    using namespace ParallelGS;
    constexpr uint32_t kVramBytes = 4u * 1024u * 1024u;
    constexpr size_t kQueueBytes = 32u * 1024u * 1024u;
    constexpr unsigned kQueuedFrames = 6u;
    constexpr size_t kQueuedCommands = 8192u;
    constexpr size_t kBatchBytes = 64u * 1024u; // GIF packets gathered before the renderer is woken
    constexpr uint32_t kNoPage = 0xFFFFu;
    constexpr uint64_t kInterlacedTiming = 0x0000000740814504ull;
    constexpr uint64_t kProgressiveTiming = 0x0000000740810504ull;

    bool optionEnabled(const char *name)
    {
        const char *value = std::getenv(name);
        return value && std::strcmp(value, "1") == 0;
    }

    int requestedScale()
    {
        if (const char *value = std::getenv("PS2X_SCALE"))
        {
            const int scale = std::atoi(value);
            return scale >= 4 ? 4 : scale >= 2 ? 2 : 1;
        }
        return 1;
    }

    SuperSampling samplingFor(int scale)
    {
        return scale == 4 ? SuperSampling::X16 : scale == 2 ? SuperSampling::X4 : SuperSampling::X1;
    }

    struct Frame
    {
        std::vector<uint8_t> pixels;
        Vulkan::ImageHandle image;
        uint32_t width = 0, height = 0;
        uint32_t displayPage = 0, sourcePage = 0;
        bool usedBlitSource = false;
    };

    // Narrow recognition of an unblended textured sprite copying an offscreen surface to the displayed page.
    struct DisplayBlit
    {
        uint32_t displayPage = kNoPage;
        uint32_t frame[2]{};
        uint64_t tex0[2]{};
        uint32_t prim = 0, rgba = 0x80808080u;
        uint32_t uMax = 0, vMax = 0;
        bool copied = false, other = false;
        uint64_t source = 0;
        Frame capture;
        uint32_t capturedPage = kNoPage;
        bool fresh = false;

        void begin()
        {
            copied = other = false;
            uMax = vMax = 0u;
        }

        // True when every loop of a tag but the last can be skipped: no register addressed freely (A+D) and no
        // texel coordinates (they add up in uMax and vMax), and no context draws to the displayed page, so the
        // vertices count for nothing. What is left is state, of which the last value stays.
        bool onlyLastLoop(uint64_t registers, uint32_t count) const
        {
            if (frame[0] == displayPage || frame[1] == displayPage)
                return false;
            for (uint32_t i = 0; i < count; ++i)
            {
                const uint32_t address = (registers >> (4u * i)) & 0xFu;
                if (address == 0xEu || address == 0x3u)
                    return false;
            }
            return true;
        }

        void reg(uint8_t addr, uint64_t value)
        {
            switch (addr)
            {
            case 0x00: prim = static_cast<uint32_t>(value) & 0x7FFu; break;
            case 0x01: rgba = static_cast<uint32_t>(value); break;
            case 0x06: case 0x07: tex0[addr - 0x06u] = value; break;
            case 0x4C: case 0x4D: frame[addr - 0x4Cu] = static_cast<uint32_t>(value & 0x1FFu); break;
            case 0x03:
                uMax = std::max(uMax, static_cast<uint32_t>(value & 0x3FFFu));
                vMax = std::max(vMax, static_cast<uint32_t>((value >> 16u) & 0x3FFFu));
                break;
            case 0x04: case 0x05: case 0x0C: case 0x0D:
            {
                const uint32_t context = (prim >> 9u) & 1u;
                if (frame[context] != displayPage)
                    break;
                const uint64_t texture = tex0[context];
                const uint32_t tbp = static_cast<uint32_t>(texture & 0x3FFFu);
                const uint32_t psm = static_cast<uint32_t>((texture >> 20u) & 0x3Fu);
                const bool copy = (prim & 7u) == 6u && (prim & 0x10u) && !(prim & 0x40u) &&
                                  (prim & 0x100u) && (tbp & 31u) == 0u && psm <= 1u &&
                                  (rgba & 0xFFFFFFu) == 0x808080u && tbp / 32u != displayPage;
                if (!copy || (copied && source != texture))
                    other = true;
                else
                {
                    copied = true;
                    source = texture;
                }
                break;
            }
            default:
                break;
            }
        }
    };
}

struct GSVulkanBackend::Impl
{
    Vulkan::Context context;
    Vulkan::Device standaloneDevice;
#if defined(PS2X_HAVE_SDL_HOST)
    std::unique_ptr<SdlVulkanPresenter> presenter;
    Vulkan::ImageHandle lastImage;
    std::atomic<bool> redrawQueued{false};
    hostclock::Clock::time_point lastPresent{};
#endif
    Vulkan::Device *device = &standaloneDevice;
    GSPostProcessor postProcessor;
    std::unique_ptr<GSTextureMemory> textureMemory;
    std::unique_ptr<GSTexturePack> texturePack;
    std::filesystem::path textureDirectory;
    GSInterface gs;
    RegisterState initialRegisters{};
    int scale = 1;
    int textureFilter = 0;
    GSDrawFilter drawFilter;
    // The state the filter was last asked about, and its answer, which holds until the state changes.
    std::array<uint64_t, 5> filteredState{};
    bool filterAsked = false, filterAnswer = false;
    bool fogDisabled = false;
    std::shared_ptr<GSTextureProvider> textureProvider;
    ps2host::Presentation presentation;
    bool profile = false, measurePasses = false;

    Vulkan::BufferHandle readback;
    uint64_t readbackSize = 0;
    GSCpuBackend cpuVramAccess;
    std::vector<uint8_t> fifoTail;
    DisplayBlit blit;
    GSScanoutPolicy policy = GSScanoutPolicy::BackendDefault;
    GSPresentationRequest lastDisplay{};
    unsigned capturedFrames = 0;
    std::array<uint32_t, 2> displayPages{};
    std::array<uint32_t, 2> appliedPages{};
    uint64_t profileFrames = 0;
    std::chrono::steady_clock::time_point profileStart = std::chrono::steady_clock::now();
    double previousShading = 0.0, previousBinning = 0.0;

    mutable std::mutex frameMutex;
    Frame latest;
    uint64_t publishedFrames = 0;

    struct Work
    {
        std::function<void()> run;
        size_t bytes = 0;
        bool frame = false;
    };
    std::mutex queueMutex;
    std::condition_variable workAvailable, queueSpace;
    std::deque<Work> queue;
    size_t queuedBytes = 0;
    unsigned queuedFrames = 0;
    bool stopping = false;
    // GIF packets not yet queued, back to back, and the buffers to gather the next ones in. Under queueMutex.
    struct GifBatch
    {
        std::vector<uint8_t> data;
        std::vector<uint32_t> sizes;
    };
    std::shared_ptr<GifBatch> batch;
    std::vector<std::shared_ptr<GifBatch>> spareBatches;
    std::exception_ptr failure;
    std::thread worker;

    bool initialize(std::span<const uint8_t> vram, SDL_Window *window, const GSTexturePackOptions &textures)
    {
        if (vram.size() != kVramBytes || !Vulkan::Context::init_loader(nullptr))
            return false;

        Util::register_thread_index(0);
        const char *contexts = std::getenv("PS2X_FRAMECTX");
        const unsigned frameContexts = contexts ? std::clamp(std::atoi(contexts), 2, 16) : 3;
        if (window)
        {
#if defined(PS2X_HAVE_SDL_HOST)
            presenter = std::make_unique<SdlVulkanPresenter>(window);
            if (!presenter->initialize(frameContexts))
                return false;
            device = &presenter->device();
#else
            return false;
#endif
        }
        else
        {
            context.set_num_thread_indices(1);
            constexpr Vulkan::ContextCreationFlags flags = Vulkan::CONTEXT_CREATION_ENABLE_PUSH_DESCRIPTOR_BIT |
                                                           Vulkan::CONTEXT_CREATION_ENABLE_DESCRIPTOR_HEAP_BIT |
                                                           Vulkan::CONTEXT_CREATION_ENABLE_DESCRIPTOR_BUFFER_BIT;
            if (!context.init_instance_and_device(nullptr, 0, nullptr, 0, flags))
                return false;
            standaloneDevice.set_context(context);
            standaloneDevice.init_frame_contexts(frameContexts);
        }
        scale = requestedScale();
        if (const char *filter = std::getenv("PS2X_VK_TEXTURE_FILTER"))
            textureFilter = std::clamp(std::atoi(filter), 0, 2);
        profile = optionEnabled("PS2X_VK_PROFILE");
        measurePasses = optionEnabled("PS2X_VK_PROFILE_PASSES");

        GSOptions options{};
        options.super_sampling = samplingFor(scale);
        options.dynamic_super_sampling = true;
        options.super_sampled_textures = scale >= 2;
        if (!gs.init(device, options))
            return false;

        DebugMode debug{};
        debug.timestamps = profile || measurePasses;
        gs.set_debug_mode(debug);
        gs.measure_instances(measurePasses);
        auto *destination = gs.map_vram_write(0, kVramBytes);
        if (!destination)
            return false;
        std::memcpy(destination, vram.data(), vram.size());
        gs.end_vram_write(0, kVramBytes);
        gs.write_register(RegisterAddr::PRMODECONT, uint64_t{1});
        gs.write_register(RegisterAddr::COLCLAMP, uint64_t{1});
        initialRegisters = gs.get_register_state();
        textureDirectory = textures.directory;
        textureProvider = textures.provider;
        if (optionEnabled("PS2X_VK_OPACITY_PROOF"))
        {
            textureMemory = std::make_unique<GSTextureMemory>(vram, true);
            gs.set_texture_watch(textureMemory.get());
        }
        if (textures.replace || textures.dump)
            configureTextures(textures.replace, textures.dump, vram);
        applyHacks();
        std::fprintf(stderr, "[vulkan-gs] %s, %dx scanout\n",
                     device->get_gpu_properties().deviceName, scale);
        worker = std::thread([this] { run(); });
        return true;
    }

    bool configureTextures(bool replace, bool dump, std::span<const uint8_t> initial = {})
    {
        if (!texturePack && !replace && !dump)
            return true;
        if (textureDirectory.empty())
            return false;

        gs.set_texture_replacement_interface(nullptr);
        try
        {
            if (!textureMemory)
            {
                textureMemory = std::make_unique<GSTextureMemory>(initial, false);
                gs.set_texture_watch(textureMemory.get());
            }
            if (!texturePack)
                texturePack = std::make_unique<GSTexturePack>(textureDirectory, *textureMemory, textureProvider);
            const bool configured = texturePack->setModes(replace, dump);
            if (texturePack->active())
                gs.set_texture_replacement_interface(texturePack.get());
            return configured;
        }
        catch (const std::exception &error)
        {
            std::fprintf(stderr, "[texture-pack] Setup failed: %s\n", error.what());
            return false;
        }
    }

    ~Impl()
    {
        if (!worker.joinable())
            return;
        {
            std::lock_guard lock(queueMutex);
            stopping = true;
        }
        workAvailable.notify_all();
        queueSpace.notify_all();
        worker.join();
    }

    void enqueue(Work work)
    {
        std::unique_lock lock(queueMutex);
        flushBatch(lock); // packets sent before this command run before it
        push(lock, std::move(work));
    }

    void gifPacket(std::span<const uint8_t> bytes)
    {
        std::unique_lock lock(queueMutex);
        if (!batch)
        {
            if (spareBatches.empty())
                batch = std::make_shared<GifBatch>();
            else
            {
                batch = std::move(spareBatches.back());
                spareBatches.pop_back();
            }
        }
        batch->data.insert(batch->data.end(), bytes.begin(), bytes.end());
        batch->sizes.push_back(static_cast<uint32_t>(bytes.size()));
        if (batch->data.size() >= kBatchBytes)
            flushBatch(lock);
    }

    void flushBatch(std::unique_lock<std::mutex> &lock)
    {
        if (!batch || batch->sizes.empty())
            return;
        auto full = std::move(batch);
        batch.reset();
        const size_t bytes = full->data.size();
        if (ps2stats::enabled())
            ++ps2stats::batches;
        push(lock, {[this, full]
                    {
                        size_t offset = 0;
                        for (const uint32_t size : full->sizes)
                        {
                            gif(std::span<const uint8_t>(full->data).subspan(offset, size));
                            offset += size;
                        }
                        full->data.clear();
                        full->sizes.clear();
                        std::lock_guard spare(queueMutex);
                        if (spareBatches.size() < 8u)
                            spareBatches.push_back(full);
                    }, bytes});
    }

    // lock holds queueMutex, and holds it again on return.
    void push(std::unique_lock<std::mutex> &lock, Work work)
    {
        ps2stats::Timer waited{ps2stats::waitNs};
        queueSpace.wait(lock, [&]
                        {
                            return stopping || failure ||
                                   (queue.size() < kQueuedCommands &&
                                    (queuedBytes == 0 || work.bytes <= kQueueBytes - std::min(queuedBytes, kQueueBytes)) &&
                                    (!work.frame || queuedFrames < kQueuedFrames));
                        });
        if (failure)
            std::rethrow_exception(failure);
        if (stopping)
            throw std::runtime_error("Vulkan GS stopped while submitting work");
        const size_t bytes = work.bytes;
        const bool frame = work.frame;
        queue.push_back(std::move(work));
        queuedBytes += bytes;
        queuedFrames += frame ? 1u : 0u;
        lock.unlock();
        workAvailable.notify_one();
        lock.lock();
    }

    template <typename Fn>
    auto call(Fn fn)
    {
        using Result = std::invoke_result_t<Fn>;
        auto task = std::make_shared<std::packaged_task<Result()>>(std::move(fn));
        auto result = task->get_future();
        enqueue({[task] { (*task)(); }});
        task.reset();
        return result.get();
    }

    void run()
    {
        ThreadNaming::SetCurrentThreadName("Vulkan GS");
        Util::register_thread_index(0);
        try
        {
            for (;;)
            {
                Work work;
                {
                    std::unique_lock lock(queueMutex);
                    workAvailable.wait(lock, [&] { return stopping || !queue.empty(); });
                    if (queue.empty())
                        break;
                    work = std::move(queue.front());
                    queue.pop_front();
                }
                work.run();
                {
                    std::lock_guard lock(queueMutex);
                    queuedBytes -= work.bytes;
                    queuedFrames -= work.frame ? 1u : 0u;
                }
                queueSpace.notify_all();
            }
            gs.flush();
            device->wait_idle();
        }
        catch (...)
        {
            {
                std::lock_guard lock(queueMutex);
                failure = std::current_exception();
                queue.clear();
            }
            queueSpace.notify_all();
        }
    }

    static bool filterDraw(void *user, const RegisterState &r)
    {
        const auto &c = r.ctx[r.prim.desc.CTXT];
        auto *impl = static_cast<Impl *>(user);
        const std::array<uint64_t, 5> state{uint64_t(r.prim.desc.TME) | uint64_t(r.prim.desc.ABE) << 1u,
                                            c.frame.bits, c.tex0.bits, c.alpha.bits, c.test.bits};
        if (impl->filterAsked && state == impl->filteredState)
            return impl->filterAnswer;
        GSDrawInfo info{};
        info.textured = r.prim.desc.TME != 0;
        info.blend = r.prim.desc.ABE != 0;
        info.fbp = uint32_t(c.frame.desc.FBP);
        info.fbw = uint32_t(c.frame.desc.FBW);
        info.fbpsm = uint32_t(c.frame.desc.PSM);
        info.fbmask = uint32_t(c.frame.desc.FBMSK);
        info.tbp = uint32_t(c.tex0.desc.TBP0);
        info.tbw = uint32_t(c.tex0.desc.TBW);
        info.tpsm = uint32_t(c.tex0.desc.PSM);
        info.tw = uint32_t(c.tex0.desc.TW);
        info.th = uint32_t(c.tex0.desc.TH);
        info.alpha = uint32_t(c.alpha.bits) & 0xffu;
        info.test = uint32_t(c.test.bits) & 0xfffffu;
        const bool skip = impl->drawFilter(info);
        if (info.singleSample)
            impl->gs.mark_single_sample_target(info.fbp, info.fbw);
        impl->filteredState = state;
        impl->filterAsked = true;
        impl->filterAnswer = skip;
        return skip;
    }

    void applyHacks()
    {
        Hacks hacks{};
        hacks.force_bilinear = hacks.smooth_sprites = textureFilter != 0;
        hacks.bicubic = textureFilter == 2;
        hacks.disable_fog = fogDisabled || optionEnabled("PS2X_VK_DISABLE_FOG");
        hacks.single_sample_display_pages[0] = appliedPages[0];
        hacks.single_sample_display_pages[1] = appliedPages[1];
        hacks.disable_opacity_proof = !optionEnabled("PS2X_VK_OPACITY_PROOF");
        hacks.prefer_wave32 = optionEnabled("PS2X_VK_WAVE32");
        if (const char *bias = std::getenv("PS2X_VK_TILE_BIAS"))
            hacks.coarse_tile_bias = std::clamp(std::atoi(bias), -1, 1);
        gs.set_hacks(hacks);
    }

    bool scanout(const GSPresentationRequest &request, Frame &out)
    {
        filterAsked = false;
        gs.flush();
        auto &regs = gs.get_priv_register_state();
        const auto put = [](void *dst, uint64_t value) { std::memcpy(dst, &value, sizeof(value)); };
        put(&regs.pmode, request.pmode);
        put(&regs.smode1, request.smode1 ? request.smode1 :
                          (request.smode2 & 1u) ? kInterlacedTiming : kProgressiveTiming);
        put(&regs.smode2, request.smode2);
        put(&regs.dispfb1, request.dispfb1);
        put(&regs.display1, request.display1);
        put(&regs.dispfb2, request.dispfb2);
        put(&regs.display2, request.display2);
        put(&regs.bgcolor, request.bgcolor);

        const bool singleCircuit = (request.pmode & 3u) == 1u || (request.pmode & 3u) == 2u;
        const bool enhanced = request.scanoutPolicy != GSScanoutPolicy::DisplayBuffer;
        VSyncInfo info{};
        info.phase = static_cast<uint32_t>(request.vsyncTick & 1u);
        info.dst_layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        info.dst_stage = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
        info.dst_access = VK_ACCESS_2_TRANSFER_READ_BIT;
        info.force_progressive = enhanced;
        info.anti_blur = enhanced && singleCircuit;
        info.adapt_to_internal_horizontal_resolution = enhanced;
        info.raw_circuit_scanout = enhanced && singleCircuit;
        info.high_resolution_scanout = enhanced && scale >= 2;
        info.high_resolution_scanout_shift = scale >= 4 ? 2u : 1u;
        const ScanoutResult image = gs.vsync(info);
        if (!image.image)
            return false;

        const auto filtered = postProcessor.apply(*device, image.image, presentation.antiAliasing);
        const uint32_t width = filtered->get_width();
        const uint32_t height = filtered->get_height();
        out.width = width;
        out.height = height;
        out.displayPage = out.sourcePage = static_cast<uint32_t>(((request.pmode & 1u) ?
                                  request.dispfb1 : request.dispfb2) & 0x1FFu);
        out.usedBlitSource = false;
#if defined(PS2X_HAVE_SDL_HOST)
        if (presenter)
        {
            out.image = filtered;
            return true;
        }
#endif
        const uint64_t bytes = uint64_t(width) * height * 4u;
        if (!readback || readbackSize < bytes)
        {
            Vulkan::BufferCreateInfo buffer{};
            buffer.domain = Vulkan::BufferDomain::CachedHost;
            buffer.size = bytes;
            buffer.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
            readback = device->create_buffer(buffer);
            if (!readback)
                return false;
            readbackSize = bytes;
        }

        auto commands = device->request_command_buffer();
        commands->copy_image_to_buffer(*readback, *filtered, 0, {}, {width, height, 1}, 0, 0,
                                       {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1});
        commands->barrier(VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                          VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT);
        Vulkan::Fence fence;
        device->submit(commands, &fence);
        fence->wait();

        out.pixels.resize(static_cast<size_t>(bytes));
        const auto *pixels = static_cast<const uint8_t *>(device->map_host_buffer(*readback, Vulkan::MEMORY_ACCESS_READ_BIT));
        if (!pixels)
            return false;
        std::memcpy(out.pixels.data(), pixels, out.pixels.size());
        device->unmap_host_buffer(*readback, Vulkan::MEMORY_ACCESS_READ_BIT);
        const VkFormat format = filtered->get_format();
        const bool bgra = format == VK_FORMAT_B8G8R8A8_UNORM || format == VK_FORMAT_B8G8R8A8_SRGB;
        for (size_t i = 0; i < out.pixels.size(); i += 4u)
        {
            if (bgra)
                std::swap(out.pixels[i], out.pixels[i + 2u]);
            out.pixels[i + 3u] = 0xFFu;
        }
        return true;
    }

    void captureBlit()
    {
        if (blit.other)
        {
            blit.capturedPage = kNoPage;
            blit.fresh = false;
            return;
        }
        if (!blit.copied)
            return;

        const uint32_t width = std::min((blit.uMax + 15u) / 16u, 1024u);
        const uint32_t height = std::min((blit.vMax / 16u) & ~15u, 1024u);
        if (width < 256u || height < 192u)
            return;
        const uint32_t magh = std::max(1u, 2560u / width);
        GSPresentationRequest request{};
        request.pmode = 0xFF21u;
        request.smode2 = 1u;
        request.vsyncTick = lastDisplay.vsyncTick + 1u;
        request.dispfb1 = ((blit.source & 0x3FFFu) / 32u) | (((blit.source >> 14u) & 0x3Fu) << 9u) |
                           (((blit.source >> 20u) & 0x1Fu) << 15u);
        request.display1 = 636u | (50ull << 12u) | (uint64_t(magh - 1u) << 23u) |
                           (uint64_t(width * magh - 1u) << 32u) | (uint64_t(height - 1u) << 44u);
        if (scanout(request, blit.capture))
        {
            blit.capturedPage = blit.displayPage;
            blit.fresh = true;
            blit.capture.displayPage = blit.displayPage;
            blit.capture.usedBlitSource = true;
        }
    }

    void gif(std::span<const uint8_t> data)
    {
        gs.get_gif_path(0) = {};
        if (policy == GSScanoutPolicy::PreferDisplayBlitSource)
        {
            blit.begin();
            if (ps2stats::gifFast())
                gs_gif::visitRegisters(data, [this](uint8_t address, uint64_t value) { blit.reg(address, value); },
                                       [this](uint64_t registers, uint32_t count) { return blit.onlyLastLoop(registers, count); });
            else
                gs_gif::visitRegisters(data, [this](uint8_t address, uint64_t value) { blit.reg(address, value); });
        }
        // A raw transfer setup supersedes any partially consumed readback qword.
        if (!fifoTail.empty())
            gs_gif::visitRegisters(data, [&](uint8_t address, uint64_t)
                                   { if (address == 0x53u) fifoTail.clear(); });
        gs.gif_transfer(0, data.data(), static_cast<uint32_t>(data.size()));
        if (policy == GSScanoutPolicy::PreferDisplayBlitSource)
            captureBlit();
    }

    void publish(Frame &&frame)
    {
#if defined(PS2X_HAVE_SDL_HOST)
        if (presenter)
        {
            const auto now = hostclock::Clock::now();
            if (frame.image)
                lastImage = frame.image;
            // Fast forward simulates every vblank without submitting every frame to the display.
            if (frame.image && (hostclock::speedPercent() == 100u ||
                                now - lastPresent >= std::chrono::milliseconds(15)))
            {
                lastPresent = now;
                // The presenter starts a new frame context, which waits for every command buffer still open. A
                // frame captured from a display blit gets here without the vsync that would have submitted them.
                gs.flush();
                presenter->present(*frame.image, presentation);
            }
            return;
        }
#endif
        std::lock_guard lock(frameMutex);
        latest = std::move(frame);
        ++publishedFrames;
    }

#if defined(PS2X_HAVE_SDL_HOST)
    // A held game presents nothing, and the menu over it still has to move.
    void presentAgain()
    {
        const auto now = hostclock::Clock::now();
        if (!presenter || !lastImage || now - lastPresent < std::chrono::milliseconds(15))
            return;
        lastPresent = now;
        gs.flush();
        presenter->present(*lastImage, presentation);
    }
#endif

    void present(const GSPresentationRequest &request)
    {
        if (policy != request.scanoutPolicy)
        {
            policy = request.scanoutPolicy;
            blit = {};
            capturedFrames = 0;
            displayPages = {};
        }
        lastDisplay = request;
        const bool single = (request.pmode & 3u) == 1u || (request.pmode & 3u) == 2u;
        blit.displayPage = single ? static_cast<uint32_t>(((request.pmode & 1u) ?
                                request.dispfb1 : request.dispfb2) & 0x1FFu) : kNoPage;
        if (policy == GSScanoutPolicy::PreferDisplayBlitSource && single &&
            blit.capturedPage == blit.displayPage)
        {
            // With no new copy since the last vblank (a 30 fps scene) the picture already shown stays. Scanning
            // the display buffer out instead would alternate two differently placed images, which shakes.
            if (blit.fresh)
            {
                publish(std::move(blit.capture));
                blit.fresh = false;
                ++capturedFrames;
                const uint32_t page = blit.displayPage + 1u;
                if (displayPages[0] != page && displayPages[1] != page)
                    displayPages = {page, displayPages[0]};
            }
#if defined(PS2X_HAVE_SDL_HOST)
            else if (presenter && presenter->uiVisible())
                presentAgain(); // the menu over the game still moves; without it the same picture would go out twice
#endif
        }
        else
        {
            capturedFrames = 0;
            Frame output;
            if (scanout(request, output))
                publish(std::move(output));
        }

        // This optimization is opt-in and applies only after confirmed offscreen-source scanout.
        const auto pages = capturedFrames >= 30u && optionEnabled("PS2X_VK_CHEAP_DISPLAY")
                               ? displayPages : std::array<uint32_t, 2>{};
        if (appliedPages != pages)
        {
            gs.flush();
            appliedPages = pages;
            applyHacks();
        }
        reportProfile();
    }

    void reportProfile()
    {
        if (!profile && !measurePasses)
            return;
        ++profileFrames;
        const auto now = std::chrono::steady_clock::now();
        if (now - profileStart < std::chrono::seconds(2))
            return;

        const double shading = gs.get_accumulated_timestamps(TimestampType::Shading) * 1000.0;
        const double binning = gs.get_accumulated_timestamps(TimestampType::Binning) * 1000.0;
        uint64_t total = 0, idle = 0;
        device->get_device_local_usage(total, idle);
        const FlushStats stats = gs.consume_flush_stats();
        std::fprintf(stderr, "[vulkan-gs] shading=%.3f ms/frame binning=%.3f ms/frame passes=%u "
                             "device=%llu MiB idle=%llu MiB image pool=%llu MiB\n",
                     (shading - previousShading) / profileFrames, (binning - previousBinning) / profileFrames,
                     stats.num_render_passes, static_cast<unsigned long long>(total >> 20u),
                     static_cast<unsigned long long>(idle >> 20u),
                     static_cast<unsigned long long>(gs.get_image_pool_size() >> 20u));
        if (measurePasses)
            for (const auto &pass : gs.take_measured_instances())
                std::fprintf(stderr, "[vulkan-gs] pass %s\n", pass.c_str());

        previousShading = shading;
        previousBinning = binning;
        profileFrames = 0;
        profileStart = now;
    }
};

GSVulkanBackend::GSVulkanBackend(std::unique_ptr<Impl> impl) : m_impl(std::move(impl)) {}
GSVulkanBackend::~GSVulkanBackend() = default;

std::unique_ptr<GSVulkanBackend> GSVulkanBackend::create(std::span<const uint8_t> vram, SDL_Window *window,
                                                        const GSTexturePackOptions &textures)
{
    try
    {
        auto impl = std::make_unique<Impl>();
        if (impl->initialize(vram, window, textures))
            return std::unique_ptr<GSVulkanBackend>(new GSVulkanBackend(std::move(impl)));
    }
    catch (const std::exception &error)
    {
        std::fprintf(stderr, "[vulkan-gs] initialization failed: %s\n", error.what());
    }
    return nullptr;
}

bool GSVulkanBackend::setTexturePackModes(bool replace, bool dump)
{
    return m_impl->call([&]
    {
        m_impl->gs.invalidate_all_cached_textures();
        return m_impl->configureTextures(replace, dump);
    });
}

void GSVulkanBackend::setUi(ImDrawData *data, bool redraw)
{
#if defined(PS2X_HAVE_SDL_MENU)
    if (!m_impl->presenter)
        return;
    m_impl->presenter->updateUi(data);
    // Never waits: showing a picture may need the window's thread, which is the one calling.
    if (redraw && !m_impl->redrawQueued.exchange(true))
        m_impl->enqueue({[impl = m_impl.get()]
        {
            impl->redrawQueued = false;
            impl->presentAgain();
        }});
#else
    (void)data;
    (void)redraw;
#endif
}

void GSVulkanBackend::setWindowExtent(uint32_t width, uint32_t height)
{
#if defined(PS2X_HAVE_SDL_HOST)
    if (m_impl->presenter)
        m_impl->presenter->setExtent(width, height);
#else
    (void)width;
    (void)height;
#endif
}

void GSVulkanBackend::state(ps2x::StateArchive &archive)
{
    m_impl->call([&]
    {
        GSInterface::Checkpoint checkpoint{};
        std::vector<uint8_t> vram(kVramBytes);
        std::vector<uint8_t> fifo;
        std::vector<uint8_t> textureKnown;
        std::array<bool, 512> paletteKnown{};
        if (!archive.loading())
        {
            if (!m_impl->gs.capture_checkpoint(checkpoint))
                throw std::runtime_error("Vulkan CLUT readback failed");
            const auto *pixels = m_impl->gs.map_vram_read(0, kVramBytes);
            if (!pixels)
                throw std::runtime_error("Vulkan VRAM readback failed");
            std::memcpy(vram.data(), pixels, vram.size());
            fifo = m_impl->fifoTail;
            if (m_impl->textureMemory)
            {
                textureKnown = m_impl->textureMemory->knownBytes();
                paletteKnown = m_impl->textureMemory->knownPalette();
            }
        }

        archive.fixed(vram);
        archive(checkpoint.registers, checkpoint.paths, checkpoint.positions, checkpoint.attributes, checkpoint.vertices,
                checkpoint.palette, checkpoint.bitbltbuf, checkpoint.trxpos, checkpoint.trxreg, checkpoint.trxdir,
                checkpoint.required_qwords, checkpoint.flushed_qwords, checkpoint.upload_active);
        archive.limited(checkpoint.upload, kVramBytes);
        archive.limited(checkpoint.fifo, kVramBytes * 32u);
        archive.limited(fifo, 15u);
        archive.limited(textureKnown, kVramBytes);
        archive(paletteKnown);
        if (!textureKnown.empty() && textureKnown.size() != kVramBytes)
            throw std::runtime_error("Invalid texture memory mask");

        if (archive.loading())
        {
            m_impl->gs.flush();
            m_impl->device->wait_idle();
            auto *pixels = m_impl->gs.map_vram_write(0, kVramBytes);
            if (!pixels)
                throw std::runtime_error("Vulkan VRAM restore failed");
            std::memcpy(pixels, vram.data(), vram.size());
            m_impl->gs.end_vram_write(0, kVramBytes);
            if (!m_impl->gs.restore_checkpoint(checkpoint))
                throw std::runtime_error("Vulkan GS checkpoint restore failed");
            if (m_impl->textureMemory)
                m_impl->textureMemory->restoreKnownState(vram, textureKnown, paletteKnown, checkpoint.palette);
            m_impl->fifoTail = std::move(fifo);
            m_impl->blit = {};
            m_impl->lastDisplay = {};
            m_impl->capturedFrames = 0;
            m_impl->displayPages = {};
            m_impl->appliedPages = {};
            m_impl->applyHacks();
            std::lock_guard lock(m_impl->frameMutex);
            m_impl->latest = {};
        }
    });
}

void GSVulkanBackend::submitGif(std::span<const uint8_t> bytes)
{
    const size_t completeBytes = bytes.size() & ~size_t(15);
    if (completeBytes == 0)
        return;
    if (ps2stats::enabled())
    {
        ++ps2stats::packets;
        ps2stats::bytes += completeBytes;
        // Reading the thread's clock is a system call: once in 64 packets is enough for a 2 s report.
        if ((ps2stats::packets.load() & 63u) == 0u)
            (ps2stats::onGraphicsThread ? ps2stats::graphicsCpuNs : ps2stats::gameCpuNs) = ps2stats::threadCpuNs();
    }
    if (ps2stats::gifFast())
    {
        m_impl->gifPacket(bytes.first(completeBytes));
        return;
    }
    auto *impl = m_impl.get();
    ++ps2stats::batches;
    m_impl->enqueue({[impl, packet = std::vector<uint8_t>(bytes.begin(), bytes.begin() + completeBytes)]
                    { impl->gif(packet); }, completeBytes});
}

void GSVulkanBackend::writeRegister(uint8_t address, uint64_t value)
{
    auto *impl = m_impl.get();
    m_impl->enqueue({[impl, address, value]
    {
        impl->blit.begin();
        impl->blit.reg(address, value);
        impl->gs.write_register(static_cast<ParallelGS::RegisterAddr>(address), value);
        if (address == 0x53u)
            impl->fifoTail.clear();
        if (impl->policy == GSScanoutPolicy::PreferDisplayBlitSource)
            impl->captureBlit();
    }});
}

void GSVulkanBackend::queueVBlank(const GSPresentationRequest &request)
{
    auto *impl = m_impl.get();
    m_impl->enqueue({[impl, request] { impl->present(request); ps2stats::frame(); ps2session::presented(); if (Vulkan::is_device_lost()) ps2session::graphicsLost(); }, 0u, true});
}

void GSVulkanBackend::finish()
{
    m_impl->call([&] { m_impl->gs.flush(); m_impl->device->wait_idle(); });
}

void GSVulkanBackend::setScale(int scale)
{
    auto *impl = m_impl.get();
    m_impl->enqueue({[impl, scale]
    {
        if (impl->scale == scale)
            return;
        impl->gs.flush();
        impl->device->wait_idle();
        impl->gs.set_super_sampling_rate(samplingFor(scale), true, scale >= 2);
        impl->scale = scale;
        impl->blit.capturedPage = kNoPage;
        impl->blit.fresh = false;
        impl->capturedFrames = 0;
        impl->displayPages = {};
        impl->appliedPages = {};
        impl->applyHacks();
    }});
}

void GSVulkanBackend::setDrawFilter(GSDrawFilter filter)
{
    auto *impl = m_impl.get();
    impl->enqueue({[impl, filter = std::move(filter)]
    {
        impl->drawFilter = filter;
        impl->filterAsked = false;
        impl->gs.set_draw_filter(impl->drawFilter ? &Impl::filterDraw : nullptr, impl);
    }});
}

void GSVulkanBackend::setFogDisabled(bool disabled)
{
    auto *impl = m_impl.get();
    impl->enqueue({[impl, disabled]
    {
        if (impl->fogDisabled != disabled)
        {
            impl->fogDisabled = disabled;
            impl->applyHacks();
        }
    }});
}

void GSVulkanBackend::setTextureFilter(int filter)
{
    auto *impl = m_impl.get();
    impl->enqueue({[impl, filter]
    {
        if (impl->textureFilter != filter)
        {
            impl->gs.invalidate_all_cached_textures();
            impl->textureFilter = filter;
            impl->applyHacks();
        }
    }});
}

void GSVulkanBackend::setPresentationOptions(ps2host::Presentation options)
{
    auto *impl = m_impl.get();
    impl->enqueue({[impl, options]
    {
        if (impl->presentation.antiAliasing != options.antiAliasing)
        {
            impl->blit.fresh = false;
            impl->blit.capture = {};
        }
        impl->presentation = options;
    }});
}

void GSVulkanBackend::resetRegisters()
{
    m_impl->call([&]
    {
        if (m_impl->textureMemory)
            m_impl->textureMemory->invalidate();
        m_impl->gs.restore_register_state(m_impl->initialRegisters);
        m_impl->fifoTail.clear();
        m_impl->blit = {};
        m_impl->capturedFrames = 0;
        m_impl->displayPages = {};
        m_impl->appliedPages = {};
        m_impl->applyHacks();
        std::lock_guard lock(m_impl->frameMutex);
        m_impl->latest = {};
    });
}

uint32_t GSVulkanBackend::readFifo(uint8_t *destination, uint32_t size)
{
    if (!destination || !size)
        return 0;
    return m_impl->call([&]
    {
        auto &tail = m_impl->fifoTail;
        uint32_t copied = std::min<uint32_t>(size, static_cast<uint32_t>(tail.size()));
        if (copied)
        {
            std::memcpy(destination, tail.data(), copied);
            tail.erase(tail.begin(), tail.begin() + copied);
        }
        const uint32_t qwords = (size - copied) / 16u;
        if (qwords)
        {
            const uint32_t words = m_impl->gs.read_transfer_fifo(destination + copied, qwords);
            copied += words * 16u;
            if (words != qwords)
                return copied;
        }
        if (copied < size)
        {
            std::array<uint8_t, 16> last{};
            if (m_impl->gs.read_transfer_fifo(last.data(), 1) != 0u)
            {
                const uint32_t remainder = size - copied;
                std::memcpy(destination + copied, last.data(), remainder);
                tail.assign(last.begin() + remainder, last.end());
                copied += remainder;
            }
        }
        return copied;
    });
}

void GSVulkanBackend::snapshotVram(std::vector<uint8_t> &out)
{
    m_impl->call([&]
    {
        const auto *vram = static_cast<const uint8_t *>(m_impl->gs.map_vram_read(0, kVramBytes));
        if (vram)
            out.assign(vram, vram + kVramBytes);
        else
            out.clear();
    });
}

uint32_t GSVulkanBackend::readPixel(uint32_t psm, uint32_t base, uint32_t width, uint32_t x, uint32_t y)
{
    return m_impl->call([&]
    {
        auto *vram = const_cast<uint8_t *>(static_cast<const uint8_t *>(m_impl->gs.map_vram_read(0, kVramBytes)));
        if (!vram)
            return 0u;
        m_impl->cpuVramAccess.Initialize(vram, kVramBytes);
        return m_impl->cpuVramAccess.ReadVram(psm, base, width, x, y);
    });
}

void GSVulkanBackend::writePixel(uint32_t psm, uint32_t base, uint32_t width, uint32_t x, uint32_t y, uint32_t value)
{
    m_impl->call([&]
    {
        auto *vram = static_cast<uint8_t *>(m_impl->gs.map_vram_write(0, kVramBytes));
        if (vram)
        {
            m_impl->cpuVramAccess.Initialize(vram, kVramBytes);
            m_impl->cpuVramAccess.WriteVram(psm, base, width, x, y, value);
            m_impl->gs.end_vram_write(0, kVramBytes);
            if (m_impl->textureMemory)
                m_impl->textureMemory->invalidate();
        }
    });
}

bool GSVulkanBackend::copyFrame(std::vector<uint8_t> &out, uint32_t &width, uint32_t &height,
                                 uint32_t *displayPage, uint32_t *sourcePage, bool *usedBlitSource,
                                 uint64_t *lastFrame) const
{
    std::lock_guard lock(m_impl->frameMutex);
    const Frame &frame = m_impl->latest;
    if (lastFrame)
    {
        if (frame.pixels.empty() || *lastFrame == m_impl->publishedFrames)
            return false;
        *lastFrame = m_impl->publishedFrames;
    }
    out = frame.pixels;
    width = frame.width;
    height = frame.height;
    if (displayPage) *displayPage = frame.displayPage;
    if (sourcePage) *sourcePage = frame.sourcePage;
    if (usedBlitSource) *usedBlitSource = frame.usedBlitSource;
    return !out.empty();
}

#else
struct GSVulkanBackend::Impl {};
GSVulkanBackend::GSVulkanBackend(std::unique_ptr<Impl> impl) : m_impl(std::move(impl)) {}
GSVulkanBackend::~GSVulkanBackend() = default;
std::unique_ptr<GSVulkanBackend> GSVulkanBackend::create(std::span<const uint8_t>, SDL_Window *,
                                                        const GSTexturePackOptions &) { return nullptr; }
bool GSVulkanBackend::setTexturePackModes(bool, bool) { return false; }
void GSVulkanBackend::setWindowExtent(uint32_t, uint32_t) {}
void GSVulkanBackend::state(ps2x::StateArchive &) { throw std::runtime_error("Vulkan support is unavailable"); }
void GSVulkanBackend::submitGif(std::span<const uint8_t>) {}
void GSVulkanBackend::writeRegister(uint8_t, uint64_t) {}
void GSVulkanBackend::queueVBlank(const GSPresentationRequest &) {}
void GSVulkanBackend::finish() {}
void GSVulkanBackend::resetRegisters() {}
void GSVulkanBackend::setScale(int) {}
void GSVulkanBackend::setTextureFilter(int) {}
void GSVulkanBackend::setPresentationOptions(ps2host::Presentation) {}
uint32_t GSVulkanBackend::readFifo(uint8_t *, uint32_t) { return 0; }
void GSVulkanBackend::snapshotVram(std::vector<uint8_t> &out) { out.clear(); }
uint32_t GSVulkanBackend::readPixel(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) { return 0; }
void GSVulkanBackend::writePixel(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) {}
bool GSVulkanBackend::copyFrame(std::vector<uint8_t> &, uint32_t &, uint32_t &, uint32_t *, uint32_t *, bool *, uint64_t *) const { return false; }
#endif

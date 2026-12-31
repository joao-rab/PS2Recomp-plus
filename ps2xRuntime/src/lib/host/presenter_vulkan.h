#pragma once

#include "host_overlay.h"
#include "../host_clock.h"
#include "../session_log.h"
#include "ui_vulkan.h"
#include "fsr_vulkan.h"
#include "wsi.hpp"
#include "render_pass.hpp"
#include "runtime/ps2_host_settings.h"

#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <vector>

// The GS worker owns swapchain work. The SDL thread publishes drawable dimensions.
class SdlVulkanPresenter
{
    class Platform final : public Vulkan::WSIPlatform
    {
    public:
        explicit Platform(SDL_Window *window) : m_window(window)
        {
            int width = 0, height = 0;
            SDL_GetWindowSizeInPixels(window, &width, &height);
            setExtent(std::max(0, width), std::max(0, height));
        }

        void setExtent(uint32_t width, uint32_t height)
        {
            m_extent.store((uint64_t(width) << 32u) | height, std::memory_order_relaxed);
        }

        bool refreshExtent()
        {
            const uint64_t extent = m_extent.load(std::memory_order_relaxed);
            const auto width = static_cast<uint32_t>(extent >> 32u);
            const auto height = static_cast<uint32_t>(extent);
            resize = resize || width != m_width || height != m_height;
            m_width = width;
            m_height = height;
            return width != 0 && height != 0;
        }

        VkSurfaceKHR create_surface(VkInstance instance, VkPhysicalDevice) override
        {
            VkSurfaceKHR surface = VK_NULL_HANDLE;
            if (!SDL_Vulkan_CreateSurface(m_window, instance, nullptr, &surface))
                std::fprintf(stderr, "[sdl-vulkan] Cannot create surface: %s\n", SDL_GetError());
            return surface;
        }

        std::vector<const char *> get_instance_extensions() override
        {
            uint32_t count = 0;
            const char *const *names = SDL_Vulkan_GetInstanceExtensions(&count);
            if (!names)
                return {};
            return {names, names + count};
        }

        uint32_t get_surface_width() override { return m_width; }
        uint32_t get_surface_height() override { return m_height; }
        bool alive(Vulkan::WSI &) override { return m_extent.load(std::memory_order_relaxed) != 0; }
        void poll_input() override {}
        void poll_input_async(Granite::InputTrackerHandler *) override {}

        // Let the EE and SDL thread continue while the compositor has no drawable.
        bool wait_for_drawable() const override { return false; }

    private:
        SDL_Window *m_window;
        std::atomic<uint64_t> m_extent{0};
        uint32_t m_width = 0, m_height = 0;
    };

public:
    explicit SdlVulkanPresenter(SDL_Window *window) : m_platform(window) {}

    bool initialize(unsigned frameContexts)
    {
        if (!m_platform.refreshExtent() || m_platform.get_instance_extensions().empty())
            return false;
        m_wsi.set_platform(&m_platform);
        m_wsi.set_support_prerotate(false);
        m_wsi.set_backbuffer_format(Vulkan::BackbufferFormat::UNORM);
        m_wsi.set_extra_usage_flags(VK_IMAGE_USAGE_TRANSFER_DST_BIT);
        m_wsi.set_acquire_timeout(5'000'000u);
        m_wsi.set_present_low_latency_mode(false);
        if (!m_wsi.init_context_from_platform(1, {}) || !m_wsi.init_device())
            return false;

        device().init_frame_contexts(frameContexts);
        if (!m_wsi.init_surface_swapchain() || !canBlitTo(device().get_swapchain_view(0).get_image()))
            return false;
        if (!m_ui.start(device()))
            std::fprintf(stderr, "[sdl-vulkan] The menu cannot be drawn over the game\n");
        return true;
    }

    Vulkan::Device &device() { return m_wsi.get_device(); }

    void setExtent(uint32_t width, uint32_t height)
    {
        m_platform.setExtent(width, height);
    }

    void present(const Vulkan::Image &source, const ps2host::Presentation &options)
    {
        if (!m_platform.refreshExtent())
            return;
        ps2host::Sync sync = options.sync;
        bool noWait = options.noWait;
        bool following = false;
        if (!noWait && sync != ps2host::Sync::Off)
        {
            // Following the monitor each picture has a refresh of its own: a plain queue keeps them in order. More
            // pictures than it shows must not make the game wait for it.
            if (hostclock::followingMonitor())
            {
                sync = ps2host::Sync::Fifo;
                following = true;
                if (!hostclock::monitorDue())
                {
                    ps2session::pictureSkipped();
                    return;
                }
            }
            else if (hostclock::aboveMonitor())
            {
                // Some drivers make the game wait even in front of a queue that keeps only the newest picture, and it
                // would run slow. So the monitor gets no more pictures than it can show.
                noWait = true;
                if (!hostclock::monitorTakes())
                {
                    ps2session::pictureSkipped();
                    return;
                }
            }
        }
        if (sync != m_sync || noWait != m_noWait)
        {
            m_sync = sync;
            m_noWait = noWait;
            // Fast forward shows the newest picture whatever the setting: it neither queues nor tears where the card can.
            const auto mode = m_noWait                       ? Vulkan::PresentMode::UnlockedMaybeTear :
                              m_sync == ps2host::Sync::Off ? Vulkan::PresentMode::UnlockedForceTearing :
                              m_sync == ps2host::Sync::Mailbox ? Vulkan::PresentMode::UnlockedNoTearing :
                                                                Vulkan::PresentMode::SyncToVBlank;
            m_wsi.set_present_mode(mode);
        }
        const auto began = hostclock::Clock::now();
        if (!m_wsi.begin_frame())
            return;
        const auto ready = hostclock::Clock::now();

        const auto &target = device().get_swapchain_view().get_image();
        if (!canBlitTo(target))
        {
            // Release the acquired image even if a recreated surface lost transfer usage.
            auto cmd = device().request_command_buffer();
            const auto pass = device().get_swapchain_render_pass(Vulkan::SwapchainRenderPass::ColorOnly);
            cmd->begin_render_pass(pass);
            cmd->end_render_pass();
            device().submit(cmd);
            m_wsi.end_frame();
            return;
        }

        const auto width = static_cast<int32_t>(target.get_width());
        const auto height = static_cast<int32_t>(target.get_height());
        auto sourceWidth = static_cast<int32_t>(source.get_width());
        auto sourceHeight = static_cast<int32_t>(source.get_height());
        const auto fit = ps2host::fit(float(width), float(height), float(sourceWidth), float(sourceHeight), options.aspect);
        const int32_t w = std::clamp(static_cast<int32_t>(fit.width), 1, width);
        const int32_t h = std::clamp(static_cast<int32_t>(fit.height), 1, height);
        const Vulkan::Image *picture = &source;
        if (options.fsr)
            if (const auto *scaled = m_fsr.apply(device(), source, uint32_t(w), uint32_t(h), options.fsrSharpness))
            {
                picture = scaled;
                sourceWidth = w;
                sourceHeight = h;
            }
        constexpr auto transfer = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
        constexpr auto write = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        constexpr auto destination = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;

        auto commands = device().request_command_buffer();
        commands->swapchain_touch_in_stages(transfer);
        commands->image_barrier(target, VK_IMAGE_LAYOUT_UNDEFINED, destination, transfer, 0, transfer, write);
        VkClearValue black{};
        black.color.float32[3] = 1.0f;
        commands->clear_image(target, black);
        if (device().image_format_is_supported(picture->get_format(), VK_FORMAT_FEATURE_BLIT_SRC_BIT))
        {
            commands->barrier(transfer, write, transfer, write);
            const VkFilter filter = !options.sharp && device().image_format_is_supported(
                picture->get_format(), VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
            commands->blit_image(target, *picture, {(width - w) / 2, (height - h) / 2, 0}, {w, h, 1},
                                 {}, {sourceWidth, sourceHeight, 1}, 0, 0, 0, 0, 1, filter);
        }
        commands->image_barrier(target, destination, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, transfer, write,
                                VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                                VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
        m_ui.draw(device(), *commands);
        device().submit(commands);
        const auto drawn = hostclock::Clock::now();
        m_wsi.end_frame();
        const auto shown = hostclock::Clock::now();
        const auto &waits = m_wsi.get_begin_times();
        ps2session::presenting({ready - began, std::chrono::nanoseconds(waits.context), std::chrono::nanoseconds(waits.acquire),
                                std::chrono::nanoseconds(waits.latency), drawn - ready, shown - drawn});
        if (following)
            hostclock::monitorPresented(shown - began);
        ps2host::countPresentedFrame();
    }

    // SDL thread: takes a copy of what Dear ImGui has just drawn, shown over the pictures from now on.
    bool uiVisible() { return m_ui.visible(); }
    void updateUi(ImDrawData *data) { m_ui.update(device(), data); }

private:
    bool canBlitTo(const Vulkan::Image &image)
    {
        return (image.get_create_info().usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT) &&
               device().image_format_is_supported(image.get_format(), VK_FORMAT_FEATURE_BLIT_DST_BIT);
    }

    Platform m_platform;
    Vulkan::WSI m_wsi;
    ps2host::UiVulkan m_ui; // released before the device
    ps2host::FsrVulkan m_fsr;
    ps2host::Sync m_sync = ps2host::Sync::Fifo;
    bool m_noWait = false;
};

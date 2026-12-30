#pragma once

#include "command_buffer.hpp"
#include "device.hpp"
#include "host_menu.h"

#if defined(PS2X_HAVE_SDL_MENU)
#ifndef IMGUI_IMPL_VULKAN_USE_VOLK
#define IMGUI_IMPL_VULKAN_USE_VOLK // the functions the renderer already loads
#endif
#include <imgui.h>
#include <backends/imgui_impl_vulkan.h>
#endif

#include <cstdint>
#include <memory>
#include <mutex>
#include <unordered_map>

namespace ps2host
{
    // Draws Dear ImGui over the swapchain. The SDL thread builds the frames and owns the textures; the GS worker
    // draws the latest copy of them.
    class UiVulkan
    {
    public:
#if defined(PS2X_HAVE_SDL_MENU)
        ~UiVulkan()
        {
            if (!m_ready)
                return;
            vkDeviceWaitIdle(m_device);
            ImGui_ImplVulkan_Shutdown();
            for (const auto &[cookie, frame] : m_frames)
                vkDestroyFramebuffer(m_device, frame, nullptr);
            vkDestroyRenderPass(m_device, m_pass, nullptr);
        }

        bool start(Vulkan::Device &device)
        {
            useGameUi();
            m_device = device.get_device();

            VkAttachmentDescription color{};
            color.format = device.get_swapchain_view(0).get_image().get_format();
            color.samples = VK_SAMPLE_COUNT_1_BIT;
            color.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
            color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            color.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
            color.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
            color.initialLayout = color.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
            const VkAttachmentReference reference{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
            VkSubpassDescription subpass{};
            subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
            subpass.colorAttachmentCount = 1;
            subpass.pColorAttachments = &reference;
            VkSubpassDependency dependency{};
            dependency.srcSubpass = VK_SUBPASS_EXTERNAL;
            dependency.srcStageMask = dependency.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
            dependency.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            VkRenderPassCreateInfo pass{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
            pass.attachmentCount = 1;
            pass.pAttachments = &color;
            pass.subpassCount = 1;
            pass.pSubpasses = &subpass;
            pass.dependencyCount = 1;
            pass.pDependencies = &dependency;
            if (vkCreateRenderPass(m_device, &pass, nullptr, &m_pass) != VK_SUCCESS)
                return false;

            const auto &queues = device.get_queue_info();
            ImGui_ImplVulkan_InitInfo info{};
            info.ApiVersion = VK_API_VERSION_1_1;
            info.Instance = device.get_instance();
            info.PhysicalDevice = device.get_physical_device();
            info.Device = m_device;
            info.QueueFamily = queues.family_indices[Vulkan::QUEUE_INDEX_GRAPHICS];
            info.Queue = queues.queues[Vulkan::QUEUE_INDEX_GRAPHICS];
            info.DescriptorPoolSize = 64;
            info.MinImageCount = 2;
            info.ImageCount = 8; // vertex buffers kept: more than the frames the GPU has in hand
            info.PipelineInfoMain.RenderPass = m_pass;
            info.PipelineInfoMain.MSAASamples = VK_SAMPLE_COUNT_1_BIT;
            m_ready = ImGui_ImplVulkan_Init(&info);
            return m_ready;
        }

        // null: nothing to draw.
        void update(Vulkan::Device &device, ImDrawData *source)
        {
            std::shared_ptr<Frame> frame;
            if (m_ready && source && source->Valid && source->CmdListsCount)
            {
                if (source->Textures)
                    for (ImTextureData *texture : *source->Textures)
                        if (texture->Status != ImTextureStatus_OK)
                        {
                            device.external_queue_lock();
                            ImGui_ImplVulkan_UpdateTexture(texture);
                            device.external_queue_unlock();
                        }
                frame = std::make_shared<Frame>();
                frame->data = *source;
                frame->data.Textures = nullptr;
                for (ImDrawList *&list : frame->data.CmdLists)
                {
                    list = list->CloneOutput();
                    for (ImDrawCmd &command : list->CmdBuffer)
                        command.TexRef = ImTextureRef(command.GetTexID());
                }
            }
            std::lock_guard lock(m_mutex);
            m_latest = std::move(frame);
        }

        // GS worker, on the acquired swapchain image, already in the layout for presenting.
        bool visible()
        {
            std::lock_guard lock(m_mutex);
            return m_latest != nullptr;
        }

        void draw(Vulkan::Device &device, Vulkan::CommandBuffer &commands)
        {
            std::shared_ptr<Frame> frame;
            {
                std::lock_guard lock(m_mutex);
                frame = m_latest;
            }
            if (!frame)
                return;
            auto &view = device.get_swapchain_view();
            const uint32_t width = view.get_image().get_width(), height = view.get_image().get_height();
            // Made for the window's size of a moment ago: the next one fits.
            if (frame->data.DisplaySize.x * frame->data.FramebufferScale.x > float(width) + 1.0f ||
                frame->data.DisplaySize.y * frame->data.FramebufferScale.y > float(height) + 1.0f)
                return;
            VkFramebuffer &target = m_frames[view.get_cookie()];
            if (!target)
            {
                if (m_frames.size() > 8u) // the swapchain was remade: drop the old pictures' framebuffers
                {
                    vkDeviceWaitIdle(m_device);
                    for (const auto &[cookie, old] : m_frames)
                        if (old)
                            vkDestroyFramebuffer(m_device, old, nullptr);
                    m_frames.clear();
                }
                const VkImageView attachment = view.get_view().view;
                VkFramebufferCreateInfo info{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
                info.renderPass = m_pass;
                info.attachmentCount = 1;
                info.pAttachments = &attachment;
                info.width = width;
                info.height = height;
                info.layers = 1;
                VkFramebuffer made = VK_NULL_HANDLE;
                if (vkCreateFramebuffer(m_device, &info, nullptr, &made) != VK_SUCCESS)
                    return;
                m_frames[view.get_cookie()] = made;
                record(commands, made, width, height, frame->data);
                return;
            }
            record(commands, target, width, height, frame->data);
        }

    private:
        struct Frame
        {
            ImDrawData data;
            ~Frame()
            {
                for (ImDrawList *list : data.CmdLists)
                    IM_DELETE(list);
            }
        };

        void record(Vulkan::CommandBuffer &commands, VkFramebuffer target, uint32_t width, uint32_t height,
                    ImDrawData &data)
        {
            VkRenderPassBeginInfo begin{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
            begin.renderPass = m_pass;
            begin.framebuffer = target;
            begin.renderArea.extent = {width, height};
            vkCmdBeginRenderPass(commands.get_command_buffer(), &begin, VK_SUBPASS_CONTENTS_INLINE);
            ImGui_ImplVulkan_RenderDrawData(&data, commands.get_command_buffer());
            vkCmdEndRenderPass(commands.get_command_buffer());
        }

        VkDevice m_device = VK_NULL_HANDLE;
        VkRenderPass m_pass = VK_NULL_HANDLE;
        std::unordered_map<uint64_t, VkFramebuffer> m_frames;
        std::mutex m_mutex;
        std::shared_ptr<Frame> m_latest;
        bool m_ready = false;
#else
        bool start(Vulkan::Device &) { return true; }
        bool visible() { return false; }
        void draw(Vulkan::Device &, Vulkan::CommandBuffer &) {}
#endif
    };
}

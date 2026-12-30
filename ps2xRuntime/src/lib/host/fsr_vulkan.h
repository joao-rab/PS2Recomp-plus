#pragma once

#include "device.hpp"
#include "../gs/gs_fullscreen_program.h"
#include <cstdio>

namespace ps2host
{
#include "fsr/fsr_spirv.inc"

    // FidelityFX Super Resolution 1: brings the finished picture to its size in the window and sharpens it there.
    // A smaller picture is enlarged with EASU; any other is resized plainly (or left as it is) before RCAS.
    class FsrVulkan
    {
    public:
        // The picture at width x height, ready to be copied from, or nullptr when FSR cannot take it.
        const Vulkan::Image *apply(Vulkan::Device &device, const Vulkan::Image &source,
                                   uint32_t width, uint32_t height, int sharpness)
        {
            const uint32_t sourceWidth = source.get_width(), sourceHeight = source.get_height();
            const bool same = width == sourceWidth && height == sourceHeight;
            const bool enlarge = !same && width >= sourceWidth && height >= sourceHeight;
            if (!(source.get_create_info().usage & VK_IMAGE_USAGE_SAMPLED_BIT) ||
                source.get_layout(VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL) != VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL ||
                !prepare(device, width, height))
                return nullptr;

            auto cmd = device.request_command_buffer();
            // RCAS counts in stops below its strongest: 0 is the sharpest, 2 is barely there.
            const float sizes[]{float(sourceWidth), float(sourceHeight), float(width), float(height),
                                float(100 - sharpness) / 50.0f, 0.0f, 0.0f, 0.0f};
            const bool resize = !enlarge && !same;
            if (resize)
            {
                cmd->image_barrier(*m_upscaled, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                   VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_NONE,
                                   VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
                cmd->barrier(VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT,
                             VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
                cmd->blit_image(*m_upscaled, source, {}, {int32_t(width), int32_t(height), 1},
                                {}, {int32_t(sourceWidth), int32_t(sourceHeight), 1}, 0, 0, 0, 0, 1, VK_FILTER_LINEAR);
                cmd->image_barrier(*m_upscaled, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL,
                                   VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                   VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            }
            else
            {
                cmd->image_barrier(source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL,
                                   VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT,
                                   VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
                if (enlarge)
                    pass(*cmd, source, *m_upscaled, *m_easu, sizes, VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL,
                         VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            }
            pass(*cmd, same ? source : *m_upscaled, *m_sharpened, *m_rcas, sizes, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                 VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
            if (!resize)
                cmd->image_barrier(source, VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                   VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
                                   VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
            device.submit(cmd);
            return m_sharpened.get();
        }

    private:
        bool prepare(Vulkan::Device &device, uint32_t width, uint32_t height)
        {
            if (!m_easu)
                m_easu = requestFullscreenProgram(device, k_fsr_quad_vert, sizeof(k_fsr_quad_vert),
                                                  k_fsr_easu_frag, sizeof(k_fsr_easu_frag), 1, 32);
            if (!m_rcas)
                m_rcas = requestFullscreenProgram(device, k_fsr_quad_vert, sizeof(k_fsr_quad_vert),
                                                  k_fsr_rcas_frag, sizeof(k_fsr_rcas_frag), 1, 32);
            if (!m_sharpened || m_sharpened->get_width() != width || m_sharpened->get_height() != height)
            {
                auto info = Vulkan::ImageCreateInfo::immutable_2d_image(width, height, VK_FORMAT_R8G8B8A8_UNORM);
                info.initial_layout = VK_IMAGE_LAYOUT_UNDEFINED;
                info.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                             VK_IMAGE_USAGE_TRANSFER_DST_BIT;
                m_upscaled = device.create_image(info);
                info.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
                m_sharpened = device.create_image(info);
            }
            return m_easu && m_rcas && m_upscaled && m_sharpened;
        }

        static void pass(Vulkan::CommandBuffer &cmd, const Vulkan::Image &input, const Vulkan::Image &output,
                         Vulkan::Program &program, const float (&sizes)[8], VkImageLayout after,
                         VkPipelineStageFlags2 stage, VkAccessFlags2 access)
        {
            // Every pixel is written again, so what the image held can be thrown away.
            cmd.image_barrier(output, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL,
                              VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_NONE,
                              VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
            Vulkan::RenderPassInfo render{};
            render.num_color_attachments = 1;
            render.color_attachments[0] = &output.get_view();
            render.clear_attachments = render.store_attachments = 1;
            cmd.begin_render_pass(render);
            cmd.set_quad_state();
            cmd.set_program(&program);
            cmd.set_texture(0, 0, input.get_view(), Vulkan::StockSampler::LinearClamp);
            cmd.push_constants(sizes, 0, sizeof(sizes));
            cmd.draw(3);
            cmd.end_render_pass();
            cmd.image_barrier(output, VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL, after,
                              VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                              stage, access);
        }

        Vulkan::Program *m_easu = nullptr, *m_rcas = nullptr;
        Vulkan::ImageHandle m_upscaled, m_sharpened;
    };
}

#pragma once

#include "runtime/ps2_host_settings.h"
#include "device.hpp"
#include "gs_fullscreen_program.h"

#include <array>
#include <cstdio>
#include <span>

namespace
{
#include "post/aa_spirv.inc"
#include "AreaTex.h"
#include "SearchTex.h"

    class GSPostProcessor
    {
    public:
        Vulkan::ImageHandle apply(Vulkan::Device &device, const Vulkan::ImageHandle &source,
                                  ps2host::AntiAliasing mode)
        {
            if (mode == ps2host::AntiAliasing::Off)
                return source;
            const bool smaa = mode == ps2host::AntiAliasing::Smaa;
            if (!(source->get_create_info().usage & VK_IMAGE_USAGE_SAMPLED_BIT) ||
                source->get_layout(VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL) != VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL)
                return fallback(source, mode);

            const auto width = source->get_width();
            const auto height = source->get_height();
            if (!prepare(device, smaa, width, height))
                return fallback(source, mode);

            // This image can outlive the current vblank when the display uses a cached blit.
            auto result = target(device, width, height, VK_FORMAT_R8G8B8A8_UNORM,
                                 VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
            if (!result)
                return fallback(source, mode);

            auto cmd = device.request_command_buffer();
            const float metrics[]{1.0f / float(width), 1.0f / float(height), float(width), float(height)};
            cmd->image_barrier(*source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL,
                               VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT,
                               VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            if (smaa)
            {
                const Vulkan::Image *edgeInputs[]{source.get()};
                pass(*cmd, *m_edges, m_scratchUsed, *m_programs[1], metrics, edgeInputs, true);

                const Vulkan::Image *weightInputs[]{m_edges.get(), m_area.get(), m_search.get()};
                pass(*cmd, *m_weights, m_scratchUsed, *m_programs[2], metrics, weightInputs, true);
                m_scratchUsed = true;

                const Vulkan::Image *blendInputs[]{source.get(), m_weights.get()};
                pass(*cmd, *result, false, *m_programs[3], metrics, blendInputs, false);
            }
            else
            {
                const Vulkan::Image *inputs[]{source.get()};
                pass(*cmd, *result, false, *m_programs[0], metrics, inputs, false);
            }
            cmd->image_barrier(*source, VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
                               VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
            device.submit(cmd);
            return result;
        }

    private:
        Vulkan::ImageHandle fallback(const Vulkan::ImageHandle &source, ps2host::AntiAliasing mode)
        {
            auto &warned = m_warned[mode == ps2host::AntiAliasing::Smaa ? 1 : 0];
            if (!warned)
            {
                std::fprintf(stderr, "[vulkan-gs] %s is unavailable for this scanout.\n",
                             mode == ps2host::AntiAliasing::Smaa ? "SMAA" : "FXAA");
                warned = true;
            }
            return source;
        }

        static Vulkan::ImageHandle target(Vulkan::Device &device, uint32_t width, uint32_t height,
                                          VkFormat format, VkImageUsageFlags usage)
        {
            auto info = Vulkan::ImageCreateInfo::immutable_2d_image(width, height, format);
            info.initial_layout = VK_IMAGE_LAYOUT_UNDEFINED;
            info.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | usage;
            return device.create_image(info);
        }

        static Vulkan::ImageHandle lookup(Vulkan::Device &device, unsigned width, unsigned height, VkFormat format,
                                          const void *data)
        {
            const auto info = Vulkan::ImageCreateInfo::immutable_2d_image(width, height, format);
            const Vulkan::ImageInitialData initial{data, 0, 0};
            return device.create_image(info, &initial);
        }

        bool prepare(Vulkan::Device &device, bool smaa, uint32_t width, uint32_t height)
        {
            if (!smaa)
            {
                if (!m_programs[0])
                    m_programs[0] = ps2host::requestFullscreenProgram(device, k_quad_vert, sizeof(k_quad_vert), k_fxaa_frag, sizeof(k_fxaa_frag), 1, 16);
                return m_programs[0] != nullptr;
            }
            if (!m_programs[1])
                m_programs[1] = ps2host::requestFullscreenProgram(device, k_smaa1_vert, sizeof(k_smaa1_vert), k_smaa1_frag, sizeof(k_smaa1_frag), 1, 16);
            if (!m_programs[2])
                m_programs[2] = ps2host::requestFullscreenProgram(device, k_smaa2_vert, sizeof(k_smaa2_vert), k_smaa2_frag, sizeof(k_smaa2_frag), 3, 16);
            if (!m_programs[3])
                m_programs[3] = ps2host::requestFullscreenProgram(device, k_smaa3_vert, sizeof(k_smaa3_vert), k_smaa3_frag, sizeof(k_smaa3_frag), 2, 16);
            if (!m_area)
                m_area = lookup(device, AREATEX_WIDTH, AREATEX_HEIGHT, VK_FORMAT_R8G8_UNORM, areaTexBytes);
            if (!m_search)
                m_search = lookup(device, SEARCHTEX_WIDTH, SEARCHTEX_HEIGHT, VK_FORMAT_R8_UNORM, searchTexBytes);

            if (!m_edges || !m_weights || m_edges->get_width() != width || m_edges->get_height() != height)
            {
                m_edges = target(device, width, height, VK_FORMAT_R8G8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT);
                m_weights = target(device, width, height, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT);
                m_scratchUsed = false;
            }
            return m_programs[1] && m_programs[2] && m_programs[3] && m_area && m_search && m_edges && m_weights;
        }

        static void pass(Vulkan::CommandBuffer &cmd, const Vulkan::Image &output, bool reused,
                         Vulkan::Program &program, const float (&metrics)[4],
                         std::span<const Vulkan::Image *const> textures, bool sampled)
        {
            cmd.image_barrier(output, reused ? VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
                              VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL,
                              reused ? VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT : VK_PIPELINE_STAGE_2_NONE,
                              reused ? VK_ACCESS_2_SHADER_SAMPLED_READ_BIT : VK_ACCESS_2_NONE,
                              VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
            Vulkan::RenderPassInfo render{};
            render.num_color_attachments = 1;
            render.color_attachments[0] = &output.get_view();
            render.clear_attachments = render.store_attachments = 1;
            cmd.begin_render_pass(render);
            cmd.set_quad_state();
            cmd.set_program(&program);
            cmd.push_constants(metrics, 0, sizeof(metrics));
            for (unsigned i = 0; i < textures.size(); ++i)
                cmd.set_texture(0, i, textures[i]->get_view(), Vulkan::StockSampler::LinearClamp);
            cmd.draw(3);
            cmd.end_render_pass();
            cmd.image_barrier(output, VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL,
                              sampled ? VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                              VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                              sampled ? VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT : VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                              sampled ? VK_ACCESS_2_SHADER_SAMPLED_READ_BIT : VK_ACCESS_2_TRANSFER_READ_BIT);
        }

        std::array<Vulkan::Program *, 4> m_programs{};
        std::array<bool, 2> m_warned{};
        Vulkan::ImageHandle m_area, m_search, m_edges, m_weights;
        bool m_scratchUsed = false;
    };
}

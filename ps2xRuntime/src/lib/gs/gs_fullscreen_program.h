#pragma once

#include "device.hpp"

namespace ps2host
{
    // A program that draws over the whole picture, reading textures at set 0, bindings 0 to textures - 1.
    // Granite is built without SPIRV-Cross here, so it cannot work the layout out from the SPIR-V: without
    // this one, building the pipeline crashes.
    inline Vulkan::Program *requestFullscreenProgram(Vulkan::Device &device, const uint32_t *vertex, size_t vertexSize,
                                                     const uint32_t *fragment, size_t fragmentSize,
                                                     unsigned textures, uint32_t pushSize)
    {
        Vulkan::ResourceLayout vertexLayout, fragmentLayout;
        vertexLayout.push_constant_size = fragmentLayout.push_constant_size = pushSize;
        fragmentLayout.output_mask = 1;
        fragmentLayout.sets[0].sampled_image_mask = fragmentLayout.sets[0].fp_mask = (1u << textures) - 1u;
        return device.request_program(vertex, vertexSize, fragment, fragmentSize, &vertexLayout, &fragmentLayout);
    }
}

#pragma once

#include "gs_texture_memory.h"
#include "runtime/ps2_game_extensions.h"

#include <filesystem>
#include <memory>

class GSTexturePack final : public ParallelGS::TextureReplacementInterface
{
public:
    GSTexturePack(std::filesystem::path root, GSTextureMemory &memory,
                  std::shared_ptr<GSTextureProvider> provider = {});
    ~GSTexturePack() override;

    bool setModes(bool replace, bool dump);
    bool active() const;

    Vulkan::ImageHandle replace(const ParallelGS::TextureDescriptor &desc, uint64_t tex0, uint64_t texclut,
                                uint64_t texa, uint64_t clamp, Vulkan::Device &device) override;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

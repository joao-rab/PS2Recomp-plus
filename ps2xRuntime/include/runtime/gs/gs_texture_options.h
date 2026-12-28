#pragma once

#include <filesystem>
#include <memory>

class GSTextureProvider;

struct GSTexturePackOptions
{
    std::filesystem::path directory;
    bool replace = false;
    bool dump = false;
    std::shared_ptr<GSTextureProvider> provider;
};

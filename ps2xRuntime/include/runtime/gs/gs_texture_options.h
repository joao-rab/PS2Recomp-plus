#pragma once

#include <filesystem>

struct GSTexturePackOptions
{
    std::filesystem::path directory;
    bool replace = false;
    bool dump = false;
};

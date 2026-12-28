#pragma once

// What a game profile can plug into the renderer. Set from a game override, after the ELF loads.

#include <cstdint>
#include <filesystem>
#include <functional>
#include <span>
#include <vector>

// The GS registers that tell one kind of draw from another. Fields are as the hardware packs them.
struct GSDrawInfo
{
    bool textured, blend;
    uint32_t fbp, fbw, fbpsm, fbmask;       // FRAME
    uint32_t tbp, tbw, tpsm, tw, th;        // TEX0 (only meaningful when textured)
    uint32_t alpha;                         // ALPHA, bits 0-7: A, B, C, D
    uint32_t test;                          // TEST, bits 0-19
};

// True leaves the primitive out. Called for every primitive on the renderer's thread (Vulkan only).
using GSDrawFilter = std::function<bool(const GSDrawInfo &)>;

struct GSGameImage
{
    uint32_t width = 0, height = 0;
    std::vector<uint8_t> rgba;              // alpha as the PS2 has it: 128 is opaque
};

// A palette texture the GS asked for, described the way texture pack file names describe it.
struct GSTextureSource
{
    uint64_t hash, paletteHash;
    uint32_t width, height;
    std::span<const uint32_t> palette;      // RGBA
    const std::filesystem::path &root;      // the game's texture folder
};

// Makes textures no file name can stand for, such as an atlas the game assembles per line of dialogue.
// Used with texture replacement on, after the pack's files. All calls come from the renderer's thread.
class GSTextureProvider
{
public:
    virtual ~GSTextureProvider() = default;
    virtual bool claims(const GSTextureSource &source) = 0;
    virtual uint64_t revision() = 0;        // changes when make() would draw something else
    // indices holds width * height palette entries.
    virtual bool make(const GSTextureSource &source, std::span<const uint8_t> indices, GSGameImage &out) = 0;
};

// Helpers for providers (the runtime's own PNG reader and XXH3).
bool loadGamePng(const std::filesystem::path &path, GSGameImage &out);
uint64_t gameTextureHash(std::span<const uint8_t> bytes);

#pragma once

#include "runtime/gs/gs_types.h"
#include "runtime/gs/gs_texture_options.h"
#include "runtime/ps2_host_settings.h"
#include "runtime/ps2_game_extensions.h"

#include <cstdint>
#include <memory>
#include <span>
#include <vector>

struct SDL_Window;

namespace ps2x { class StateArchive; }

struct ImDrawData;
class GSVulkanBackend
{
public:
    static std::unique_ptr<GSVulkanBackend> create(std::span<const uint8_t> vram, SDL_Window *window,
                                                 const GSTexturePackOptions &textures);
    bool setTexturePackModes(bool replace, bool dump);
    // Over the pictures in the game's window (null: nothing). `redraw`: the game is held, show the last one again.
    void setUi(ImDrawData *data, bool redraw);
    void setWindowExtent(uint32_t width, uint32_t height);
    ~GSVulkanBackend();

    void state(ps2x::StateArchive &archive);
    void submitGif(std::span<const uint8_t> bytes);
    void writeRegister(uint8_t address, uint64_t value);
    void queueVBlank(const GSPresentationRequest &request);
    void finish();
    void setScale(int scale);
    void setTextureFilter(int filter);
    void setDrawFilter(GSDrawFilter filter);
    void setFogDisabled(bool disabled);
    void setPresentationOptions(ps2host::Presentation options);
    void resetRegisters();

    uint32_t readFifo(uint8_t *destination, uint32_t size);
    void snapshotVram(std::vector<uint8_t> &out);
    uint32_t readPixel(uint32_t psm, uint32_t base, uint32_t width, uint32_t x, uint32_t y);
    void writePixel(uint32_t psm, uint32_t base, uint32_t width, uint32_t x, uint32_t y, uint32_t value);

    bool copyFrame(std::vector<uint8_t> &out, uint32_t &width, uint32_t &height,
                   uint32_t *displayPage, uint32_t *sourcePage, bool *usedBlitSource,
                   uint64_t *lastFrame = nullptr) const;

private:
    struct Impl;
    explicit GSVulkanBackend(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> m_impl;
};

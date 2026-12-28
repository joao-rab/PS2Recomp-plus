#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>

struct SDL_Window;

// The main thread owns SDL video and controller handles. The EE reads published pad samples.
class SdlHost
{
public:
    static std::unique_ptr<SdlHost> create(const char *title, int width, int height, bool vulkan);
    ~SdlHost();

    enum StateShortcut : uint8_t { SaveSlot = 1u, NextSlot = 2u, LoadSlot = 4u };
    uint8_t takeStateShortcuts();

    bool usePixelPresentation();
    bool pump();
    void present(const uint8_t *rgba, uint32_t width, uint32_t height);
    void drawableSize(uint32_t &width, uint32_t &height) const;
    bool readPad(int port, uint8_t *data, size_t size);

    SDL_Window *vulkanWindow() const;

private:
    struct Impl;
    explicit SdlHost(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> m_impl;
};

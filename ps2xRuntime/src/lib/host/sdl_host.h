#pragma once

#include "runtime/ps2_host_settings.h"

#include <cstddef>
#include <cstdint>
#include <memory>

struct SDL_Window;

// The main thread owns SDL video and controller handles. The EE reads published pad samples.
class PS2Runtime;

class SdlHost
{
public:
    static std::unique_ptr<SdlHost> create(const char *title, int width, int height, bool vulkan);
    ~SdlHost();

    // The program shortcuts pressed since the last call: bits of ps2host::Action, and ps2host::kEsc.
    uint32_t takeShortcuts();

    void configure(const ps2host::Settings &settings);
    void rememberWindow(ps2host::Settings &settings) const;
    void setWindowPosition(int x, int y);
    [[nodiscard]] bool hasFocus() const;
    [[nodiscard]] bool fullscreen() const;
    bool usePixelPresentation();
    bool pump();
    // The menu and the notices over the game. True when `out` is news: what to draw from now on, null for nothing.
    bool drawUi(PS2Runtime &runtime, struct ImDrawData *&out);
    void setTitle(const char *title);
    void present(const uint8_t *rgba, uint32_t width, uint32_t height);
    void drawableSize(uint32_t &width, uint32_t &height) const;
    bool readPad(int port, uint8_t *data, size_t size);

    SDL_Window *vulkanWindow() const;

private:
    struct Impl;
    explicit SdlHost(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> m_impl;
};

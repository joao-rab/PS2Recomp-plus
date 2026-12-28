#include "sdl_host.h"

#if defined(PS2X_HAVE_SDL_HOST)
#include <SDL3/SDL.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <utility>

namespace
{
    constexpr int kPortCount = 2;

    // The SDL button index maps to a bit in the active-low DualShock packet.
    constexpr std::array<uint16_t, 15> kButtonMap{
        1u << 14, 1u << 13, 1u << 15, 1u << 12, // South, East, West, North
        1u << 0, 0u, 1u << 3, 1u << 1, 1u << 2, 1u << 10, 1u << 11,
        1u << 4, 1u << 6, 1u << 7, 1u << 5
    };

    constexpr std::array<std::pair<SDL_Scancode, uint16_t>, 16> kKeys{{
        {SDL_SCANCODE_RIGHT_SHIFT, 1u << 0}, {SDL_SCANCODE_LCTRL, 1u << 1},
        {SDL_SCANCODE_RCTRL, 1u << 2}, {SDL_SCANCODE_RETURN, 1u << 3},
        {SDL_SCANCODE_UP, 1u << 4}, {SDL_SCANCODE_RIGHT, 1u << 5},
        {SDL_SCANCODE_DOWN, 1u << 6}, {SDL_SCANCODE_LEFT, 1u << 7},
        {SDL_SCANCODE_1, 1u << 8}, {SDL_SCANCODE_3, 1u << 9},
        {SDL_SCANCODE_Q, 1u << 10}, {SDL_SCANCODE_E, 1u << 11},
        {SDL_SCANCODE_V, 1u << 12}, {SDL_SCANCODE_C, 1u << 13},
        {SDL_SCANCODE_X, 1u << 14}, {SDL_SCANCODE_Z, 1u << 15},
    }};

    uint8_t axisByte(int16_t value)
    {
        return static_cast<uint8_t>((int(value) + 32768) >> 8);
    }

    struct PadSample
    {
        uint16_t held = 0;
        std::array<uint8_t, 4> axes{128, 128, 128, 128};
    };
}

struct SdlHost::Impl
{
    std::string title;
    SDL_Window *window = nullptr;
    SDL_Renderer *renderer = nullptr;
    SDL_Texture *texture = nullptr;
    uint32_t textureWidth = 0, textureHeight = 0;
    bool videoReady = false, gamepadReady = false, vulkan = false;
    bool dirty = true;
    uint8_t stateShortcuts = 0;
    bool menuRequested = false, fastRequested = false;
    ps2host::Input inputMap;
    ps2host::Presentation presentation;
    std::array<SDL_Gamepad *, kPortCount> gamepads{};
    std::mutex inputMutex;
    std::array<PadSample, kPortCount> input{};
    std::array<uint16_t, kPortCount> taps{};

    ~Impl()
    {
        closeWindow();
        for (auto *pad : gamepads)
            if (pad)
                SDL_CloseGamepad(pad);
        if (gamepadReady)
            SDL_QuitSubSystem(SDL_INIT_GAMEPAD);
        if (videoReady)
            SDL_QuitSubSystem(SDL_INIT_VIDEO);
    }

    void closeWindow()
    {
        if (texture)
            SDL_DestroyTexture(texture);
        if (renderer)
            SDL_DestroyRenderer(renderer);
        if (window)
            SDL_DestroyWindow(window);
        texture = nullptr;
        renderer = nullptr;
        window = nullptr;
    }

    bool openWindow(int width, int height, bool native)
    {
        SDL_WindowFlags flags = SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY;
        if (native)
            flags |= SDL_WINDOW_VULKAN;
        window = SDL_CreateWindow(title.c_str(), width, height, flags);
        vulkan = window && native;
        dirty = true;
        if (window && !native)
        {
            renderer = SDL_CreateRenderer(window, nullptr);
            if (renderer)
            {
                // The EE paces emulation. Vsync can still smooth presentation on a separate refresh clock.
                SDL_SetRenderVSync(renderer, 1);
                return true;
            }
            closeWindow();
        }
        return vulkan;
    }

    void addGamepad(SDL_JoystickID id)
    {
        if (portFor(id) >= 0)
            return;
        const auto free = std::find(gamepads.begin(), gamepads.end(), nullptr);
        if (free != gamepads.end())
            *free = SDL_OpenGamepad(id);
    }

    int portFor(SDL_JoystickID id) const
    {
        for (int port = 0; port < kPortCount; ++port)
            if (gamepads[port] && SDL_GetGamepadID(gamepads[port]) == id)
                return port;
        return -1;
    }

    void scanGamepads()
    {
        int count = 0;
        SDL_JoystickID *ids = SDL_GetGamepads(&count);
        for (int i = 0; ids && i < count; ++i)
            addGamepad(ids[i]);
        SDL_free(ids);
    }

    PadSample gamepadSample(int port) const
    {
        PadSample sample;
        auto *pad = gamepads[port];
        if (!pad)
            return sample;
        for (size_t button = 0; button < kButtonMap.size(); ++button)
            if (SDL_GetGamepadButton(pad, static_cast<SDL_GamepadButton>(button)))
                sample.held |= kButtonMap[button];
        if (SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) > 8192)
            sample.held |= 1u << 8;
        if (SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) > 8192)
            sample.held |= 1u << 9;
        sample.axes = {
            axisByte(SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHTX)),
            axisByte(SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHTY)),
            axisByte(SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTX)),
            axisByte(SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTY))
        };
        return sample;
    }
};

SdlHost::SdlHost(std::unique_ptr<Impl> impl) : m_impl(std::move(impl)) {}
SdlHost::~SdlHost() = default;

std::unique_ptr<SdlHost> SdlHost::create(const char *title, int width, int height, bool vulkan)
{
    auto impl = std::make_unique<Impl>();
    impl->title = title ? title : "PS2Recomp Plus";
    impl->videoReady = SDL_InitSubSystem(SDL_INIT_VIDEO);
    if (!impl->videoReady || ((!vulkan || !impl->openWindow(width, height, true)) &&
                              !impl->openWindow(width, height, false)))
    {
        std::fprintf(stderr, "[sdl] Cannot open the window: %s\n", SDL_GetError());
        return {};
    }
    impl->gamepadReady = SDL_InitSubSystem(SDL_INIT_GAMEPAD);
    if (impl->gamepadReady)
        impl->scanGamepads();
    else
        std::fprintf(stderr, "[sdl] Cannot initialize controllers: %s\n", SDL_GetError());

    return std::unique_ptr<SdlHost>(new SdlHost(std::move(impl)));
}

void SdlHost::configure(const ps2host::Settings &settings)
{
    auto &host = *m_impl;
    const bool fullscreen = (SDL_GetWindowFlags(host.window) & SDL_WINDOW_FULLSCREEN) != 0;
    if (fullscreen != settings.fullscreen)
        SDL_SetWindowFullscreen(host.window, settings.fullscreen);

    if (!settings.fullscreen && settings.width > 0 && settings.height > 0)
    {
        int width = 0, height = 0;
        SDL_GetWindowSize(host.window, &width, &height);
        if (width != settings.width || height != settings.height)
            SDL_SetWindowSize(host.window, settings.width, settings.height);
    }
    host.inputMap = settings.input;
    host.presentation = settings.present;
    if (host.renderer)
        SDL_SetRenderVSync(host.renderer, settings.present.sync == ps2host::Sync::Off ? 0 : 1);
    if (host.texture)
        SDL_SetTextureScaleMode(host.texture, settings.present.sharp ? SDL_SCALEMODE_NEAREST : SDL_SCALEMODE_LINEAR);
    host.dirty = true;
}

void SdlHost::rememberWindow(ps2host::Settings &settings) const
{
    const auto flags = SDL_GetWindowFlags(m_impl->window);
    if (flags & (SDL_WINDOW_FULLSCREEN | SDL_WINDOW_MAXIMIZED | SDL_WINDOW_MINIMIZED))
        return;
    SDL_GetWindowSize(m_impl->window, &settings.width, &settings.height);
    SDL_GetWindowPosition(m_impl->window, &settings.x, &settings.y);
}

void SdlHost::setWindowPosition(int x, int y)
{
    const SDL_Point point{x, y};
    if (SDL_GetDisplayForPoint(&point))
        SDL_SetWindowPosition(m_impl->window, x, y);
}

bool SdlHost::hasFocus() const
{
    return SDL_GetKeyboardFocus() == m_impl->window;
}

bool SdlHost::takeMenuRequest() { return std::exchange(m_impl->menuRequested, false); }
bool SdlHost::takeFastRequest() { return std::exchange(m_impl->fastRequested, false); }

SDL_Window *SdlHost::vulkanWindow() const
{
    return m_impl->vulkan ? m_impl->window : nullptr;
}

bool SdlHost::usePixelPresentation()
{
    if (m_impl->renderer)
        return true;
    int width = 960, height = 720;
    SDL_GetWindowSize(m_impl->window, &width, &height);
    m_impl->closeWindow();
    return m_impl->openWindow(std::max(width, 1), std::max(height, 1), false);
}

bool SdlHost::pump()
{
    std::array<uint16_t, kPortCount> pressed{};
    std::array<bool, kPortCount> disconnected{};
    SDL_Event event{};
    while (SDL_PollEvent(&event))
    {
        if (event.type == SDL_EVENT_QUIT ||
            (event.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED &&
             event.window.windowID == SDL_GetWindowID(m_impl->window)))
            return false;
        if (event.type == SDL_EVENT_GAMEPAD_ADDED)
            m_impl->addGamepad(event.gdevice.which);
        if (event.type == SDL_EVENT_GAMEPAD_REMOVED)
        {
            const int port = m_impl->portFor(event.gdevice.which);
            if (port >= 0)
            {
                SDL_CloseGamepad(m_impl->gamepads[port]);
                m_impl->gamepads[port] = nullptr;
                disconnected[port] = true;
                pressed[port] = 0;
                m_impl->scanGamepads();
            }
        }
        if (event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN)
        {
            const int port = m_impl->portFor(event.gbutton.which);
            if (port >= 0 && event.gbutton.button < kButtonMap.size())
                pressed[port] |= kButtonMap[event.gbutton.button];
        }
        if (event.type == SDL_EVENT_GAMEPAD_AXIS_MOTION && event.gaxis.value > 8192)
        {
            const int port = m_impl->portFor(event.gaxis.which);
            if (port >= 0 && event.gaxis.axis == SDL_GAMEPAD_AXIS_LEFT_TRIGGER)
                pressed[port] |= 1u << 8;
            if (port >= 0 && event.gaxis.axis == SDL_GAMEPAD_AXIS_RIGHT_TRIGGER)
                pressed[port] |= 1u << 9;
        }
        if (event.type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED || event.type == SDL_EVENT_WINDOW_EXPOSED ||
            event.type == SDL_EVENT_WINDOW_RESTORED)
            m_impl->dirty = true;
        if (event.type == SDL_EVENT_KEY_DOWN && !event.key.repeat && event.key.windowID == SDL_GetWindowID(m_impl->window))
        {
            if (event.key.scancode == SDL_SCANCODE_F10)
                m_impl->menuRequested = true;
            if (event.key.scancode == SDL_SCANCODE_F5)
                m_impl->fastRequested = true;
            if (event.key.scancode == SDL_SCANCODE_F2)
                m_impl->stateShortcuts |= SaveSlot;
            if (event.key.scancode == SDL_SCANCODE_F3)
                m_impl->stateShortcuts |= NextSlot;
            if (event.key.scancode == SDL_SCANCODE_F4)
                m_impl->stateShortcuts |= LoadSlot;

            if (event.key.scancode == SDL_SCANCODE_RETURN && (event.key.mod & SDL_KMOD_ALT))
            {
                SDL_SetWindowFullscreen(m_impl->window,
                                        !(SDL_GetWindowFlags(m_impl->window) & SDL_WINDOW_FULLSCREEN));
            }
            else
            {
                for (const auto &[key, bit] : kKeys)
                    if (event.key.scancode == key)
                        pressed[0] |= bit;
            }
        }
    }

    std::array<PadSample, kPortCount> next{};
    for (int port = 0; port < kPortCount; ++port)
        next[port] = m_impl->gamepadSample(port);
    if (SDL_GetKeyboardFocus() == m_impl->window)
    {
        const bool *keys = SDL_GetKeyboardState(nullptr);
        for (const auto &[key, bit] : kKeys)
            if (keys[key] && (key != SDL_SCANCODE_RETURN || !(SDL_GetModState() & SDL_KMOD_ALT)))
                next[0].held |= bit;
        const auto digitalAxis = [&](SDL_Scancode negative, SDL_Scancode positive, uint8_t axis)
        {
            if (keys[negative] == keys[positive])
                return axis;
            return static_cast<uint8_t>(keys[positive] ? 255 : 0);
        };
        next[0].axes[2] = digitalAxis(SDL_SCANCODE_A, SDL_SCANCODE_D, next[0].axes[2]);
        next[0].axes[3] = digitalAxis(SDL_SCANCODE_W, SDL_SCANCODE_S, next[0].axes[3]);
    }

    std::lock_guard lock(m_impl->inputMutex);
    for (int port = 0; port < kPortCount; ++port)
    {
        if (disconnected[port])
            m_impl->taps[port] = 0;
        m_impl->taps[port] |= pressed[port] | (next[port].held & ~m_impl->input[port].held);
    }
    m_impl->input = next;
    return true;
}

uint8_t SdlHost::takeStateShortcuts()
{
    return std::exchange(m_impl->stateShortcuts, 0);
}

bool SdlHost::readPad(int port, uint8_t *data, size_t size)
{
    if (!data || size < 32)
        return false;
    std::memset(data, 0, 32);
    PadSample sample;
    if (port >= 0 && port < kPortCount)
    {
        std::lock_guard lock(m_impl->inputMutex);
        sample = m_impl->input[port];
        sample.held |= std::exchange(m_impl->taps[port], 0u);
    }
    const uint16_t buttons = static_cast<uint16_t>(~sample.held);
    data[0] = 0x01;
    data[1] = 0x73;
    data[2] = static_cast<uint8_t>(buttons);
    data[3] = static_cast<uint8_t>(buttons >> 8u);
    std::copy(sample.axes.begin(), sample.axes.end(), data + 4u);
    return true;
}

void SdlHost::drawableSize(uint32_t &width, uint32_t &height) const
{
    int w = 0, h = 0;
    if (!(SDL_GetWindowFlags(m_impl->window) & SDL_WINDOW_MINIMIZED))
        SDL_GetWindowSizeInPixels(m_impl->window, &w, &h);
    width = static_cast<uint32_t>(std::max(0, w));
    height = static_cast<uint32_t>(std::max(0, h));
}

void SdlHost::present(const uint8_t *rgba, uint32_t width, uint32_t height)
{
    auto &host = *m_impl;
    if (!host.renderer || (!rgba && !host.dirty))
        return;
    uint32_t outputWidth = 0, outputHeight = 0;
    drawableSize(outputWidth, outputHeight);
    if (!outputWidth || !outputHeight)
        return;

    if (rgba && width && height)
    {
        if (!host.texture || width != host.textureWidth || height != host.textureHeight)
        {
            SDL_Texture *texture = SDL_CreateTexture(host.renderer, SDL_PIXELFORMAT_RGBA32,
                                                     SDL_TEXTUREACCESS_STREAMING, int(width), int(height));
            if (texture)
            {
                if (host.texture)
                    SDL_DestroyTexture(host.texture);
                host.texture = texture;
                host.textureWidth = width;
                host.textureHeight = height;
                SDL_SetTextureScaleMode(texture, host.presentation.sharp ? SDL_SCALEMODE_NEAREST : SDL_SCALEMODE_LINEAR);
            }
        }
        if (host.texture && width == host.textureWidth && height == host.textureHeight)
            SDL_UpdateTexture(host.texture, nullptr, rgba, int(width * 4u));
    }

    SDL_SetRenderDrawColor(host.renderer, 0, 0, 0, 255);
    SDL_RenderClear(host.renderer);
    if (host.texture)
    {
        const auto fit = ps2host::fit(float(outputWidth), float(outputHeight), float(host.textureWidth),
                                      float(host.textureHeight), host.presentation.aspect);
        const SDL_FRect dest{fit.x, fit.y, fit.width, fit.height};
        SDL_RenderTexture(host.renderer, host.texture, nullptr, &dest);
    }
    SDL_RenderPresent(host.renderer);
    host.dirty = false;
}


#else
struct SdlHost::Impl {};
SdlHost::~SdlHost() = default;

std::unique_ptr<SdlHost> SdlHost::create(const char *, int, int, bool) { return {}; }
void SdlHost::configure(const ps2host::Settings &) {}
void SdlHost::rememberWindow(ps2host::Settings &) const {}
void SdlHost::setWindowPosition(int, int) {}
bool SdlHost::hasFocus() const { return false; }
bool SdlHost::takeMenuRequest() { return false; }
bool SdlHost::takeFastRequest() { return false; }
bool SdlHost::usePixelPresentation() { return false; }
uint8_t SdlHost::takeStateShortcuts() { return 0; }
bool SdlHost::pump() { return false; }
void SdlHost::present(const uint8_t *, uint32_t, uint32_t) {}
void SdlHost::drawableSize(uint32_t &width, uint32_t &height) const { width = height = 0; }
bool SdlHost::readPad(int, uint8_t *, size_t) { return false; }
SDL_Window *SdlHost::vulkanWindow() const { return nullptr; }
#endif

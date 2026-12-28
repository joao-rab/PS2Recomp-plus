#include "sdl_host.h"

#include "host_menu.h"

#if defined(PS2X_HAVE_SDL_HOST)
#include <SDL3/SDL.h>

#include "host_shortcuts.h"

#include "host_menu.h"
#if defined(PS2X_HAVE_SDL_MENU)
#include <imgui.h>
#include <backends/imgui_impl_sdl3.h>
#include <backends/imgui_impl_sdlrenderer3.h>
#endif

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

    uint16_t bindingsFor(const std::array<int, 16> &bindings, int code)
    {
        uint16_t bits = 0;
        for (unsigned i = 0; i < bindings.size(); ++i)
            if (bindings[i] == code)
                bits |= uint16_t(1u << i);
        return bits;
    }

    uint8_t axisByte(int value, int deadzone)
    {
        if (value >= -deadzone && value <= deadzone)
            return 128;
        const int adjusted = value > 0 ? value - deadzone : value + deadzone;
        return static_cast<uint8_t>(((adjusted * 32768 / (32768 - deadzone)) + 32768) >> 8);
    }

    struct PadSample
    {
        uint16_t held = 0;
        std::array<uint8_t, 4> axes{128, 128, 128, 128};
    };
}

namespace
{
#if defined(PS2X_HAVE_SDL_MENU)
    struct SettingsWindow
    {
        SDL_Window *window = nullptr;
        SDL_Renderer *renderer = nullptr;
        ImGuiContext *context = nullptr;
        bool platformReady = false;
        bool rendererReady = false;

        void open()
        {
            if (!SDL_CreateWindowAndRenderer("Menu", 816, 656, SDL_WINDOW_RESIZABLE,
                                             &window, &renderer))
            {
                std::fprintf(stderr, "[sdl] Cannot open settings: %s\n", SDL_GetError());
                close();
                return;
            }
            const auto previous = ImGui::GetCurrentContext();
            context = ImGui::CreateContext();
            ImGui::SetCurrentContext(context);
            ImGui::GetIO().IniFilename = nullptr;
            ps2host::loadMenuFonts();
            platformReady = ImGui_ImplSDL3_InitForSDLRenderer(window, renderer);
            rendererReady = platformReady && ImGui_ImplSDLRenderer3_Init(renderer);
            ImGui::SetCurrentContext(previous);
            if (!rendererReady)
                close();
        }

        void close()
        {
            if (context)
            {
                const auto previous = ImGui::GetCurrentContext();
                ImGui::SetCurrentContext(context);
                if (rendererReady)
                    ImGui_ImplSDLRenderer3_Shutdown();
                if (platformReady)
                    ImGui_ImplSDL3_Shutdown();
                ImGui::DestroyContext(context);
                ImGui::SetCurrentContext(previous == context ? nullptr : previous);
                context = nullptr;
            }
            if (renderer)
                SDL_DestroyRenderer(renderer);
            if (window)
                SDL_DestroyWindow(window);
            renderer = nullptr;
            window = nullptr;
            rendererReady = platformReady = false;
        }

        bool event(const SDL_Event &event)
        {
            if (!context || SDL_GetWindowFromEvent(&event) != window)
                return false;
            if (event.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED)
            {
                ps2host::openMenu(false);
                return true;
            }
            if (event.type == SDL_EVENT_KEY_DOWN && !event.key.repeat && !ps2host::menuCapturing())
            {
                if (event.key.scancode == SDL_SCANCODE_ESCAPE)
                    ps2host::menuBack();
                else if (event.key.scancode == SDL_SCANCODE_F1 || event.key.scancode == SDL_SCANCODE_HOME)
                    ps2host::openMenu(false);
            }
            const auto previous = ImGui::GetCurrentContext();
            ImGui::SetCurrentContext(context);
            ImGui_ImplSDL3_ProcessEvent(&event);
            ImGui::SetCurrentContext(previous);
            return true;
        }

        void draw(PS2Runtime &runtime)
        {
            if (!context || (SDL_GetWindowFlags(window) & SDL_WINDOW_MINIMIZED))
                return;
            const auto previous = ImGui::GetCurrentContext();
            ImGui::SetCurrentContext(context);
            ImGui_ImplSDLRenderer3_NewFrame();
            ImGui_ImplSDL3_NewFrame();
            ImGui::NewFrame();
            ps2host::drawMenu(runtime);
            ImGui::Render();
            SDL_SetRenderDrawColor(renderer, 15, 15, 17, 255);
            SDL_RenderClear(renderer);
            ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), renderer);
            SDL_RenderPresent(renderer);
            ImGui::SetCurrentContext(previous);
        }
    };
#endif
}

struct SdlHost::Impl
{
    std::string title;
#if defined(PS2X_HAVE_SDL_MENU)
    SettingsWindow settingsWindow;
#endif
    SDL_Window *window = nullptr;
    SDL_Renderer *renderer = nullptr;
    SDL_Texture *texture = nullptr;
    uint32_t textureWidth = 0, textureHeight = 0;
    bool videoReady = false, gamepadReady = false, vulkan = false;
    bool dirty = true;
    uint32_t shortcuts = 0;
    ps2host::ShortcutState shortcutState;
    ps2host::Settings shortcutSettings;
    ps2host::Input inputMap;
    ps2host::Settings applied;
    SDL_Window *configuredWindow = nullptr;
    ps2host::Presentation presentation;
    std::array<SDL_Gamepad *, kPortCount> gamepads{};
    std::mutex inputMutex;
    std::array<PadSample, kPortCount> input{};
    std::array<uint16_t, kPortCount> taps{};

    ~Impl()
    {
#if defined(PS2X_HAVE_SDL_MENU)
        settingsWindow.close();
#endif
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
        configuredWindow = nullptr;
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
        for (int button = 0; button < SDL_GAMEPAD_BUTTON_COUNT && button < 24; ++button)
            if (SDL_GetGamepadButton(pad, static_cast<SDL_GamepadButton>(button)))
                sample.held |= bindingsFor(inputMap.buttons, button);
        if (SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) > 8192)
            sample.held |= bindingsFor(inputMap.buttons, 24);
        if (SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) > 8192)
            sample.held |= bindingsFor(inputMap.buttons, 25);
        sample.axes = {
            axisByte(SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHTX), inputMap.deadzone),
            axisByte(SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHTY), inputMap.deadzone),
            axisByte(SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTX), inputMap.deadzone),
            axisByte(SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTY), inputMap.deadzone)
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
    if (!host.window)
        return;
    const bool fresh = host.configuredWindow != host.window;
    host.inputMap = settings.input;
    host.shortcutSettings.shortcuts = settings.shortcuts;
    host.presentation = settings.present;
    if (host.renderer && (fresh || settings.present.sync != host.applied.present.sync))
        SDL_SetRenderVSync(host.renderer, settings.present.sync == ps2host::Sync::Off ? 0 : 1);
    if (host.texture)
        SDL_SetTextureScaleMode(host.texture, settings.present.sharp ? SDL_SCALEMODE_NEAREST : SDL_SCALEMODE_LINEAR);
    if (fresh || settings.fullscreen != host.applied.fullscreen)
        SDL_SetWindowFullscreen(host.window, settings.fullscreen);
    if (!(SDL_GetWindowFlags(host.window) & SDL_WINDOW_FULLSCREEN) && settings.width > 0 && settings.height > 0 &&
        (fresh || settings.width != host.applied.width || settings.height != host.applied.height))
        SDL_SetWindowSize(host.window, settings.width, settings.height);
    host.applied = settings;
    host.configuredWindow = host.window;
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

bool SdlHost::fullscreen() const
{
    return m_impl->window && (SDL_GetWindowFlags(m_impl->window) & SDL_WINDOW_FULLSCREEN);
}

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
#if defined(PS2X_HAVE_SDL_MENU)
        if (m_impl->settingsWindow.event(event))
            continue;
#endif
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
            if (port >= 0 && event.gbutton.button < 24)
                pressed[port] |= bindingsFor(m_impl->inputMap.buttons, event.gbutton.button);
        }
        if (event.type == SDL_EVENT_GAMEPAD_AXIS_MOTION && event.gaxis.value > 8192)
        {
            const int port = m_impl->portFor(event.gaxis.which);
            if (port >= 0 && event.gaxis.axis == SDL_GAMEPAD_AXIS_LEFT_TRIGGER)
                pressed[port] |= bindingsFor(m_impl->inputMap.buttons, 24);
            if (port >= 0 && event.gaxis.axis == SDL_GAMEPAD_AXIS_RIGHT_TRIGGER)
                pressed[port] |= bindingsFor(m_impl->inputMap.buttons, 25);
        }
        if (event.type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED || event.type == SDL_EVENT_WINDOW_EXPOSED ||
            event.type == SDL_EVENT_WINDOW_RESTORED)
            m_impl->dirty = true;
        if (event.type == SDL_EVENT_KEY_DOWN && !event.key.repeat && event.key.windowID == SDL_GetWindowID(m_impl->window))
        {
            if (event.key.scancode == SDL_SCANCODE_RETURN && (event.key.mod & SDL_KMOD_ALT))
            {
                SDL_SetWindowFullscreen(m_impl->window,
                                        !(SDL_GetWindowFlags(m_impl->window) & SDL_WINDOW_FULLSCREEN));
            }
            else
            {
                pressed[0] |= bindingsFor(m_impl->inputMap.keys, event.key.scancode);
            }
        }
    }

    std::array<PadSample, kPortCount> next{};
    for (int port = 0; port < kPortCount; ++port)
        next[port] = m_impl->gamepadSample(port);
    if (SDL_GetKeyboardFocus() == m_impl->window)
    {
        int keyCount = 0;
        const bool *keys = SDL_GetKeyboardState(&keyCount);
        for (unsigned i = 0; i < m_impl->inputMap.keys.size(); ++i)
        {
            const int key = m_impl->inputMap.keys[i];
            if (key > 0 && key < keyCount && keys[key] &&
                (key != SDL_SCANCODE_RETURN || !(SDL_GetModState() & SDL_KMOD_ALT)))
                next[0].held |= uint16_t(1u << i);
        }
        const auto digitalAxis = [&](SDL_Scancode negative, SDL_Scancode positive, uint8_t axis)
        {
            if (keys[negative] == keys[positive])
                return axis;
            return static_cast<uint8_t>(keys[positive] ? 255 : 0);
        };
        next[0].axes[2] = digitalAxis(SDL_SCANCODE_A, SDL_SCANCODE_D, next[0].axes[2]);
        next[0].axes[3] = digitalAxis(SDL_SCANCODE_W, SDL_SCANCODE_S, next[0].axes[3]);
    }

    {
        uint32_t pad = 0;
        for (auto *gamepad : m_impl->gamepads)
        {
            if (!gamepad)
                continue;
            for (const ps2host::PadId &p : ps2host::kPads)
                if (p.button < SDL_GAMEPAD_BUTTON_COUNT && SDL_GetGamepadButton(gamepad, static_cast<SDL_GamepadButton>(p.button)))
                    pad |= 1u << p.button;
            if (SDL_GetGamepadAxis(gamepad, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) > 8192)
                pad |= 1u << 24;
            if (SDL_GetGamepadAxis(gamepad, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) > 8192)
                pad |= 1u << 25;
        }
        const bool focused = SDL_GetKeyboardFocus() == m_impl->window;
        int count = 0;
        const bool *keys = SDL_GetKeyboardState(&count);
        const uint32_t pressedNow = m_impl->shortcutState.take(
            m_impl->shortcutSettings, [&](int code) { return focused && code < count && keys[code]; }, pad);
        // With the menu's window in use, its own events and pages do this.
        if (!ps2host::menuCapturing())
            m_impl->shortcuts |= pressedNow;
    }
    // Nothing pressed over the menu reaches the game once it goes on.
    if (ps2host::menu().open)
    {
        pressed = {};
        for (auto &sample : next)
            sample = {};
    }

    std::lock_guard lock(m_impl->inputMutex);
    for (int port = 0; port < kPortCount; ++port)
    {
        if (disconnected[port] || ps2host::menu().open)
            m_impl->taps[port] = 0;
        m_impl->taps[port] |= pressed[port] | (next[port].held & ~m_impl->input[port].held);
    }
    m_impl->input = next;
    return true;
}

void SdlHost::drawSettings(PS2Runtime &runtime)
{
#if defined(PS2X_HAVE_SDL_MENU)
    auto &window = m_impl->settingsWindow;
    if (ps2host::menu().open != (window.window != nullptr))
    {
        if (window.window)
            window.close();
        else
        {
            window.open();
            if (!window.window)
                ps2host::openMenu(false);
        }
    }
    window.draw(runtime);
#else
    (void)runtime;
#endif
}

uint32_t SdlHost::takeShortcuts()
{
    return std::exchange(m_impl->shortcuts, 0u);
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



std::string ps2host::systemLanguageCode()
{
    std::string code = "en";
    int count = 0;
    if (SDL_Locale **list = SDL_GetPreferredLocales(&count))
    {
        if (count > 0 && list[0]->language)
            code = list[0]->language;
        SDL_free(list);
    }
    return code;
}

#else
std::string ps2host::systemLanguageCode() { return "en"; }
struct SdlHost::Impl {};
SdlHost::~SdlHost() = default;

std::unique_ptr<SdlHost> SdlHost::create(const char *, int, int, bool) { return {}; }
void SdlHost::configure(const ps2host::Settings &) {}
void SdlHost::rememberWindow(ps2host::Settings &) const {}
void SdlHost::setWindowPosition(int, int) {}
bool SdlHost::hasFocus() const { return false; }
bool SdlHost::fullscreen() const { return false; }
bool SdlHost::usePixelPresentation() { return false; }
uint32_t SdlHost::takeShortcuts() { return 0; }
bool SdlHost::pump() { return false; }
void SdlHost::drawSettings(PS2Runtime &) {}
void SdlHost::present(const uint8_t *, uint32_t, uint32_t) {}
void SdlHost::drawableSize(uint32_t &width, uint32_t &height) const { width = height = 0; }
bool SdlHost::readPad(int, uint8_t *, size_t) { return false; }
SDL_Window *SdlHost::vulkanWindow() const { return nullptr; }
#endif

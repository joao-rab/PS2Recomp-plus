#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <string>

namespace ps2host
{
    enum class Aspect : uint8_t { Source, Tv, Wide, Fill };
    enum class Sync : uint8_t { Off, Fifo, Mailbox };
    enum class AntiAliasing : uint8_t { Off, Fxaa, Smaa };

    struct Presentation
    {
        Aspect aspect = Aspect::Source;
        Sync sync = Sync::Fifo;
        AntiAliasing antiAliasing = AntiAliasing::Off;
        bool sharp = false;
        bool noWait = false; // Set while fast forwarding, never saved.
        bool fsr = false; // FSR 1 when the window is larger than the picture; only with the Vulkan window.
        int fsrSharpness = 90; // Percent of RCAS's strongest sharpening.

        bool operator==(const Presentation &) const = default;
    };

    struct Destination
    {
        float x, y, width, height;
    };

    inline Destination fit(float outputWidth, float outputHeight, float width, float height, Aspect aspect)
    {
        if (aspect == Aspect::Fill)
            return {0.0f, 0.0f, outputWidth, outputHeight};
        if (aspect == Aspect::Tv)
            width = height * 4.0f / 3.0f;
        else if (aspect == Aspect::Wide)
            width = height * 16.0f / 9.0f;
        const float scale = outputWidth / width < outputHeight / height ? outputWidth / width : outputHeight / height;
        width *= scale;
        height *= scale;
        return {(outputWidth - width) * 0.5f, (outputHeight - height) * 0.5f, width, height};
    }

    enum class Backend : uint8_t { Cpu, Vulkan };
    enum class WindowHost : uint8_t { Raylib, Sdl };

    // Stable IDs in the settings file. Keyboard bindings use SDL scancodes and apply to the SDL host.
    struct Input
    {
        std::array<int, 16> keys{229, 224, 228, 40, 82, 79, 81, 80, 30, 32, 20, 8, 25, 6, 27, 29};
        std::array<int, 16> buttons{4, 7, 8, 6, 11, 14, 12, 13, 24, 25, 9, 10, 3, 1, 0, 2};
        int deadzone = 0;
    };

    // The program's own shortcuts, in the order of the settings file.
    enum Action { ActMenu, ActFast, ActFullscreen, ActScale, ActFps, ActMute, ActTextures, ActDump, ActSaveState, ActNextSlot, ActLoadState, Actions };
    struct Shortcut
    {
        int key = 0; // SDL scancode
        int pad = 0; // bits of SDL gamepad buttons: one, or two held together
    };

    struct Settings
    {
        std::string language; // of the menus; empty: the system's
        bool swapConfirm = false;
        // Menu, fast forward (Tab, Select+R3), fullscreen, resolution, frame rate, mute, textures, dump, save, next, load.
        std::array<Shortcut, Actions> shortcuts{{{58, 1 << 5}, {43, (1 << 4) | (1 << 8)}, {68, 0}, {63, 0}, {64, 0}, {16, 0},
                                                 {62, 0}, {67, 0}, {59, 0}, {60, 0}, {61, 0}}};
        // Not in the menu or the file: the game always opens in the SDL window and is drawn with Vulkan. The
        // other two remain for tests, through PS2X_HOST and PS2X_GS.
        WindowHost host = WindowHost::Sdl;
        Backend backend = Backend::Vulkan;
        int width = 0, height = 0;
        int x = 0, y = 0;
        bool rememberPosition = false, fullscreen = false;
        Presentation present;
        int scale = 1, textureFilter = 0;
        int speed = 100, fastSpeed = 200, volume = 100;
        bool mute = false, pauseUnfocused = false, showFps = false;
        bool textureReplace = false, textureDump = false, stateBackup = false;
        std::string textureRoot = "textures";
        std::string stateRoot = "states";
        // The guest ELF and the disc image to start with when none is given on the command line.
        std::string bootElf, discImage;
        // .ps2 files in the memcards folder beside the ELF; empty: the folder mc0 or mc1.
        std::array<std::string, 2> memoryCards{"Mcd001.ps2", "Mcd002.ps2"};
        Input input;
    };

    std::filesystem::path settingsPath();
    bool load(Settings &settings, const std::filesystem::path &path, std::string &error);
    bool save(const Settings &settings, const std::filesystem::path &path, std::string &error);
    void applyEnvironment(Settings &settings);
}

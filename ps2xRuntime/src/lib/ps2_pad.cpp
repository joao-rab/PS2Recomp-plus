#include "host/host_keys.h"
#include "runtime/ps2_host_settings.h"
#include "runtime/ps2_pad.h"
#include "ps2_host_backend.h"
#include "host/sdl_host.h"
#include <cstring>

namespace
{
    constexpr uint8_t kPadAnalogMarker = 0x73;
    constexpr uint8_t kPadStickCenter = 0x80;

    constexpr uint16_t PAD_LEFT = 0x0080u;
    constexpr uint16_t PAD_DOWN = 0x0040u;
    constexpr uint16_t PAD_RIGHT = 0x0020u;
    constexpr uint16_t PAD_UP = 0x0010u;
    constexpr uint16_t PAD_START = 0x0008u;
    constexpr uint16_t PAD_R3 = 0x0004u;
    constexpr uint16_t PAD_L3 = 0x0002u;
    constexpr uint16_t PAD_SELECT = 0x0001u;
    constexpr uint16_t PAD_SQUARE = 0x8000u;
    constexpr uint16_t PAD_CROSS = 0x4000u;
    constexpr uint16_t PAD_CIRCLE = 0x2000u;
    constexpr uint16_t PAD_TRIANGLE = 0x1000u;
    constexpr uint16_t PAD_R1 = 0x0800u;
    constexpr uint16_t PAD_L1 = 0x0400u;
    constexpr uint16_t PAD_R2 = 0x0200u;
    constexpr uint16_t PAD_L2 = 0x0100u;
}

bool PSPadBackend::readState(int port, int /*slot*/, uint8_t *data, size_t size)
{
    if (m_sdlHost)
        return m_sdlHost->readPad(port, data, size);
    if (!data || size < 32)
        return false;

    std::memset(data, 0, 32);
    data[0] = 0x01;
    data[1] = kPadAnalogMarker;
    data[2] = 0xFF;
    data[3] = 0xFF;
    data[4] = data[5] = data[6] = data[7] = kPadStickCenter;

    if (m_headless)
        return true;

    uint16_t btns = 0xFFFFu;
    constexpr int kGamepad = 0;
    const bool useGamepad = IsGamepadAvailable(kGamepad);
    static const ps2host::Input defaults;
    const ps2host::Input &input = m_input ? *m_input : defaults;

    // Bit i of the pad's two button bytes: the i-th binding of the settings.
    for (unsigned i = 0; i < input.keys.size(); ++i)
    {
        bool held = false;
        for (const ps2host::KeyId &k : ps2host::kKeys)
            if (k.scancode == input.keys[i] && IsKeyDown(k.raylib))
                held = true;
        if (useGamepad)
            for (const ps2host::PadId &p : ps2host::kPads)
                if (p.button == input.buttons[i] && IsGamepadButtonDown(kGamepad, p.raylib))
                    held = true;
        if (held)
            btns &= static_cast<uint16_t>(~(1u << i));
    }

    if (useGamepad)
    {
        const float dead = static_cast<float>(input.deadzone) / 32768.0f;
        const auto axis = [&](int which)
        {
            float v = GetGamepadAxisMovement(kGamepad, which);
            v = v > dead ? (v - dead) / (1.0f - dead) : v < -dead ? (v + dead) / (1.0f - dead) : 0.0f;
            return static_cast<uint8_t>(128 + v * 127);
        };
        data[6] = axis(GAMEPAD_AXIS_LEFT_X);
        data[7] = axis(GAMEPAD_AXIS_LEFT_Y);
        data[4] = axis(GAMEPAD_AXIS_RIGHT_X);
        data[5] = axis(GAMEPAD_AXIS_RIGHT_Y);
    }
    if (IsKeyDown(KEY_A) != IsKeyDown(KEY_D))
        data[6] = IsKeyDown(KEY_D) ? 255 : 0;
    if (IsKeyDown(KEY_W) != IsKeyDown(KEY_S))
        data[7] = IsKeyDown(KEY_S) ? 255 : 0;

    data[2] = static_cast<uint8_t>(btns & 0xFF);
    data[3] = static_cast<uint8_t>(btns >> 8);
    return true;
}

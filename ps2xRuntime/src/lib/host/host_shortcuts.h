#pragma once

#include "host_keys.h"
#include "runtime/ps2_host_settings.h"

#include <array>
#include <cstdint>

namespace ps2host
{
    // Which shortcuts were just pressed: one bit per Action, and kEsc for the key that always works.
    inline constexpr uint32_t kEsc = 1u << Actions;

    struct ShortcutState
    {
        uint32_t held = 0;

        template <typename KeyDown>
        uint32_t take(const Settings &settings, KeyDown keyDown, uint32_t pad)
        {
            uint32_t now = 0;
            for (int i = 0; i < Actions; ++i)
            {
                const Shortcut &s = settings.shortcuts[i];
                if ((s.key && keyDown(s.key)) || (s.pad && (pad & uint32_t(s.pad)) == uint32_t(s.pad)) ||
                    (i == ActMenu && keyDown(74))) // Home
                    now |= 1u << i;
            }
            if (keyDown(41)) // Esc
                now |= kEsc;
            const uint32_t pressed = now & ~held;
            held = now;
            return pressed;
        }
    };
}

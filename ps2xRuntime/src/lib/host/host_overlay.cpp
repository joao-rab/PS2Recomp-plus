#include "host_overlay.h"
#include "../host_clock.h"

#include "host_menu.h"

#include <atomic>
#include <chrono>
#include <cstring>
#include <mutex>

namespace ps2host
{
    namespace
    {
        const char *const kRows[][7] = {
#include "overlay_i18n.inc"
        };

        struct Overlay
        {
            std::mutex mutex;
            std::string toast, status[2];
            std::chrono::steady_clock::time_point until{};
            std::atomic<int> language{0};
            std::atomic<uint32_t> frames{0};
        };

        Overlay &overlay()
        {
            static Overlay state;
            return state;
        }
    }

    void setOverlayLanguage(const std::string &code)
    {
        static const std::string system = systemLanguageCode();
        const std::string &wanted = code.empty() ? system : code;
        const char *const codes[7] = {"en", "pt", "es", "fr", "de", "it", "ja"};
        int language = 0;
        for (int i = 0; i < 7; ++i)
            if (wanted == codes[i])
                language = i;
        overlay().language = language;
    }

    const char *overlayText(const char *english)
    {
        if (const int language = overlay().language)
            for (const auto &row : kRows)
                if (std::strcmp(row[0], english) == 0)
                    return row[language];
        return english;
    }

    void notify(const std::string &text)
    {
        auto &state = overlay();
        std::lock_guard lock(state.mutex);
        state.toast = text;
        state.until = std::chrono::steady_clock::now() + std::chrono::milliseconds(1800);
    }

    void setStatusLine(Corner corner, const std::string &text)
    {
        if (corner == Corner::BottomLeft)
            return;
        auto &state = overlay();
        std::lock_guard lock(state.mutex);
        state.status[static_cast<int>(corner)] = text;
    }

    std::vector<OverlayLine> overlayLines()
    {
        auto &state = overlay();
        std::lock_guard lock(state.mutex);
        std::vector<OverlayLine> lines;
        for (int i = 0; i < 2; ++i)
            if (!state.status[i].empty())
                lines.push_back({state.status[i], static_cast<Corner>(i)});
        if (!state.toast.empty() && std::chrono::steady_clock::now() < state.until)
            lines.push_back({state.toast, Corner::BottomLeft});
        return lines;
    }

    void countPresentedFrame() { ++overlay().frames; }
    uint32_t takePresentedFrames() { return overlay().frames.exchange(0); }

}

void ps2host::setGameFrameRate(unsigned hz) { hostclock::setFrameRate(hz); }
unsigned ps2host::gameFrameRate() { return hostclock::frameRate(); }

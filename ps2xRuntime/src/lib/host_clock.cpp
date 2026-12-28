#include "host_clock.h"

#include <atomic>
#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <string_view>
#include <thread>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

namespace
{
    unsigned configuredPercent(const char *name, unsigned fallback, unsigned minimum, unsigned maximum)
    {
        const char *value = std::getenv(name);
        if (!value)
            return fallback;
        const std::string_view text(value);
        unsigned number = 0;
        const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), number);
        return error == std::errc{} && end == text.data() + text.size()
                   ? std::clamp(number, minimum, maximum) : fallback;
    }

    std::atomic<unsigned> &hostSpeed()
    {
        static std::atomic<unsigned> value{configuredPercent("PS2X_SPEED", 100u, 100u, 800u)};
        return value;
    }

    std::atomic<unsigned> &hostVolume()
    {
        static std::atomic<unsigned> value{configuredPercent("PS2X_VOLUME", 100u, 0u, 100u)};
        return value;
    }
}

unsigned hostclock::speedPercent() { return hostSpeed().load(std::memory_order_relaxed); }
unsigned hostclock::volumePercent() { return hostVolume().load(std::memory_order_relaxed); }

void hostclock::setSpeedPercent(unsigned speed)
{
    hostSpeed().store(std::clamp(speed, 100u, 800u), std::memory_order_relaxed);
}

void hostclock::setVolumePercent(unsigned volume)
{
    hostVolume().store(std::min(volume, 100u), std::memory_order_relaxed);
}

void hostclock::sleepFor(std::chrono::nanoseconds duration)
{
    if (duration <= std::chrono::nanoseconds::zero())
        return;
#if defined(_WIN32)
    struct Timer
    {
        // Older Windows versions may reject the high-resolution timer flag.
        HANDLE handle = CreateWaitableTimerExW(nullptr, nullptr, 0x2u, TIMER_MODIFY_STATE | SYNCHRONIZE);
        ~Timer()
        {
            if (handle)
                CloseHandle(handle);
        }
    };
    thread_local Timer timer;
    LARGE_INTEGER due{};
    due.QuadPart = -std::max<int64_t>(1, duration.count() / 100);
    if (timer.handle && SetWaitableTimer(timer.handle, &due, 0, nullptr, nullptr, FALSE) &&
        WaitForSingleObject(timer.handle, INFINITE) == WAIT_OBJECT_0)
        return;
#endif
    std::this_thread::sleep_for(duration);
}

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

    std::atomic<unsigned> g_wantedRate{60u};
    std::atomic<unsigned> g_rate{60u};
    std::atomic<unsigned> g_videoVBlanks{0u};
    std::atomic<double> g_monitorHz{60.0};
    std::atomic<unsigned> g_slack{0u};    // nanoseconds more per picture than the monitor claims
    std::atomic<int64_t> g_restUntil{0};

    // Faster monitors show each picture two or more times.
    double followRate()
    {
        const double monitor = g_monitorHz.load(std::memory_order_relaxed);
        double rate = monitor;
        for (int n = 2; rate > 121.0; ++n)
            rate = monitor / n;
        return rate < 59.0 ? 60.0 : rate;
    }

    std::atomic<unsigned> &hostVolume()
    {
        static std::atomic<unsigned> value{configuredPercent("PS2X_VOLUME", 100u, 0u, 100u)};
        return value;
    }
}

unsigned hostclock::speedPercent() { return hostSpeed().load(std::memory_order_relaxed); }
unsigned hostclock::volumePercent() { return hostVolume().load(std::memory_order_relaxed); }

void hostclock::setFrameRate(unsigned hz) { g_wantedRate.store(hz ? std::clamp(hz, 60u, 240u) : 0u, std::memory_order_relaxed); }
unsigned hostclock::frameRate() { return g_rate.load(std::memory_order_relaxed); }
void hostclock::holdVideoRate() { g_videoVBlanks.store(60u, std::memory_order_relaxed); }

unsigned hostclock::nextFrameRate()
{
    const unsigned video = g_videoVBlanks.load(std::memory_order_relaxed);
    if (video)
        g_videoVBlanks.store(video - 1u, std::memory_order_relaxed);
    const unsigned wanted = g_wantedRate.load(std::memory_order_relaxed);
    const unsigned rate = video || speedPercent() > 100u ? 60u
                          : wanted                       ? wanted
                                                         : static_cast<unsigned>(followRate() + 0.5);
    g_rate.store(rate, std::memory_order_relaxed);
    return rate;
}

uint64_t hostclock::frameMicroseconds(unsigned rate)
{
    if (followingMonitor() && rate == static_cast<unsigned>(followRate() + 0.5))
    {
        // Rounded up: a hair slower than the monitor, so that pictures never pile up in front of it.
        const auto period = static_cast<uint64_t>(1e9 / followRate()) + g_slack.load(std::memory_order_relaxed);
        return (period + 999u) / 1000u;
    }
    return rate <= 60u ? 16667u : 1000000u / rate;
}

void hostclock::setMonitorRate(double hz) { g_monitorHz.store(hz > 1.0 ? hz : 60.0, std::memory_order_relaxed); }

double hostclock::monitorRate() { return g_monitorHz.load(std::memory_order_relaxed); }

bool hostclock::followingMonitor() { return g_wantedRate.load(std::memory_order_relaxed) == 0u && speedPercent() == 100u; }

bool hostclock::aboveMonitor()
{
    return g_wantedRate.load(std::memory_order_relaxed) > g_monitorHz.load(std::memory_order_relaxed) + 1.0;
}

bool hostclock::monitorDue() { return Clock::now().time_since_epoch().count() >= g_restUntil.load(std::memory_order_relaxed); }

bool hostclock::monitorTakes()
{
    // A little under the rate the monitor claims, so that the pictures cannot pile up.
    static Clock::time_point due{};
    const auto period = std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(1.005 / g_monitorHz.load(std::memory_order_relaxed)));
    const auto now = Clock::now();
    if (now < due)
        return false;
    due = std::max(due + period, now);
    return true;
}

void hostclock::monitorPresented(std::chrono::nanoseconds spent)
{
    // Made to wait: the pictures come faster than the monitor really takes them (it reports 75, it does 74.97).
    // The game's clock gives way a little at a time.
    static unsigned calm = 0u;
    static unsigned sinceRest = 1000u, noRest = 0u, patience = 0u;
    const unsigned slack = g_slack.load(std::memory_order_relaxed);
    sinceRest = std::min(sinceRest + 1u, 1000u);
    if (noRest)
        --noRest;
    if (spent > std::chrono::milliseconds(4))
    {
        // A rest empties the queue. When the very next pictures take long all the same, the queue is not what they
        // wait for, and resting again and again would show one picture in three.
        if (noRest)
            return;
        if (sinceRest <= 4u)
        {
            patience = std::min(patience ? patience * 2u : 600u, 9600u);
            noRest = patience;
            return;
        }
        sinceRest = 0u;
        g_slack.store(std::min(slack + 2000u, 40000u), std::memory_order_relaxed);
        const std::chrono::duration<double> two(2.0 / g_monitorHz.load(std::memory_order_relaxed));
        g_restUntil.store((Clock::now() + std::chrono::duration_cast<Clock::duration>(two)).time_since_epoch().count(),
                          std::memory_order_relaxed);
        calm = 0u;
    }
    else if (++calm >= 1200u)
    {
        g_slack.store(slack - std::min(slack, 1000u), std::memory_order_relaxed);
        calm = 0u;
        patience = 0u;
    }
}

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

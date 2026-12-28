#pragma once

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <mutex>

namespace hostclock
{
    using Clock = std::chrono::steady_clock;

    unsigned speedPercent();
    unsigned volumePercent();
    void setSpeedPercent(unsigned speed);
    void setVolumePercent(unsigned volume);
    void sleepFor(std::chrono::nanoseconds duration);

    template <typename Rep, typename Period>
    Clock::duration atGuestSpeed(std::chrono::duration<Rep, Period> duration)
    {
        return std::chrono::duration_cast<Clock::duration>(duration) * 100 / speedPercent();
    }

    template <typename Ready>
    bool waitUntil(std::condition_variable &cv, std::unique_lock<std::mutex> &lock,
                   Clock::time_point deadline, Ready ready)
    {
#if defined(_WIN32) && defined(__MINGW32__)
        (void)cv;
        while (!ready())
        {
            const auto now = Clock::now();
            if (now >= deadline)
                return false;
            const auto slice = std::min(std::chrono::duration_cast<std::chrono::nanoseconds>(deadline - now),
                                        std::chrono::nanoseconds(std::chrono::milliseconds(1)));
            lock.unlock();
            sleepFor(slice);
            lock.lock();
        }
        return true;
#else
        return cv.wait_until(lock, deadline, ready);
#endif
    }
}

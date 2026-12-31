#pragma once

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>

namespace hostclock
{
    using Clock = std::chrono::steady_clock;

    unsigned speedPercent();
    unsigned volumePercent();
    void setSpeedPercent(unsigned speed);
    void setVolumePercent(unsigned volume);

    // Vblanks a second. 60 is the console; a game profile that scales its own step may ask for more, or 0 to follow
    // the monitor.
    // Videos count vblanks, and fast forward would only add frames, so both are held at 60.
    void setFrameRate(unsigned hz);
    unsigned frameRate();     // in use since the last vblank
    unsigned nextFrameRate(); // the scheduler calls it at each vblank
    void holdVideoRate();     // a video picture was asked for
    uint64_t frameMicroseconds(unsigned rate); // between two vblanks at the rate in use

    // The window reports what its monitor refreshes at; the presenter asks how to hand pictures to it.
    void setMonitorRate(double hz);
    double monitorRate();
    bool followingMonitor(); // one picture for each refresh
    bool aboveMonitor();     // more pictures than the monitor shows
    bool monitorDue();       // false while a queue in front of the monitor empties
    bool monitorTakes();     // above the monitor's rate: true for as many pictures as it shows
    void monitorPresented(std::chrono::nanoseconds spent);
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

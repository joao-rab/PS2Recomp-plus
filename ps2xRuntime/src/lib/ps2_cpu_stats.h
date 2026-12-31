#pragma once

// PS2X_CPU_STATS=1: every 2 s, where the processor's time went, written to stderr.
// PS2X_GIF_FAST=0: the older, slower handling of GIF packets, to compare.
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

namespace ps2stats
{
    inline bool enabled()
    {
        static const bool on = [] { const char *v = std::getenv("PS2X_CPU_STATS"); return v && std::strcmp(v, "1") == 0; }();
        return on;
    }
    inline bool gifFast()
    {
        static const bool on = [] { const char *v = std::getenv("PS2X_GIF_FAST"); return !v || std::strcmp(v, "0") != 0; }();
        return on;
    }

    inline std::atomic<uint64_t> gameCpuNs{0}, vuNs{0}, gifNs{0}, waitNs{0}, packets{0}, bytes{0}, batches{0};
    // With VU1 on its own thread: that thread's time, and the game thread's waits for it.
    inline std::atomic<uint64_t> graphicsCpuNs{0}, syncNs{0}, syncs{0};
    inline std::atomic<uint64_t> gsCpuNs{0}; // the renderer's thread, for the log
    inline thread_local bool onGraphicsThread = false;
    inline std::atomic<bool> heavy{false}; // the game thread used most of the last interval's frames
    void startProfiler();                  // call on the game thread

    inline uint64_t threadCpuNs()
    {
        timespec t{};
        clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
        return uint64_t(t.tv_sec) * 1000000000ull + uint64_t(t.tv_nsec);
    }

    // Adds the wall time of its scope to a counter.
    struct Timer
    {
        std::atomic<uint64_t> &total;
        const bool on = enabled();
        std::chrono::steady_clock::time_point start = on ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        ~Timer()
        {
            if (on)
                total += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
        }
    };

    // Called by the renderer's thread for each frame the game shows.
    inline void frame()
    {
        if (!enabled())
            return;
        static auto last = std::chrono::steady_clock::now();
        static uint64_t frames = 0, lastGs = threadCpuNs(), lastGame = 0, lastVu = 0, lastGif = 0, lastWait = 0,
                        lastPackets = 0, lastBytes = 0, lastBatches = 0, lastGraphics = 0, lastSync = 0, lastSyncs = 0;
        ++frames;
        const auto now = std::chrono::steady_clock::now();
        const double seconds = std::chrono::duration<double>(now - last).count();
        if (seconds < 2.0)
            return;
        const auto perFrame = [&](uint64_t total, uint64_t &previous)
        {
            const double value = double(total - previous) / double(frames);
            previous = total;
            return value;
        };
        const double game = perFrame(gameCpuNs.load(), lastGame) / 1e6, gs = perFrame(threadCpuNs(), lastGs) / 1e6,
                     vu = perFrame(vuNs.load(), lastVu) / 1e6, gif = perFrame(gifNs.load(), lastGif) / 1e6,
                     wait = perFrame(waitNs.load(), lastWait) / 1e6, count = perFrame(packets.load(), lastPackets),
                     size = perFrame(bytes.load(), lastBytes) / 1024.0, sent = perFrame(batches.load(), lastBatches),
                     graphics = perFrame(graphicsCpuNs.load(), lastGraphics) / 1e6,
                     sync = perFrame(syncNs.load(), lastSync) / 1e6, waits = perFrame(syncs.load(), lastSyncs);
        heavy = game > 12.0;
        std::fprintf(stderr, "[cpu] gif_fast=%d fps=%.1f game_thread=%.2f ms (vu=%.2f, of which gif=%.2f, waiting_gs=%.2f) "
                             "gs_thread=%.2f ms packets=%.0f batches=%.0f KB=%.0f (all per frame)\n",
                     gifFast() ? 1 : 0, double(frames) / seconds, game, vu, gif, wait, gs, count, sent, size);
        if (graphics > 0.0)
            std::fprintf(stderr, "[cpu] mtvu: graphics_thread=%.2f ms, game waited for it %.2f ms, %.1f syncs (all per frame)\n",
                         graphics, sync, waits);
        frames = 0;
        last = now;
    }
}

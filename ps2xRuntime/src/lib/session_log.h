#pragma once

// The log of a session: logs/log.txt beside the game, always on, meant to be attached to a bug report. The logs of the
// last sessions are kept as log-1.txt (the newest) to log-4.txt.
#include <atomic>
#include <cstdint>
#include <string>

namespace ps2session
{
    inline constexpr const char *kFolder = "logs";

    // Sends stdout and stderr to the log, keeps the older ones and writes what is known about the PC.
    void begin(const std::string &program);
    void end(); // a log without this line belongs to a session that crashed, froze or was killed

    // Writes a crash to the log: what happened, where, and where the game was. Safe to call without begin().
    void installCrashHandler();
    void protectThread(); // once on each thread that runs the game, so that a stack overflow can be reported too
    void watchGame(const std::atomic<uint32_t> *pc, const std::atomic<uint32_t> *ra, const std::atomic<uint64_t> *vblanks);
    void writeGameState(); // where the game is now

    // printf with the time in front
    [[gnu::format(printf, 1, 2)]] void line(const char *format, ...);

    void presented();                                    // on the renderer's thread, for each frame the game shows
    void gap();                                          // the next frame may take long and says nothing about speed
    void poll(bool paused, uint64_t audioUnderruns);     // often, on the window's thread
}

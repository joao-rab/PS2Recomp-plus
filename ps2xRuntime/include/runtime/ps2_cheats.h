#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

class PS2Runtime;
struct R5900Context;

// PCSX2 .pnach cheats, each switched on and off in the menu. Data writes are made every vblank. A cheat that
// patches the game's code cannot change what was recompiled, so the functions it touches are interpreted
// from RAM while it is on.
namespace ps2cheats
{
    struct Entry
    {
        std::string name, file;
        bool on = false;
        bool unsupported = false; // patches a function the interpreter cannot run: left off
    };

    // Reads every .pnach in folder. Cheats listed in stateFile start switched on.
    void load(const std::string &folder, const std::string &stateFile);
    std::vector<Entry> list();
    std::string folder();
    void set(size_t index, bool on);

    using Function = void (*)(uint8_t *, R5900Context *, PS2Runtime *);
    // Called on the game's thread at each vblank. find gives the recompiled function that owns an address.
    void apply(uint8_t *rdram, const std::function<Function(uint32_t)> &find);
    bool interprets(uint32_t address) noexcept;
    void interpret(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
}

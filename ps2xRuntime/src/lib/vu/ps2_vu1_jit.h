#ifndef PS2_VU1_JIT_H
#define PS2_VU1_JIT_H

#include "runtime/ps2_vu1.h"

// VU0/VU1 dynamic recompiler for x86-64 with AVX2. Falls back to the interpreter for anything it does not support.
struct VuJit
{
    // Runs a fresh invocation from vu.state().pc. A false result leaves the entry state intact.
    static bool run(VU1Interpreter &vu, uint8_t *code, uint32_t codeSize, uint8_t *data, uint32_t dataSize,
                    GS &gs, PS2Memory *memory, uint32_t maxCycles);
    static bool enabled();
    static void setEnabled(bool on);
};

#endif

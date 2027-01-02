#pragma once

// The part of the scheduler that runs at every checkpoint, apart so that the runtime can inline it.
#include "ps2_runtime.h"
#include "runtime/ee_scheduler.h"

#include <algorithm>

inline bool EeScheduler::deadlineDue() const noexcept
{
    const uint64_t next = m_nextDeadlineCycle.load(std::memory_order_acquire);
    return next != 0u && m_eeCycle >= next;
}

inline void EeScheduler::advanceGuestCycles(uint32_t cycles) noexcept
{
    const uint64_t elapsed = std::max<uint64_t>(1u, cycles);
    m_eeCycle += elapsed;
    m_pendingEeTimerInterrupts |= m_runtime.memory().advanceEeTimers(elapsed);
    m_iopPendingEeCycles += elapsed;
    if (m_pendingEeTimerInterrupts != 0u)
    {
        m_checkpointPending.store(true, std::memory_order_release);
    }
}

inline bool EeScheduler::checkDue(uint32_t cycles) noexcept
{
    advanceGuestCycles(cycles);
    if (m_iopPendingEeCycles >= kIopBatchEeCycles)
    {
        flushIopCycles();
    }

    if (m_checkpointPending.load(std::memory_order_acquire) ||
        m_stateWake.load(std::memory_order_acquire) || hostPaused() ||
        m_stopRequested.load(std::memory_order_acquire))
    {
        return true;
    }

    if (deadlineDue())
    {
        m_checkpointPending.store(true, std::memory_order_release);
        return true;
    }

    if (m_eeCycle < m_sliceEndCycle)
    {
        return false;
    }

    const GuestThread *running = currentThread();
    if (running != nullptr && hasReadyAtOrAbovePriority(running->currentPriority))
    {
        m_rescheduleRequested = true;
        m_timeSliceExpired = true;
        return true;
    }

    renewTimeSlice();
    return false;
}

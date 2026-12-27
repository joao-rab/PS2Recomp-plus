#include "iop_vblank.h"

#include "../core/iop_cpu.h"
#include "../iop_emulator_const.h"
#include "../core/iop_kernel.h"
#include "../services/iop_rpc.h"

#include <algorithm>

namespace ps2x::iop::detail
{
    namespace
    {
        constexpr int32_t kFoundHandler = -104;
        constexpr int32_t kNotFoundHandler = -105;

        uint64_t nextEdge(size_t edge, uint64_t currentCycle) noexcept
        {
            const uint64_t phase = edge == 0u ? 0u : kVblankEndPhaseCycles;
            uint64_t cycle = currentCycle - (currentCycle % kVblankPeriodCycles) + phase;
            if (cycle <= currentCycle)
                cycle += kVblankPeriodCycles;
            return cycle;
        }
    }

    IopVblank::IopVblank(IopKernel &kernel) noexcept
        : m_kernel(kernel)
    {
    }

    bool IopVblank::dispatchImport(uint16_t ordinal, IopCpuState &cpu, uint64_t currentCycle)
    {
        switch (ordinal)
        {
        case 4: // WaitVblankStart
        case 5: // WaitVblankEnd
        case 6: // WaitVblank
        case 7: // WaitNonVblank
        {
            const bool waitForEnd = ordinal == 5u || ordinal == 7u;
            const uint64_t phase = waitForEnd ? kVblankEndPhaseCycles : 0u;
            const uint64_t fieldStart = currentCycle - (currentCycle % kVblankPeriodCycles);
            uint64_t wakeCycle = fieldStart + phase;
            if (wakeCycle <= currentCycle)
                wakeCycle += kVblankPeriodCycles;
            m_kernel.delayCurrentUntil(wakeCycle, cpu);
            cpu.gpr[2] = 0u;
            return true;
        }
        case 8: // RegisterVblankHandler(edge, priority, handler, argument)
        {
            const size_t edge = cpu.gpr[4] == 0u ? 0u : 1u;
            auto &handlers = m_handlers[edge];
            const uint32_t function = cpu.gpr[6];
            if (std::any_of(handlers.begin(), handlers.end(), [&](const Handler &h) { return h.function == function; }))
            {
                cpu.gpr[2] = static_cast<uint32_t>(kFoundHandler);
                return true;
            }
            const Handler handler{function, cpu.gpr[7], cpu.gpr[28], static_cast<int32_t>(cpu.gpr[5])};
            const auto position = std::find_if(handlers.begin(), handlers.end(),
                                               [&](const Handler &h) { return h.priority > handler.priority; });
            handlers.insert(position, handler);
            if (m_nextCycle[edge] == UINT64_MAX)
                m_nextCycle[edge] = nextEdge(edge, currentCycle);
            cpu.gpr[2] = 0u;
            return true;
        }
        case 9: // ReleaseVblankHandler(edge, handler)
        {
            const size_t edge = cpu.gpr[4] == 0u ? 0u : 1u;
            auto &handlers = m_handlers[edge];
            const auto found = std::find_if(handlers.begin(), handlers.end(),
                                            [&](const Handler &h) { return h.function == cpu.gpr[5]; });
            if (found == handlers.end())
            {
                cpu.gpr[2] = static_cast<uint32_t>(kNotFoundHandler);
                return true;
            }
            handlers.erase(found);
            if (handlers.empty())
                m_nextCycle[edge] = UINT64_MAX;
            cpu.gpr[2] = 0u;
            return true;
        }
        default:
            return false;
        }
    }

    void IopVblank::reset() noexcept
    {
        for (auto &handlers : m_handlers)
            handlers.clear();
        m_nextCycle.fill(UINT64_MAX);
        m_servicing = false;
    }

    uint64_t IopVblank::nextEventCycle(uint64_t fallback) const noexcept
    {
        return std::min({fallback, m_nextCycle[0], m_nextCycle[1]});
    }

    void IopVblank::serviceDue(uint64_t currentCycle, IopGuestExecutor &executor)
    {
        if (m_servicing || currentCycle < std::min(m_nextCycle[0], m_nextCycle[1]))
            return;
        m_servicing = true;
        struct ServiceGuard
        {
            bool &flag;
            ~ServiceGuard() { flag = false; }
        } guard{m_servicing};

        for (size_t edge = 0u; edge < m_handlers.size(); ++edge)
        {
            if (currentCycle < m_nextCycle[edge])
                continue;
            m_nextCycle[edge] = nextEdge(edge, currentCycle);
            // A handler may register or release others, so walk a copy.
            const std::vector<Handler> handlers = m_handlers[edge];
            for (const Handler &handler : handlers)
            {
                const uint32_t keep = executor.executeGuestFunctionWithBudget(
                    handler.function, handler.argument, 0u, 0u, 0u, handler.gp, 100000u);
                if (keep != 0u)
                    continue;
                // Like the ROM's vblank module: a handler that returns 0 is unregistered.
                auto &live = m_handlers[edge];
                live.erase(std::remove_if(live.begin(), live.end(),
                                          [&](const Handler &h) { return h.function == handler.function; }),
                           live.end());
            }
            if (m_handlers[edge].empty())
                m_nextCycle[edge] = UINT64_MAX;
        }
    }
}

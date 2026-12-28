#pragma once

#include "ps2x/iop/state_archive.h"


#include <array>
#include <cstdint>
#include <vector>

namespace ps2x::iop::detail
{
    struct IopCpuState;
    class IopKernel;
    class IopGuestExecutor;

    class IopVblank
    {
    public:
        explicit IopVblank(IopKernel &kernel) noexcept;

        [[nodiscard]] bool dispatchImport(uint16_t ordinal, IopCpuState &cpu, uint64_t currentCycle);

        void reset() noexcept;
        // Runs the handlers registered for every vblank start/end reached by currentCycle.
        void serviceDue(uint64_t currentCycle, IopGuestExecutor &executor);
        [[nodiscard]] uint64_t nextEventCycle(uint64_t fallback) const noexcept;

        void state(StateArchive &a)
        {
            a(m_handlers, m_nextCycle);
            if (a.loading())
                m_servicing = false;
        }

    private:
        struct Handler
        {
            uint32_t function = 0u;
            uint32_t argument = 0u;
            uint32_t gp = 0u;
            int32_t priority = 0;
        };

        IopKernel &m_kernel;
        // [0] = vblank start, [1] = vblank end.
        std::array<std::vector<Handler>, 2> m_handlers{};
        std::array<uint64_t, 2> m_nextCycle{UINT64_MAX, UINT64_MAX};
        bool m_servicing = false;
    };
}

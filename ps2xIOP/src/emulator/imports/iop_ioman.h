#pragma once

#include "ps2x/iop/state_archive.h"

#include <cstdint>
#include <string>
#include <vector>

namespace ps2x::iop::detail
{
    struct IopCpuState;
    class IopGuestExecutor;
    class IopMemory;

    class IopIoman
    {
    public:
        explicit IopIoman(IopMemory &memory) noexcept;

        void reset();
        [[nodiscard]] bool dispatchImport(uint16_t ordinal, IopCpuState &cpu, IopGuestExecutor &executor);

        void state(StateArchive &a)
        {
            a(m_devices);
        }

    private:
        struct Device
        {
            uint32_t address = 0u;
            uint32_t gp = 0u;
            std::string name;
            void state(StateArchive &a) { a(address, gp, name); }
        };

        IopMemory &m_memory;
        std::vector<Device> m_devices;
    };
}

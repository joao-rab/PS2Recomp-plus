#ifndef PS2_PAD_H
#define PS2_PAD_H

#include <cstddef>
#include <cstdint>
#include <span>

namespace ps2_pad
{
    enum class ReadApi : uint8_t
    {
        Libpad,
        Libpad2,
    };

    // Active-low buttons, four stick axes, then twelve pressure bytes.
    inline constexpr size_t kPayloadSize = 18u;
    using Payload = std::span<uint8_t, kPayloadSize>;
}

class SdlHost;
namespace ps2host { struct Input; }

class PSPadBackend
{
public:
    PSPadBackend() = default;
    ~PSPadBackend() = default;

    bool readState(int port, int slot, uint8_t *data, size_t size);
    void setHeadless(bool headless) { m_headless = headless; }
    void setSdlHost(SdlHost *host) { m_sdlHost = host; }
    void setInput(const ps2host::Input *input) { m_input = input; }

private:
    SdlHost *m_sdlHost = nullptr;
    const ps2host::Input *m_input = nullptr;
    bool m_headless = false;
};

#endif

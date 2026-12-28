#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <span>

namespace ps2host
{
    enum class TraceOp : uint8_t { End, InitialVram, Gif, Upload, Register, VBlank, Reset, Pixel, Clear, ClearActive, ReadFifo, PackedGif };
    inline constexpr std::array<uint8_t, 8> TraceMagic{'P', 'S', '2', 'G', 'S', 1, '\r', '\n'};
    inline constexpr uint32_t TraceVramBytes = 4u * 1024u * 1024u;
    inline constexpr uint32_t TraceMaxRecord = 16u * 1024u * 1024u;
    inline constexpr uint64_t TraceMaxFile = 2ull * 1024u * 1024u * 1024u;

    inline uint64_t decodeLE(std::span<const uint8_t> bytes)
    {
        uint64_t value = 0;
        for (size_t i = 0; i < bytes.size(); ++i)
            value |= uint64_t(bytes[i]) << (i * 8);
        return value;
    }

    class TraceWriter
    {
    public:
        TraceWriter(const std::filesystem::path &path, std::span<const uint8_t> vram);
        ~TraceWriter();
        void write(TraceOp type, std::span<const uint64_t> words = {}, std::span<const uint8_t> data = {});
        [[nodiscard]] bool ready() const { return m_ready; }
        void finish();

    private:
        std::ofstream m_out;
        uint64_t m_size = TraceMagic.size();
        bool m_ready = false;
    };

    bool writePpm(const std::filesystem::path &path, uint32_t width, uint32_t height,
                  std::span<const uint8_t> rgba);
}

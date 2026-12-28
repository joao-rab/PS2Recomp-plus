#include "runtime/gs/gs_frontend.h"
#include "runtime/gs/gs_trace.h"
#include "runtime/ps2_memory.h"

#include <algorithm>
#include <array>
#include <iostream>
#include <string_view>
#include <vector>

namespace
{
    using ps2host::TraceOp;
    bool applyRecord(GS &gs, GSRegisters &regs, TraceOp type, std::span<const uint8_t> payload)
    {
        const auto word = [&](size_t i) { return ps2host::decodeLE(payload.subspan(i * 8, 8)); };
        switch (type)
        {
        case TraceOp::Gif:
            if (payload.size() < 16 || payload.size() % 16 != 0)
                return false;
            gs.processGIFPacket(payload.data(), static_cast<uint32_t>(payload.size()));
            return true;
        case TraceOp::PackedGif:
            return payload.size() >= 16 && payload.size() % 16 == 0 &&
                   gs.processNativePackedGIFPacket(payload.data(), static_cast<uint32_t>(payload.size()));
        case TraceOp::Upload:
            if (payload.size() <= 32)
                return false;
            gs.uploadImageNative(word(0), word(1), word(2), word(3), payload.data() + 32,
                                 static_cast<uint32_t>(payload.size() - 32));
            return true;
        case TraceOp::Register:
            if (payload.size() != 16 || word(0) > 0xff)
                return false;
            gs.writeRegister(static_cast<uint8_t>(word(0)), word(1));
            return true;
        case TraceOp::VBlank:
            if (payload.size() != 80 || word(9) > static_cast<uint64_t>(GSScanoutPolicy::PreferDisplayBlitSource))
                return false;
            regs.pmode = word(0);
            regs.smode1 = word(1);
            regs.smode2 = word(2);
            regs.dispfb1 = word(3);
            regs.display1 = word(4);
            regs.dispfb2 = word(5);
            regs.display2 = word(6);
            regs.bgcolor = word(7);
            regs.vsyncTick.store(word(8), std::memory_order_relaxed);
            gs.setScanoutPolicy(static_cast<GSScanoutPolicy>(word(9)));
            gs.queueVBlank();
            return true;
        case TraceOp::Reset:
            if (!payload.empty())
                return false;
            gs.reset();
            return true;
        case TraceOp::Pixel:
            if (payload.size() != 48)
                return false;
            for (size_t i = 0; i < 6; ++i)
                if (word(i) > UINT32_MAX)
                    return false;
            gs.WriteVram(uint32_t(word(0)), uint32_t(word(1)), uint32_t(word(2)),
                         uint32_t(word(3)), uint32_t(word(4)), uint32_t(word(5)));
            return true;
        case TraceOp::Clear:
            if (payload.size() != 16 || word(0) > UINT32_MAX || word(1) > UINT32_MAX)
                return false;
            gs.clearFramebufferContext(uint32_t(word(0)), uint32_t(word(1)));
            return true;
        case TraceOp::ClearActive:
            if (payload.size() != 8 || word(0) > UINT32_MAX)
                return false;
            gs.clearActiveFramebuffer(uint32_t(word(0)));
            return true;
        case TraceOp::ReadFifo:
            if (payload.size() != 8 || word(0) == 0 || word(0) > ps2host::TraceMaxRecord)
                return false;
            {
                std::vector<uint8_t> readback(static_cast<size_t>(word(0)));
                gs.consumeLocalToHostBytes(readback.data(), static_cast<uint32_t>(readback.size()));
            }
            return true;
        default:
            return false;
        }
    }

    int replay(const std::filesystem::path &path, bool vulkan, const std::filesystem::path &output)
    {
        std::error_code error;
        const auto fileSize = std::filesystem::file_size(path, error);
        if (error || fileSize > ps2host::TraceMaxFile)
        {
            std::cerr << "Cannot read capture or capture exceeds the format limit.\n";
            return 1;
        }
        std::ifstream in(path, std::ios::binary);
        std::array<uint8_t, ps2host::TraceMagic.size()> magic{};
        if (!in.read(reinterpret_cast<char *>(magic.data()), magic.size()) || magic != ps2host::TraceMagic)
        {
            std::cerr << "Unrecognized GS capture header.\n";
            return 1;
        }

        GSRegisters regs{};
        std::vector<uint8_t> vram(ps2host::TraceVramBytes);
        GS gs;
        bool initialized = false;
        uint64_t commands = 0, frames = 0, offset = magic.size();
        std::vector<uint8_t> payload;
        std::array<uint8_t, 5> header{};
        bool ended = false;
        while (in.read(reinterpret_cast<char *>(header.data()), header.size()))
        {
            offset += header.size();
            const auto type = static_cast<TraceOp>(header[0]);
            const auto length = ps2host::decodeLE(std::span(header).subspan(1));
            if (length > ps2host::TraceMaxRecord || offset + length > fileSize)
                break;
            if (!initialized)
            {
                if (type != TraceOp::InitialVram || length != vram.size() ||
                    !in.read(reinterpret_cast<char *>(vram.data()), vram.size()))
                    break;
                gs.init(vram.data(), static_cast<uint32_t>(vram.size()), &regs);
                if (vulkan && !gs.startVulkanRenderer(nullptr, {}))
                {
                    std::cerr << "Vulkan GS is unavailable.\n";
                    return 1;
                }
                initialized = true;
            }
            else if (type == TraceOp::End)
            {
                ended = length == 0 && offset == fileSize;
                break;
            }
            else
            {
                payload.resize(static_cast<size_t>(length));
                if ((length && !in.read(reinterpret_cast<char *>(payload.data()), payload.size())) ||
                    !applyRecord(gs, regs, type, payload))
                    break;
                ++commands;
                if (type == TraceOp::VBlank)
                    ++frames;
            }
            offset += length;
        }

        if (!ended)
        {
            std::cerr << "Invalid or incomplete capture near byte " << offset << ".\n";
            return 1;
        }
        if (!output.empty())
        {
            std::vector<uint8_t> pixels;
            uint32_t width = 0, height = 0;
            if (frames == 0 || !gs.readFinalFrame(pixels, width, height) ||
                !ps2host::writePpm(output, width, height, pixels))
            {
                std::cerr << "Cannot write the final replay frame.\n";
                return 1;
            }
        }
        std::cout << commands << " GS commands through " << frames << " vblanks.\n";
        return 0;
    }
}

int main(int argc, char **argv)
{
    if (argc < 3 || argc > 4 || (std::string_view(argv[2]) != "cpu" && std::string_view(argv[2]) != "vulkan"))
    {
        std::cerr << "Usage: ps2GsReplay <capture> <cpu|vulkan> [output.ppm]\n";
        return 2;
    }
    try
    {
        return replay(argv[1], std::string_view(argv[2]) == "vulkan", argc == 4 ? argv[3] : "");
    }
    catch (const std::exception &error)
    {
        std::cerr << "Replay failed: " << error.what() << '\n';
        return 1;
    }
}

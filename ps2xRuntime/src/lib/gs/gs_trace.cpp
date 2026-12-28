#include "runtime/gs/gs_trace.h"

#include <cstdio>
#include <system_error>
#include <vector>

namespace ps2host
{
    namespace
    {
        void encodeLE(uint64_t value, std::span<uint8_t> bytes)
        {
            for (size_t i = 0; i < bytes.size(); ++i)
                bytes[i] = uint8_t(value >> (i * 8));
        }

        void writeBytes(std::ostream &out, std::span<const uint8_t> bytes)
        {
            if (!bytes.empty())
                out.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        }
    }

    TraceWriter::TraceWriter(const std::filesystem::path &path, std::span<const uint8_t> vram)
    {
        std::error_code error;
        if (vram.size() != TraceVramBytes || std::filesystem::exists(path, error) || error)
            return;
        m_out.open(path, std::ios::binary);
        if (!m_out)
            return;
        writeBytes(m_out, TraceMagic);
        m_ready = bool(m_out);
        write(TraceOp::InitialVram, {}, vram);
    }

    TraceWriter::~TraceWriter()
    {
        finish();
    }

    void TraceWriter::finish()
    {
        if (!m_ready)
            return;
        write(TraceOp::End);
        m_out.close();
        if (!m_out)
            std::fputs("[gs-capture] Could not finalize the trace.\n", stderr);
        m_ready = false;
    }

    void TraceWriter::write(TraceOp type, std::span<const uint64_t> words, std::span<const uint8_t> data)
    {
        if (!m_ready)
            return;
        const size_t length = words.size_bytes() + data.size();
        std::array<uint8_t, 5> header{};
        const uint64_t recordBytes = header.size() + length;
        if (length > TraceMaxRecord || m_size + recordBytes + (type == TraceOp::End ? 0u : header.size()) > TraceMaxFile)
        {
            std::fputs("[gs-capture] Size limit reached. The trace ends before this command.\n", stderr);
            finish();
            return;
        }

        header[0] = static_cast<uint8_t>(type);
        encodeLE(length, std::span(header).subspan(1));
        writeBytes(m_out, header);
        for (uint64_t word : words)
        {
            std::array<uint8_t, 8> bytes{};
            encodeLE(word, bytes);
            writeBytes(m_out, bytes);
        }
        writeBytes(m_out, data);
        if (!m_out)
        {
            std::fputs("[gs-capture] Trace write failed.\n", stderr);
            m_ready = false;
            m_out.close();
        }
        m_size += recordBytes;
    }

    bool writePpm(const std::filesystem::path &path, uint32_t width, uint32_t height,
                  std::span<const uint8_t> rgba)
    {
        constexpr uint32_t maxDimension = 16384;
        if (width == 0 || height == 0 || width > maxDimension || height > maxDimension ||
            rgba.size() != uint64_t(width) * height * 4)
            return false;
        std::ofstream out(path, std::ios::binary);
        if (!out)
            return false;
        out << "P6\n" << width << ' ' << height << "\n255\n";
        std::vector<uint8_t> row(size_t(width) * 3);
        for (uint32_t y = 0; y < height && out; ++y)
        {
            const auto input = rgba.subspan(size_t(y) * width * 4);
            for (uint32_t x = 0; x < width; ++x)
                for (size_t c = 0; c < 3; ++c)
                    row[x * 3 + c] = input[x * 4 + c];
            writeBytes(out, row);
        }
        out.close();
        return bool(out);
    }
}

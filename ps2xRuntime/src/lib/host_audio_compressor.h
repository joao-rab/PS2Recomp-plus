#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

// Crossfade short, correlated stereo blocks to compress time while preserving pitch.
class AudioCompressor
{
public:
    void process(const int16_t *samples, size_t frames, double rate, std::vector<int16_t> &output)
    {
        m_input.insert(m_input.end(), samples, samples + frames * 2u);
        output.clear();
        size_t head = 0;
        const size_t skip = static_cast<size_t>(kHop * rate);
        const size_t needed = std::max(skip, kHop + kFade + kSearch);
        while (m_input.size() / 2u - head >= needed)
        {
            const int16_t *input = m_input.data() + head * 2u;
            const size_t offset = m_hasTail ? bestOverlap(input) : 0u;
            const int16_t *block = input + offset * 2u;
            for (size_t frame = 0; frame < kHop; ++frame)
            {
                for (size_t channel = 0; channel < 2u; ++channel)
                {
                    const size_t i = frame * 2u + channel;
                    const double mix = double(frame) / kFade;
                    const double value = m_hasTail && frame < kFade
                                             ? block[i] * mix + m_tail[i] * (1.0 - mix)
                                             : block[i];
                    output.push_back(static_cast<int16_t>(std::lrint(value)));
                }
            }
            std::copy_n(block + kHop * 2u, m_tail.size(), m_tail.begin());
            m_hasTail = true;
            head += skip;
        }
        m_input.erase(m_input.begin(), m_input.begin() + static_cast<std::ptrdiff_t>(head * 2u));
    }

    void reset()
    {
        m_input.clear();
        m_hasTail = false;
    }

private:
    static constexpr size_t kHop = 1440u;
    static constexpr size_t kFade = 480u;
    static constexpr size_t kSearch = 480u;
    std::vector<int16_t> m_input;
    std::array<int16_t, kFade * 2u> m_tail{};
    bool m_hasTail = false;

    size_t bestOverlap(const int16_t *input) const
    {
        double bestScore = 0.0;
        size_t best = 0;
        for (size_t offset = 0; offset < kSearch; offset += 4)
        {
            double dot = 0.0;
            double power = 1.0;
            for (size_t frame = 0; frame < kFade; frame += 4)
            {
                for (size_t channel = 0; channel < 2u; ++channel)
                {
                    const size_t i = frame * 2u + channel;
                    const double value = input[offset * 2u + i];
                    dot += value * m_tail[i];
                    power += value * value;
                }
            }
            const double score = dot / std::sqrt(power);
            if (score > bestScore)
            {
                bestScore = score;
                best = offset;
            }
        }
        return best;
    }
};

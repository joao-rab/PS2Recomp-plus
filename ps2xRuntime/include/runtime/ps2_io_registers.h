#pragma once

// The EE hardware registers. Almost every access is in 0x10000000-0x1000FFFF and happens very often,
// so that range is a plain array; anything else stays in a map. Saved states keep the old map layout.
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <unordered_map>

class Ps2IoRegisters
{
    static constexpr uint32_t kBase = 0x10000000u, kSlots = 0x10000u / 4u;

public:
    struct Entry
    {
        uint32_t first = 0, second = 0;
    };

    uint32_t &operator[](uint32_t address)
    {
        Entry *entry;
        if (direct(address))
        {
            const uint32_t slot = (address - kBase) >> 2;
            (*m_used)[slot] = true;
            entry = &(*m_fast)[slot];
        }
        else
            entry = &m_other[address];
        entry->first = address;
        return entry->second;
    }
    // nullptr, which is also end(), when the register was never written
    const Entry *find(uint32_t address) const
    {
        if (direct(address))
        {
            const uint32_t slot = (address - kBase) >> 2;
            return (*m_used)[slot] ? &(*m_fast)[slot] : nullptr;
        }
        const auto it = m_other.find(address);
        return it == m_other.end() ? nullptr : &it->second;
    }
    Entry *find(uint32_t address) { return const_cast<Entry *>(static_cast<const Ps2IoRegisters *>(this)->find(address)); }
    // The value of a register in the direct range, 0 when it was never written. Marks nothing.
    uint32_t peek(uint32_t address) const { return (*m_fast)[(address - kBase) >> 2].second; }
    const Entry *end() const { return nullptr; }
    size_t count(uint32_t address) const { return find(address) ? 1u : 0u; }
    void clear()
    {
        m_fast->fill({});
        m_used->fill(false);
        m_other.clear();
    }

    template <class Archive>
    void state(Archive &archive)
    {
        std::unordered_map<uint32_t, uint32_t> all;
        for (uint32_t slot = 0; slot < kSlots; ++slot)
            if ((*m_used)[slot])
                all.emplace((*m_fast)[slot].first, (*m_fast)[slot].second);
        for (const auto &[address, entry] : m_other)
            all.emplace(address, entry.second);
        archive(all);
        if (archive.loading())
        {
            clear();
            for (const auto &[address, value] : all)
                (*this)[address] = value;
        }
    }

private:
    static bool direct(uint32_t address) { return address - kBase < kSlots * 4u && (address & 3u) == 0u; }

    std::unique_ptr<std::array<Entry, kSlots>> m_fast = std::make_unique<std::array<Entry, kSlots>>();
    std::unique_ptr<std::array<bool, kSlots>> m_used = std::make_unique<std::array<bool, kSlots>>();
    std::unordered_map<uint32_t, Entry> m_other;
};

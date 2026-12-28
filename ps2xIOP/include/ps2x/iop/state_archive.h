#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace ps2x
{
    // Machine payloads use the native guest-state layout. The file header binds them to a compatible runner.
    class StateArchive
    {
    public:
        static constexpr size_t MaxPayload = 256u * 1024u * 1024u;
        static constexpr size_t MaxContainerItems = 4u * 1024u * 1024u;

        StateArchive(std::vector<uint8_t> &bytes, bool loading)
            : m_bytes(bytes), m_loading(loading), m_limit(loading ? bytes.size() : MaxPayload)
        {
            if (bytes.size() > MaxPayload || (!loading && !bytes.empty()))
                throw std::invalid_argument("Invalid state archive buffer");
        }

        [[nodiscard]] bool loading() const noexcept { return m_loading; }

        void finish() const
        {
            if (loading() && m_offset != m_limit)
                fail("Unexpected trailing data");
        }

        void raw(void *data, size_t size)
        {
            if (size > m_limit - m_offset)
                fail("State payload exceeds its section length");
            if (size)
            {
                auto *bytes = static_cast<uint8_t *>(data);
                if (loading())
                    std::memcpy(bytes, m_bytes.data() + m_offset, size);
                else
                    m_bytes.insert(m_bytes.end(), bytes, bytes + size);
                m_offset += size;
            }
        }

        template <typename... T>
        void operator()(T &...value) { (one(value), ...); }

        template <typename T>
        void fixed(std::vector<T> &value)
        {
            static_assert(std::is_trivial_v<T>);
            raw(value.data(), value.size() * sizeof(T));
        }

        template <typename T>
        void limited(T &value, size_t maximum)
        {
            const size_t n = count(value.size(), maximum, sizeof(typename T::value_type));
            value.resize(n);
            fixed(value);
        }

        template <typename Body>
        void section(std::string_view name, Body body)
        {
            std::string stored(name);
            one(stored);
            if (stored != name)
                fail("Unexpected state section");
            const size_t lengthOffset = m_offset;
            uint64_t length = 0;
            one(length);
            const size_t begin = m_offset;
            const size_t previousLimit = m_limit;
            const auto previousName = m_section;
            m_section = name;
            if (loading())
            {
                if (length > m_limit - begin)
                    fail("Invalid state section length");
                m_limit = begin + static_cast<size_t>(length);
            }

            body();
            if (loading())
                finish();
            else
            {
                length = m_offset - begin;
                std::memcpy(m_bytes.data() + lengthOffset, &length, sizeof(length));
            }
            m_section = previousName;
            m_limit = previousLimit;
        }

    private:
        [[noreturn]] void fail(const char *reason) const
        {
            throw std::runtime_error(std::string(reason) + " in " + std::string(m_section));
        }

        size_t count(size_t current, size_t maximum, size_t width = 1u)
        {
            uint64_t n = current;
            one(n);
            if (n > maximum || (loading() && n > (m_limit - m_offset) / width))
                fail("Invalid state container length");
            return static_cast<size_t>(n);
        }

        template <typename T>
        void one(T &value)
        {
            if constexpr (requires { value.state(*this); })
                value.state(*this);
            else
            {
                static_assert(std::is_trivially_copyable_v<T> && !std::is_pointer_v<T>,
                              "State requires an explicit serializer");
                raw(&value, sizeof(value));
            }
        }

        void one(bool &value)
        {
            uint8_t flag = loading() ? 0u : static_cast<uint8_t>(value);
            one(flag);
            if (flag > 1u)
                fail("Invalid state boolean");
            if (loading())
                value = flag != 0u;
        }

        template <typename T>
        void one(std::atomic<T> &value)
        {
            T plain = value.load();
            one(plain);
            if (loading())
                value.store(plain);
        }

        template <typename T, size_t N>
        void one(T (&value)[N])
        {
            for (auto &element : value)
                one(element);
        }

        template <typename T, size_t N>
        void one(std::array<T, N> &value)
        {
            if constexpr ((std::is_arithmetic_v<T> && !std::is_same_v<T, bool>) || std::is_enum_v<T>)
                raw(value.data(), value.size() * sizeof(T));
            else
                for (auto &element : value)
                    one(element);
        }

        void one(std::string &value)
        {
            const size_t n = count(value.size(), 64u * 1024u);
            value.resize(n);
            raw(value.data(), n);
        }

        template <typename A, typename B>
        void one(std::pair<A, B> &value) { one(value.first); one(value.second); }

        template <typename T>
        void one(std::vector<T> &value)
        {
            static_assert(!std::is_same_v<T, bool> && !std::is_pointer_v<T>);
            if constexpr (std::is_arithmetic_v<T> || std::is_enum_v<T>)
                limited(value, MaxPayload / sizeof(T));
            else
            {
                value.resize(count(value.size(), std::min(MaxContainerItems, MaxPayload / sizeof(T))));
                for (auto &element : value)
                    one(element);
            }
        }

        template <typename T>
        void one(std::deque<T> &value)
        {
            value.resize(count(value.size(), std::min(MaxContainerItems, MaxPayload / sizeof(T))));
            for (auto &element : value)
                one(element);
        }

        template <typename T>
        void one(std::optional<T> &value)
        {
            bool present = value.has_value();
            one(present);
            if (loading())
            {
                if (present)
                    value.emplace();
                else
                    value.reset();
            }
            if (present)
                one(*value);
        }

        void one(std::monostate &) {}

        template <size_t I = 0, typename... T>
        void readVariant(std::variant<T...> &value, size_t index)
        {
            if constexpr (I < sizeof...(T))
            {
                if (I == index)
                    one(value.template emplace<I>());
                else
                    readVariant<I + 1>(value, index);
            }
            else
                fail("Invalid state variant");
        }

        template <typename... T>
        void one(std::variant<T...> &value)
        {
            uint32_t index = static_cast<uint32_t>(value.index());
            one(index);
            if (loading())
                readVariant(value, index);
            else
                std::visit([&](auto &item) { one(item); }, value);
        }

        template <typename Map>
        void readMap(Map &value, size_t n)
        {
            value.clear();
            while (n--)
            {
                typename Map::key_type key{};
                typename Map::mapped_type item{};
                one(key);
                one(item);
                if constexpr (requires { value.try_emplace(std::move(key), std::move(item)); })
                {
                    if (!value.try_emplace(std::move(key), std::move(item)).second)
                        fail("Duplicate state map key");
                }
                else
                    value.emplace(std::move(key), std::move(item));
            }
        }

        template <typename Map>
        void orderedMap(Map &value)
        {
            const size_t n = count(value.size(), std::min(MaxContainerItems, MaxPayload / sizeof(typename Map::value_type)));
            if (loading())
                readMap(value, n);
            else
                for (auto &[key, item] : value)
                {
                    auto copy = key;
                    one(copy);
                    one(item);
                }
        }

        template <typename K, typename T>
        void one(std::map<K, T> &value) { orderedMap(value); }
        template <typename K, typename T>
        void one(std::multimap<K, T> &value) { orderedMap(value); }

        template <typename K, typename T>
        void one(std::unordered_map<K, T> &value)
        {
            const size_t n = count(value.size(), std::min(MaxContainerItems, MaxPayload / sizeof(typename std::unordered_map<K, T>::value_type)));
            if (loading())
                readMap(value, n);
            else
            {
                std::vector<K> keys;
                keys.reserve(n);
                for (const auto &entry : value)
                    keys.push_back(entry.first);
                std::sort(keys.begin(), keys.end());
                for (auto &key : keys)
                {
                    one(key);
                    one(value.at(key));
                }
            }
        }

        template <typename K>
        void one(std::unordered_set<K> &value)
        {
            std::vector<K> keys;
            if (!loading())
            {
                keys.assign(value.begin(), value.end());
                std::sort(keys.begin(), keys.end());
            }
            one(keys);
            if (loading())
            {
                value = std::unordered_set<K>(keys.begin(), keys.end());
                if (value.size() != keys.size())
                    fail("Duplicate state set key");
            }
        }

        std::vector<uint8_t> &m_bytes;
        bool m_loading;
        size_t m_limit;
        size_t m_offset = 0;
        std::string_view m_section = "archive";
    };
}

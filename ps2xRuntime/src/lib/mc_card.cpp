#include "mc_card.h"

#include <algorithm>
#include <cstring>
#include <ctime>
#include <fstream>

// Clusters are 1 KB, two pages of 512 bytes. A file is a chain of clusters: the FAT has a word for each, counted from
// the first one files may use, with the top bit set for those in use. The FAT is itself reached through a table of
// tables listed in the superblock (page 0). A directory is a file of 512-byte entries; its length counts them.
namespace mccard
{
    namespace fs = std::filesystem;
    namespace
    {
        constexpr uint32_t kPage = 512u, kCluster = 1024u, kWords = kCluster / 4u;
        constexpr uint32_t kEnd = 0xFFFFFFFFu, kUsed = 0x80000000u, kFree = 0x7FFFFFFFu;
        constexpr uint16_t kExists = 0x8000u, kDirectory = 0x8427u, kFile = 0x8497u;
        constexpr char kMagic[] = "Sony PS2 Memory Card Format ";

        uint32_t get32(const uint8_t *p) { uint32_t v; std::memcpy(&v, p, 4); return v; }
        uint16_t get16(const uint8_t *p) { uint16_t v; std::memcpy(&v, p, 2); return v; }
        void put32(uint8_t *p, uint32_t v) { std::memcpy(p, &v, 4); }
        void put16(uint8_t *p, uint16_t v) { std::memcpy(p, &v, 2); }

        // The spare bytes: for each 128, a parity of the columns and two of the lines.
        void spare(const uint8_t *data, uint8_t *out)
        {
            static const auto table = []
            {
                std::array<uint8_t, 256> t{};
                constexpr uint8_t masks[8] = {0x55, 0x33, 0x0F, 0x00, 0xAA, 0xCC, 0xF0, 0x00};
                const auto odd = [](unsigned v) { v ^= v >> 4; v ^= v >> 2; v ^= v >> 1; return v & 1u; };
                for (unsigned b = 0; b < 256u; ++b)
                {
                    for (unsigned i = 0; i < 8u; ++i) t[b] |= uint8_t(odd(b & masks[i]) << i);
                    t[b] |= uint8_t(odd(b) << 7); // bits 3 and 7 are not part of the parity: 7 says the byte is odd
                }
                return t;
            }();
            std::memset(out, 0, 16);
            for (unsigned part = 0; part < 4u; ++part, data += 128, out += 3)
            {
                uint8_t column = 0x77, line0 = 0x7F, line1 = 0x7F;
                for (unsigned i = 0; i < 128u; ++i)
                {
                    const uint8_t v = table[data[i]];
                    column ^= v & 0x77u;
                    if (v & 0x80u) { line0 ^= uint8_t(~i); line1 ^= uint8_t(i); }
                }
                out[0] = column;
                out[1] = line0 & 0x7Fu;
                out[2] = line1 & 0x7Fu;
            }
        }

        // The console keeps Japan's time on the card, whatever it shows.
        std::array<uint8_t, 8> now()
        {
            const std::time_t t = std::time(nullptr) + 9 * 3600;
            std::tm d{};
#ifdef _WIN32
            gmtime_s(&d, &t);
#else
            gmtime_r(&t, &d);
#endif
            const unsigned year = unsigned(d.tm_year) + 1900u;
            return {0, uint8_t(d.tm_sec), uint8_t(d.tm_min), uint8_t(d.tm_hour), uint8_t(d.tm_mday), uint8_t(d.tm_mon + 1), uint8_t(year), uint8_t(year >> 8)};
        }

        Entry readEntry(const uint8_t *p)
        {
            Entry e;
            e.mode = get16(p);
            e.length = get32(p + 4);
            std::memcpy(e.created.data(), p + 8, 8);
            e.cluster = get32(p + 0x10);
            std::memcpy(e.modified.data(), p + 0x18, 8);
            e.attributes = get32(p + 0x20);
            const char *name = reinterpret_cast<const char *>(p + 0x40);
            e.name.assign(name, strnlen(name, 32));
            return e;
        }

        std::vector<std::string> split(const std::string &path)
        {
            std::vector<std::string> parts;
            for (size_t i = 0; i < path.size();)
            {
                const size_t end = std::min(path.find('/', i), path.size());
                if (end > i) parts.push_back(path.substr(i, end - i));
                i = end + 1u;
            }
            return parts;
        }

        std::pair<std::string, std::string> parentAndName(const std::string &path)
        {
            const size_t slash = path.find_last_of('/');
            if (slash == std::string::npos) return {"/", path};
            return {slash ? path.substr(0, slash) : "/", path.substr(slash + 1u)};
        }

        bool goodName(const std::string &n) { return !n.empty() && n.size() < 32u && n != "." && n != ".." && n.find('/') == std::string::npos; }
        uint32_t clustersFor(uint32_t bytes) { return (bytes + kCluster - 1u) / kCluster; }
    }

    // ---- pages, clusters and the FAT

    void Card::putPage(uint32_t n, const uint8_t *data)
    {
        uint8_t *to = page(n), whole[528];
        std::memcpy(whole, data, kPage);
        if (m_pageBytes > kPage)
            spare(data, whole + kPage);
        if (std::memcmp(to, whole, m_pageBytes) == 0)
            return;
        if (std::none_of(m_undo.begin(), m_undo.end(), [&](const auto &u) { return u.first == n; }))
            m_undo.emplace_back(n, std::vector<uint8_t>(to, to + m_pageBytes));
        std::memcpy(to, whole, m_pageBytes);
    }

    void Card::readCluster(uint32_t c, uint8_t *out) const
    {
        std::memcpy(out, page(c * 2u), kPage);
        std::memcpy(out + kPage, page(c * 2u + 1u), kPage);
    }

    void Card::writeCluster(uint32_t c, const uint8_t *data)
    {
        putPage(c * 2u, data);
        putPage(c * 2u + 1u, data + kPage);
    }

    uint32_t Card::word(uint32_t c, uint32_t i) const { return get32(page(c * 2u + i / 128u) + (i % 128u) * 4u); }

    bool Card::fatPlace(uint32_t n, uint32_t &cluster, uint32_t &index) const
    {
        const uint32_t block = n / kWords, clusters = m_pages / 2u;
        if (n >= m_allocEnd || block / kWords >= m_indirect.size())
            return false;
        const uint32_t table = m_indirect[block / kWords];
        if (table == 0u || table >= clusters)
            return false;
        cluster = word(table, block % kWords);
        index = n % kWords;
        return cluster != 0u && cluster < clusters;
    }

    uint32_t Card::fat(uint32_t n) const
    {
        uint32_t c, i;
        return fatPlace(n, c, i) ? word(c, i) : kEnd;
    }

    void Card::setFat(uint32_t n, uint32_t value)
    {
        uint32_t c, i;
        if (!fatPlace(n, c, i))
            return;
        uint8_t data[kPage];
        std::memcpy(data, page(c * 2u + i / 128u), kPage);
        put32(data + (i % 128u) * 4u, value);
        putPage(c * 2u + i / 128u, data);
    }

    std::vector<uint32_t> Card::chain(uint32_t first) const
    {
        std::vector<uint32_t> all;
        while (first < m_allocEnd && all.size() < m_allocEnd)
        {
            all.push_back(first);
            const uint32_t next = fat(first);
            if (next == kEnd || !(next & kUsed))
                break;
            first = next & ~kUsed;
        }
        return all;
    }

    uint32_t Card::take()
    {
        for (uint32_t k = 0; k < m_allocEnd; ++k)
        {
            const uint32_t n = (m_next + k) % m_allocEnd;
            if (fat(n) & kUsed)
                continue;
            setFat(n, kEnd);
            m_next = n + 1u;
            return n;
        }
        return kEnd;
    }

    void Card::release(uint32_t first)
    {
        for (const uint32_t n : chain(first))
        {
            setFat(n, kFree);
            m_next = std::min(m_next, n);
        }
    }

    uint32_t Card::freeClusters() const
    {
        uint32_t n = 0;
        if (m_formatted)
            for (uint32_t i = 0; i < m_allocEnd; ++i) n += !(fat(i) & kUsed);
        return n;
    }

    // ---- the file

    bool Card::readSuperblock()
    {
        const uint8_t *p = page(0);
        if (std::memcmp(p, kMagic, sizeof(kMagic) - 1u) != 0)
            return true; // a card that was never formatted
        const uint32_t clusters = m_pages / 2u;
        m_allocStart = get32(p + 0x34);
        m_allocEnd = get32(p + 0x38);
        m_root = get32(p + 0x3C);
        for (uint32_t i = 0; i < 32u; ++i) m_indirect[i] = get32(p + 0x50 + 4u * i);
        if (get16(p + 0x28) != kPage || get16(p + 0x2A) != 2u || get32(p + 0x30) > clusters || m_allocStart == 0u || m_allocStart >= clusters ||
            m_allocEnd == 0u || m_allocEnd > clusters - m_allocStart || m_root >= m_allocEnd)
        {
            m_why = "damaged";
            return false;
        }
        m_formatted = true;
        const std::vector<Found> top = entries(root());
        if (top.size() < 2u || top[0].entry.name != ".")
        {
            m_why = "damaged";
            m_formatted = false;
            return false;
        }
        return true;
    }

    bool Card::open(const fs::path &file)
    {
        *this = Card();
        m_path = file;
        std::error_code ec;
        const uint64_t size = fs::file_size(file, ec);
        if (ec)
        {
            m_why = "missing";
            return false;
        }
        for (const uint32_t bytes : {528u, 512u})
            for (const uint32_t megabytes : {8u, 16u, 32u, 64u})
                if (size == uint64_t(megabytes) * 2048u * bytes)
                {
                    m_pageBytes = bytes;
                    m_pages = megabytes * 2048u;
                }
        if (!m_pages)
        {
            m_why = "not a card";
            return false;
        }
        m_time = fs::last_write_time(file, ec);
        m_image.resize(size_t(size));
        std::ifstream in(file, std::ios::binary);
        if (!in.read(reinterpret_cast<char *>(m_image.data()), std::streamsize(size)))
        {
            m_why = "cannot be read";
            m_image.clear();
            return false;
        }
        if (!readSuperblock())
        {
            m_image.clear();
            return false;
        }
        return true;
    }

    bool Card::changedOutside() const
    {
        std::error_code ec;
        const auto t = fs::last_write_time(m_path, ec);
        return ec || t != m_time;
    }

    void Card::undo()
    {
        for (const auto &[n, bytes] : m_undo) std::memcpy(page(n), bytes.data(), bytes.size());
        m_undo.clear();
    }

    bool Card::commit()
    {
        if (m_undo.empty())
            return true;
        if (changedOutside())
        {
            m_why = "changed by another program";
            return false;
        }
        std::error_code ec;
        if (!m_copied && !m_copy.empty())
        {
            fs::create_directories(m_copy.parent_path(), ec);
            if (!fs::copy_file(m_path, m_copy, fs::copy_options::overwrite_existing, ec) || ec)
            {
                m_why = "no backup could be made";
                return false;
            }
            m_copied = true;
        }
        std::fstream out(m_path, std::ios::binary | std::ios::in | std::ios::out);
        if (!out)
        {
            m_why = "cannot be written";
            return false;
        }
        const auto put = [&](uint32_t n, const uint8_t *bytes)
        {
            out.seekp(std::streamoff(n) * m_pageBytes);
            out.write(reinterpret_cast<const char *>(bytes), m_pageBytes);
        };
        // From the end to the start of the card: what files hold before the FAT that points to it.
        std::sort(m_undo.begin(), m_undo.end(), [](const auto &a, const auto &b) { return a.first > b.first; });
        for (const auto &u : m_undo) put(u.first, page(u.first));
        out.flush();
        bool good = bool(out);
        if (!good)
        {
            out.clear();
            for (const auto &[n, bytes] : m_undo) put(n, bytes.data());
            m_why = "cannot be written";
        }
        out.close();
        m_time = fs::last_write_time(m_path, ec);
        if (good)
            m_undo.clear();
        return good;
    }

    Result Card::finish(Result r)
    {
        if (r == Result::Ok && !commit())
            r = Result::Denied;
        if (r != Result::Ok)
            undo();
        return r;
    }

    // ---- directories

    Card::Found Card::root() const
    {
        // The root has no entry of its own: its "." is the first one in it, and holds its length.
        Found f;
        uint8_t data[kCluster];
        readCluster(m_allocStart + m_root, data);
        f.entry = readEntry(data);
        f.entry.cluster = m_root;
        f.place = {m_root, 0u};
        return f;
    }

    std::vector<Card::Found> Card::entries(const Found &directory) const
    {
        std::vector<Found> all;
        uint8_t data[kCluster];
        uint32_t left = directory.entry.length;
        for (const uint32_t c : chain(directory.entry.cluster))
        {
            if (!left) break;
            readCluster(m_allocStart + c, data);
            for (uint32_t i = 0; i < 2u && left; ++i, --left)
                all.push_back({readEntry(data + i * kPage), {c, i}});
        }
        return all;
    }

    bool Card::locate(const std::string &path, Found &out) const
    {
        if (!m_formatted)
            return false;
        out = root();
        for (const std::string &part : split(path))
        {
            if (!out.entry.directory())
                return false;
            const std::vector<Found> all = entries(out);
            const auto it = std::find_if(all.begin(), all.end(), [&](const Found &f) { return (f.entry.mode & kExists) && f.entry.name == part; });
            if (it == all.end() || part == "." || part == "..")
                return false;
            out = *it;
        }
        return true;
    }

    bool Card::find(const std::string &path, Entry &out) const
    {
        Found f;
        if (!locate(path, f)) return false;
        out = f.entry;
        return true;
    }

    std::vector<Entry> Card::list(const std::string &directory) const
    {
        std::vector<Entry> all;
        Found f;
        if (locate(directory, f) && f.entry.directory())
            for (const Found &e : entries(f))
                if ((e.entry.mode & kExists) && !(all.size() >= 2u && (e.entry.name == "." || e.entry.name == ".."))) all.push_back(e.entry);
        return all;
    }

    std::vector<uint8_t> Card::read(const Entry &file) const
    {
        const std::vector<uint32_t> all = chain(file.length ? file.cluster : kEnd);
        std::vector<uint8_t> data(all.size() * kCluster);
        for (size_t i = 0; i < all.size(); ++i) readCluster(m_allocStart + all[i], &data[i * kCluster]);
        data.resize(std::min<size_t>(data.size(), file.length));
        return data;
    }

    // Only what Entry holds is changed; a fresh one is cleared first.
    void Card::putEntry(const Place &place, const Entry &e, bool fresh)
    {
        const uint32_t n = (m_allocStart + place.cluster) * 2u + place.index;
        uint8_t p[kPage] = {};
        if (!fresh) std::memcpy(p, page(n), kPage);
        put16(p, e.mode);
        put32(p + 4, e.length);
        std::memcpy(p + 8, e.created.data(), 8);
        put32(p + 0x10, e.cluster);
        std::memcpy(p + 0x18, e.modified.data(), 8);
        put32(p + 0x20, e.attributes);
        std::memset(p + 0x40, 0, 32);
        std::memcpy(p + 0x40, e.name.data(), std::min<size_t>(e.name.size(), 31u));
        putPage(n, p);
    }

    // The directory's own entry, with what changes in it. The root's is its ".", whose cluster stays 0.
    void Card::touch(const std::string &directory)
    {
        Found f;
        if (!locate(directory, f)) return;
        if (f.place.cluster == m_root && f.place.index == 0u) f.entry.cluster = 0u;
        f.entry.modified = now();
        putEntry(f.place, f.entry, false);
    }

    Result Card::add(const std::string &directory, const Entry &e, Place &place)
    {
        Found d;
        if (!locate(directory, d) || !d.entry.directory())
            return Result::NoEntry;
        const std::vector<Found> all = entries(d);
        for (size_t i = 2; i < all.size(); ++i)
            if (!(all[i].entry.mode & kExists))
            {
                place = all[i].place;
                putEntry(place, e, true);
                return Result::Ok;
            }
        const std::vector<uint32_t> clusters = chain(d.entry.cluster);
        const uint32_t n = d.entry.length;
        if (clusters.empty())
            return Result::Denied;
        if (n / 2u < clusters.size())
            place = {clusters[n / 2u], n % 2u};
        else
        {
            const uint32_t c = take();
            if (c == kEnd) return Result::Full;
            setFat(clusters.back(), c | kUsed);
            const uint8_t blank[kCluster] = {};
            writeCluster(m_allocStart + c, blank);
            place = {c, 0u};
        }
        putEntry(place, e, true);
        const bool isRoot = d.place.cluster == m_root && d.place.index == 0u;
        d.entry.length = n + 1u;
        if (isRoot) d.entry.cluster = 0u;
        putEntry(d.place, d.entry, false);
        return Result::Ok;
    }

    // ---- what the game does

    Result Card::write(const std::string &path, const std::vector<uint8_t> &data)
    {
        if (!m_formatted) return Result::Denied;
        const auto [directory, name] = parentAndName(path);
        if (!goodName(name)) return Result::Denied;
        Found f;
        const bool there = locate(path, f);
        if (there && f.entry.directory()) return Result::Denied;
        if (!there)
        {
            f.entry = Entry();
            f.entry.mode = kFile;
            f.entry.name = name;
            f.entry.cluster = kEnd;
            f.entry.created = f.entry.modified = now();
            if (const Result r = add(directory, f.entry, f.place); r != Result::Ok) return finish(r);
        }
        std::vector<uint32_t> clusters = chain(there && f.entry.length ? f.entry.cluster : kEnd);
        const uint32_t need = clustersFor(uint32_t(data.size()));
        while (clusters.size() < need)
        {
            const uint32_t c = take();
            if (c == kEnd) return finish(Result::Full);
            if (!clusters.empty()) setFat(clusters.back(), c | kUsed);
            clusters.push_back(c);
        }
        if (clusters.size() > need)
        {
            for (size_t i = need; i < clusters.size(); ++i) setFat(clusters[i], kFree);
            clusters.resize(need);
            if (need) setFat(clusters.back(), kEnd);
        }
        for (uint32_t i = 0; i < need; ++i)
        {
            uint8_t part[kCluster] = {};
            std::memcpy(part, &data[size_t(i) * kCluster], std::min<size_t>(kCluster, data.size() - size_t(i) * kCluster));
            writeCluster(m_allocStart + clusters[i], part);
        }
        f.entry.length = uint32_t(data.size());
        f.entry.cluster = need ? clusters[0] : kEnd;
        f.entry.modified = now();
        putEntry(f.place, f.entry, false);
        touch(directory);
        return finish(Result::Ok);
    }

    Result Card::makeDirectory(const std::string &path)
    {
        if (!m_formatted) return Result::Denied;
        const auto [directory, name] = parentAndName(path);
        if (!goodName(name)) return Result::Denied;
        Found f;
        if (locate(path, f)) return f.entry.directory() ? Result::Ok : Result::Denied;
        Found parent;
        if (!locate(directory, parent) || !parent.entry.directory()) return Result::NoEntry;
        const uint32_t c = take();
        if (c == kEnd) return finish(Result::Full);
        Entry e;
        e.mode = kDirectory;
        e.name = name;
        e.cluster = c;
        e.length = 2u;
        e.created = e.modified = now();
        Place place;
        if (const Result r = add(directory, e, place); r != Result::Ok) return finish(r);
        // "." says where its own entry is: the parent's first cluster (0 for the root) and the number there.
        locate(directory, parent);
        const std::vector<Found> siblings = entries(parent);
        const uint32_t number = uint32_t(std::find_if(siblings.begin(), siblings.end(), [&](const Found &s)
                                                      { return s.place.cluster == place.cluster && s.place.index == place.index; }) - siblings.begin());
        const bool top = directory == "/";
        Entry dot = e;
        dot.name = ".";
        dot.length = 0u;
        dot.cluster = top ? 0u : parent.entry.cluster;
        putEntry({c, 0u}, dot, true);
        uint8_t p[kPage];
        const uint32_t n = (m_allocStart + c) * 2u;
        std::memcpy(p, page(n), kPage);
        put32(p + 0x14, number);
        putPage(n, p);
        dot.name = "..";
        dot.cluster = 0u;
        putEntry({c, 1u}, dot, true);
        touch(directory);
        return finish(Result::Ok);
    }

    Result Card::remove(const std::string &path)
    {
        Found f;
        if (!locate(path, f) || split(path).empty()) return Result::NoEntry;
        if (f.entry.directory() && list(path).size() > 2u) return Result::NotEmpty;
        if (f.entry.length) release(f.entry.cluster);
        f.entry.mode &= uint16_t(~kExists);
        putEntry(f.place, f.entry, false);
        touch(parentAndName(path).first);
        return finish(Result::Ok);
    }

    Result Card::rename(const std::string &path, const std::string &name)
    {
        Found f, other;
        if (!locate(path, f) || split(path).empty()) return Result::NoEntry;
        const std::string directory = parentAndName(path).first;
        if (!goodName(name) || locate((directory == "/" ? "" : directory) + "/" + name, other)) return Result::Denied;
        f.entry.name = name;
        putEntry(f.place, f.entry, false);
        touch(directory);
        return finish(Result::Ok);
    }

    // ---- a new card

    // The same layout the console gives an 8 MB card; bigger ones only move the numbers.
    void Card::buildEmpty()
    {
        const uint32_t clusters = m_pages / 2u;
        const uint32_t tables = (clusters + kWords - 1u) / kWords, lists = (tables + kWords - 1u) / kWords;
        m_indirect.fill(0u);
        for (uint32_t i = 0; i < lists; ++i) m_indirect[i] = 8u + i;
        m_allocStart = 8u + lists + tables;
        m_allocEnd = clusters - 2u * 8u - m_allocStart; // the last two blocks are kept for a write cut short
        m_root = m_next = 0u;

        const std::vector<uint8_t> erased(kPage, 0xFFu);
        for (uint32_t n = 0; n < m_pages; ++n) putPage(n, erased.data());

        uint8_t p[kPage] = {};
        std::memcpy(p, kMagic, sizeof(kMagic) - 1u);
        std::memcpy(p + 0x1C, "1.2.0.0", 7);
        put16(p + 0x28, kPage);
        put16(p + 0x2A, 2u);
        put16(p + 0x2C, 16u);
        put16(p + 0x2E, 0xFF00u);
        put32(p + 0x30, clusters);
        put32(p + 0x34, m_allocStart);
        put32(p + 0x38, m_allocEnd);
        put32(p + 0x3C, m_root);
        put32(p + 0x40, clusters / 8u - 1u);
        put32(p + 0x44, clusters / 8u - 2u);
        for (uint32_t i = 0; i < 32u; ++i) put32(p + 0x50 + 4u * i, m_indirect[i]);
        std::memset(p + 0xD0, 0xFF, 128); // no bad blocks
        p[0x150] = 2u;
        p[0x151] = 0x2Bu;
        put32(p + 0x154, kCluster);
        put32(p + 0x158, kWords);
        put32(p + 0x15C, 8u);
        put32(p + 0x160, kEnd);
        put32(p + 0x17C, kEnd);
        putPage(0, p);

        std::vector<uint8_t> c(kCluster);
        for (uint32_t i = 0; i < lists; ++i)
        {
            for (uint32_t k = 0; k < kWords; ++k)
                put32(&c[k * 4u], i * kWords + k < tables ? 8u + lists + i * kWords + k : kEnd);
            writeCluster(8u + i, c.data());
        }
        for (uint32_t i = 0; i < tables; ++i)
        {
            for (uint32_t k = 0; k < kWords; ++k)
            {
                const uint32_t n = i * kWords + k;
                put32(&c[k * 4u], n == m_root ? kEnd : n < m_allocEnd ? kFree : kEnd);
            }
            writeCluster(8u + lists + i, c.data());
        }
        Entry dot;
        dot.mode = kDirectory;
        dot.length = 2u;
        dot.name = ".";
        dot.created = dot.modified = now();
        putEntry({m_root, 0u}, dot, true);
        dot.mode = 0xA426u;
        dot.length = 0u;
        dot.name = "..";
        putEntry({m_root, 1u}, dot, true);
        m_formatted = true;
    }

    bool Card::format()
    {
        if (m_image.empty()) return false;
        const Card before = *this;
        buildEmpty();
        if (commit()) return true;
        const std::string why = m_why;
        *this = before;
        m_why = why;
        return false;
    }

    bool Card::create(const fs::path &file, std::string &why)
    {
        std::error_code ec;
        if (fs::exists(file, ec))
        {
            why = "there is one already";
            return false;
        }
        Card card;
        card.m_path = file;
        card.m_pages = 8u * 2048u;
        card.m_image.assign(size_t(card.m_pages) * card.m_pageBytes, 0u);
        card.buildEmpty();
        fs::create_directories(file.parent_path(), ec);
        std::ofstream out(file, std::ios::binary);
        out.write(reinterpret_cast<const char *>(card.m_image.data()), std::streamsize(card.m_image.size()));
        out.close();
        if (!out)
        {
            why = "cannot be written";
            fs::remove(file, ec);
            return false;
        }
        return true;
    }
}

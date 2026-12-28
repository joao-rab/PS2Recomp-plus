#ifndef PS2X_MC_CARD_H
#define PS2X_MC_CARD_H

#include <array>
#include <cstdint>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

// A PS2 memory card in one file, as PCSX2 keeps it: .ps2, 8 MB or more, with or without the 16 spare bytes a page.
// Not locked: whoever holds it sees to that.
namespace mccard
{
    enum class Result { Ok, NoEntry, Denied, NotEmpty, Full };

    struct Entry
    {
        uint16_t mode = 0;
        uint32_t length = 0, cluster = 0, attributes = 0;
        std::array<uint8_t, 8> created{}, modified{}; // as the console keeps them: 0, s, min, h, day, month, year (2)
        std::string name;
        bool directory() const { return (mode & 0x20u) != 0u; }
    };

    class Card
    {
    public:
        // Reads the file. False, with why(), if it is not a card.
        bool open(const std::filesystem::path &file);
        bool open() const { return !m_image.empty(); }
        bool formatted() const { return m_formatted; }
        // A new formatted card of 8 MB. Never over a file that is there.
        static bool create(const std::filesystem::path &file, std::string &why);

        const std::filesystem::path &path() const { return m_path; }
        const std::string &why() const { return m_why; }
        bool changedOutside() const; // another program wrote the file since
        // Where a copy goes before the first change; empty: none is made.
        void keepCopyAt(const std::filesystem::path &copy) { m_copy = copy; m_copied = false; }

        // Paths are absolute, as in "/BASLUS-00000-01/icon.sys".
        bool find(const std::string &path, Entry &out) const;
        std::vector<Entry> list(const std::string &directory) const; // "." and ".." come first
        std::vector<uint8_t> read(const Entry &file) const;
        uint32_t freeClusters() const; // of 1 KB

        // Each leaves the file on disk up to date, or as it was.
        Result write(const std::string &path, const std::vector<uint8_t> &data); // makes it if needed
        Result makeDirectory(const std::string &path);
        Result remove(const std::string &path);
        Result rename(const std::string &path, const std::string &name);
        bool format();

    private:
        struct Place { uint32_t cluster = 0, index = 0; }; // the cluster an entry is in, and which of its two
        struct Found { Entry entry; Place place; };

        uint8_t *page(uint32_t n) { return &m_image[size_t(n) * m_pageBytes]; }
        const uint8_t *page(uint32_t n) const { return &m_image[size_t(n) * m_pageBytes]; }
        void putPage(uint32_t n, const uint8_t *data);
        void readCluster(uint32_t absolute, uint8_t *out) const;
        void writeCluster(uint32_t absolute, const uint8_t *data);
        uint32_t word(uint32_t cluster, uint32_t index) const;
        bool fatPlace(uint32_t n, uint32_t &cluster, uint32_t &index) const;
        uint32_t fat(uint32_t n) const;
        void setFat(uint32_t n, uint32_t value);
        std::vector<uint32_t> chain(uint32_t first) const;
        uint32_t take(); // a free cluster, ended; kEnd if none
        void release(uint32_t first);
        bool readSuperblock();
        void buildEmpty();
        bool locate(const std::string &path, Found &out) const;
        std::vector<Found> entries(const Found &directory) const;
        Found root() const;
        void putEntry(const Place &place, const Entry &e, bool fresh);
        Result add(const std::string &directory, const Entry &e, Place &place);
        void touch(const std::string &directory);
        void undo();
        bool commit();
        Result finish(Result r);

        std::filesystem::path m_path, m_copy;
        std::filesystem::file_time_type m_time{};
        bool m_copied = false, m_formatted = false;
        std::string m_why;
        std::vector<uint8_t> m_image;
        std::vector<std::pair<uint32_t, std::vector<uint8_t>>> m_undo; // the pages changed and not yet on disk, as they were
        uint32_t m_pageBytes = 528, m_pages = 0, m_allocStart = 0, m_allocEnd = 0, m_root = 0, m_next = 0;
        std::array<uint32_t, 32> m_indirect{};
    };
}

#endif

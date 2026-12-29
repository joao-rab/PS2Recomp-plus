#include "runtime/ps2_cheats.h"

#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <set>

namespace ps2cheats
{
namespace
{
    constexpr uint32_t kRamMask = 0x01FFFFFFu, kRamSize = 0x02000000u, kProgram = 0x00100000u;

    struct Line
    {
        uint32_t place, address, type; // type: 0 extended, else 1, 2, 4 or 8 bytes
        uint64_t value;
    };
    struct Cheat
    {
        Entry entry;
        std::vector<Line> lines;
        bool applied = false, once = false;
    };
    struct Change
    {
        uint32_t cheat, size;
        uint64_t before, after;
    };
    struct Range
    {
        uint32_t start, end;
    };

    std::mutex g_mutex; // the cheats: the menu's thread and the game's
    std::vector<Cheat> g_cheats;
    std::string g_folder, g_stateFile;

    // Game thread only.
    std::map<uint32_t, Change> g_code; // words of code a cheat changed, to put back
    std::vector<Range> g_ranges;       // functions to interpret
    std::set<uint32_t> g_caves;        // code a cheat wrote below the program
    std::atomic<bool> g_interpreting{false};

    std::string trimmed(std::string s)
    {
        while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back())))
            s.pop_back();
        size_t at = 0;
        while (at < s.size() && std::isspace(static_cast<unsigned char>(s[at])))
            ++at;
        return s.substr(at);
    }

    bool parsePatch(const std::string &text, Line &line)
    {
        unsigned place = 0;
        char cpu[8] = {}, type[16] = {};
        unsigned long long value = 0;
        unsigned address = 0;
        if (std::sscanf(text.c_str(), "patch=%u,%7[^,],%x,%15[^,],%llx", &place, cpu, &address, type, &value) != 5)
            return false;
        if (std::string_view(cpu) != "EE")
            return false;
        const std::string_view kind(type);
        line = {place, address, kind == "byte" ? 1u : kind == "short" ? 2u : kind == "word" ? 4u : kind == "double" ? 8u : 0u, value};
        return kind == "extended" || line.type != 0u;
    }

    // A cheat is the patch lines under a "[name]" or "// name" line. PCSX2 files also keep cheats switched off
    // by commenting their lines out: those are listed all the same.
    void read(const std::filesystem::path &path, std::vector<Cheat> &out)
    {
        std::ifstream file(path);
        std::string name = path.stem().string();
        bool open = false;
        for (std::string raw; std::getline(file, raw);)
        {
            std::string text = trimmed(raw);
            if (text.starts_with("\xEF\xBB\xBF"))
                text.erase(0, 3);
            if (text.size() > 2 && text.front() == '[' && text.back() == ']')
            {
                name = text.substr(1, text.size() - 2);
                open = false;
                continue;
            }
            const bool comment = text.starts_with("//");
            if (comment)
                text = trimmed(text.substr(2));
            if (text.starts_with("patch="))
            {
                Line line;
                const size_t tail = text.find("//");
                if (tail != std::string::npos)
                    text = trimmed(text.substr(0, tail));
                if (!parsePatch(text, line))
                    continue;
                if (!open)
                {
                    out.push_back({{name, path.filename().string(), false, false}, {}});
                    open = true;
                }
                out.back().lines.push_back(line);
                continue;
            }
            // A rule of "=====" or an empty comment is decoration; any other comment may name what follows.
            if (comment && !text.empty() && text.find_first_not_of("=-*#/ ") != std::string::npos)
            {
                name = text;
                open = false;
            }
        }
    }

    std::string key(const Entry &e) { return e.file + "|" + e.name; }

    void saveState()
    {
        std::ofstream out(g_stateFile, std::ios::trunc);
        for (const Cheat &c : g_cheats)
            if (c.entry.on)
                out << key(c.entry) << '\n';
    }

    uint64_t peek(const uint8_t *ram, uint32_t address, uint32_t size)
    {
        uint64_t v = 0;
        address &= kRamMask;
        if (address + size <= kRamSize)
            std::memcpy(&v, ram + address, size);
        return v;
    }

    // ---- the interpreter ----------------------------------------------------------------------------------

    bool supported(uint32_t w)
    {
        const uint32_t op = w >> 26, rs = (w >> 21) & 31u, rt = (w >> 16) & 31u, fn = w & 63u;
        switch (op)
        {
        case 0x00:
            switch (fn)
            {
            case 0x00: case 0x02: case 0x03: case 0x04: case 0x06: case 0x07: case 0x08: case 0x09: case 0x0A:
            case 0x0B: case 0x0D: case 0x0F: case 0x10: case 0x11: case 0x12: case 0x13: case 0x14: case 0x16:
            case 0x17: case 0x18: case 0x19: case 0x1A: case 0x1B: case 0x20: case 0x21: case 0x22: case 0x23:
            case 0x24: case 0x25: case 0x26: case 0x27: case 0x2A: case 0x2B: case 0x2C: case 0x2D: case 0x2E:
            case 0x2F: case 0x34: case 0x38: case 0x3A: case 0x3B: case 0x3C: case 0x3E: case 0x3F:
                return true;
            default:
                return false;
            }
        case 0x01: return rt <= 3u || rt == 16u || rt == 17u;
        case 0x11:
            if (rs == 0u || rs == 4u) return true;
            if (rs == 8u) return rt <= 3u;
            if (rs == 0x10u)
                return fn <= 0x07u || fn == 0x16u || (fn >= 0x18u && fn <= 0x1Fu) || fn == 0x24u || fn == 0x28u ||
                       fn == 0x29u || fn == 0x30u || fn == 0x32u || fn == 0x34u || fn == 0x36u;
            return rs == 0x14u && fn == 0x20u;
        case 0x02: case 0x03: case 0x04: case 0x05: case 0x06: case 0x07: case 0x08: case 0x09: case 0x0A: case 0x0B:
        case 0x0C: case 0x0D: case 0x0E: case 0x0F: case 0x14: case 0x15: case 0x16: case 0x17: case 0x18: case 0x19:
        case 0x1A: case 0x1B: case 0x1E: case 0x1F: case 0x20: case 0x21: case 0x22: case 0x23: case 0x24: case 0x25:
        case 0x26: case 0x27: case 0x28: case 0x29: case 0x2A: case 0x2B: case 0x2C: case 0x2D: case 0x2E: case 0x2F:
        case 0x31: case 0x33: case 0x37: case 0x39: case 0x3F:
            return true;
        default:
            return false;
        }
    }

    // One instruction that is not a branch or jump.
    void execute(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t w)
    {
        const int rs = (w >> 21) & 31, rt = (w >> 16) & 31, rd = (w >> 11) & 31, sa = (w >> 6) & 31;
        const uint32_t op = w >> 26, fn = w & 63u, imm = w & 0xFFFFu;
        const int32_t simm = static_cast<int16_t>(imm);
        const uint64_t s = GPR_U64(ctx, rs), t = GPR_U64(ctx, rt);
        const uint32_t s32 = static_cast<uint32_t>(s), t32 = static_cast<uint32_t>(t), at = s32 + simm;
        const auto set32 = [&](int r, uint32_t v) { if (r) SET_GPR_S32(ctx, r, static_cast<int32_t>(v)); };
        const auto set64 = [&](int r, uint64_t v) { if (r) SET_GPR_U64(ctx, r, v); };
        const auto sext = [](uint32_t v) { return static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(v))); };
        switch (op)
        {
        case 0x00:
            switch (fn)
            {
            case 0x00: set32(rd, t32 << sa); break;
            case 0x02: set32(rd, t32 >> sa); break;
            case 0x03: set32(rd, static_cast<uint32_t>(static_cast<int32_t>(t32) >> sa)); break;
            case 0x04: set32(rd, t32 << (s32 & 31)); break;
            case 0x06: set32(rd, t32 >> (s32 & 31)); break;
            case 0x07: set32(rd, static_cast<uint32_t>(static_cast<int32_t>(t32) >> (s32 & 31))); break;
            case 0x0A: if (t == 0) set64(rd, s); break;
            case 0x0B: if (t != 0) set64(rd, s); break;
            case 0x10: set64(rd, ctx->hi); break;
            case 0x11: ctx->hi = s; break;
            case 0x12: set64(rd, ctx->lo); break;
            case 0x13: ctx->lo = s; break;
            case 0x14: set64(rd, t << (s32 & 63)); break;
            case 0x16: set64(rd, t >> (s32 & 63)); break;
            case 0x17: set64(rd, static_cast<uint64_t>(static_cast<int64_t>(t) >> (s32 & 63))); break;
            case 0x18: case 0x19:
            {
                const uint64_t product = fn == 0x18
                    ? static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(s32)) * static_cast<int32_t>(t32))
                    : static_cast<uint64_t>(s32) * t32;
                ctx->lo = sext(static_cast<uint32_t>(product));
                ctx->hi = sext(static_cast<uint32_t>(product >> 32));
                set64(rd, ctx->lo);
                break;
            }
            case 0x1A:
            {
                const int32_t a = static_cast<int32_t>(s32), b = static_cast<int32_t>(t32);
                if (b == 0) { ctx->lo = sext(a < 0 ? 1u : ~0u); ctx->hi = sext(s32); }
                else if (b == -1 && s32 == 0x80000000u) { ctx->lo = sext(s32); ctx->hi = 0; }
                else { ctx->lo = sext(static_cast<uint32_t>(a / b)); ctx->hi = sext(static_cast<uint32_t>(a % b)); }
                break;
            }
            case 0x1B:
                if (t32 == 0) { ctx->lo = ~0ull; ctx->hi = sext(s32); }
                else { ctx->lo = sext(s32 / t32); ctx->hi = sext(s32 % t32); }
                break;
            case 0x20: case 0x21: set32(rd, s32 + t32); break;
            case 0x22: case 0x23: set32(rd, s32 - t32); break;
            case 0x24: set64(rd, s & t); break;
            case 0x25: set64(rd, s | t); break;
            case 0x26: set64(rd, s ^ t); break;
            case 0x27: set64(rd, ~(s | t)); break;
            case 0x2A: set64(rd, static_cast<int64_t>(s) < static_cast<int64_t>(t)); break;
            case 0x2B: set64(rd, s < t); break;
            case 0x2C: case 0x2D: set64(rd, s + t); break;
            case 0x2E: case 0x2F: set64(rd, s - t); break;
            case 0x38: set64(rd, t << sa); break;
            case 0x3A: set64(rd, t >> sa); break;
            case 0x3B: set64(rd, static_cast<uint64_t>(static_cast<int64_t>(t) >> sa)); break;
            case 0x3C: set64(rd, t << (sa + 32)); break;
            case 0x3E: set64(rd, t >> (sa + 32)); break;
            case 0x3F: set64(rd, static_cast<uint64_t>(static_cast<int64_t>(t) >> (sa + 32))); break;
            default: break; // break, sync, teq
            }
            break;
        case 0x08: case 0x09: set32(rt, at); break;
        case 0x0A: set64(rt, static_cast<int64_t>(s) < simm); break;
        case 0x0B: set64(rt, s < static_cast<uint64_t>(static_cast<int64_t>(simm))); break;
        case 0x0C: set64(rt, s & imm); break;
        case 0x0D: set64(rt, s | imm); break;
        case 0x0E: set64(rt, s ^ imm); break;
        case 0x0F: set32(rt, imm << 16); break;
        case 0x18: case 0x19: set64(rt, s + static_cast<uint64_t>(static_cast<int64_t>(simm))); break;
        case 0x11:
        {
            const int ft = rt, fs = rd, fd = sa;
            float *f = ctx->f;
            const auto condition = [&](bool v) { ctx->fcr31 = v ? (ctx->fcr31 | 0x800000u) : (ctx->fcr31 & ~0x800000u); };
            const auto bits = [&](int r) { uint32_t v; std::memcpy(&v, &f[r], 4); return v; };
            const auto put = [&](int r, uint32_t v) { std::memcpy(&f[r], &v, 4); };
            float &accumulator = ctx->f_acc;
            if (rs == 0) set32(rt, bits(fs));
            else if (rs == 4) put(fs, t32);
            else if (rs == 0x14) f[fd] = FPU_CVT_S_W(bits(fs));
            else switch (fn)
            {
            case 0x00: f[fd] = FPU_ADD_S(f[fs], f[ft]); break;
            case 0x01: f[fd] = FPU_SUB_S(f[fs], f[ft]); break;
            case 0x02: f[fd] = FPU_MUL_S(f[fs], f[ft]); break;
            case 0x03: f[fd] = FPU_DIV_S(f[fs], f[ft]); break;
            case 0x04: f[fd] = FPU_SQRT_S(f[ft]); break;
            case 0x05: f[fd] = FPU_ABS_S(f[fs]); break;
            case 0x06: f[fd] = FPU_MOV_S(f[fs]); break;
            case 0x07: put(fd, bits(fs) ^ 0x80000000u); break;
            case 0x16: f[fd] = FPU_RSQRT_S(f[fs], f[ft]); break;
            case 0x18: accumulator = FPU_ADD_S(f[fs], f[ft]); break;
            case 0x19: accumulator = FPU_SUB_S(f[fs], f[ft]); break;
            case 0x1A: accumulator = FPU_MUL_S(f[fs], f[ft]); break;
            case 0x1C: f[fd] = FPU_ADD_S(accumulator, FPU_MUL_S(f[fs], f[ft])); break;
            case 0x1D: f[fd] = FPU_SUB_S(accumulator, FPU_MUL_S(f[fs], f[ft])); break;
            case 0x1E: accumulator = FPU_ADD_S(accumulator, FPU_MUL_S(f[fs], f[ft])); break;
            case 0x1F: accumulator = FPU_SUB_S(accumulator, FPU_MUL_S(f[fs], f[ft])); break;
            case 0x24: { const int32_t v = FPU_CVT_W_S(f[fs]); put(fd, static_cast<uint32_t>(v)); break; }
            case 0x28: f[fd] = std::max(f[fs], f[ft]); break;
            case 0x29: f[fd] = std::min(f[fs], f[ft]); break;
            case 0x30: condition(false); break;
            case 0x32: condition(f[fs] == f[ft]); break;
            case 0x34: condition(f[fs] < f[ft]); break;
            case 0x36: condition(f[fs] <= f[ft]); break;
            default: break;
            }
            break;
        }
        case 0x1A: case 0x1B: // ldl, ldr
        {
            const uint64_t memory = READ64(at & ~7u);
            const uint32_t n = at & 7u;
            if (op == 0x1A)
                set64(rt, n == 7u ? memory : (t & (~0ull >> ((n + 1u) * 8u))) | (memory << ((7u - n) * 8u)));
            else
                set64(rt, n == 0u ? memory : (t & (~0ull << ((8u - n) * 8u))) | (memory >> (n * 8u)));
            break;
        }
        case 0x1E: { const __m128i v = READ128(at & ~15u); if (rt) ctx->r[rt] = v; break; }
        case 0x1F: WRITE128(at & ~15u, GPR_VEC(ctx, rt)); break;
        case 0x20: set64(rt, static_cast<uint64_t>(static_cast<int64_t>(static_cast<int8_t>(READ8(at))))); break;
        case 0x21: set64(rt, static_cast<uint64_t>(static_cast<int64_t>(static_cast<int16_t>(READ16(at))))); break;
        case 0x22: case 0x26: // lwl, lwr
        {
            const uint32_t memory = READ32(at & ~3u), n = at & 3u;
            if (op == 0x22)
                set32(rt, n == 3u ? memory : (t32 & (0x00FFFFFFu >> (n * 8u))) | (memory << ((3u - n) * 8u)));
            else if (n == 0u)
                set32(rt, memory);
            else if (rt) // the upper half of the register stays
                SET_GPR_U64(ctx, rt, (t & 0xFFFFFFFF00000000ull) | ((t32 & (0xFFFFFFFFu << ((4u - n) * 8u))) | (memory >> (n * 8u))));
            break;
        }
        case 0x23: set32(rt, READ32(at)); break;
        case 0x24: set64(rt, static_cast<uint8_t>(READ8(at))); break;
        case 0x25: set64(rt, static_cast<uint16_t>(READ16(at))); break;
        case 0x27: set64(rt, static_cast<uint32_t>(READ32(at))); break;
        case 0x28: WRITE8(at, static_cast<uint8_t>(t)); break;
        case 0x29: WRITE16(at, static_cast<uint16_t>(t)); break;
        case 0x2B: WRITE32(at, t32); break;
        case 0x2A: case 0x2E: // swl, swr
        {
            const uint32_t aligned = at & ~3u, memory = READ32(aligned), n = at & 3u;
            const uint32_t v = op == 0x2A
                ? (n == 3u ? t32 : (memory & (0xFFFFFFFFu << ((n + 1u) * 8u))) | (t32 >> ((3u - n) * 8u)))
                : (n == 0u ? t32 : (memory & (0xFFFFFFFFu >> ((4u - n) * 8u))) | (t32 << (n * 8u)));
            WRITE32(aligned, v);
            break;
        }
        case 0x2C: case 0x2D: // sdl, sdr
        {
            const uint32_t aligned = at & ~7u, n = at & 7u;
            const uint64_t memory = READ64(aligned);
            const uint64_t v = op == 0x2C
                ? (n == 7u ? t : (memory & (~0ull << ((n + 1u) * 8u))) | (t >> ((7u - n) * 8u)))
                : (n == 0u ? t : (memory & (~0ull >> ((8u - n) * 8u))) | (t << (n * 8u)));
            WRITE64(aligned, v);
            break;
        }
        case 0x31: { const uint32_t v = READ32(at); std::memcpy(&ctx->f[rt], &v, 4); break; }
        case 0x39: { uint32_t v; std::memcpy(&v, &ctx->f[rt], 4); WRITE32(at, v); break; }
        case 0x37: set64(rt, READ64(at)); break;
        case 0x3F: WRITE64(at, t); break;
        default: break; // cache, pref
        }
    }

    // ---- which functions a patch touches ------------------------------------------------------------------

    bool covered(uint32_t address)
    {
        for (const Range &r : g_ranges)
            if (address >= r.start && address < r.end)
                return true;
        return false;
    }

    // The function around address, up to its last "jr $ra". False when address is not in recompiled code.
    bool functionAround(const uint8_t *rdram, uint32_t address, const std::function<Function(uint32_t)> &find, Range &out)
    {
        constexpr uint32_t kReturn = 0x03E00008u, kReach = 0x4000u;
        uint32_t entry = address & ~3u;
        while (entry >= kProgram && address - entry < kReach && !find(entry))
            entry -= 4u;
        const Function function = find(entry);
        if (!function)
            return false;
        uint32_t start = entry;
        for (uint32_t a = entry; a >= kProgram + 4u && entry - a < kReach; a -= 4u)
        {
            const Function other = find(a - 4u);
            if (other && other != function)
                break;
            if (other)
                start = a - 4u;
        }
        uint32_t next = entry + 4u;
        while (next < kRamSize && next - entry < kReach)
        {
            const Function other = find(next);
            if (other && other != function)
                break;
            next += 4u;
        }
        uint32_t end = 0u;
        for (uint32_t a = start; a < next; a += 4u)
            if (peek(rdram, a, 4) == kReturn)
                end = a + 8u;
        if (address >= end)
            return false;
        out = {start, end};
        return true;
    }

    // ---- applying -----------------------------------------------------------------------------------------

    struct Writer
    {
        uint8_t *ram;
        uint32_t cheat;
        std::vector<std::pair<uint32_t, Change>> changed; // code words this pass changed

        void write(uint32_t address, uint64_t value, uint32_t size)
        {
            address &= kRamMask;
            if (address + size > kRamSize)
                return;
            const uint64_t before = peek(ram, address, size);
            const uint64_t after = size >= 8u ? value : value & ((1ull << (size * 8u)) - 1u);
            if (before == after)
                return;
            std::memcpy(ram + address, &after, size);
            changed.push_back({address, {cheat, size, before, after}});
        }
    };

    bool compare(uint32_t kind, uint32_t memory, uint32_t value)
    {
        switch (kind)
        {
        case 0: return memory == value;
        case 1: return memory != value;
        case 2: return memory < value;
        case 3: return memory > value;
        case 4: return (memory & value) == 0u;
        case 5: return (memory & value) != 0u;
        case 6: return (memory | value) == 0u;
        case 7: return (memory | value) != 0u;
        default: return true;
        }
    }

    // PCSX2's "extended" codes, named by the first digit of the address.
    void run(Writer &w, const std::vector<Line> &lines, bool first)
    {
        const uint8_t *ram = w.ram;
        for (size_t i = 0; i < lines.size(); ++i)
        {
            const Line &l = lines[i];
            if (l.place == 0u && !first)
                continue;
            const uint32_t data = static_cast<uint32_t>(l.value);
            if (l.type != 0u)
            {
                w.write(l.address, l.value, l.type);
                continue;
            }
            const uint32_t a = l.address & 0x0FFFFFFFu;
            const bool more = i + 1 < lines.size();
            switch (l.address >> 28)
            {
            case 0x0: w.write(a, data, 1); break;
            case 0x1: w.write(a, data, 2); break;
            case 0x2: w.write(a, data, 4); break;
            case 0x3:
            {
                const uint32_t mode = (l.address >> 20) & 0xFu, amount = l.address & 0xFFFFu;
                if (mode <= 3u)
                {
                    const uint32_t size = mode < 2u ? 1u : 2u, v = static_cast<uint32_t>(peek(ram, data, size));
                    w.write(data, (mode & 1u) ? v - amount : v + amount, size);
                }
                else if (more)
                {
                    const uint32_t v = static_cast<uint32_t>(peek(ram, data, 4)), by = lines[++i].address;
                    w.write(data, mode == 5u ? v - by : v + by, 4);
                }
                break;
            }
            case 0x4:
                if (more)
                {
                    const Line &n = lines[++i];
                    const uint32_t count = data >> 16, step = (data & 0xFFFFu) * 4u;
                    for (uint32_t k = 0; k < count; ++k)
                        w.write(a + k * step, n.address + k * static_cast<uint32_t>(n.value), 4);
                }
                break;
            case 0x5:
                if (more)
                {
                    const uint32_t to = lines[++i].address & 0x0FFFFFFFu;
                    for (uint32_t k = 0; k < std::min(data, 0x10000u); ++k)
                        w.write(to + k, peek(ram, a + k, 1), 1);
                }
                break;
            case 0x6:
                if (more)
                {
                    // value; then width and number of pointers, followed by the offsets, two to a line
                    const Line &n = lines[++i];
                    const uint32_t width = 1u << std::min((n.address >> 16) & 0xFu, 2u), count = n.address & 0xFFFFu;
                    uint32_t target = static_cast<uint32_t>(peek(ram, a, 4));
                    uint32_t offset = static_cast<uint32_t>(n.value);
                    for (uint32_t k = 1; k < count && i + 1 < lines.size(); ++k)
                    {
                        target = static_cast<uint32_t>(peek(ram, target + offset, 4));
                        const Line &o = lines[i + 1];
                        offset = (k & 1u) ? o.address : static_cast<uint32_t>(o.value);
                        if ((k & 1u) == 0u || k + 1u == count)
                            ++i;
                    }
                    if (target != 0u)
                        w.write(target + offset, data, width);
                }
                break;
            case 0x7:
            {
                const uint32_t mode = (data >> 20) & 0xFu, size = (mode & 1u) ? 2u : 1u;
                const uint32_t v = static_cast<uint32_t>(peek(ram, a, size)), x = data & 0xFFFFu;
                w.write(a, mode < 2u ? v | x : mode < 4u ? v & x : v ^ x, size);
                break;
            }
            case 0xC:
                if (peek(ram, a, 4) != data)
                    return;
                break;
            case 0xD:
            {
                const uint32_t count = std::max(data >> 24, 1u), kind = (data >> 20) & 0xFu, size = ((data >> 16) & 0xFu) == 1u ? 1u : 2u;
                // PCSX2 would skip only the first line of an E block here and run its writes unguarded, into whatever
                // else is at those addresses: the E condition alone guards them instead.
                const bool beforeBlock = count == 1u && more && (lines[i + 1].address >> 28) == 0xEu;
                if (!beforeBlock && !compare(kind, static_cast<uint32_t>(peek(ram, a, size)), data & (size == 1u ? 0xFFu : 0xFFFFu)))
                    i += count;
                break;
            }
            case 0xE:
            {
                const uint32_t size = ((l.address >> 24) & 0xFu) == 1u ? 1u : 2u, count = (l.address >> 16) & 0xFFu;
                if (!compare(data >> 28, static_cast<uint32_t>(peek(ram, data & 0x0FFFFFFFu, size)), l.address & (size == 1u ? 0xFFu : 0xFFFFu)))
                    i += count;
                break;
            }
            default:
                break;
            }
        }
    }

    // Puts back the code a cheat changed; data it wrote (money, items) stays.
    void restore(uint8_t *ram, uint32_t cheat)
    {
        for (auto it = g_code.begin(); it != g_code.end();)
        {
            if (it->second.cheat != cheat)
            {
                ++it;
                continue;
            }
            if (peek(ram, it->first, it->second.size) == it->second.after)
                std::memcpy(ram + it->first, &it->second.before, it->second.size);
            it = g_code.erase(it);
        }
    }
}

void load(const std::string &folder, const std::string &stateFile)
{
    std::vector<Cheat> cheats;
    std::error_code ec;
    std::vector<std::filesystem::path> files;
    for (std::filesystem::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec))
    {
        std::string extension = it->path().extension().string();
        std::transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (extension == ".pnach")
            files.push_back(it->path());
    }
    std::sort(files.begin(), files.end());
    for (const auto &file : files)
        read(file, cheats);
    std::set<std::string> on;
    std::ifstream state(stateFile);
    for (std::string line; std::getline(state, line);)
        on.insert(trimmed(line));

    std::lock_guard lock(g_mutex);
    // A second load (the menu reading the folder again) keeps what is switched on.
    for (const Cheat &c : g_cheats)
        if (c.entry.on)
            on.insert(key(c.entry));
    bool sameList = cheats.size() == g_cheats.size();
    for (size_t i = 0; sameList && i < cheats.size(); ++i)
        sameList = key(cheats[i].entry) == key(g_cheats[i].entry) && cheats[i].lines.size() == g_cheats[i].lines.size();
    g_folder = folder;
    g_stateFile = stateFile;
    if (sameList)
        return;
    for (Cheat &c : cheats)
        c.entry.on = on.count(key(c.entry)) != 0;
    g_cheats = std::move(cheats);
}

std::vector<Entry> list()
{
    std::lock_guard lock(g_mutex);
    std::vector<Entry> out;
    for (const Cheat &c : g_cheats)
        out.push_back(c.entry);
    return out;
}

std::string folder()
{
    std::lock_guard lock(g_mutex);
    return g_folder;
}

void set(size_t index, bool on)
{
    std::lock_guard lock(g_mutex);
    if (index >= g_cheats.size())
        return;
    g_cheats[index].entry.on = on;
    g_cheats[index].entry.unsupported = false;
    saveState();
}

void apply(uint8_t *rdram, const std::function<Function(uint32_t)> &find)
{
    std::lock_guard lock(g_mutex);
    bool switched = false;
    for (uint32_t i = 0; i < g_cheats.size(); ++i)
    {
        Cheat &c = g_cheats[i];
        if (!c.entry.on && c.applied)
        {
            restore(rdram, i);
            c.applied = c.once = false;
            switched = true;
        }
    }
    // An overlay loaded over patched code takes the patch with it: that function runs compiled again.
    for (auto it = g_code.begin(); it != g_code.end();)
    {
        if (peek(rdram, it->first, it->second.size) == it->second.after)
        {
            ++it;
            continue;
        }
        it = g_code.erase(it);
        switched = true;
    }
    if (switched)
    {
        // Worked out again below from what stays changed.
        g_ranges.clear();
        g_caves.clear();
        for (const auto &[address, change] : g_code)
            if (address < kProgram)
                g_caves.insert(address);
    }
    std::vector<std::pair<uint32_t, Change>> code;
    for (uint32_t i = 0; i < g_cheats.size(); ++i)
    {
        Cheat &c = g_cheats[i];
        if (!c.entry.on)
            continue;
        Writer w{rdram, i, {}};
        run(w, c.lines, !c.once);
        c.applied = c.once = true;
        for (const auto &[address, change] : w.changed)
        {
            if (address >= kProgram)
            {
                Range range;
                // functionAround asks for the recompiled functions, not for the ones interpreted now
                g_interpreting = false;
                const bool inCode = functionAround(rdram, address, find, range);
                if (!inCode)
                    continue; // data
                bool runnable = true;
                for (uint32_t a = range.start; runnable && a < range.end; a += 4u)
                    runnable = supported(static_cast<uint32_t>(peek(rdram, a, 4)));
                if (!runnable)
                {
                    std::fprintf(stderr, "[cheats] %s: the function at 0x%x cannot be interpreted\n", c.entry.name.c_str(), range.start);
                    for (const auto &[at, done] : w.changed)
                        std::memcpy(rdram + at, &done.before, done.size);
                    restore(rdram, i);
                    c.entry.on = c.applied = false;
                    c.entry.unsupported = true;
                    break;
                }
                if (!covered(range.start))
                    g_ranges.push_back(range);
                g_code.insert_or_assign(address, change);
            }
            else if (address >= 0x80000u)
            {
                g_caves.insert(address & ~3u);
                g_code.insert_or_assign(address, change);
            }
        }
    }
    // What stayed changed from earlier passes, after ranges were thrown away.
    if (switched)
        for (const auto &[address, change] : g_code)
        {
            Range range;
            g_interpreting = false;
            if (address >= kProgram && !covered(address) && functionAround(rdram, address, find, range))
                g_ranges.push_back(range);
        }
    g_interpreting = !g_ranges.empty();
}

bool interprets(uint32_t address) noexcept
{
    if (!g_interpreting.load(std::memory_order_relaxed))
        return false;
    if (address < kProgram)
        return g_caves.count(address) != 0;
    return covered(address);
}

void interpret(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    uint32_t pc = ctx->pc;
    // Code below the program is only ever a cheat's: it runs here up to the jump back.
    const auto ours = [](uint32_t a) { return (a >= 0x80000u && a < kProgram) || covered(a); };
    while (!runtime->isStopRequested())
    {
        const uint32_t w = static_cast<uint32_t>(peek(rdram, pc, 4));
        const uint32_t op = w >> 26, rs = (w >> 21) & 31u, rt = (w >> 16) & 31u, rd = (w >> 11) & 31u, fn = w & 63u;
        const uint32_t branch = pc + 4u + (static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(w))) << 2);
        const int64_t s = GPR_S64(ctx, rs), t = GPR_S64(ctx, rt);
        bool transfer = true, taken = true, likely = false;
        uint32_t target = branch, link = 0;
        const bool fpu = (ctx->fcr31 & 0x800000u) != 0u;
        if (op == 0 && (fn == 8u || fn == 9u))
        {
            target = static_cast<uint32_t>(s);
            if (fn == 9u)
                link = rd;
        }
        else if (op == 2u || op == 3u)
        {
            target = ((pc + 4u) & 0xF0000000u) | ((w & 0x03FFFFFFu) << 2);
            if (op == 3u)
                link = 31u;
        }
        else if (op == 1u)
        {
            taken = (rt & 1u) ? s >= 0 : s < 0;
            likely = (rt & 2u) != 0u;
            if (rt & 16u)
                SET_GPR_S32(ctx, 31, static_cast<int32_t>(pc + 8u));
        }
        else if (op == 4u || op == 0x14u) { taken = s == t; likely = op == 0x14u; }
        else if (op == 5u || op == 0x15u) { taken = s != t; likely = op == 0x15u; }
        else if (op == 6u || op == 0x16u) { taken = s <= 0; likely = op == 0x16u; }
        else if (op == 7u || op == 0x17u) { taken = s > 0; likely = op == 0x17u; }
        else if (op == 0x11u && rs == 8u) { taken = (rt & 1u) ? fpu : !fpu; likely = (rt & 2u) != 0u; }
        else
            transfer = false;

        if (!transfer)
        {
            execute(rdram, ctx, runtime, w);
            pc += 4u;
            if (!ours(pc))
                break;
            continue;
        }
        if (link)
            SET_GPR_S32(ctx, link, static_cast<int32_t>(pc + 8u));
        if (taken || !likely)
            execute(rdram, ctx, runtime, static_cast<uint32_t>(peek(rdram, pc + 4u, 4)));
        const uint32_t next = taken ? target : pc + 8u;
        if (link && taken && !ours(next))
        {
            const uint32_t back = pc + 8u;
            if (!runtime->dispatchGuestBranch(rdram, ctx, next, pc, back, PS2Runtime::GuestBranchKind::DirectCall, "CHEAT"))
                return;
            pc = back;
            continue;
        }
        const bool backward = next <= pc;
        pc = next;
        if (!ours(pc))
            break;
        if (backward && runtime->eeCheckpointDue())
            break;
    }
    ctx->pc = pc;
}
}

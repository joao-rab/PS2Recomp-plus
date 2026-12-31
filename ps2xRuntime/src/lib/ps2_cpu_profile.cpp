// PS2X_CPU_PROFILE=1 (Windows): samples where the game thread is, about once a millisecond, and keeps
// logs/cpu_profile.txt up to date with the counts. Only offsets inside this program are written; names are
// looked up afterwards from its symbol table.
#include "ps2_cpu_stats.h"

#ifdef _WIN32
#include <windows.h>
#include <map>
#include <string>
#include <thread>

namespace ps2stats
{
    namespace
    {
        void sample(HANDLE target)
        {
            const auto base = reinterpret_cast<uint64_t>(GetModuleHandleW(nullptr));
            const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(base);
            const auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS64 *>(base + dos->e_lfanew);
            const IMAGE_SECTION_HEADER *section = IMAGE_FIRST_SECTION(nt);
            const uint64_t textBegin = base + section->VirtualAddress, textEnd = textBegin + section->Misc.VirtualSize;

            // key: module name ("" = this program, "jit" = generated code), offset, offset of the caller here
            struct Key
            {
                std::string module;
                uint64_t offset, caller;
                bool operator<(const Key &o) const
                {
                    if (offset != o.offset) return offset < o.offset;
                    if (caller != o.caller) return caller < o.caller;
                    return module < o.module;
                }
            };
            std::map<Key, uint64_t> counts[2]; // [heavy]
            uint64_t idle[2]{}, total[2]{};
            ULONG64 lastCycles = 0;
            uint32_t ticks = 0;
            CreateDirectoryA("logs", nullptr);
            timeBeginPeriod(1);
            for (;;)
            {
                Sleep(1);
                const int busyScene = heavy.load(std::memory_order_relaxed) ? 1 : 0;
                ULONG64 cycles = 0;
                if (!QueryThreadCycleTime(target, &cycles))
                    break;
                const ULONG64 used = cycles - lastCycles;
                lastCycles = cycles;
                ++total[busyScene];
                if (used < 200000u)
                    ++idle[busyScene];
                else if (SuspendThread(target) != DWORD(-1))
                {
                    // nothing here may allocate or lock: the thread can be holding the lock
                    CONTEXT context{};
                    context.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
                    uint64_t pc = 0, caller = 0;
                    if (GetThreadContext(target, &context))
                    {
                        pc = context.Rip;
                        if (pc < textBegin || pc >= textEnd)
                        {
                            uint64_t stack[256];
                            SIZE_T got = 0;
                            ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void *>(context.Rsp), stack, sizeof stack, &got);
                            for (SIZE_T i = 0; i < got / 8 && !caller; ++i)
                                if (stack[i] > textBegin && stack[i] < textEnd)
                                    caller = stack[i] - base;
                        }
                    }
                    ResumeThread(target);
                    Key key{"", 0, caller};
                    if (pc >= textBegin && pc < textEnd)
                        key.offset = pc - base;
                    else
                    {
                        HMODULE module = nullptr;
                        char path[MAX_PATH] = "";
                        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                               reinterpret_cast<const char *>(pc), &module) &&
                            GetModuleFileNameA(module, path, MAX_PATH))
                        {
                            const char *name = std::strrchr(path, '\\');
                            key.module = name ? name + 1 : path;
                            key.offset = pc - reinterpret_cast<uint64_t>(module);
                        }
                        else
                            key.module = "jit";
                        if (key.module == "jit")
                            key.offset = 0;
                    }
                    ++counts[busyScene][key];
                }
                if (++ticks < 3000u)
                    continue;
                ticks = 0;
                if (FILE *file = std::fopen("logs/cpu_profile.tmp", "w"))
                {
                    for (int h = 0; h < 2; ++h)
                    {
                        std::fprintf(file, "total %d %llu idle %llu\n", h, (unsigned long long)total[h], (unsigned long long)idle[h]);
                        for (const auto &[key, count] : counts[h])
                            std::fprintf(file, "%d %llu %llx %llx %s\n", h, (unsigned long long)count, (unsigned long long)key.offset,
                                         (unsigned long long)key.caller, key.module.empty() ? "." : key.module.c_str());
                    }
                    std::fclose(file);
                    MoveFileExA("logs/cpu_profile.tmp", "logs/cpu_profile.txt", MOVEFILE_REPLACE_EXISTING);
                }
            }
        }
    }

    void startProfiler()
    {
        const char *value = std::getenv("PS2X_CPU_PROFILE");
        if (!value || std::strcmp(value, "1") != 0)
            return;
        HANDLE self = nullptr;
        if (DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &self, 0, FALSE, DUPLICATE_SAME_ACCESS))
            std::thread(sample, self).detach();
    }
}
#else
namespace ps2stats { void startProfiler() {} }
#endif

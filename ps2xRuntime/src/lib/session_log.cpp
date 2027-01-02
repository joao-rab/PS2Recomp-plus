#include "session_log.h"
#include "host_clock.h"
#include "ps2_cpu_stats.h"

#include <algorithm>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#elif !defined(PLATFORM_VITA)
#include <csignal>
#include <sys/utsname.h>
#include <unistd.h>
#if defined(__GLIBC__)
#include <execinfo.h>
#endif
#endif
#if defined(__x86_64__) || defined(__i386__)
#include <cpuid.h>
#endif

namespace
{
    namespace fs = std::filesystem;
    using Clock = std::chrono::steady_clock;

    constexpr const char *kEnd = "[session] ended normally";
    constexpr int kOldLogs = 4;

    const std::atomic<uint32_t> *g_pc = nullptr, *g_ra = nullptr;
    const std::atomic<uint64_t> *g_vblanks = nullptr;
    bool g_open = false;
#if defined(_WIN32)
    wchar_t g_path[1024] = L""; // of the log, for the crash handler, which must not allocate
#endif

    // Frames since the last report. Written by the renderer's thread, taken by the window's.
    std::atomic<uint32_t> g_pictures{0}, g_skipped{0}, g_slowPictures{0};
    std::atomic<uint64_t> g_pictureNs[6]{};
    std::atomic<uint32_t> g_frames{0}, g_slow{0}, g_verySlow{0}, g_worstUs{0};
    std::atomic<bool> g_gap{true};

    bool endedNormally(const fs::path &log)
    {
        std::ifstream file(log, std::ios::binary | std::ios::ate);
        if (!file)
            return true;
        const auto size = static_cast<std::streamoff>(file.tellg());
        const std::streamoff length = std::min<std::streamoff>(size, 4096);
        std::string tail(static_cast<size_t>(length), '\0');
        file.seekg(size - length);
        file.read(tail.data(), length);
        return size == 0 || tail.find(kEnd) != std::string::npos;
    }

    fs::path numbered(int n) { return fs::path(ps2session::kFolder) / ("log-" + std::to_string(n) + ".txt"); }

    std::string processorName()
    {
#if defined(__x86_64__) || defined(__i386__)
        unsigned words[12]{};
        if (__get_cpuid_max(0x80000000u, nullptr) >= 0x80000004u)
        {
            for (unsigned i = 0; i < 3u; ++i)
                __get_cpuid(0x80000002u + i, &words[i * 4], &words[i * 4 + 1], &words[i * 4 + 2], &words[i * 4 + 3]);
            char text[sizeof(words) + 1]{};
            std::memcpy(text, words, sizeof(words));
            std::string name(text);
            const size_t first = name.find_first_not_of(' '), last = name.find_last_not_of(' ');
            if (first != std::string::npos)
                return name.substr(first, last - first + 1);
        }
#endif
        return "unknown";
    }

    bool hasAvx2()
    {
#if defined(__x86_64__) || defined(__i386__)
        unsigned a = 0, b = 0, c = 0, d = 0;
        return __get_cpuid_count(7, 0, &a, &b, &c, &d) && (b & (1u << 5)) != 0u;
#else
        return false;
#endif
    }

    void describePc()
    {
#if defined(_WIN32)
        using GetVersionFn = LONG(WINAPI *)(OSVERSIONINFOW *);
        OSVERSIONINFOW version{};
        version.dwOSVersionInfoSize = sizeof(version);
        if (HMODULE ntdll = GetModuleHandleW(L"ntdll.dll"))
            if (auto get = reinterpret_cast<GetVersionFn>(reinterpret_cast<void *>(GetProcAddress(ntdll, "RtlGetVersion"))))
                get(&version);
        // Windows 11 still calls itself 10.0; its builds start at 22000. Wine says so by a function of its own.
        const bool wine = GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "wine_get_version") != nullptr;
        std::fprintf(stderr, "System: Windows %lu build %lu%s\n",
                     version.dwMajorVersion == 10 && version.dwBuildNumber >= 22000 ? 11ul : static_cast<unsigned long>(version.dwMajorVersion),
                     static_cast<unsigned long>(version.dwBuildNumber), wine ? " (Wine)" : "");
        MEMORYSTATUSEX memory{};
        memory.dwLength = sizeof(memory);
        if (GlobalMemoryStatusEx(&memory))
            std::fprintf(stderr, "Memory: %.1f GB, %.1f GB free\n", double(memory.ullTotalPhys) / (1ull << 30), double(memory.ullAvailPhys) / (1ull << 30));
        SYSTEM_POWER_STATUS power{};
        if (GetSystemPowerStatus(&power) && power.ACLineStatus == 0)
            std::fprintf(stderr, "Power: on battery\n");
#elif !defined(PLATFORM_VITA)
        utsname name{};
        if (uname(&name) == 0)
            std::fprintf(stderr, "System: %s %s %s\n", name.sysname, name.release, name.machine);
        const long pages = sysconf(_SC_PHYS_PAGES), page = sysconf(_SC_PAGE_SIZE);
        if (pages > 0 && page > 0)
            std::fprintf(stderr, "Memory: %.1f GB\n", double(pages) * double(page) / (1ull << 30));
#endif
        std::fprintf(stderr, "Processor: %s, %u threads, AVX2 %s\n", processorName().c_str(), std::thread::hardware_concurrency(),
                     hasAvx2() ? "yes" : "no");
    }

#if defined(_WIN32)
    HANDLE g_crashFile = INVALID_HANDLE_VALUE;

    void crashWrite(const char *format, ...)
    {
        char text[512];
        va_list arguments;
        va_start(arguments, format);
        const int length = std::vsnprintf(text, sizeof(text), format, arguments);
        va_end(arguments);
        DWORD written = 0;
        WriteFile(g_crashFile, text, static_cast<DWORD>(std::clamp(length, 0, int(sizeof(text)) - 1)), &written, nullptr);
    }

    // "module.dll+0x1234", or what the address is when no module holds it
    void crashAddress(const char *what, uint64_t address)
    {
        HMODULE module = nullptr;
        char path[MAX_PATH] = "";
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<const char *>(address), &module) &&
            GetModuleFileNameA(module, path, MAX_PATH))
        {
            const char *name = std::strrchr(path, '\\');
            crashWrite("%s%s+0x%llx\r\n", what, name ? name + 1 : path,
                       static_cast<unsigned long long>(address - reinterpret_cast<uint64_t>(module)));
        }
        else
            crashWrite("%s0x%llx (generated code, or not code)\r\n", what, static_cast<unsigned long long>(address));
    }

    LONG WINAPI onCrash(EXCEPTION_POINTERS *info)
    {
        static std::atomic_flag once = ATOMIC_FLAG_INIT;
        if (once.test_and_set())
            return EXCEPTION_CONTINUE_SEARCH;
        if (g_path[0])
            g_crashFile = CreateFileW(g_path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, 0, nullptr);
        if (g_crashFile == INVALID_HANDLE_VALUE)
            g_crashFile = GetStdHandle(STD_ERROR_HANDLE);

        const EXCEPTION_RECORD &record = *info->ExceptionRecord;
        const DWORD code = record.ExceptionCode;
        const char *name = code == EXCEPTION_ACCESS_VIOLATION      ? "access violation"
                           : code == EXCEPTION_STACK_OVERFLOW      ? "stack overflow"
                           : code == EXCEPTION_ILLEGAL_INSTRUCTION ? "illegal instruction"
                           : code == EXCEPTION_INT_DIVIDE_BY_ZERO  ? "division by zero"
                           : code == EXCEPTION_IN_PAGE_ERROR       ? "a file or disk could not be read"
                                                                   : "exception";
        SYSTEMTIME now{};
        GetLocalTime(&now);
        crashWrite("\r\n[crash] %02d:%02d:%02d %s (0x%08lx), thread %lu\r\n", now.wHour, now.wMinute, now.wSecond, name,
                   static_cast<unsigned long>(code), static_cast<unsigned long>(GetCurrentThreadId()));
        crashAddress("[crash] at ", reinterpret_cast<uint64_t>(record.ExceptionAddress));
        if (code == EXCEPTION_ACCESS_VIOLATION && record.NumberParameters >= 2)
            crashWrite("[crash] %s address 0x%llx\r\n",
                       record.ExceptionInformation[0] == 1 ? "writing to" : record.ExceptionInformation[0] == 8 ? "running" : "reading",
                       static_cast<unsigned long long>(record.ExceptionInformation[1]));
        if (g_pc && g_ra && g_vblanks)
            crashWrite("[crash] game pc=0x%08x ra=0x%08x vblank=%llu\r\n", g_pc->load(std::memory_order_relaxed),
                       g_ra->load(std::memory_order_relaxed), static_cast<unsigned long long>(g_vblanks->load(std::memory_order_relaxed)));

        // From here on a damaged stack can fail again: the essential part is already in the file.
        CONTEXT context = *info->ContextRecord;
        for (int depth = 0; depth < 40 && context.Rip != 0; ++depth)
        {
            crashAddress("[crash]   ", context.Rip);
            DWORD64 base = 0;
            if (PRUNTIME_FUNCTION function = RtlLookupFunctionEntry(context.Rip, &base, nullptr))
            {
                void *handler = nullptr;
                DWORD64 frame = 0;
                RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, context.Rip, function, &context, &handler, &frame, nullptr);
            }
            else
            {
                DWORD64 back = 0;
                SIZE_T got = 0;
                if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void *>(context.Rsp), &back, sizeof(back), &got) || got != sizeof(back))
                    break;
                context.Rip = back;
                context.Rsp += sizeof(back);
            }
        }
        FlushFileBuffers(g_crashFile);
        return EXCEPTION_CONTINUE_SEARCH;
    }
#elif !defined(PLATFORM_VITA) && !defined(__ANDROID__)
    void onSignal(int signal, siginfo_t *info, void *)
    {
        char text[256];
        const int length = std::snprintf(text, sizeof(text), "\n[crash] signal %d, address %p, game pc=0x%08x ra=0x%08x vblank=%llu\n", signal,
                                         info ? info->si_addr : nullptr, g_pc ? g_pc->load(std::memory_order_relaxed) : 0u,
                                         g_ra ? g_ra->load(std::memory_order_relaxed) : 0u,
                                         g_vblanks ? static_cast<unsigned long long>(g_vblanks->load(std::memory_order_relaxed)) : 0ull);
        if (write(STDERR_FILENO, text, static_cast<size_t>(std::clamp(length, 0, int(sizeof(text)) - 1))) < 0) {}
#if defined(__GLIBC__)
        void *frames[40];
        backtrace_symbols_fd(frames, backtrace(frames, 40), STDERR_FILENO);
#endif
        std::signal(signal, SIG_DFL);
        raise(signal);
    }
#endif
}

void ps2session::line(const char *format, ...)
{
    char text[1024];
    const std::time_t now = std::time(nullptr);
    size_t used = 0;
    if (const std::tm *local = std::localtime(&now))
        used = std::strftime(text, sizeof(text), "%H:%M:%S ", local);
    va_list arguments;
    va_start(arguments, format);
    std::vsnprintf(text + used, sizeof(text) - used - 1u, format, arguments);
    va_end(arguments);
    std::strcat(text, "\n");
    std::fputs(text, stderr);
}

void ps2session::begin(const std::string &program)
{
    std::error_code error;
    const fs::path folder(kFolder), current = folder / "log.txt";
    fs::create_directories(folder, error);
    const bool complete = endedNormally(current);
    if (fs::exists(current, error))
    {
        fs::remove(numbered(kOldLogs), error);
        for (int n = kOldLogs - 1; n >= 1; --n)
            fs::rename(numbered(n), numbered(n + 1), error);
        fs::rename(current, numbered(1), error);
    }
    // Both append, or each would write over what the other has written.
    const std::string path = current.string();
    if (!std::freopen(path.c_str(), "w", stdout) || !std::freopen(path.c_str(), "a", stdout) || !std::freopen(path.c_str(), "a", stderr))
        return;
    std::setvbuf(stdout, nullptr, _IONBF, 0); // whatever was printed before a crash has to be in the file
    std::setvbuf(stderr, nullptr, _IONBF, 0);
    g_open = true;
#if defined(_WIN32)
    GetFullPathNameW(current.c_str(), DWORD(std::size(g_path)), g_path, nullptr);
#endif

    char date[40] = "";
    const std::time_t now = std::time(nullptr);
    if (const std::tm *local = std::localtime(&now))
        std::strftime(date, sizeof(date), "%Y-%m-%d %H:%M:%S", local);
    std::fprintf(stderr, "%s, session of %s\nRuntime built %s %s\n", program.c_str(), date, __DATE__, __TIME__);
    describePc();
    if (!complete)
        std::fprintf(stderr, "[session] The session before this one crashed, froze or was killed: see log-1.txt\n");
}

void ps2session::end()
{
    if (g_open)
        line("%s", kEnd);
}

void ps2session::installCrashHandler()
{
#if defined(_WIN32)
    SetUnhandledExceptionFilter(onCrash);
    protectThread();
#elif !defined(PLATFORM_VITA) && !defined(__ANDROID__)
    struct sigaction action{};
    action.sa_sigaction = onSignal;
    action.sa_flags = SA_SIGINFO;
    for (const int signal : {SIGSEGV, SIGBUS, SIGILL, SIGFPE})
        sigaction(signal, &action, nullptr);
#endif
}

void ps2session::protectThread()
{
#if defined(_WIN32)
    ULONG bytes = 64u * 1024u; // kept free for the handler after a stack overflow
    SetThreadStackGuarantee(&bytes);
#endif
}

void ps2session::watchGame(const std::atomic<uint32_t> *pc, const std::atomic<uint32_t> *ra, const std::atomic<uint64_t> *vblanks)
{
    g_pc = pc;
    g_ra = ra;
    g_vblanks = vblanks;
}

void ps2session::writeGameState()
{
    if (g_pc && g_ra && g_vblanks)
        std::fprintf(stderr, "[game] pc=0x%08x ra=0x%08x vblank=%llu\n", g_pc->load(std::memory_order_relaxed),
                     g_ra->load(std::memory_order_relaxed), static_cast<unsigned long long>(g_vblanks->load(std::memory_order_relaxed)));
}

void ps2session::gap() { g_gap.store(true, std::memory_order_relaxed); }

void ps2session::presented()
{
    static Clock::time_point last;
    static uint32_t count = 0;
    const auto now = Clock::now();
    const auto took = std::chrono::duration_cast<std::chrono::microseconds>(now - last).count();
    last = now;
    if ((++count & 63u) == 0u) // a system call: not for every frame
        ps2stats::gsCpuNs = ps2stats::threadCpuNs();
    if (g_gap.exchange(false, std::memory_order_relaxed))
        return;
    g_frames.fetch_add(1, std::memory_order_relaxed);
    const auto us = static_cast<uint32_t>(std::min<long long>(took, 60000000ll));
    if (us > 25000u)
        g_slow.fetch_add(1, std::memory_order_relaxed);
    if (us > 50000u)
        g_verySlow.fetch_add(1, std::memory_order_relaxed);
    uint32_t worst = g_worstUs.load(std::memory_order_relaxed);
    while (us > worst && !g_worstUs.compare_exchange_weak(worst, us, std::memory_order_relaxed)) {}
    static unsigned told = 0;
    if (us > 100000u && told < 40u)
    {
        ++told;
        line("[perf] %u ms without a new picture%s", us / 1000u, told == 40u ? " (the next ones are only counted)" : "");
    }
}

void ps2session::presenting(const PictureTimes &times)
{
    const std::chrono::nanoseconds parts[] = {times.place, times.gpu, times.image, times.screen, times.draw, times.give};
    g_pictures.fetch_add(1, std::memory_order_relaxed);
    for (unsigned i = 0; i < 6u; ++i)
        g_pictureNs[i].fetch_add(static_cast<uint64_t>(parts[i].count()), std::memory_order_relaxed);
    if (times.place + times.draw + times.give <= std::chrono::milliseconds(4))
        return;
    g_slowPictures.fetch_add(1, std::memory_order_relaxed);
    // A run of them is worth a line of its own: a session may be shorter than the minute's summary.
    static unsigned run = 0, told = 0;
    static Clock::time_point last;
    const auto now = Clock::now();
    run = now - last < std::chrono::milliseconds(100) ? run + 1u : 1u;
    last = now;
    if (run == 30u && told < 20u)
    {
        ++told;
        const auto ms = [&](unsigned i) { return double(parts[i].count()) / 1e6; };
        line("[perf] pictures are slow to reach the window: wait %.1f ms (card %.1f, image %.1f, screen %.1f), drawing %.1f, system %.1f",
             ms(0), ms(1), ms(2), ms(3), ms(4), ms(5));
    }
}

namespace
{
    std::atomic<bool> g_graphicsLost{false};
}

void ps2session::graphicsLost()
{
    if (!g_graphicsLost.exchange(true))
        line("[vulkan-gs] The graphics card stopped answering (VK_ERROR_DEVICE_LOST): nothing more can be drawn");
}

bool ps2session::graphicsAreLost() { return g_graphicsLost.load(std::memory_order_relaxed); }

void ps2session::pictureSkipped() { g_skipped.fetch_add(1, std::memory_order_relaxed); }

void ps2session::poll(bool paused, uint64_t audioUnderruns)
{
    static auto last = Clock::now();
    static double playing = 0.0;
    static uint64_t underruns = 0, game = 0, graphics = 0, gs = 0;
    static uint64_t vblanksSeen = 0;
    static double stillFor = 0.0;
    static bool frozen = false;

    if (!g_vblanks)
        return;
    const auto now = Clock::now();
    const double step = std::chrono::duration<double>(now - last).count();
    last = now;
    const uint64_t vblanks = g_vblanks->load(std::memory_order_relaxed);
    if (paused)
    {
        gap();
        stillFor = 0.0;
        return;
    }

    if (vblanks != vblanksSeen)
    {
        if (frozen)
            line("[freeze] the game goes on after %.0f s", stillFor);
        vblanksSeen = vblanks;
        stillFor = 0.0;
        frozen = false;
    }
    else if ((stillFor += std::min(step, 1.0)) > 10.0 && !frozen)
    {
        frozen = true;
        line("[freeze] the game has stood still for 10 s");
        writeGameState();
    }

    playing += step;
    if (playing < 60.0)
        return;
    const uint32_t frames = g_frames.exchange(0), slow = g_slow.exchange(0), verySlow = g_verySlow.exchange(0), worst = g_worstUs.exchange(0);
    const auto perFrame = [&](const std::atomic<uint64_t> &total, uint64_t &previous)
    {
        const uint64_t value = total.load(std::memory_order_relaxed);
        const double ms = frames ? double(value - previous) / double(frames) / 1e6 : 0.0;
        previous = value;
        return ms;
    };
    const double gameMs = perFrame(ps2stats::gameCpuNs, game), graphicsMs = perFrame(ps2stats::graphicsCpuNs, graphics),
                 gsMs = perFrame(ps2stats::gsCpuNs, gs);
    // The minute's average hides short trouble, so the slow frames are counted too.
    line("[perf] last minute: %.1f fps of %u, speed %u%%, longest frame %.0f ms, %u over 25 ms, %u over 50 ms; "
         "processor per frame: game %.1f, vu1 thread %.1f, renderer %.1f ms; sound gaps %llu",
         double(frames) / playing, hostclock::frameRate(), hostclock::speedPercent(), double(worst) / 1000.0, slow, verySlow, gameMs, graphicsMs,
         gsMs, static_cast<unsigned long long>(audioUnderruns - underruns));
    const uint32_t pictures = g_pictures.exchange(0), skipped = g_skipped.exchange(0), slowPictures = g_slowPictures.exchange(0);
    double part[6];
    for (unsigned i = 0; i < 6u; ++i)
        part[i] = double(g_pictureNs[i].exchange(0)) / double(std::max(pictures, 1u)) / 1e6;
    if (pictures)
        line("[perf] window: %u pictures, %u left out, %u over 4 ms; per picture: wait %.1f ms (card %.1f, image %.1f, screen %.1f), "
             "drawing %.1f, system %.1f", pictures, skipped, slowPictures, part[0], part[1], part[2], part[3], part[4], part[5]);
    underruns = audioUnderruns;
    playing = 0.0;
}

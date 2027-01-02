#include "host/host_menu.h"
#include "ps2_cpu_stats.h"
#include "session_log.h"
#include "host/host_overlay.h"
#include "runtime/ps2_cheats.h"
#include "host/host_shortcuts.h"
#include "runtime/savestate.h"
#include "ps2x/iop/state_archive.h"
#include "ps2_runtime.h"
#include "ps2_log.h"
#include "ps2_stubs.h"
#include "ps2_syscalls.h"
#include "game_overrides.h"
#include "games_database.h"
#include "Kernel/Stubs/MemoryCard.h"
#include "ps2_runtime_macros.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/gs/gs_cpu_backend.h"
#include "runtime/ee_scheduler.h"
#include "Kernel/EeSchedulerClock.h"
#include "ThreadNaming.h"
#include "Kernel/Stubs/Audio.h"
#include "host/sdl_host.h"
#include "host_clock.h"
#include "Kernel/Stubs/CD.h"
#include "Kernel/Stubs/GS.h"
#include "Kernel/Stubs/MPEG.h"
#include "Kernel/Syscalls/System.h"
#include "ps2_host_backend.h"
#include "ps2_iop_host.h"
#include "ps2_audio_stream.h"
#include "ps2x/iop/iop_subsystem.h"

#include <iostream>
#include <stdexcept>
#include <fstream>
#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <chrono>
#include <charconv>
#include <string_view>
#include "runtime/gs/gs_trace.h"
#include <atomic>
#include <cstdio>
#include <ctime>
#include <cinttypes>
#include <cstdlib>
#include <thread>
#include <unordered_map>
#include <sstream>

namespace ps2_stubs
{
    void resetSifState();
}

#define ELF_MAGIC 0x464C457F // "\x7FELF" in little endian
#define ET_EXEC 2            // Executable file
#define EM_MIPS 8            // MIPS architecture
#define PT_LOAD 1            // Loadable segment

static constexpr int FB_WIDTH = 640;
static constexpr int FB_HEIGHT = 512;
static constexpr int DEFAULT_DISPLAY_HEIGHT = 448;
static constexpr uint32_t DEFAULT_FB_SIZE = FB_WIDTH * FB_HEIGHT * 4;
static constexpr uint32_t DEFAULT_FB_ADDR = (PS2_RAM_SIZE - DEFAULT_FB_SIZE - 0x10000u);
#if defined(PLATFORM_VITA)
static constexpr int HOST_WINDOW_WIDTH = 960;
static constexpr int HOST_WINDOW_HEIGHT = 544;
#else
static constexpr int HOST_WINDOW_WIDTH = FB_WIDTH;
static constexpr int HOST_WINDOW_HEIGHT = DEFAULT_DISPLAY_HEIGHT;
#endif
struct ElfHeader
{
    uint32_t magic;
    uint8_t elf_class;
    uint8_t endianness;
    uint8_t version;
    uint8_t os_abi;
    uint8_t abi_version;
    uint8_t padding[7];
    uint16_t type;
    uint16_t machine;
    uint32_t version2;
    uint32_t entry;
    uint32_t phoff;
    uint32_t shoff;
    uint32_t flags;
    uint16_t ehsize;
    uint16_t phentsize;
    uint16_t phnum;
    uint16_t shentsize;
    uint16_t shnum;
    uint16_t shstrndx;
};

struct ProgramHeader
{
    uint32_t type;
    uint32_t offset;
    uint32_t vaddr;
    uint32_t paddr;
    uint32_t filesz;
    uint32_t memsz;
    uint32_t flags;
    uint32_t align;
};

namespace
{
    constexpr uint32_t kGuestHeapDefaultBase = 0x00100000u;
    constexpr uint32_t kGuestHeapDefaultAlignment = 16u;
    constexpr uint32_t kGuestHeapSafetyPad = 0x1000u;

    constexpr uint32_t COP0_CAUSE_EXCCODE_MASK = 0x0000007Cu;
    constexpr uint32_t COP0_CAUSE_BD = 0x80000000u;
    constexpr uint32_t COP0_STATUS_EXL = 0x00000002u;
    constexpr uint32_t COP0_STATUS_BEV = 0x00400000u;
    constexpr uint32_t EXCEPTION_VECTOR_GENERAL = 0x80000080u;
    constexpr uint32_t EXCEPTION_VECTOR_TLB_REFILL = 0x80000000u;
    constexpr uint32_t EXCEPTION_VECTOR_BOOT = 0xBFC00200u;

    struct DispatchHistory
    {
        std::array<uint32_t, 64> pcs{};
        uint32_t next = 0u;
        bool wrapped = false;
    };

    thread_local DispatchHistory g_dispatchHistory;

    std::optional<uint32_t> computeElfCrc32(std::ifstream &file)
    {
        file.clear();
        file.seekg(0, std::ios::beg);
        if (!file)
            return std::nullopt;

        static const std::array<uint32_t, 256> table = []
        {
            std::array<uint32_t, 256> values{};
            for (uint32_t i = 0; i < values.size(); ++i)
            {
                uint32_t value = i;
                for (uint32_t bit = 0; bit < 8; ++bit)
                {
                    value = (value & 1u) ? (0xEDB88320u ^ (value >> 1u)) : (value >> 1u);
                }
                values[i] = value;
            }
            return values;
        }();

        uint32_t crc = 0xFFFFFFFFu;
        std::array<uint8_t, 16 * 1024> buffer{};
        while (file.good())
        {
            file.read(reinterpret_cast<char *>(buffer.data()), static_cast<std::streamsize>(buffer.size()));
            const std::streamsize count = file.gcount();
            for (std::streamsize i = 0; i < count; ++i)
            {
                crc = table[(crc ^ buffer[static_cast<size_t>(i)]) & 0xFFu] ^ (crc >> 8u);
            }
        }
        if (file.bad() || !file.eof())
            return std::nullopt;
        return ~crc;
    }

    std::string makeGameStorageKey(const ps2x::iop::GameIdentity &identity)
    {
        std::string serial = normalizeDiscSerial(identity.elfName);
        if (!serial.empty())
            return serial;
        if (!identity.crc32)
            return {};

        char key[sizeof("ELF-00000000-00000000")];
        std::snprintf(key, sizeof(key), "ELF-%08" PRIX32 "-%08" PRIX32,
                      *identity.crc32, identity.entryPoint);
        return key;
    }

    void pushDispatchPc(uint32_t pc)
    {
        DispatchHistory &h = g_dispatchHistory;
        h.pcs[h.next] = pc;
        h.next = (h.next + 1u) % static_cast<uint32_t>(h.pcs.size());
        if (h.next == 0u)
        {
            h.wrapped = true;
        }
    }

    std::string formatDispatchHistory()
    {
        const DispatchHistory &h = g_dispatchHistory;
        const uint32_t count = h.wrapped ? static_cast<uint32_t>(h.pcs.size()) : h.next;
        if (count == 0u)
        {
            return "(empty)";
        }

        std::ostringstream oss;
        bool first = true;
        for (uint32_t i = 0u; i < count; ++i)
        {
            const uint32_t idx = (h.next + h.pcs.size() - count + i) % static_cast<uint32_t>(h.pcs.size());
            if (!first)
            {
                oss << " -> ";
            }
            first = false;
            oss << "0x" << std::hex << h.pcs[idx];
        }
        return oss.str();
    }

    uint32_t selectExceptionVector(const R5900Context *ctx, bool tlbRefill)
    {
        if (ctx->cop0_status & COP0_STATUS_BEV)
        {
            return EXCEPTION_VECTOR_BOOT;
        }
        return tlbRefill ? EXCEPTION_VECTOR_TLB_REFILL : EXCEPTION_VECTOR_GENERAL;
    }

    void seedVu0IdleSuccess(R5900Context *ctx)
    {
        if (!ctx)
        {
            return;
        }

        ctx->vu0_clip_flags = 0;
        ctx->vu0_clip_flags2 = 0;
        ctx->vu0_mac_flags = 0;
        ctx->vu0_status = 0;
        ctx->vu0_q = 1.0f;
        ctx->vu0_r = _mm_castsi128_ps(_mm_set1_epi32(0x3F800000));
        ctx->vu0_vpu_stat = 0;
        ctx->vu0_vpu_stat2 = 0;
    }

    void copyVu0ContextToState(const R5900Context *ctx, VU1State &state)
    {
        // vf, vi and acc are written in full below; only what comes after them needs clearing.
        std::memset(&state.q, 0, sizeof(state) - offsetof(VU1State, q));

        for (uint32_t i = 0; i < 32u; ++i)
        {
            _mm_storeu_ps(state.vf[i], ctx->vu0_vf[i]);
        }
        for (uint32_t i = 0; i < 16u; ++i)
        {
            state.vi[i] = static_cast<int16_t>(ctx->vi[i]);
        }

        _mm_storeu_ps(state.acc, ctx->vu0_acc);
        state.q = ctx->vu0_q;
        state.p = ctx->vu0_p;
        state.i = ctx->vu0_i;
        alignas(16) uint32_t rWords[4]{};
        _mm_storeu_si128(reinterpret_cast<__m128i *>(rWords), _mm_castps_si128(ctx->vu0_r));
        state.r = 0x3F800000u | (rWords[0] & 0x007FFFFFu);
        state.pc = ctx->vu0_pc;
        state.mac = ctx->vu0_mac_flags;
        state.clip = ctx->vu0_clip_flags;
        state.status = ctx->vu0_status;
        state.itop = ctx->vu0_itop;
        state.dBitEnabled = (ctx->vu0_fbrst & (1u << 2)) != 0u;
        state.tBitEnabled = (ctx->vu0_fbrst & (1u << 3)) != 0u;

        state.vf[0][0] = 0.0f;
        state.vf[0][1] = 0.0f;
        state.vf[0][2] = 0.0f;
        state.vf[0][3] = 1.0f;
        state.vi[0] = 0;
    }

    void copyVu0StateToContext(const VU1State &state, R5900Context *ctx)
    {
        for (uint32_t i = 0; i < 32u; ++i)
        {
            ctx->vu0_vf[i] = _mm_loadu_ps(state.vf[i]);
        }
        for (uint32_t i = 0; i < 16u; ++i)
        {
            ctx->vi[i] = static_cast<uint16_t>(state.vi[i]);
        }

        ctx->vu0_acc = _mm_loadu_ps(state.acc);
        ctx->vu0_q = state.q;
        ctx->vu0_p = state.p;
        ctx->vu0_i = state.i;
        ctx->vu0_r = _mm_castsi128_ps(_mm_set1_epi32(static_cast<int32_t>(state.r)));
        ctx->vu0_mac_flags = state.mac;
        ctx->vu0_clip_flags = state.clip;
        ctx->vu0_clip_flags2 = state.clip;
        ctx->vu0_status = static_cast<uint16_t>(state.status);
        ctx->vu0_itop = state.itop;
        ctx->vu0_pc = state.pc;
        ctx->vu0_tpc = state.pc;
        ctx->vu0_vpu_stat = (ctx->vu0_vpu_stat & 0xFF00u) | (state.stoppedByD ? (1u << 1) : 0u) | (state.stoppedByT ? (1u << 2) : 0u);
        ctx->vu0_vpu_stat2 = 0;

        ctx->vu0_vf[0] = _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f);
        ctx->vi[0] = 0;
    }

    void raiseCop0Exception(R5900Context *ctx, uint32_t exceptionCode, bool tlbRefill = false)
    {
        if (ctx->in_delay_slot)
        {
            ctx->cop0_epc = ctx->branch_pc;
            ctx->cop0_cause = (ctx->cop0_cause & ~COP0_CAUSE_EXCCODE_MASK) |
                              ((exceptionCode << 2) & COP0_CAUSE_EXCCODE_MASK) |
                              COP0_CAUSE_BD;
        }
        else
        {
            ctx->cop0_epc = ctx->pc;
            ctx->cop0_cause = (ctx->cop0_cause & ~(COP0_CAUSE_EXCCODE_MASK | COP0_CAUSE_BD)) |
                              ((exceptionCode << 2) & COP0_CAUSE_EXCCODE_MASK);
        }

        ctx->cop0_status |= COP0_STATUS_EXL;
        ctx->pc = selectExceptionVector(ctx, tlbRefill);
        ctx->in_delay_slot = false;
    }

    std::filesystem::path normalizeAbsolutePath(const std::filesystem::path &path)
    {
        if (path.empty())
        {
            return {};
        }

#if defined(PLATFORM_VITA)
        const std::string generic = path.generic_string();
        const std::size_t colon = generic.find(':');
        if (colon != std::string::npos && colon != 0u)
        {
            const std::size_t slash = generic.find_first_of("/\\");
            if (slash == std::string::npos || colon < slash)
            {
                return path.lexically_normal();
            }
        }
#endif

        std::error_code ec;
        const std::filesystem::path absolute = std::filesystem::absolute(path, ec);
        if (ec)
        {
            return path.lexically_normal();
        }
        return absolute.lexically_normal();
    }

    PS2Runtime::IoPaths &runtimeIoPaths()
    {
        static PS2Runtime::IoPaths paths = []()
        {
            PS2Runtime::IoPaths defaults;
            std::error_code ec;
            const std::filesystem::path cwd = std::filesystem::current_path(ec);
            defaults.elfDirectory = ec ? std::filesystem::path(".") : cwd.lexically_normal();
            defaults.hostRoot = defaults.elfDirectory;
            defaults.cdRoot = defaults.elfDirectory;
            defaults.mcRoot = defaults.elfDirectory / "mc0";
            return defaults;
        }();

        return paths;
    }

    std::string readGuestPrintableString(const uint8_t *rdram, uint32_t addr, size_t maxLen)
    {
        std::string out;
        if (!rdram || maxLen == 0)
        {
            return out;
        }

        out.reserve(std::min<size_t>(maxLen, 64));
        for (size_t i = 0; i < maxLen; ++i)
        {
            const char ch = static_cast<char>(rdram[(addr + static_cast<uint32_t>(i)) & PS2_RAM_MASK]);
            if (ch == '\0')
            {
                break;
            }
            if (ch >= 0x20 && ch < 0x7F)
            {
                out.push_back(ch);
            }
            else
            {
                out.push_back('.');
            }
        }
        return out;
    }
}

static void UploadFrame(Texture2D &tex, PS2Runtime *rt, uint32_t &outWidth, uint32_t &outHeight)
{
    static uint64_t s_lastPresentationTick = std::numeric_limits<uint64_t>::max();
    static bool s_hasLatchedInitialFrame = false;
    static uint32_t s_lastDisplayFbp = std::numeric_limits<uint32_t>::max();
    static uint32_t s_lastSourceFbp = std::numeric_limits<uint32_t>::max();
    static bool s_lastPreferred = false;
    static uint32_t s_lastWidth = 0u;
    static uint32_t s_lastHeight = 0u;
    static bool s_hasUploadedFrame = false;
    static std::vector<uint8_t> s_scratch;
    static std::vector<uint8_t> s_uploadBuffer(DEFAULT_FB_SIZE, 0u);

    if (rt->gs().usesVulkanRenderer())
    {
        uint32_t width = 0u, height = 0u;
        if (rt->gs().copyLatchedHostPresentationFrame(s_scratch, width, height))
        {
            if (width != static_cast<uint32_t>(tex.width) || height != static_cast<uint32_t>(tex.height))
            {
                Image image{ s_scratch.data(), static_cast<int>(width), static_cast<int>(height),
                             1, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8 };
                const Texture2D next = LoadTextureFromImage(image);
                if (next.id != 0u)
                {
                    UnloadTexture(tex);
                    tex = next;
                }
            }
            else
                UpdateTexture(tex, s_scratch.data());
        }
        outWidth = static_cast<uint32_t>(tex.width);
        outHeight = static_cast<uint32_t>(tex.height);
        return;
    }

    const uint64_t currentTick = rt->memory().gs().vsyncTick.load(std::memory_order_acquire);
    // PS2X_PERF_LOG=1 prints guest vblanks/s against host frames/s every 5 s, so a
    // scripted run's log shows where the game drops below full speed. The same line counts
    // all-black frames latched for display (a black flash a player reports is one of these)
    // and the host audio ring's underruns and latency drops (audible as skips or crackle).
    static const bool s_perfLog = std::getenv("PS2X_PERF_LOG") != nullptr;
    static uint32_t s_blackFrames = 0u;
    static uint64_t s_lastBlackTick = 0u;
    static uint32_t s_lastBlackDisplayFbp = 0u;
    static uint32_t s_lastBlackSourceFbp = 0u;
    {
        if (s_perfLog)
        {
            static auto s_lastReport = std::chrono::steady_clock::now();
            static uint64_t s_lastTick = currentTick;
            static uint32_t s_hostFrames = 0u;
            static uint64_t s_lastUnderruns = 0u;
            static uint64_t s_lastAudioDrops = 0u;
            static uint64_t s_lastPushed = 0u;
            ++s_hostFrames;
            const auto now = std::chrono::steady_clock::now();
            const double elapsed = std::chrono::duration<double>(now - s_lastReport).count();
            if (elapsed >= 5.0)
            {
                const uint64_t underruns = spu2AudioUnderruns();
                const uint64_t audioDrops = spu2AudioLatencyDroppedFrames();
                const uint64_t pushed = spu2AudioPushedFrames();
                std::fprintf(stderr,
                             "[perf] vsync=%llu guest_vps=%.1f host_fps=%.1f black_frames=%u last_black(tick=%llu dispfbp=0x%x srcfbp=0x%x) audio_rate=%.0f audio_underruns=+%llu audio_dropped_frames=+%llu\n",
                             static_cast<unsigned long long>(currentTick),
                             static_cast<double>(currentTick >= s_lastTick ? currentTick - s_lastTick : 0u) / elapsed,
                             static_cast<double>(s_hostFrames) / elapsed,
                             s_blackFrames,
                             static_cast<unsigned long long>(s_lastBlackTick),
                             s_lastBlackDisplayFbp,
                             s_lastBlackSourceFbp,
                             static_cast<double>(pushed - s_lastPushed) / elapsed,
                             static_cast<unsigned long long>(underruns - s_lastUnderruns),
                             static_cast<unsigned long long>(audioDrops - s_lastAudioDrops));
                s_lastReport = now;
                s_lastTick = currentTick;
                s_hostFrames = 0u;
                s_blackFrames = 0u;
                s_lastUnderruns = underruns;
                s_lastAudioDrops = audioDrops;
                s_lastPushed = pushed;
            }
        }
    }
    const bool needsLatch = !s_hasLatchedInitialFrame || currentTick != s_lastPresentationTick;
    if (needsLatch)
    {
        rt->gs().latchHostPresentationFrame();
        s_lastPresentationTick = currentTick;
        s_hasLatchedInitialFrame = true;
    }
    else if (s_hasUploadedFrame)
    {
        outWidth = (s_lastWidth != 0u) ? s_lastWidth : FB_WIDTH;
        outHeight = (s_lastHeight != 0u) ? s_lastHeight : DEFAULT_DISPLAY_HEIGHT;
        return;
    }

    s_scratch.clear();
    uint32_t width = 0u;
    uint32_t height = 0u;
    uint32_t displayFbp = 0u;
    uint32_t sourceFbp = 0u;
    bool usedPreferredDisplaySource = false;
    if (!rt->gs().copyLatchedHostPresentationFrame(s_scratch,
                                                   width,
                                                   height,
                                                   &displayFbp,
                                                   &sourceFbp,
                                                   &usedPreferredDisplaySource))
    {
        Image blank = GenImageColor(FB_WIDTH, FB_HEIGHT, MAGENTA);
        UpdateTexture(tex, blank.data);
        UnloadImage(blank);
        outWidth = FB_WIDTH;
        outHeight = DEFAULT_DISPLAY_HEIGHT;
        s_lastWidth = outWidth;
        s_lastHeight = outHeight;
        s_hasUploadedFrame = true;
        return;
    }

    if (s_perfLog && needsLatch && !s_scratch.empty() && width != 0u && height != 0u)
    {
        bool allBlack = true;
        const size_t rowBytes = static_cast<size_t>(width) * 4u;
        for (uint32_t y = 0; y < height && allBlack; ++y)
        {
            const uint8_t *row = s_scratch.data() + static_cast<size_t>(y) * rowBytes;
            if (static_cast<size_t>(y) * rowBytes + rowBytes > s_scratch.size())
                break;
            for (uint32_t x = 0; x < width; ++x)
            {
                if (row[x * 4u] != 0u || row[x * 4u + 1u] != 0u || row[x * 4u + 2u] != 0u)
                {
                    allBlack = false;
                    break;
                }
            }
        }
        if (allBlack)
        {
            ++s_blackFrames;
            s_lastBlackTick = currentTick;
            s_lastBlackDisplayFbp = displayFbp;
            s_lastBlackSourceFbp = sourceFbp;
        }
    }

    PS2_IF_AGRESSIVE_LOGS({
        static uint32_t s_uploadDebugCount = 0u;
        if (s_uploadDebugCount < 128u ||
            displayFbp != s_lastDisplayFbp ||
            sourceFbp != s_lastSourceFbp ||
            usedPreferredDisplaySource != s_lastPreferred ||
            width != s_lastWidth ||
            height != s_lastHeight)
        {
            std::cout << "[frame:upload] idx=" << s_uploadDebugCount
                      << " tick=" << currentTick
                      << " displayFbp=" << displayFbp
                      << " sourceFbp=" << sourceFbp
                      << " size=" << width << "x" << height
                      << " preferred=" << static_cast<uint32_t>(usedPreferredDisplaySource ? 1u : 0u)
                      << std::endl;
        }
        ++s_uploadDebugCount;
    });
    s_lastDisplayFbp = displayFbp;
    s_lastSourceFbp = sourceFbp;
    s_lastPreferred = usedPreferredDisplaySource;
    s_lastWidth = width;
    s_lastHeight = height;

    std::fill(s_uploadBuffer.begin(), s_uploadBuffer.end(), 0u);
    if (!s_scratch.empty() && width != 0u && height != 0u)
    {
        const uint32_t copyWidth = std::min<uint32_t>(width, FB_WIDTH);
        const uint32_t copyHeight = std::min<uint32_t>(height, FB_HEIGHT);
        const size_t srcRowBytes = static_cast<size_t>(width) * 4u;
        const size_t dstRowBytes = static_cast<size_t>(FB_WIDTH) * 4u;
        const size_t copyRowBytes = static_cast<size_t>(copyWidth) * 4u;
        for (uint32_t y = 0; y < copyHeight; ++y)
        {
            const size_t srcOffset = static_cast<size_t>(y) * srcRowBytes;
            const size_t dstOffset = static_cast<size_t>(y) * dstRowBytes;
            if (srcOffset + copyRowBytes > s_scratch.size() ||
                dstOffset + copyRowBytes > s_uploadBuffer.size())
            {
                break;
            }
            std::memcpy(s_uploadBuffer.data() + dstOffset, s_scratch.data() + srcOffset, copyRowBytes);
        }
    }

    UpdateTexture(tex, s_uploadBuffer.data());
    outWidth = width;
    outHeight = height;
    s_hasUploadedFrame = true;
}

PS2Runtime::PS2Runtime()
{
    m_iopHost = std::make_unique<PS2IopHostAdapter>(*this);
    m_iopSubsystem = std::make_unique<ps2x::iop::IopSubsystem>(*m_iopHost);

    m_eeScheduler = std::make_unique<EeScheduler>(*this);
    m_saveStates = std::make_unique<SaveStateManager>(*this);

    // Assign rather than memset: R5900Context's constructor zeroes itself and
    // then applies the COP0 reset values, which a memset here would discard.
    m_cpuContext = R5900Context{};

    // R0 is always zero in MIPS
    m_cpuContext.r[0] = _mm_set1_epi32(0);
    m_cpuContext.vu0_vf[0] = _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f);
    m_cpuContext.vu0_q = 1.0f;
    m_cpuContext.vu0_r = _mm_castsi128_ps(_mm_set1_epi32(0x3F800000));

    // Stack pointer (SP) and global pointer (GP) will be set by the loaded ELF

    m_loadedModules.clear();
    m_guestHeapBlocks.clear();
    m_guestHeapBase = kGuestHeapDefaultBase;
    m_guestHeapEnd = kGuestHeapDefaultBase;
    m_guestHeapLimit = m_guestMemoryLayout.heapCeiling;
    m_guestHeapSuggestedBase = kGuestHeapDefaultBase;
    m_guestHeapConfigured = false;
    m_asyncCallbackStackFloor = m_guestMemoryLayout.callbackStackFloor;
    m_asyncCallbackStackTop = PS2_RAM_SIZE;
}

void PS2Runtime::setDebugUiCallbacks(DebugUiCallback initCallback,
                                     DebugUiCallback drawCallback,
                                     DebugUiCallback shutdownCallback,
                                     void *userData)
{
    if (m_debugUiInitialized && m_debugUiShutdownCallback)
    {
        m_debugUiShutdownCallback(*this, m_debugUiUserData);
        m_debugUiInitialized = false;
    }

    m_debugUiInitCallback = initCallback;
    m_debugUiDrawCallback = drawCallback;
    m_debugUiShutdownCallback = shutdownCallback;
    m_debugUiUserData = userData;
}

PS2Runtime::~PS2Runtime()
{
    try
    {
        requestStop();
        m_memory.stopGraphicsThread();
        m_saveStates->finish();
        m_iopSubsystem.reset();
        m_iopHost.reset();
#if defined(PLATFORM_VITA)
        m_audioBackend.stopAll();
        m_audioBackend.setAudioReady(false);
#else
        if (IsAudioDeviceReady())
        {
            CloseAudioDevice();
            m_audioBackend.setAudioReady(false);
        }
#endif
        if (m_debugUiInitialized && m_debugUiShutdownCallback)
        {
            m_debugUiShutdownCallback(*this, m_debugUiUserData);
            m_debugUiInitialized = false;
        }

        if (IsWindowReady())
        {
            CloseWindow();
        }

        m_loadedModules.clear();
    }
    catch (const std::exception &e)
    {
        std::cerr << "[~PS2Runtime] cleanup exception: " << e.what() << std::endl;
    }
    catch (...)
    {
        std::cerr << "[~PS2Runtime] cleanup exception: unknown" << std::endl;
    }
}

ps2x::iop::ModuleLoadResult PS2Runtime::loadIopModule(std::string_view path, const void *arguments, uint32_t argumentSize)
{
    auto scope = m_iopHost->enterCall(nullptr, m_memory.getRDRAM());
    return m_iopSubsystem->loadModule(path, arguments, argumentSize);
}

ps2x::iop::ModuleLoadResult PS2Runtime::loadIopModuleBuffer(uint32_t guestAddress, const void *arguments, uint32_t argumentSize)
{
    auto scope = m_iopHost->enterCall(nullptr, m_memory.getRDRAM());
    return m_iopSubsystem->loadModuleBuffer(guestAddress, arguments, argumentSize);
}

bool PS2Runtime::stopIopModule(int32_t moduleId, int32_t *result)
{
    auto scope = m_iopHost->enterCall(nullptr, m_memory.getRDRAM());
    return m_iopSubsystem->stopModule(moduleId, result);
}

ps2x::iop::RpcAbi PS2Runtime::selectIopRpcAbi(const ps2x::iop::RpcAbiRequest &request) const
{
    return m_iopSubsystem->selectRpcAbi(request);
}

int32_t PS2Runtime::findIopModuleByAddress(uint32_t iopAddress) const noexcept
{
    return m_iopSubsystem->findModuleByAddress(iopAddress);
}

bool PS2Runtime::canBindIopRpc(uint32_t sid) const noexcept
{
    return m_iopSubsystem->canBindRpc(sid);
}

ps2x::iop::RpcResult PS2Runtime::handleIopRpc(uint8_t *rdram, R5900Context *ctx, ps2x::iop::RpcRequest request)
{
    auto scope = m_iopHost->enterCall(ctx, rdram);
    request.callToken = scope.token();
    return m_iopSubsystem->handleRpc(request);
}

void PS2Runtime::notifyIopSifTransfer(uint8_t *rdram, const ps2x::iop::SifTransfer &transfer)
{
    auto scope = m_iopHost->enterCall(nullptr, rdram);
    m_iopSubsystem->onSifTransfer(transfer);
}

bool PS2Runtime::sendIopSifCommand(uint8_t *rdram, const void *packet, size_t size)
{
    auto scope = m_iopHost->enterCall(nullptr, rdram);
    return m_iopSubsystem->handleSifCommand(packet, size);
}

void PS2Runtime::advanceIopEeCycles(uint64_t eeCycles) noexcept
{
    m_iopSubsystem->runEeCycles(eeCycles);
}

void PS2Runtime::resetIop()
{
    m_iopSubsystem->reset();
}

ps2x::iop::DebugSnapshot PS2Runtime::iopDebugSnapshot() const
{
    return m_iopSubsystem->debugSnapshot();
}

uint32_t PS2Runtime::allocateIopMemory(uint32_t size, uint32_t alignment)
{
    return m_iopSubsystem ? m_iopSubsystem->allocateMemory(size, alignment) : 0u;
}

bool PS2Runtime::freeIopMemory(uint32_t address)
{
    return m_iopSubsystem && m_iopSubsystem->freeMemory(address);
}

bool PS2Runtime::readIopMemory(uint32_t address, void *destination, size_t size) const
{
    return m_iopSubsystem && m_iopSubsystem->readMemory(address, destination, size);
}

bool PS2Runtime::writeIopMemory(uint32_t address, const void *source, size_t size)
{
    return m_iopSubsystem && m_iopSubsystem->writeMemory(address, source, size);
}

bool PS2Runtime::zeroIopMemory(uint32_t address, size_t size)
{
    return m_iopSubsystem && m_iopSubsystem->zeroMemory(address, size);
}

bool PS2Runtime::isIopMemoryRange(uint32_t address, size_t size) const
{
    return m_iopSubsystem && m_iopSubsystem->isMemoryRange(address, size);
}

bool PS2Runtime::syncCoreSubsystems()
{
    uint8_t *const rdram = m_memory.getRDRAM();
    uint8_t *const gsVram = m_memory.getGSVRAM();
    if (!rdram || !gsVram)
    {
        return false;
    }

    if (m_boundRdram == rdram && m_boundGSVram == gsVram)
    {
        return true;
    }

    m_memory.stopGraphicsThread();
    m_gs.init(gsVram, static_cast<uint32_t>(PS2_GS_VRAM_SIZE), &m_memory.gs());
    m_gifArbiter.setProcessPacketFn([this](const uint8_t *data, uint32_t size)
                                    { m_gs.processGIFPacket(data, size); });
    m_memory.setGifArbiter(&m_gifArbiter);
    // run is the call to the VU, between passing it the EE's debug-stop enables and reporting what stopped it.
    const auto runVu1 = [this](const auto &run)
    {
        if (m_memory.onGraphicsThread())
        {
            // The EE's registers are out of reach here; with stops enabled this runs on the EE's own thread.
            m_vu1.state().dBitEnabled = false;
            m_vu1.state().tBitEnabled = false;
            run();
            return;
        }
        R5900Context *cpuContext = m_eeScheduler ? m_eeScheduler->currentContext() : nullptr;
        if (!cpuContext)
            cpuContext = &m_cpuContext;
        m_vu1.state().dBitEnabled = (cpuContext->vu0_fbrst & (1u << 10)) != 0u;
        m_vu1.state().tBitEnabled = (cpuContext->vu0_fbrst & (1u << 11)) != 0u;
        run();
        cpuContext->vu0_vpu_stat = (cpuContext->vu0_vpu_stat & ~0x0600u) |
                                   (m_vu1.state().stoppedByD ? 0x0200u : 0u) |
                                   (m_vu1.state().stoppedByT ? 0x0400u : 0u);
    };
    m_memory.setVu1MscalCallback([this, runVu1](uint32_t startPC, uint32_t top, uint32_t itop)
    {
        runVu1([&] { m_vu1.execute(m_memory.getVU1Code(), PS2_VU1_CODE_SIZE, m_memory.getVU1Data(), PS2_VU1_DATA_SIZE,
                                   m_gs, &m_memory, startPC, top, itop, 65536); });
    });
    m_memory.setVu1MscntCallback([this, runVu1](uint32_t top, uint32_t itop)
    {
        runVu1([&] { m_vu1.resume(m_memory.getVU1Code(), PS2_VU1_CODE_SIZE, m_memory.getVU1Data(), PS2_VU1_DATA_SIZE,
                                  m_gs, &m_memory, top, itop, 65536); });
    });
    m_memory.setGraphicsAtOnce([this]
    {
        const R5900Context *cpuContext = m_eeScheduler ? m_eeScheduler->currentContext() : nullptr;
        if (!cpuContext)
            cpuContext = &m_cpuContext;
        return (cpuContext->vu0_fbrst & 0x0C00u) != 0u || (cpuContext->vu0_vpu_stat & 0x0600u) != 0u;
    });
    resetIop();
    m_vu0.reset();
    m_vu1.reset();

    m_boundRdram = rdram;
    m_boundGSVram = gsVram;
    return true;
}

bool PS2Runtime::initialize(const char *title)
{
    try
    {
        m_hostSettingsPath = ps2host::settingsPath();
        std::string settingsError;
        if (!ps2host::load(m_hostSettings, m_hostSettingsPath, settingsError))
            std::cerr << "[settings] " << settingsError << '\n';
        ps2host::applyEnvironment(m_hostSettings);
        ps2cheats::load("cheats", "cheats_enabled.txt");
        if (const char *mode = std::getenv("PS2X_HEADLESS"))
            m_headless = std::string_view(mode) == "1";
        if (const char *frames = std::getenv("PS2X_HEADLESS_FRAMES"); m_headless && frames)
        {
            const std::string_view text(frames);
            const auto result = std::from_chars(text.data(), text.data() + text.size(), m_headlessFrames);
            if (result.ec != std::errc{} || result.ptr != text.data() + text.size() || m_headlessFrames == 0)
                throw std::runtime_error("PS2X_HEADLESS_FRAMES must be a positive integer");
        }
        if (const char *input = std::getenv("PS2X_HEADLESS_INPUT"); m_headless && input)
            loadHeadlessInput(input);
        m_padBackend.setHeadless(m_headless);
        if (!m_memory.initialize())
        {
            std::cerr << "Failed to initialize PS2 memory" << std::endl;
            return false;
        }

        if (!syncCoreSubsystems())
        {
            std::cerr << "Failed to bind runtime core subsystems" << std::endl;
            return false;
        }
        if (m_headless)
        {
            applyHostSettings();
            return true;
        }
#if defined(PLATFORM_VITA)
        InitWindow(HOST_WINDOW_WIDTH, HOST_WINDOW_HEIGHT, title); // raylib vita does not support audio
#else
        const int width = m_hostSettings.width > 0 ? m_hostSettings.width : HOST_WINDOW_WIDTH;
        const int height = m_hostSettings.height > 0 ? m_hostSettings.height : HOST_WINDOW_HEIGHT;
        if (m_hostSettings.host == ps2host::WindowHost::Sdl)
        {
#if defined(PS2X_HAVE_VULKAN_GS)
            const bool native = m_hostSettings.backend == ps2host::Backend::Vulkan;
#else
            constexpr bool native = false;
#endif
            m_sdlHost = SdlHost::create(title, width, height, native);
            if (!m_sdlHost)
                std::cerr << "[sdl] Desktop host unavailable, using raylib" << std::endl;
        }
        m_padBackend.setSdlHost(m_sdlHost.get());
        m_padBackend.setInput(&m_hostSettings.input);
        if (!m_sdlHost)
        {
            SetConfigFlags(FLAG_WINDOW_RESIZABLE);
            InitWindow(width, height, title);
            SetExitKey(KEY_NULL); // Esc opens the menu
        }
        if (m_hostSettings.rememberPosition)
        {
            if (m_sdlHost)
                m_sdlHost->setWindowPosition(m_hostSettings.x, m_hostSettings.y);
            else if (IsWindowReady())
                SetWindowPosition(m_hostSettings.x, m_hostSettings.y);
        }
        InitAudioDevice();
        m_audioBackend.setAudioReady(IsAudioDeviceReady());
#endif
        if (!m_sdlHost && !IsWindowReady())
            return false;
        if (!m_sdlHost)
            SetTargetFPS(60);
        applyHostSettings();
        if (!m_sdlHost && m_debugUiInitCallback)
        {
            m_debugUiInitCallback(*this, m_debugUiUserData);
            m_debugUiInitialized = true;
        }

        return true;
    }
    catch (const std::exception &e)
    {
        std::cerr << "Failed to initialize PS2 runtime: " << e.what() << std::endl;
    }
    catch (...)
    {
        std::cerr << "Failed to initialize PS2 runtime: unknown exception" << std::endl;
    }

    return false;
}

bool PS2Runtime::loadELF(const std::string &elfPath)
{
    m_gameConfigurationLocked = true;
    m_gameIdentity.reset();
    m_gameStorageKey.clear();
    m_overlayResolver = {};
    m_padInputFilter = {};
    m_gameMenu = {};
    m_gs.setGameDrawFilter({});
    m_gs.setGameFogDisabled(false);
    m_gs.setGameTextureProvider({});
    m_gs.setScanoutPolicy(GSScanoutPolicy::BackendDefault);
    configureIoPathsFromElf(elfPath);

    std::ifstream file(elfPath, std::ios::binary);
    if (!file)
    {
        std::cerr << "Failed to open ELF file: " << elfPath << std::endl;
        return false;
    }

    file.seekg(0, std::ios::end);
    const std::streamoff fileSize = file.tellg();
    if (fileSize < static_cast<std::streamoff>(sizeof(ElfHeader)))
    {
        std::cerr << "ELF file is too small: " << elfPath << std::endl;
        return false;
    }
    file.seekg(0, std::ios::beg);

    ElfHeader header{};
    if (!file.read(reinterpret_cast<char *>(&header), sizeof(header)))
    {
        std::cerr << "Failed to read ELF header from: " << elfPath << std::endl;
        return false;
    }

    if (header.magic != ELF_MAGIC)
    {
        std::cerr << "Invalid ELF magic number" << std::endl;
        return false;
    }

    if (header.elf_class != 1u || header.endianness != 1u)
    {
        std::cerr << "Unsupported ELF format (expected 32-bit little-endian)." << std::endl;
        return false;
    }

    if (header.machine != EM_MIPS || header.type != ET_EXEC)
    {
        std::cerr << "Not a MIPS executable ELF file" << std::endl;
        return false;
    }

    if (header.phnum != 0u && header.phentsize < sizeof(ProgramHeader))
    {
        std::cerr << "Unsupported ELF program-header entry size: " << header.phentsize << std::endl;
        return false;
    }

    const uint64_t programHeaderTableEnd =
        static_cast<uint64_t>(header.phoff) +
        static_cast<uint64_t>(header.phnum) * static_cast<uint64_t>(header.phentsize);
    if (programHeaderTableEnd > static_cast<uint64_t>(fileSize))
    {
        std::cerr << "ELF program-header table is out of range." << std::endl;
        return false;
    }

    m_cpuContext.pc = header.entry;
    m_debugPc.store(m_cpuContext.pc, std::memory_order_relaxed);

    uint32_t maxLoadedRdramEnd = kGuestHeapDefaultBase;
    std::vector<std::pair<uint32_t, uint32_t>> loadedRdramRanges;
    uint32_t moduleBase = std::numeric_limits<uint32_t>::max();
    uint32_t moduleEnd = 0u;
    bool loadedAnySegment = false;

    for (uint16_t i = 0; i < header.phnum; i++)
    {
        const uint64_t phOffset =
            static_cast<uint64_t>(header.phoff) +
            static_cast<uint64_t>(i) * static_cast<uint64_t>(header.phentsize);
        if (phOffset + sizeof(ProgramHeader) > static_cast<uint64_t>(fileSize))
        {
            std::cerr << "ELF program header " << i << " is out of range." << std::endl;
            return false;
        }

        ProgramHeader ph{};
        file.seekg(static_cast<std::streamoff>(phOffset), std::ios::beg);
        if (!file.read(reinterpret_cast<char *>(&ph), sizeof(ph)))
        {
            std::cerr << "Failed to read ELF program header " << i << std::endl;
            return false;
        }

        if (ph.type != PT_LOAD || ph.memsz == 0u)
        {
            continue;
        }

        if (ph.filesz > ph.memsz)
        {
            std::cerr << "ELF segment " << i << " has filesz > memsz." << std::endl;
            return false;
        }

        const uint64_t segmentFileEnd = static_cast<uint64_t>(ph.offset) + static_cast<uint64_t>(ph.filesz);
        if (segmentFileEnd > static_cast<uint64_t>(fileSize))
        {
            std::cerr << "ELF segment " << i << " exceeds file bounds." << std::endl;
            return false;
        }

        const bool scratch =
            ph.vaddr >= PS2_SCRATCHPAD_BASE &&
            ph.vaddr < (PS2_SCRATCHPAD_BASE + PS2_SCRATCHPAD_SIZE);

        uint32_t physAddr = 0u;
        try
        {
            physAddr = m_memory.translateAddress(ph.vaddr);
        }
        catch (const std::exception &e)
        {
            std::cerr << "Failed to translate ELF segment " << i
                      << " virtual address 0x" << std::hex << ph.vaddr
                      << std::dec << ": " << e.what() << std::endl;
            return false;
        }
        const uint64_t regionSize = scratch ? static_cast<uint64_t>(PS2_SCRATCHPAD_SIZE)
                                            : static_cast<uint64_t>(PS2_RAM_SIZE);
        const uint64_t segmentMemEnd = static_cast<uint64_t>(physAddr) + static_cast<uint64_t>(ph.memsz);
        if (segmentMemEnd > regionSize)
        {
            std::cerr << "ELF segment " << i << " exceeds "
                      << (scratch ? "scratchpad" : "RDRAM")
                      << " bounds (vaddr=0x" << std::hex << ph.vaddr
                      << " memsz=0x" << ph.memsz << std::dec << ")." << std::endl;
            return false;
        }

        uint8_t *destBase = scratch ? m_memory.getScratchpad() : m_memory.getRDRAM();
        if (!destBase)
        {
            std::cerr << "ELF segment " << i << " has no destination memory backing." << std::endl;
            return false;
        }

        uint8_t *dest = destBase + physAddr;
        if (ph.filesz > 0u)
        {
            file.seekg(static_cast<std::streamoff>(ph.offset), std::ios::beg);
            if (!file.read(reinterpret_cast<char *>(dest), ph.filesz))
            {
                std::cerr << "Failed to read ELF segment " << i << " payload." << std::endl;
                return false;
            }
        }

        if (ph.memsz > ph.filesz)
        {
            std::memset(dest + ph.filesz, 0, ph.memsz - ph.filesz);
        }

        RUNTIME_DETAIL("Loading segment: 0x" << std::hex << ph.vaddr
                                          << " - 0x" << (static_cast<uint64_t>(ph.vaddr) + static_cast<uint64_t>(ph.memsz))
                                          << " (filesz: 0x" << ph.filesz
                                          << ", memsz: 0x" << ph.memsz << ")"
                                          << std::dec << std::endl);

        if (!scratch)
        {
            maxLoadedRdramEnd = std::max(maxLoadedRdramEnd, static_cast<uint32_t>(segmentMemEnd));
            if (ph.memsz != 0u)
                loadedRdramRanges.emplace_back(physAddr, static_cast<uint32_t>(segmentMemEnd));
        }

        if (ph.flags & 0x1u) // PF_X
        {
            const uint64_t execEnd = static_cast<uint64_t>(ph.vaddr) + static_cast<uint64_t>(ph.filesz);
            if (execEnd <= std::numeric_limits<uint32_t>::max())
            {
                m_memory.registerCodeRegion(ph.vaddr, static_cast<uint32_t>(execEnd));
            }
        }

        loadedAnySegment = true;
        moduleBase = std::min(moduleBase, ph.vaddr);
        const uint64_t segmentVirtualEnd = static_cast<uint64_t>(ph.vaddr) + static_cast<uint64_t>(ph.memsz);
        const uint32_t clampedVirtualEnd =
            (segmentVirtualEnd > std::numeric_limits<uint32_t>::max())
                ? std::numeric_limits<uint32_t>::max()
                : static_cast<uint32_t>(segmentVirtualEnd);
        moduleEnd = std::max(moduleEnd, clampedVirtualEnd);
    }

    if (!loadedAnySegment)
    {
        std::cerr << "ELF contains no loadable PT_LOAD segments." << std::endl;
        return false;
    }

    if (maxLoadedRdramEnd > PS2_RAM_SIZE)
    {
        maxLoadedRdramEnd = PS2_RAM_SIZE;
    }

    const uint32_t paddedEnd = (maxLoadedRdramEnd > (PS2_RAM_SIZE - kGuestHeapSafetyPad))
                                   ? PS2_RAM_SIZE
                                   : (maxLoadedRdramEnd + kGuestHeapSafetyPad);
    const uint32_t suggestedHeapBase = alignGuestHeapValue(paddedEnd, kGuestHeapDefaultAlignment);
    m_loadedRdramRanges = std::move(loadedRdramRanges);
    {
        std::scoped_lock lock(m_guestHeapMutex, m_asyncCallbackStackMutex);
        m_guestMemoryLayout = {};
        m_guestHeapBlocks.clear();
        m_guestHeapConfigured = false;
        m_loadedHeapBase = suggestedHeapBase;
        m_guestHeapSuggestedBase = std::min(suggestedHeapBase, m_guestMemoryLayout.heapCeiling);
        m_guestHeapBase = m_guestHeapSuggestedBase;
        m_guestHeapEnd = m_guestHeapBase;
        m_guestHeapLimit = m_guestMemoryLayout.heapCeiling;
        m_asyncCallbackStackFloor = std::max(m_guestMemoryLayout.callbackStackFloor, suggestedHeapBase);
        m_asyncCallbackStackTop = m_guestMemoryLayout.callbackStackTop;
    }

    LoadedModule module;
    module.name = elfPath.substr(elfPath.find_last_of("/\\") + 1);
    module.baseAddress = (moduleBase == std::numeric_limits<uint32_t>::max()) ? 0x00100000u : moduleBase;
    module.size = (moduleEnd > module.baseAddress) ? static_cast<size_t>(moduleEnd - module.baseAddress) : 0u;
    module.active = true;

    m_loadedModules.push_back(module);

    ps2x::iop::GameIdentity identity{module.name, m_cpuContext.pc, computeElfCrc32(file)};
    if (!identity.crc32)
        std::cerr << "[runtime] failed to compute ELF CRC32 for '" << elfPath << "'" << std::endl;
    std::string romError;
    if (!m_romDevice.configure(identity, &romError))
    {
        std::cerr << "[ROM0] failed to configure profile: " << romError << std::endl;
        return false;
    }

    m_iopSubsystem->reset();

    m_gameStorageKey = makeGameStorageKey(identity);
    m_gameIdentity = std::move(identity);
    m_gameConfigurationLocked = false;
    ps2_game_overrides::applyMatching(*this,
                                     m_gameIdentity->elfName,
                                     m_gameIdentity->entryPoint,
                                     m_gameIdentity->crc32.value_or(0u),
                                     m_gameIdentity->crc32.has_value());

    RUNTIME_LOG("ELF file loaded successfully. Entry point: 0x" << std::hex << m_cpuContext.pc << std::dec);
    return true;
}

const PS2Runtime::IoPaths &PS2Runtime::getIoPaths()
{
    return runtimeIoPaths();
}

void PS2Runtime::setIoPaths(const IoPaths &paths)
{
    IoPaths normalized = paths;
    normalized.elfPath = normalizeAbsolutePath(normalized.elfPath);
    normalized.elfDirectory = normalizeAbsolutePath(normalized.elfDirectory);
    normalized.hostRoot = normalizeAbsolutePath(normalized.hostRoot);
    normalized.cdRoot = normalizeAbsolutePath(normalized.cdRoot);
    normalized.mcRoot = normalizeAbsolutePath(normalized.mcRoot);
    normalized.cdImage = normalizeAbsolutePath(normalized.cdImage);

    if (normalized.elfDirectory.empty() && !normalized.elfPath.empty())
    {
        normalized.elfDirectory = normalized.elfPath.parent_path();
    }

    if (normalized.hostRoot.empty())
    {
        normalized.hostRoot = normalized.elfDirectory;
    }
    if (normalized.cdRoot.empty())
    {
        normalized.cdRoot = normalized.elfDirectory;
    }
    if (normalized.mcRoot.empty())
    {
        normalized.mcRoot = normalized.elfDirectory / "mc0";
    }

    runtimeIoPaths() = normalized;
}

void PS2Runtime::configureIoPathsFromElf(const std::string &elfPath)
{
    IoPaths paths = runtimeIoPaths();
    paths.elfPath = normalizeAbsolutePath(std::filesystem::path(elfPath));
    if (!paths.elfPath.empty())
    {
        paths.elfDirectory = paths.elfPath.parent_path();
    }

    if (!paths.elfDirectory.empty())
    {
        paths.hostRoot = paths.elfDirectory;
        paths.cdRoot = paths.elfDirectory;
        paths.mcRoot = paths.elfDirectory / "mc0";
    }

    setIoPaths(paths);
}

namespace
{
    bool generatedFunctionTableSlot(uint32_t address, uint32_t &slot)
    {
        if ((address & 3u) != 0u || g_ps2RecompiledFunctionTableSlotCount == 0u)
        {
            return false;
        }

        if (address < g_ps2RecompiledFunctionTableBase || address >= g_ps2RecompiledFunctionTableEnd)
        {
            return false;
        }

        const uint32_t offset = address - g_ps2RecompiledFunctionTableBase;
        slot = offset >> 2;
        return slot < g_ps2RecompiledFunctionTableSlotCount;
    }
}

bool PS2Runtime::replaceFunction(uint32_t address, RecompiledFunction func)
{
    uint32_t slot = 0u;
    if (!generatedFunctionTableSlot(address, slot))
    {
        std::cerr << "[function-table] cannot replace guest PC 0x" << std::hex << address
                  << ": outside generated dense table [0x" << g_ps2RecompiledFunctionTableBase
                  << ", 0x" << g_ps2RecompiledFunctionTableEnd << ")"
                  << std::dec << std::endl;
        return false;
    }

    g_ps2RecompiledFunctionTable[slot] = func;
    return true;
}

bool PS2Runtime::registerFunction(uint32_t address, RecompiledFunction func)
{
    return replaceFunction(address, func);
}

bool PS2Runtime::setOverlayResolver(OverlayResolver resolver, AddressRange range, AddressRange second)
{
    if (m_gameConfigurationLocked)
        return false;
    m_overlayRanges[0] = range;
    m_overlayRanges[1] = second;
    m_overlayResolver = std::move(resolver);
    return true;
}

bool PS2Runtime::setPadInputFilter(PadInputFilter filter)
{
    if (m_gameConfigurationLocked)
        return false;
    m_padInputFilter = std::move(filter);
    return true;
}

bool PS2Runtime::setGameTextureProvider(std::shared_ptr<GSTextureProvider> provider)
{
    if (m_gameConfigurationLocked)
        return false;
    m_gs.setGameTextureProvider(std::move(provider));
    return true;
}

bool PS2Runtime::setGameMenu(GameMenu menu)
{
    if (m_gameConfigurationLocked)
        return false;
    m_gameMenu = std::move(menu);
    return true;
}

bool PS2Runtime::setGameScanoutPolicy(GSScanoutPolicy policy)
{
    if (m_gameConfigurationLocked)
        return false;
    m_gs.setScanoutPolicy(policy);
    return true;
}

void PS2Runtime::loadHeadlessInput(std::string_view text)
{
    m_headlessInput.clear();
    const auto number = [](std::string_view field, uint64_t &value, int base)
    {
        if (base == 16 && (field.starts_with("0x") || field.starts_with("0X")))
            field.remove_prefix(2);
        return !field.empty() && [&]
        {
            const auto result = std::from_chars(field.data(), field.data() + field.size(), value, base);
            return result.ec == std::errc{} && result.ptr == field.data() + field.size();
        }();
    };

    while (!text.empty())
    {
        const size_t comma = text.find(',');
        const auto entry = text.substr(0, comma);
        const size_t first = entry.find(':');
        const size_t second = first != std::string_view::npos ? entry.find(':', first + 1) : first;
        uint64_t start = 0, mask = 0, duration = 0;
        if (second == std::string_view::npos || m_headlessInput.size() >= 1024 ||
            !number(entry.substr(0, first), start, 10) ||
            !number(entry.substr(first + 1, second - first - 1), mask, 16) || mask > UINT16_MAX ||
            !number(entry.substr(second + 1), duration, 10) || duration == 0 || duration > UINT64_MAX - start ||
            (comma != std::string_view::npos && comma + 1 == text.size()))
            throw std::runtime_error("Invalid PS2X_HEADLESS_INPUT. Expected start:hex-buttons:duration entries");
        m_headlessInput.push_back({start, start + duration, static_cast<uint16_t>(mask)});
        if (comma == std::string_view::npos)
            break;
        text.remove_prefix(comma + 1);
    }
}

void PS2Runtime::filterPadInput(ps2_pad::ReadApi api, int port, int slot, ps2_pad::Payload payload)
{
    if (m_headless && port == 0 && slot == 0)
    {
        const uint64_t tick = m_hostVBlankCount.load(std::memory_order_relaxed);
        uint16_t held = 0;
        for (const auto &input : m_headlessInput)
            if (tick >= input.start && tick < input.end)
                held |= input.buttons;
        const uint16_t activeLow = static_cast<uint16_t>(~held);
        payload[0] = uint8_t(activeLow);
        payload[1] = uint8_t(activeLow >> 8);
        constexpr std::array<unsigned, 12> pressureBits{5, 7, 4, 6, 12, 13, 14, 15, 10, 11, 8, 9};
        for (size_t i = 0; i < pressureBits.size(); ++i)
            payload[6 + i] = (held & (1u << pressureBits[i])) ? 255u : 0u;
    }
    if (m_padInputFilter)
        m_padInputFilter(m_memory.rdramView(), api, port, slot, payload);
}

PS2Runtime::RecompiledFunction PS2Runtime::resolveRecompiledFunction(uint32_t address) const
{
    if ((address & 3u) != 0u)
        return nullptr;

    if (ps2cheats::interprets(address))
        return &ps2cheats::interpret;

    const auto within = [address](const AddressRange &range) { return address - range.first < range.second - range.first; };
    if ((within(m_overlayRanges[0]) || within(m_overlayRanges[1])) && m_overlayResolver)
    {
        const auto resolved = m_overlayResolver(m_memory.rdramView(), address);
        if (resolved.has_value())
            return *resolved;
    }

    uint32_t slot = 0u;
    return generatedFunctionTableSlot(address, slot) ? g_ps2RecompiledFunctionTable[slot] : nullptr;
}

bool PS2Runtime::hasFunction(uint32_t address) const
{
    return resolveRecompiledFunction(address) != nullptr;
}

const char *describeGuestBranchKind(PS2Runtime::GuestBranchKind kind)
{
    switch (kind)
    {
    case PS2Runtime::GuestBranchKind::DirectJump:
        return "DirectJump";
    case PS2Runtime::GuestBranchKind::DirectCall:
        return "DirectCall";
    case PS2Runtime::GuestBranchKind::IndirectJump:
        return "IndirectJump";
    case PS2Runtime::GuestBranchKind::IndirectCall:
        return "IndirectCall";
    case PS2Runtime::GuestBranchKind::Return:
        return "Return";
    default:
        return "Unknown";
    }
}

PS2Runtime::RecompiledFunction PS2Runtime::findFunction(uint32_t address)
{
    const RecompiledFunction function = resolveRecompiledFunction(address);
    if (function)
        pushDispatchPc(address);
    return function;
}

PS2Runtime::RecompiledFunction PS2Runtime::lookupFunction(uint32_t address)
{
    pushDispatchPc(address);

    if (RecompiledFunction fn = resolveRecompiledFunction(address))
        return fn;

    std::cerr << "Error: No exact recompiled function for guest PC 0x" << std::hex << address
              << " tableBase=0x" << g_ps2RecompiledFunctionTableBase
              << " tableEnd=0x" << g_ps2RecompiledFunctionTableEnd
              << " codeRegion=" << (m_memory.isCodeAddress(address) ? "yes" : "no")
              << " trace=" << formatDispatchHistory()
              << std::dec << std::endl;

    static RecompiledFunction missingFunction = [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t badPc = ctx->pc;
        runtime->reportMissingFunction(rdram,
                                       ctx,
                                       badPc,
                                       0u,
                                       PS2Runtime::GuestBranchKind::IndirectJump,
                                       "dispatch");
    };

    return missingFunction;
}

void PS2Runtime::setMissingFunctionPolicy(MissingFunctionPolicy policy)
{
    m_missingFunctionPolicy.store(static_cast<uint32_t>(policy), std::memory_order_release);
}

PS2Runtime::MissingFunctionPolicy PS2Runtime::missingFunctionPolicy() const
{
    return static_cast<MissingFunctionPolicy>(m_missingFunctionPolicy.load(std::memory_order_acquire));
}

void PS2Runtime::resetMissingFunctionReportOnce()
{
    m_missingFunctionReports.store(0u, std::memory_order_release);
}

void PS2Runtime::reportMissingFunction(uint8_t *rdram,
                                       R5900Context *ctx,
                                       uint32_t targetPc,
                                       uint32_t sourcePc,
                                       GuestBranchKind kind,
                                       const char *debugName)
{
    const MissingFunctionPolicy policy = missingFunctionPolicy();
    // One line per distinct failure is what a play log needs; a game that keeps hitting missing
    // targets after the first would otherwise hide every later one, so report the first few.
    constexpr uint32_t kMaxMissingFunctionReports = 16u;
    const uint32_t reportIndex = m_missingFunctionReports.fetch_add(1u, std::memory_order_acq_rel);
    const bool firstReport = reportIndex < kMaxMissingFunctionReports;
    const bool breakOnce = reportIndex == 0u;

    const uint32_t pc = ctx->pc;
    const uint32_t ra = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[31], 0));
    const uint32_t sp = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[29], 0));
    const uint32_t gp = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[28], 0));
    const uint32_t a0 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[4], 0));
    const uint32_t a1 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[5], 0));
    const uint32_t a2 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[6], 0));
    const uint32_t a3 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[7], 0));
    const uint32_t s0 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[16], 0));
    const uint32_t s1 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[17], 0));
    const uint32_t v0 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[2], 0));
    const uint32_t v1 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[3], 0));

    auto readGuestU32At = [rdram](uint32_t addr, uint32_t &out) -> bool
    {
        // TODO this !rdram exist only because of test fix those test later
        if (!rdram || addr > PS2_RAM_SIZE - sizeof(uint32_t))
        {
            out = 0u;
            return false;
        }

        std::memcpy(&out, rdram + addr, sizeof(uint32_t));
        return true;
    };

    auto readGuestU32Offset = [&readGuestU32At](uint32_t base, uint32_t offset, uint32_t &out) -> bool
    {
        if (base > PS2_RAM_SIZE - sizeof(uint32_t) || offset > PS2_RAM_SIZE - sizeof(uint32_t) - base)
        {
            out = 0u;
            return false;
        }

        return readGuestU32At(base + offset, out);
    };

    uint32_t a0Word0 = 0u;
    uint32_t a0Word4 = 0u;
    uint32_t a0Word8 = 0u;
    uint32_t a0WordC = 0u;
    const bool a0Readable =
        readGuestU32Offset(a0, 0x00u, a0Word0) &&
        readGuestU32Offset(a0, 0x04u, a0Word4) &&
        readGuestU32Offset(a0, 0x08u, a0Word8) &&
        readGuestU32Offset(a0, 0x0cu, a0WordC);

    uint32_t s0Word0 = 0u;
    uint32_t s0Word4 = 0u;
    uint32_t s0Word8 = 0u;
    uint32_t s0WordC = 0u;
    const bool s0Readable =
        readGuestU32Offset(s0, 0x00u, s0Word0) &&
        readGuestU32Offset(s0, 0x04u, s0Word4) &&
        readGuestU32Offset(s0, 0x08u, s0Word8) &&
        readGuestU32Offset(s0, 0x0cu, s0WordC);

    uint32_t recordWord0 = 0u;
    uint32_t recordWord4 = 0u;
    uint32_t recordWord8 = 0u;
    uint32_t recordWordC = 0u;
    const bool recordReadable =
        s0Readable && s0Word4 != 0u &&
        readGuestU32Offset(s0Word4, 0x00u, recordWord0) &&
        readGuestU32Offset(s0Word4, 0x04u, recordWord4) &&
        readGuestU32Offset(s0Word4, 0x08u, recordWord8) &&
        readGuestU32Offset(s0Word4, 0x0cu, recordWordC);

    uint32_t vtableSlot0 = 0u;
    uint32_t vtableSlot4 = 0u;
    uint32_t vtableSlot8 = 0u;
    uint32_t vtableSlotC = 0u;
    const bool vtableReadable =
        a0Readable && a0Word0 != 0u &&
        readGuestU32Offset(a0Word0, 0x00u, vtableSlot0) &&
        readGuestU32Offset(a0Word0, 0x04u, vtableSlot4) &&
        readGuestU32Offset(a0Word0, 0x08u, vtableSlot8) &&
        readGuestU32Offset(a0Word0, 0x0cu, vtableSlotC);

    if (firstReport)
    {
        std::ostringstream oss;
        oss << "[guest-branch:missing-target] kind=" << describeGuestBranchKind(kind)
            << " op=" << (debugName ? debugName : "<unknown>")
            << " source=0x" << std::hex << sourcePc
            << " target=0x" << targetPc
            << " pc=0x" << pc
            << " ra=0x" << ra
            << " sp=0x" << sp
            << " gp=0x" << gp
            << " a0=0x" << a0
            << " a1=0x" << a1
            << " a2=0x" << a2
            << " a3=0x" << a3
            << " s0=0x" << s0
            << " s1=0x" << s1
            << " v0=0x" << v0
            << " v1=0x" << v1
            << " a0Readable=" << (a0Readable ? "yes" : "no")
            << " a0[0]=0x" << a0Word0
            << " a0[4]=0x" << a0Word4
            << " a0[8]=0x" << a0Word8
            << " a0[c]=0x" << a0WordC
            << " s0Readable=" << (s0Readable ? "yes" : "no")
            << " s0[0]=0x" << s0Word0
            << " s0[4]=0x" << s0Word4
            << " s0[8]=0x" << s0Word8
            << " s0[c]=0x" << s0WordC
            << " recordReadable=" << (recordReadable ? "yes" : "no")
            << " record[0]=0x" << recordWord0
            << " record[4]=0x" << recordWord4
            << " record[8]=0x" << recordWord8
            << " record[c]=0x" << recordWordC
            << " vtableReadable=" << (vtableReadable ? "yes" : "no")
            << " vtbl[0]=0x" << vtableSlot0
            << " vtbl[4]=0x" << vtableSlot4
            << " vtbl[8]=0x" << vtableSlot8
            << " vtbl[c]=0x" << vtableSlotC
            << " codeRegion=" << (m_memory.isCodeAddress(targetPc) ? "yes" : "no")
            << " policy=" << static_cast<uint32_t>(policy)
            << " trace=" << formatDispatchHistory()
            << std::dec;

        static std::mutex s_missingFunctionLogMutex;
        {
            std::lock_guard<std::mutex> lock(s_missingFunctionLogMutex);
            std::cerr << oss.str() << std::endl;
        }
    }

    if (breakOnce && policy == MissingFunctionPolicy::BreakOnce)
    {
#if defined(_MSC_VER)
        __debugbreak();
#endif // TODO others breakpoints
    }

    if (ctx)
    {
        ctx->pc = targetPc;
    }

    if (policy == MissingFunctionPolicy::Stop)
    {
        requestStop();
    }
}

bool PS2Runtime::dispatchGuestBranch(uint8_t *rdram,
                                     R5900Context *ctx,
                                     uint32_t targetPc,
                                     uint32_t sourcePc,
                                     uint32_t fallthroughPc,
                                     GuestBranchKind kind,
                                     const char *debugName)
{
    ctx->pc = targetPc;
    const bool isCall = (kind == GuestBranchKind::DirectCall || kind == GuestBranchKind::IndirectCall);

    // Every inter-function transfer is also a deterministic EE safe point.
    // Backward edges inside generated functions use eeCheckpointDue(), while
    // this charge bounds straight-line call chains that have no local loop.
    if (m_eeScheduler && m_eeScheduler->checkDue(EeScheduler::kGuestDispatchCycles))
    {
        return false;
    }

    if (!isCall)
    {
        if (!hasFunction(targetPc))
        {
            reportMissingFunction(rdram, ctx, targetPc, sourcePc, kind, debugName);
        }

        ctx->pc = targetPc;
        return false;
    }

    const RecompiledFunction targetFn = resolveRecompiledFunction(targetPc);
    if (!targetFn)
    {
        reportMissingFunction(rdram, ctx, targetPc, sourcePc, kind, debugName);

        const MissingFunctionPolicy policy = missingFunctionPolicy();

        if (policy == MissingFunctionPolicy::SkipCallDebug && isCall)
        {
            ctx->pc = fallthroughPc;
            return true;
        }

        if (policy == MissingFunctionPolicy::ContinueToTarget)
        {
            ctx->pc = targetPc;
            // if you need the app to keep open to open debug pannel change this to false
            return false;
        }

        return false;
    }

    pushDispatchPc(targetPc);
    const uint32_t entryPc = ctx->pc;
    const uint32_t entryStackPointer = getRegU32(ctx, 29);
    targetFn(rdram, ctx, this);

    if (isStopRequested() || ctx->pc == 0u)
    {
        return false;
    }

    // A checkpoint in a recursive call can leave a familiar PC with a deeper guest frame.
    // Let the scheduler resume that frame instead of continuing the host call as if it returned.
    if (getRegU32(ctx, 29) != entryStackPointer)
    {
        return false;
    }

    if (ctx->pc == entryPc)
    {
        ctx->pc = fallthroughPc;
    }

    return ctx->pc == fallthroughPc;
}

void PS2Runtime::SignalException(R5900Context *ctx, PS2Exception exception)
{
    if (exception == EXCEPTION_INTEGER_OVERFLOW)
    {
        HandleIntegerOverflow(ctx);
        return;
    }

    raiseCop0Exception(ctx, static_cast<uint32_t>(exception),
                       exception == EXCEPTION_TLB_REFILL);
}

void PS2Runtime::executeVU0Microprogram(uint8_t *rdram, R5900Context *ctx, uint32_t address)
{
    (void)rdram;

    uint8_t *const vu0Code = m_memory.getVU0Code();
    uint8_t *const vu0Data = m_memory.getVU0Data();
    const uint32_t startPC = address & ~0x7u;

    if (!vu0Code || !vu0Data || startPC + 8u > PS2_VU0_CODE_SIZE)
    {
        seedVu0IdleSuccess(ctx);
        return;
    }

    // The copy sets the whole state and execute() clears the pipelines.
    m_vu0.restartClock();
    copyVu0ContextToState(ctx, m_vu0.state());
    m_vu0.execute(vu0Code, PS2_VU0_CODE_SIZE,
                  vu0Data, PS2_VU0_DATA_SIZE,
                  m_gs, &m_memory,
                  startPC, 0u, ctx->vu0_itop, 4096);
    copyVu0StateToContext(m_vu0.state(), ctx);
}

void PS2Runtime::vu0StartMicroProgram(uint8_t *rdram, R5900Context *ctx, uint32_t address)
{
    // VCALLMS and VCALLMSR both route here.
    executeVU0Microprogram(rdram, ctx, address);
}

void PS2Runtime::handleSyscall(uint8_t *rdram, R5900Context *ctx)
{
    handleSyscall(rdram, ctx, 0);
}

void PS2Runtime::handleSyscall(uint8_t *rdram, R5900Context *ctx, uint32_t encodedSyscallId)
{
    if (ctx->in_delay_slot)
    {
        throw std::runtime_error("Attempted to execute a syscall inside a branch delay slot! "
                                 "This breaks the atomic basic block model and is structurally unsupported by the emulator.");
    }

    const uint32_t syscallId = (encodedSyscallId != 0u)
                                   ? encodedSyscallId
                                   : getRegU32(ctx, 3); // $v1 / $3 is the EE kernel syscall number

    if (ps2_syscalls::dispatchNumericSyscall(syscallId, rdram, ctx, this))
    {
        return;
    }

    // God help you
    ps2_syscalls::TODO(rdram, ctx, this, encodedSyscallId);
}

void PS2Runtime::handleBreak(uint8_t *rdram, R5900Context *ctx)
{
    raiseCop0Exception(ctx, EXCEPTION_BREAKPOINT);
}

void PS2Runtime::drainCompletedDmacHandlers(uint8_t *rdram)
{
    if (!m_memory.hasCompletedDmacCauses())
        return;
    for (uint32_t cause : m_memory.consumeCompletedDmacCauses())
    {
        ps2_syscalls::dispatchDmacHandlersForCause(rdram, this, cause);
    }
}

void PS2Runtime::handleTrap(uint8_t *rdram, R5900Context *ctx)
{
    raiseCop0Exception(ctx, EXCEPTION_TRAP);
}

void PS2Runtime::handleTLBR(uint8_t *rdram, R5900Context *ctx)
{
    uint32_t vpn = 0;
    uint32_t pfn = 0;
    uint32_t mask = 0;
    bool valid = false;

    const uint32_t index = ctx->cop0_index & 0x3Fu;
    if (!m_memory.tlbRead(index, vpn, pfn, mask, valid))
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
        return;
    }

    // Preserve low ASID bits in EntryHi.
    ctx->cop0_entryhi = (ctx->cop0_entryhi & 0x00000FFFu) | (vpn & 0xFFFFF000u);
    ctx->cop0_entrylo0 = (ctx->cop0_entrylo0 & ~0x03FFFFC2u) |
                         ((pfn & 0x000FFFFFu) << 6) |
                         (valid ? 0x2u : 0u);
    ctx->cop0_pagemask = mask & 0x01FFE000u;
}

void PS2Runtime::handleTLBWI(uint8_t *rdram, R5900Context *ctx)
{
    const uint32_t index = ctx->cop0_index & 0x3Fu;
    const uint32_t vpn = ctx->cop0_entryhi & 0xFFFFF000u;
    const uint32_t pfn = (ctx->cop0_entrylo0 >> 6) & 0x000FFFFFu;
    const uint32_t mask = ctx->cop0_pagemask & 0x01FFE000u;
    const bool valid = (ctx->cop0_entrylo0 & 0x2u) != 0u;

    if (!m_memory.tlbWrite(index, vpn, pfn, mask, valid))
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
    }
}

void PS2Runtime::handleTLBWR(uint8_t *rdram, R5900Context *ctx)
{
    const uint32_t entryCount = static_cast<uint32_t>(m_memory.tlbEntryCount());
    if (entryCount == 0)
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
        return;
    }

    const uint32_t wired = std::min(ctx->cop0_wired, entryCount - 1);
    uint32_t random = ctx->cop0_random % entryCount;
    if (random < wired)
    {
        random = wired;
    }

    const uint32_t vpn = ctx->cop0_entryhi & 0xFFFFF000u;
    const uint32_t pfn = (ctx->cop0_entrylo0 >> 6) & 0x000FFFFFu;
    const uint32_t mask = ctx->cop0_pagemask & 0x01FFE000u;
    const bool valid = (ctx->cop0_entrylo0 & 0x2u) != 0u;

    if (!m_memory.tlbWrite(random, vpn, pfn, mask, valid))
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
        return;
    }

    // Keep COP0 bookkeeping in sync with the selected slot.
    ctx->cop0_index = (ctx->cop0_index & ~0x3Fu) | (random & 0x3Fu);
    ctx->cop0_random = (random <= wired) ? (entryCount - 1) : (random - 1);
}

void PS2Runtime::handleTLBP(uint8_t *rdram, R5900Context *ctx)
{
    const int32_t index = m_memory.tlbProbe(ctx->cop0_entryhi & 0xFFFFF000u);
    if (index >= 0)
    {
        ctx->cop0_index = (ctx->cop0_index & ~0x8000003Fu) |
                          (static_cast<uint32_t>(index) & 0x3Fu);
    }
    else
    {
        // MIPS sets probe failure bit (P) in Index[31].
        ctx->cop0_index |= 0x80000000u;
    }
}

void PS2Runtime::clearLLBit(R5900Context *ctx)
{
    // LL/SC reservation is tracked separately from COP0 Status.
    ctx->llbit = 0;
    ctx->lladdr = 0;
}

uint32_t PS2Runtime::alignGuestHeapValue(uint32_t value, uint32_t alignment)
{
    if (alignment == 0)
    {
        return value;
    }

    const uint32_t mask = alignment - 1u;
    if (value > (std::numeric_limits<uint32_t>::max() - mask))
    {
        return std::numeric_limits<uint32_t>::max();
    }
    return (value + mask) & ~mask;
}

bool PS2Runtime::isGuestHeapAlignmentValid(uint32_t alignment)
{
    return alignment != 0u && (alignment & (alignment - 1u)) == 0u;
}

uint32_t PS2Runtime::normalizeGuestHeapAlignment(uint32_t alignment)
{
    if (!isGuestHeapAlignmentValid(alignment))
    {
        return kGuestHeapDefaultAlignment;
    }
    return std::max(alignment, kGuestHeapDefaultAlignment);
}

uint32_t PS2Runtime::clampGuestHeapBase(uint32_t guestBase) const
{
    uint32_t normalized = guestBase;
    if (normalized >= PS2_RAM_SIZE)
    {
        normalized &= PS2_RAM_MASK;
    }
    if (normalized == 0u)
        return 0u;

    const uint32_t hardLimit = m_guestMemoryLayout.heapCeiling;
    // Keep an explicit SetupHeap range clear of reservations below the ceiling.
    if (m_guestMemoryLayout.kernelPoolBase < hardLimit)
        normalized = std::max(normalized, m_guestMemoryLayout.kernelPoolBase + GuestMemoryLayout::kKernelPoolSize);
    if (m_guestMemoryLayout.callbackStackFloor < hardLimit)
        normalized = std::max(normalized, m_guestMemoryLayout.callbackStackTop);
    return std::min(normalized, hardLimit);
}

uint32_t PS2Runtime::clampGuestHeapLimit(uint32_t guestLimit) const
{
    const uint32_t hardLimit = m_guestMemoryLayout.heapCeiling;
    if (guestLimit == 0u || guestLimit > hardLimit)
    {
        return hardLimit;
    }
    return guestLimit;
}

void PS2Runtime::resetGuestHeapLocked(uint32_t guestBase, uint32_t guestLimit)
{
    uint32_t base = alignGuestHeapValue(clampGuestHeapBase(guestBase), kGuestHeapDefaultAlignment);
    uint32_t limit = clampGuestHeapLimit(guestLimit);
    if (base == 0u)
    {
        const uint32_t fallbackBase = (m_guestHeapSuggestedBase != 0u) ? m_guestHeapSuggestedBase : kGuestHeapDefaultBase;
        base = alignGuestHeapValue(clampGuestHeapBase(fallbackBase), kGuestHeapDefaultAlignment);
    }

    if (limit <= base)
    {
        base = alignGuestHeapValue(clampGuestHeapBase(m_guestHeapSuggestedBase), kGuestHeapDefaultAlignment);
        limit = clampGuestHeapLimit(0u);
    }

    if (limit <= base)
    {
        base = 0u;
        limit = 0u;
    }

    m_guestHeapBlocks.clear();
    if (limit > base)
    {
        m_guestHeapBlocks.push_back({base, limit - base, true});
    }

    m_guestHeapBase = base;
    m_guestHeapEnd = base;
    m_guestHeapLimit = limit;
    m_guestHeapConfigured = true;
}

void PS2Runtime::ensureGuestHeapInitializedLocked()
{
    if (m_guestHeapConfigured)
    {
        return;
    }

    const uint32_t suggested = (m_guestHeapSuggestedBase == 0u) ? kGuestHeapDefaultBase : m_guestHeapSuggestedBase;
    resetGuestHeapLocked(suggested, clampGuestHeapLimit(0u));
}

int32_t PS2Runtime::findGuestHeapBlockIndexLocked(uint32_t guestAddr) const
{
    const uint32_t normalizedAddr = guestAddr & PS2_RAM_MASK;
    for (size_t i = 0; i < m_guestHeapBlocks.size(); ++i)
    {
        const GuestHeapBlock &block = m_guestHeapBlocks[i];
        if (!block.free && block.addr == normalizedAddr)
        {
            return static_cast<int32_t>(i);
        }
    }
    return -1;
}

uint32_t PS2Runtime::allocateGuestBlockLocked(uint32_t size, uint32_t alignment)
{
    if (size == 0u)
    {
        return 0u;
    }

    const uint32_t normalizedAlignment = normalizeGuestHeapAlignment(alignment);
    if (size > (std::numeric_limits<uint32_t>::max() - (kGuestHeapDefaultAlignment - 1u)))
    {
        return 0u;
    }

    const uint32_t allocSize = alignGuestHeapValue(size, kGuestHeapDefaultAlignment);
    if (allocSize == 0u)
    {
        return 0u;
    }

    for (size_t i = 0; i < m_guestHeapBlocks.size(); ++i)
    {
        const GuestHeapBlock block = m_guestHeapBlocks[i];
        if (!block.free)
        {
            continue;
        }

        const uint64_t blockStart = block.addr;
        const uint64_t blockEnd = blockStart + static_cast<uint64_t>(block.size);
        const uint32_t alignedAddr = alignGuestHeapValue(block.addr, normalizedAlignment);
        if (alignedAddr < block.addr)
        {
            continue;
        }

        const uint64_t alignedStart = alignedAddr;
        if (alignedStart > blockEnd)
        {
            continue;
        }

        const uint64_t allocEnd = alignedStart + static_cast<uint64_t>(allocSize);
        if (allocEnd > blockEnd)
        {
            continue;
        }

        const uint32_t prefixSize = static_cast<uint32_t>(alignedStart - blockStart);
        const uint32_t suffixSize = static_cast<uint32_t>(blockEnd - allocEnd);

        std::vector<GuestHeapBlock> replacement;
        replacement.reserve(3);
        if (prefixSize > 0u)
        {
            replacement.push_back({block.addr, prefixSize, true});
        }
        replacement.push_back({alignedAddr, allocSize, false});
        if (suffixSize > 0u)
        {
            replacement.push_back({static_cast<uint32_t>(allocEnd), suffixSize, true});
        }

        m_guestHeapBlocks.erase(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(i));
        m_guestHeapBlocks.insert(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(i),
                                 replacement.begin(),
                                 replacement.end());

        m_guestHeapEnd = std::max(m_guestHeapEnd, static_cast<uint32_t>(allocEnd));
        return alignedAddr;
    }

    return 0u;
}

void PS2Runtime::coalesceGuestHeapLocked()
{
    if (m_guestHeapBlocks.empty())
    {
        return;
    }

    size_t i = 1;
    while (i < m_guestHeapBlocks.size())
    {
        GuestHeapBlock &prev = m_guestHeapBlocks[i - 1];
        GuestHeapBlock &curr = m_guestHeapBlocks[i];
        const uint64_t prevEnd = static_cast<uint64_t>(prev.addr) + static_cast<uint64_t>(prev.size);
        if (prev.free && curr.free && prevEnd == curr.addr)
        {
            prev.size += curr.size;
            m_guestHeapBlocks.erase(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(i));
            continue;
        }
        ++i;
    }
}

void PS2Runtime::freeGuestBlockLocked(uint32_t guestAddr)
{
    const int32_t index = findGuestHeapBlockIndexLocked(guestAddr);
    if (index < 0)
    {
        return;
    }

    m_guestHeapBlocks[static_cast<size_t>(index)].free = true;
    coalesceGuestHeapLocked();
}

bool PS2Runtime::configureGuestMemoryLayout(const GuestMemoryLayout &layout)
{
    constexpr uint32_t kKernelMirrorEnd = 0x00080000u;
    constexpr uint32_t kCallbackStackSize = 0x4000u;
    const uint32_t alignmentMask = kGuestHeapDefaultAlignment - 1u;

    if (m_gameConfigurationLocked ||
        ((layout.heapCeiling | layout.kernelPoolBase | layout.callbackStackFloor | layout.callbackStackTop) & alignmentMask) != 0u ||
        layout.heapCeiling > PS2_RAM_SIZE ||
        layout.kernelPoolBase < kKernelMirrorEnd ||
        layout.kernelPoolBase > PS2_RAM_SIZE - GuestMemoryLayout::kKernelPoolSize ||
        layout.callbackStackFloor < kKernelMirrorEnd ||
        layout.callbackStackTop > PS2_RAM_SIZE ||
        layout.callbackStackFloor >= layout.callbackStackTop ||
        layout.callbackStackTop - layout.callbackStackFloor < kCallbackStackSize)
        return false;

    const uint32_t poolEnd = layout.kernelPoolBase + GuestMemoryLayout::kKernelPoolSize;
    const auto overlaps = [](uint32_t firstBegin, uint32_t firstEnd, uint32_t secondBegin, uint32_t secondEnd)
    {
        return firstBegin < secondEnd && secondBegin < firstEnd;
    };
    const auto overlapsReservations = [&](uint32_t begin, uint32_t end)
    {
        return overlaps(begin, end, layout.kernelPoolBase, poolEnd) ||
               overlaps(begin, end, layout.callbackStackFloor, layout.callbackStackTop);
    };

    std::scoped_lock lock(m_guestHeapMutex, m_asyncCallbackStackMutex);
    if (m_guestHeapConfigured || m_loadedHeapBase >= layout.heapCeiling ||
        overlaps(layout.kernelPoolBase, poolEnd, layout.callbackStackFloor, layout.callbackStackTop) ||
        overlapsReservations(m_loadedHeapBase, layout.heapCeiling))
        return false;

    for (const auto &[begin, end] : m_loadedRdramRanges)
        if (overlapsReservations(begin, end))
            return false;

    m_guestMemoryLayout = layout;
    m_guestHeapSuggestedBase = m_loadedHeapBase;
    m_guestHeapBase = m_guestHeapSuggestedBase;
    m_guestHeapEnd = m_guestHeapSuggestedBase;
    m_guestHeapLimit = layout.heapCeiling;
    m_asyncCallbackStackFloor = layout.callbackStackFloor;
    m_asyncCallbackStackTop = layout.callbackStackTop;
    return true;
}

void PS2Runtime::configureGuestHeap(uint32_t guestBase, uint32_t guestLimit)
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    uint32_t normalizedBase = alignGuestHeapValue(clampGuestHeapBase(guestBase), kGuestHeapDefaultAlignment);
    if (normalizedBase == 0u)
    {
        normalizedBase = (m_guestHeapSuggestedBase != 0u) ? m_guestHeapSuggestedBase : kGuestHeapDefaultBase;
    }
    m_guestHeapSuggestedBase = normalizedBase;
    resetGuestHeapLocked(normalizedBase, guestLimit);
}

uint32_t PS2Runtime::guestMalloc(uint32_t size, uint32_t alignment)
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    ensureGuestHeapInitializedLocked();
    return allocateGuestBlockLocked(size, alignment);
}

uint32_t PS2Runtime::guestCalloc(uint32_t count, uint32_t size, uint32_t alignment)
{
    if (count == 0u || size == 0u)
    {
        return 0u;
    }
    if (count > (std::numeric_limits<uint32_t>::max() / size))
    {
        return 0u;
    }

    const uint32_t totalSize = count * size;
    const uint32_t guestAddr = guestMalloc(totalSize, alignment);
    if (guestAddr != 0u)
    {
        uint8_t *rdram = m_memory.getRDRAM();
        if (rdram)
        {
            uint32_t physAddr = guestAddr & PS2_RAM_MASK;
            if (physAddr + totalSize <= PS2_RAM_SIZE)
                std::memset(rdram + physAddr, 0, totalSize);
        }
    }

    return guestAddr;
}

uint32_t PS2Runtime::guestRealloc(uint32_t guestAddr, uint32_t newSize, uint32_t alignment)
{
    if (guestAddr == 0u)
    {
        return guestMalloc(newSize, alignment);
    }
    if (newSize == 0u)
    {
        guestFree(guestAddr);
        return 0u;
    }

    if (newSize > (std::numeric_limits<uint32_t>::max() - (kGuestHeapDefaultAlignment - 1u)))
    {
        return 0u;
    }

    const uint32_t normalizedAlignment = normalizeGuestHeapAlignment(alignment);
    const uint32_t requestedSize = alignGuestHeapValue(newSize, kGuestHeapDefaultAlignment);

    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    ensureGuestHeapInitializedLocked();

    const int32_t index = findGuestHeapBlockIndexLocked(guestAddr);
    if (index < 0)
    {
        return 0u;
    }

    const size_t blockIndex = static_cast<size_t>(index);
    const uint32_t oldAddr = m_guestHeapBlocks[blockIndex].addr;
    const uint32_t oldSize = m_guestHeapBlocks[blockIndex].size;

    if (requestedSize <= oldSize)
    {
        if (requestedSize < oldSize)
        {
            const uint32_t tailAddr = oldAddr + requestedSize;
            const uint32_t tailSize = oldSize - requestedSize;
            m_guestHeapBlocks[blockIndex].size = requestedSize;
            m_guestHeapBlocks.insert(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(blockIndex + 1u),
                                     GuestHeapBlock{tailAddr, tailSize, true});
            coalesceGuestHeapLocked();
        }
        return oldAddr;
    }

    if (blockIndex + 1u < m_guestHeapBlocks.size())
    {
        GuestHeapBlock &next = m_guestHeapBlocks[blockIndex + 1u];
        const uint64_t blockEnd = static_cast<uint64_t>(m_guestHeapBlocks[blockIndex].addr) +
                                  static_cast<uint64_t>(m_guestHeapBlocks[blockIndex].size);
        if (next.free && blockEnd == next.addr)
        {
            const uint64_t combined = static_cast<uint64_t>(m_guestHeapBlocks[blockIndex].size) +
                                      static_cast<uint64_t>(next.size);
            if (combined >= requestedSize)
            {
                const uint32_t extraNeeded = requestedSize - m_guestHeapBlocks[blockIndex].size;
                m_guestHeapBlocks[blockIndex].size = requestedSize;
                if (next.size == extraNeeded)
                {
                    m_guestHeapBlocks.erase(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(blockIndex + 1u));
                }
                else
                {
                    next.addr += extraNeeded;
                    next.size -= extraNeeded;
                }
                m_guestHeapEnd = std::max(m_guestHeapEnd, oldAddr + requestedSize);
                return oldAddr;
            }
        }
    }

    const uint32_t newAddr = allocateGuestBlockLocked(newSize, normalizedAlignment);
    if (newAddr == 0u)
    {
        return 0u;
    }

    uint8_t *rdram = m_memory.getRDRAM();
    if (rdram)
    {
        const uint32_t copyBytes = std::min(oldSize, newSize);
        uint32_t dstPhys = newAddr & PS2_RAM_MASK;
        uint32_t srcPhys = oldAddr & PS2_RAM_MASK;
        if (dstPhys + copyBytes <= PS2_RAM_SIZE && srcPhys + copyBytes <= PS2_RAM_SIZE)
            std::memmove(rdram + dstPhys, rdram + srcPhys, copyBytes);
    }

    freeGuestBlockLocked(oldAddr);
    return newAddr;
}

void PS2Runtime::guestFree(uint32_t guestAddr)
{
    if (guestAddr == 0u)
    {
        return;
    }

    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    ensureGuestHeapInitializedLocked();
    freeGuestBlockLocked(guestAddr);
}

uint32_t PS2Runtime::guestHeapBase() const
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    return m_guestHeapConfigured ? m_guestHeapBase : m_guestHeapSuggestedBase;
}

uint32_t PS2Runtime::guestHeapEnd() const
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    return m_guestHeapConfigured ? m_guestHeapEnd : m_guestHeapSuggestedBase;
}

uint32_t PS2Runtime::guestHeapLimit() const
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    return m_guestHeapConfigured ? m_guestHeapLimit : m_guestHeapSuggestedBase;
}

uint32_t PS2Runtime::reserveAsyncCallbackStack(uint32_t size, uint32_t alignment)
{
    if (size == 0u)
    {
        return 0u;
    }

    const uint32_t normalizedAlignment = normalizeGuestHeapAlignment(alignment);
    const uint32_t allocSize = alignGuestHeapValue(size, kGuestHeapDefaultAlignment);
    if (allocSize == 0u)
    {
        return 0u;
    }

    std::lock_guard<std::mutex> lock(m_asyncCallbackStackMutex);
    uint32_t top = m_asyncCallbackStackTop;
    if (top > PS2_RAM_SIZE)
    {
        top = PS2_RAM_SIZE;
    }
    top &= ~(kGuestHeapDefaultAlignment - 1u);

    if (top <= allocSize)
    {
        return 0u;
    }

    uint32_t base = top - allocSize;
    base &= ~(normalizedAlignment - 1u);
    if (base < m_asyncCallbackStackFloor || base >= top)
    {
        return 0u;
    }

    m_asyncCallbackStackTop = base;
    return top - 0x10u;
}

void PS2Runtime::excludeAsyncCallbackStackRange(uint32_t base, uint32_t end)
{
    std::lock_guard<std::mutex> lock(m_asyncCallbackStackMutex);
    if (end <= m_asyncCallbackStackFloor || base >= m_asyncCallbackStackTop)
    {
        return;
    }
    const uint32_t alignedBase = base & ~(kGuestHeapDefaultAlignment - 1u);
    // A main stack that covers the whole reservation leaves no callback stack space.
    m_asyncCallbackStackTop = std::max(m_asyncCallbackStackFloor, alignedBase);
}

namespace
{
    // Offset of a naturally aligned access inside the scratchpad, or PS2_SCRATCHPAD_SIZE.
    template <typename T>
    inline uint32_t scratchpadSlot(uint32_t address)
    {
        const uint32_t offset = address - PS2_SCRATCHPAD_BASE;
        return offset < PS2_SCRATCHPAD_SIZE && (offset & (sizeof(T) - 1u)) == 0u ? offset : PS2_SCRATCHPAD_SIZE;
    }
}

uint8_t PS2Runtime::LoadUpper8(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    if (const uint32_t slot = scratchpadSlot<uint8_t>(vaddr); slot != PS2_SCRATCHPAD_SIZE)
    {
        uint8_t value;
        std::memcpy(&value, m_memory.getScratchpad() + slot, sizeof(value));
        return value;
    }
    return isSpecialAddress(vaddr) ? Load8(rdram, ctx, vaddr) : FAST_READ8(vaddr);
}

uint16_t PS2Runtime::LoadUpper16(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    if (const uint32_t slot = scratchpadSlot<uint16_t>(vaddr); slot != PS2_SCRATCHPAD_SIZE)
    {
        uint16_t value;
        std::memcpy(&value, m_memory.getScratchpad() + slot, sizeof(value));
        return value;
    }
    return isSpecialAddress(vaddr) ? Load16(rdram, ctx, vaddr) : FAST_READ16(vaddr);
}

uint32_t PS2Runtime::LoadUpper32(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    if (const uint32_t slot = scratchpadSlot<uint32_t>(vaddr); slot != PS2_SCRATCHPAD_SIZE)
    {
        uint32_t value;
        std::memcpy(&value, m_memory.getScratchpad() + slot, sizeof(value));
        return value;
    }
    return isSpecialAddress(vaddr) ? Load32(rdram, ctx, vaddr) : FAST_READ32(vaddr);
}

uint64_t PS2Runtime::LoadUpper64(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    if (const uint32_t slot = scratchpadSlot<uint64_t>(vaddr); slot != PS2_SCRATCHPAD_SIZE)
    {
        uint64_t value;
        std::memcpy(&value, m_memory.getScratchpad() + slot, sizeof(value));
        return value;
    }
    return isSpecialAddress(vaddr) ? Load64(rdram, ctx, vaddr) : FAST_READ64(vaddr);
}

__m128i PS2Runtime::LoadUpper128(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    if (const uint32_t slot = scratchpadSlot<__m128i>(vaddr & ~0xFu); slot != PS2_SCRATCHPAD_SIZE)
    {
        __m128i value;
        std::memcpy(&value, m_memory.getScratchpad() + slot, sizeof(value));
        return value;
    }
    return isSpecialAddress(vaddr) ? Load128(rdram, ctx, vaddr) : FAST_READ128(vaddr);
}

void PS2Runtime::StoreUpper8(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint8_t value)
{
    if (const uint32_t slot = scratchpadSlot<uint8_t>(vaddr); slot != PS2_SCRATCHPAD_SIZE)
    {
        std::memcpy(m_memory.getScratchpad() + slot, &value, sizeof(value));
    }
    else if (isSpecialAddress(vaddr))
        Store8(rdram, ctx, vaddr, value);
    else
        FAST_WRITE8(vaddr, value);
}

void PS2Runtime::StoreUpper16(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint16_t value)
{
    if (const uint32_t slot = scratchpadSlot<uint16_t>(vaddr); slot != PS2_SCRATCHPAD_SIZE)
    {
        std::memcpy(m_memory.getScratchpad() + slot, &value, sizeof(value));
    }
    else if (isSpecialAddress(vaddr))
        Store16(rdram, ctx, vaddr, value);
    else
        FAST_WRITE16(vaddr, value);
}

void PS2Runtime::StoreUpper32(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint32_t value)
{
    if (const uint32_t slot = scratchpadSlot<uint32_t>(vaddr); slot != PS2_SCRATCHPAD_SIZE)
    {
        std::memcpy(m_memory.getScratchpad() + slot, &value, sizeof(value));
        if (m_memory.hasCompletedDmacCauses())
            drainCompletedDmacHandlers(rdram);
    }
    else if (isSpecialAddress(vaddr))
        Store32(rdram, ctx, vaddr, value);
    else
        FAST_WRITE32(vaddr, value);
}

void PS2Runtime::StoreUpper64(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint64_t value)
{
    if (const uint32_t slot = scratchpadSlot<uint64_t>(vaddr); slot != PS2_SCRATCHPAD_SIZE)
    {
        std::memcpy(m_memory.getScratchpad() + slot, &value, sizeof(value));
    }
    else if (isSpecialAddress(vaddr))
        Store64(rdram, ctx, vaddr, value);
    else
        FAST_WRITE64(vaddr, value);
}

void PS2Runtime::StoreUpper128(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, __m128i value)
{
    if (const uint32_t slot = scratchpadSlot<__m128i>(vaddr & ~0xFu); slot != PS2_SCRATCHPAD_SIZE)
    {
        std::memcpy(m_memory.getScratchpad() + slot, &value, sizeof(value));
    }
    else if (isSpecialAddress(vaddr))
        Store128(rdram, ctx, vaddr, value);
    else
        FAST_WRITE128(vaddr, value);
}

uint8_t PS2Runtime::Load8(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    try
    {
        return m_memory.read8(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0;
    }
}

uint16_t PS2Runtime::Load16(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    try
    {
        return m_memory.read16(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0;
    }
}

uint32_t PS2Runtime::Load32(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    try
    {
        return m_memory.read32(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0;
    }
}

uint64_t PS2Runtime::Load64(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    try
    {
        return m_memory.read64(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0;
    }
}

__m128i PS2Runtime::Load128(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    try
    {
        return m_memory.read128(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return _mm_setzero_si128();
    }
}

void PS2Runtime::Store8(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint8_t value)
{
    ps2TraceGuestWrite(rdram, vaddr, 1u, value, 0u, "WRITE8", ctx);
    try
    {
        m_memory.write8(vaddr, value);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store16(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint16_t value)
{
    ps2TraceGuestWrite(rdram, vaddr, 2u, value, 0u, "WRITE16", ctx);
    try
    {
        m_memory.write16(vaddr, value);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store32(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint32_t value)
{
    ps2TraceGuestWrite(rdram, vaddr, 4u, value, 0u, "WRITE32", ctx);
    try
    {
        m_memory.write32(vaddr, value);
        drainCompletedDmacHandlers(rdram);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store64(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint64_t value)
{
    ps2TraceGuestWrite(rdram, vaddr, 8u, value, 0u, "WRITE64", ctx);
    try
    {
        m_memory.write64(vaddr, value);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store128(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, __m128i value)
{
    alignas(16) uint64_t _parts[2];
    _mm_storeu_si128(reinterpret_cast<__m128i *>(_parts), value);
    ps2TraceGuestWrite(rdram, vaddr, 16u, _parts[0], _parts[1], "WRITE128", ctx);
    try
    {
        m_memory.write128(vaddr, value);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::kickGifDmaChainFromMMIO(uint8_t *rdram,
                                         R5900Context *ctx,
                                         uint32_t dPcrValue,
                                         uint32_t dStatValue,
                                         uint32_t tadr,
                                         uint32_t chcr)
{
    constexpr uint32_t D_PCR = 0x1000E020u;
    constexpr uint32_t D_STAT = 0x1000E010u;
    constexpr uint32_t GIF_TADR = 0x1000A030u;
    constexpr uint32_t GIF_CHCR = 0x1000A000u;

    ps2TraceGuestWrite(rdram, D_PCR, 4u, dPcrValue, 0u, "WRITE32", ctx);
    m_memory.writeIORegister(D_PCR, dPcrValue);
    ps2TraceGuestWrite(rdram, D_STAT, 4u, dStatValue, 0u, "WRITE32", ctx);
    m_memory.writeIORegister(D_STAT, dStatValue);
    ps2TraceGuestWrite(rdram, GIF_TADR, 4u, tadr, 0u, "WRITE32", ctx);
    m_memory.writeIORegister(GIF_TADR, tadr);
    ps2TraceGuestWrite(rdram, GIF_CHCR, 4u, chcr, 0u, "WRITE32", ctx);
    if (m_memory.tryProcessNativeGifImageUploadChain(m_gs, tadr, chcr))
    {
        drainCompletedDmacHandlers(rdram);
        return;
    }
    if (m_memory.tryProcessNativeGifPackedChain(m_gs, tadr, chcr))
    {
        drainCompletedDmacHandlers(rdram);
        return;
    }
    m_memory.writeIORegister(GIF_CHCR, chcr);
    m_memory.processPendingTransfers();
    drainCompletedDmacHandlers(rdram);
}

void PS2Runtime::requestStop()
{
    m_stopRequested.store(true, std::memory_order_relaxed);
    if (m_eeScheduler)
    {
        m_eeScheduler->requestStop();
    }
}

void PS2Runtime::onHostVBlank()
{
    const uint64_t count = m_hostVBlankCount.fetch_add(1, std::memory_order_relaxed) + 1;
    if (m_headlessFrames != 0 && count >= m_headlessFrames)
        requestStop();
    ps2cheats::apply(m_memory.getRDRAM(), [this](uint32_t address) { return resolveRecompiledFunction(address); });
}

bool PS2Runtime::isStopRequested() const
{
    return m_stopRequested.load(std::memory_order_relaxed);
}

EeScheduler &PS2Runtime::eeScheduler()
{
    return *m_eeScheduler;
}

const EeScheduler &PS2Runtime::eeScheduler() const
{
    return *m_eeScheduler;
}

namespace ps2_stubs
{
    bool memoryCardStateIdle();
    bool mpegStateIdle();
    void stateMemoryCard(ps2x::StateArchive &a);
    void stateCd(ps2x::StateArchive &a);
    void statePad(ps2x::StateArchive &a);
    void stateSif(ps2x::StateArchive &a);
    void stateAudio(ps2x::StateArchive &a);
    void stateMpeg(ps2x::StateArchive &a);
}

namespace ps2_syscalls
{
    void stateRpc(ps2x::StateArchive &a);
}

bool PS2Runtime::canSaveMachineState() const
{
    return m_eeScheduler->canSaveState() && m_vfs.stateReady() &&
           ps2_stubs::memoryCardStateIdle() && ps2_stubs::mpegStateIdle();
}

void PS2Runtime::machineState(ps2x::StateArchive &a)
{
    m_memory.syncGraphics();
    if (a.loading())
        m_gs.stopCapture();
    m_eeScheduler->state(a);
    m_memory.state(a);
    a.section("vu", [&] { a(m_vu0, m_vu1); });
    m_gs.state(a);
    a.section("gif", [&] { a(m_gifArbiter); });
    m_iopSubsystem->state(a);

    a.section("kernel", [&]
    {
        {
            std::lock_guard lock(m_eeKernelStateMutex);
            a(m_eeExitHandlers, m_eeSyscallOverrides, m_eeSyscallMirrorAddresses);
        }
        {
            std::lock_guard lock(m_guestHeapMutex);
            a(m_guestHeapBlocks, m_guestHeapBase, m_guestHeapEnd, m_guestHeapLimit,
              m_guestHeapSuggestedBase, m_guestHeapConfigured);
            if (m_guestHeapBase > m_guestHeapEnd || m_guestHeapEnd > m_guestHeapLimit || m_guestHeapLimit > PS2_RAM_SIZE)
                throw std::runtime_error("Invalid guest heap bounds");
        }
        {
            std::lock_guard lock(m_asyncCallbackStackMutex);
            a(m_asyncCallbackStackFloor, m_asyncCallbackStackTop);
            if (m_asyncCallbackStackFloor > m_asyncCallbackStackTop || m_asyncCallbackStackTop > PS2_RAM_SIZE)
                throw std::runtime_error("Invalid guest callback stack");
        }
    });

    a.section("services", [&]
    {
        m_iopHost->state(a);
        const auto &paths = getIoPaths();
        m_vfs.state(a, {paths.hostRoot, paths.cdRoot, paths.mcRoot}, m_romDevice);
        ps2_stubs::stateMemoryCard(a);
        ps2_stubs::stateCd(a);
        ps2_stubs::statePad(a);
        ps2_stubs::stateSif(a);
        ps2_stubs::stateAudio(a);
        ps2_stubs::stateMpeg(a);
        ps2_syscalls::stateRpc(a);
    });
}

void PS2Runtime::discardHostAudioAfterRestore()
{
    m_iopHost->discardHostAudio();
    m_audioBackend.stopAll();
    m_eeScheduler->rebaseStateDeadlines();
}

void PS2Runtime::postEeEvent(EeEvent event)
{
    m_eeScheduler->postEvent(event);
}

bool PS2Runtime::eeCheckpointDue(uint32_t cycles) noexcept
{
    return m_eeScheduler->checkDue(cycles);
}

[[noreturn]] void PS2Runtime::eeWaitVSyncTicks(uint32_t ticks, uint32_t resumePc)
{
    const uint64_t currentTick = m_eeScheduler->currentVSyncTick();
    const uint64_t waitTicks = std::max<uint64_t>(1u, ticks);
    m_eeScheduler->waitVSync(currentTick + waitTicks - 1u,
                             0,
                             [resumePc](R5900Context &context)
                             {
                                 context.pc = resumePc;
                             });
}

void PS2Runtime::addEeExitHandler(int threadId, uint32_t function, uint32_t argument)
{
    std::lock_guard lock(m_eeKernelStateMutex);
    m_eeExitHandlers[threadId].push_back({function, argument});
}

std::vector<PS2Runtime::EeExitHandlerRegistration> PS2Runtime::takeEeExitHandlers(int threadId)
{
    std::lock_guard lock(m_eeKernelStateMutex);
    auto it = m_eeExitHandlers.find(threadId);
    if (it == m_eeExitHandlers.end())
    {
        return {};
    }
    auto handlers = std::move(it->second);
    m_eeExitHandlers.erase(it);
    return handlers;
}

void PS2Runtime::removeEeExitHandlers(int threadId)
{
    std::lock_guard lock(m_eeKernelStateMutex);
    m_eeExitHandlers.erase(threadId);
}

bool PS2Runtime::findEeSyscallOverride(uint32_t syscallNumber, uint32_t &handler) const
{
    std::lock_guard lock(m_eeKernelStateMutex);
    const auto it = m_eeSyscallOverrides.find(syscallNumber);
    if (it == m_eeSyscallOverrides.end())
    {
        return false;
    }
    handler = it->second;
    return true;
}

void PS2Runtime::setEeSyscallOverride(uint8_t *rdram, uint32_t syscallNumber, uint32_t handler)
{
    constexpr uint32_t kTableBase = 0x80011F80u & 0x1FFFFFFFu;
    constexpr uint32_t kMirrorLimit = 0x00080000u;
    const int64_t offset = static_cast<int64_t>(static_cast<int32_t>(syscallNumber)) * 4;
    const int64_t address = static_cast<int64_t>(kTableBase) + offset;

    std::lock_guard lock(m_eeKernelStateMutex);
    if (handler == 0u)
    {
        m_eeSyscallOverrides.erase(syscallNumber);
    }
    else
    {
        m_eeSyscallOverrides[syscallNumber] = handler;
    }
    if (!rdram || address < 0 || address + 4 > kMirrorLimit)
    {
        return;
    }
    const uint32_t guestAddress = static_cast<uint32_t>(address);
    std::memcpy(rdram + guestAddress, &handler, sizeof(handler));
    if (handler == 0u)
    {
        m_eeSyscallMirrorAddresses.erase(guestAddress);
    }
    else
    {
        m_eeSyscallMirrorAddresses.insert(guestAddress);
    }
}

void PS2Runtime::initializeEeKernelState(uint8_t *rdram)
{
    if (!rdram)
    {
        return;
    }
    constexpr uint32_t kTableGuestBase = 0x80011F80u;
    constexpr uint32_t kTableBase = kTableGuestBase & 0x1FFFFFFFu;
    constexpr uint32_t kMirrorLimit = 0x00080000u;
    constexpr uint32_t kProbeBase = 0x000002F0u;

    std::lock_guard lock(m_eeKernelStateMutex);
    for (const uint32_t address : m_eeSyscallMirrorAddresses)
    {
        const uint32_t zero = 0u;
        std::memcpy(rdram + address, &zero, sizeof(zero));
    }
    m_eeSyscallMirrorAddresses.clear();
    const uint32_t high = kTableGuestBase >> 16;
    const uint32_t low = kTableGuestBase & 0xFFFFu;
    std::memcpy(rdram + kProbeBase, &high, sizeof(high));
    std::memcpy(rdram + kProbeBase + 8u, &low, sizeof(low));
    m_eeSyscallMirrorAddresses.insert(kProbeBase);
    m_eeSyscallMirrorAddresses.insert(kProbeBase + 8u);

    for (const auto &[syscallNumber, handler] : m_eeSyscallOverrides)
    {
        const int64_t offset = static_cast<int64_t>(static_cast<int32_t>(syscallNumber)) * 4;
        const int64_t address = static_cast<int64_t>(kTableBase) + offset;
        if (address < 0 || address + 4 > kMirrorLimit)
        {
            continue;
        }
        const uint32_t guestAddress = static_cast<uint32_t>(address);
        std::memcpy(rdram + guestAddress, &handler, sizeof(handler));
        m_eeSyscallMirrorAddresses.insert(guestAddress);
    }
}

void PS2Runtime::HandleIntegerOverflow(R5900Context *ctx)
{
    raiseCop0Exception(ctx, EXCEPTION_INTEGER_OVERFLOW);
}

void PS2Runtime::selectStateSlot(unsigned slot) noexcept
{
    if (slot < SaveStateManager::Slots)
        m_stateSlot = slot;
}

void PS2Runtime::toggleFastForward()
{
    m_fastForward = !m_fastForward;
    ps2session::line("[game] fast forward %s", m_fastForward ? "on" : "off");
    hostclock::setSpeedPercent(unsigned(m_fastForward ? m_hostSettings.fastSpeed : m_hostSettings.speed));
    auto present = m_hostSettings.present;
    present.noWait = m_fastForward;
    m_gs.setPresentationOptions(present);
}

void PS2Runtime::applyHostSettings()
{
    const auto &next = m_hostSettings;
    const auto &old = m_appliedHostSettings;
    hostclock::setSpeedPercent(unsigned(m_fastForward ? next.fastSpeed : next.speed));
    hostclock::setVolumePercent(next.mute ? 0u : unsigned(next.volume));
    m_saveStates->setKeepBackup(next.stateBackup);
    m_memory.wantGraphicsThread(next.vuThread);
    for (int port = 0; port < 2; ++port)
        if (!m_settingsApplied || next.memoryCards[port] != old.memoryCards[port])
            ps2_stubs::chooseMemoryCard(port, next.memoryCards[port]);
    if (!m_settingsApplied || next.scale != old.scale)
        m_gs.setVulkanScale(next.scale);
    if (!m_settingsApplied || next.textureFilter != old.textureFilter)
        m_gs.setVulkanTextureFilter(next.textureFilter);
    if (!m_settingsApplied || next.present != old.present)
    {
        auto present = next.present;
        present.noWait = m_fastForward;
        m_gs.setPresentationOptions(present);
    }
    if (m_settingsApplied && (next.textureReplace != old.textureReplace || next.textureDump != old.textureDump))
        m_gs.setTexturePackModes(next.textureReplace, next.textureDump);

    if (m_sdlHost)
        m_sdlHost->configure(next);
#if !defined(PLATFORM_VITA) && !defined(__ANDROID__)
    else if (!m_headless && IsWindowReady())
    {
        if ((!m_settingsApplied || next.fullscreen != old.fullscreen) && next.fullscreen != IsWindowFullscreen())
            ToggleFullscreen();
        if (!next.fullscreen && next.width > 0 && next.height > 0 &&
            (!m_settingsApplied || next.width != old.width || next.height != old.height))
            SetWindowSize(next.width, next.height);
        if (next.present.sync == ps2host::Sync::Off)
            ClearWindowState(FLAG_VSYNC_HINT);
        else
            SetWindowState(FLAG_VSYNC_HINT);
    }
#endif
    // For the log: the options as they are at the start, and again when one that matters changes.
    static constexpr const char *kAspect[] = {"source", "tv", "wide", "fill", "ultrawide", "superwide"};
    static constexpr const char *kSync[] = {"off", "fifo", "mailbox"};
    static constexpr const char *kAntiAliasing[] = {"off", "fxaa", "smaa"};
    char options[512];
    std::snprintf(options, sizeof(options),
                  "window %dx%d%s, monitor %.2f Hz, resolution %dx, aspect %s, vsync %s, anti-aliasing %s, fsr %s, texture filter %d, "
                  "texture pack %s, texture dump %s, vu1 thread %s, speed %d%%, fast forward %d%%",
                  next.width, next.height, next.fullscreen ? " fullscreen" : "", hostclock::monitorRate(), next.scale,
                  kAspect[static_cast<unsigned>(next.present.aspect)], kSync[static_cast<unsigned>(next.present.sync)],
                  kAntiAliasing[static_cast<unsigned>(next.present.antiAliasing)], next.present.fsr ? "on" : "off", next.textureFilter,
                  next.textureReplace ? "on" : "off", next.textureDump ? "on" : "off", next.vuThread ? "on" : "off", next.speed, next.fastSpeed);
    if (m_loggedOptions != options)
    {
        m_loggedOptions = options;
        ps2session::line("[settings] %s", options);
    }
    m_appliedHostSettings = next;
    m_settingsApplied = true;
}

std::string PS2Runtime::saveHostSettings()
{
    if (m_sdlHost)
        m_hostSettings.fullscreen = m_sdlHost->fullscreen();
#if !defined(PLATFORM_VITA) && !defined(__ANDROID__)
    else if (IsWindowReady())
        m_hostSettings.fullscreen = IsWindowFullscreen();
#endif
    if (m_hostSettings.rememberPosition)
    {
        if (m_sdlHost)
            m_sdlHost->rememberWindow(m_hostSettings);
#if !defined(PLATFORM_VITA) && !defined(__ANDROID__)
        else if (IsWindowReady() && !IsWindowFullscreen() && !IsWindowMaximized() && !IsWindowMinimized())
        {
            const auto position = GetWindowPosition();
            m_hostSettings.x = int(position.x);
            m_hostSettings.y = int(position.y);
            m_hostSettings.width = GetScreenWidth();
            m_hostSettings.height = GetScreenHeight();
        }
#endif
    }
    std::string error;
    if (!ps2host::save(m_hostSettings, m_hostSettingsPath, error))
        return error;
    return "Saved " + m_hostSettingsPath.string();
}

void PS2Runtime::run()
{
    m_stopRequested.store(false, std::memory_order_relaxed);
    m_hostVBlankCount.store(0, std::memory_order_relaxed);
    m_gameConfigurationLocked = true;
    ps2_syscalls::resetGuestKernelPools();
    ps2_stubs::resetSifState();
    ps2_stubs::resetCdReadCallback();
    resetIop();
    ps2_stubs::resetAudioStubState();
    ps2_stubs::resetMpegStubState();
    initializeEeKernelState(m_memory.getRDRAM());
    m_cpuContext.r[4] = _mm_setzero_si128();
    m_cpuContext.r[5] = _mm_setzero_si128();
    m_cpuContext.r[29] = _mm_set_epi64x(0, static_cast<int64_t>(PS2_RAM_SIZE - 0x10u));
    m_debugPc.store(m_cpuContext.pc, std::memory_order_relaxed);
    m_debugRa.store(static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[31], 0)), std::memory_order_relaxed);
    m_debugSp.store(static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[29], 0)), std::memory_order_relaxed);
    m_debugGp.store(static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[28], 0)), std::memory_order_relaxed);

    RUNTIME_LOG("Starting execution at address 0x" << std::hex << m_cpuContext.pc << std::dec);

    Texture2D frameTex{};
    if (!m_sdlHost && !m_headless)
    {
        Image blank = GenImageColor(FB_WIDTH, FB_HEIGHT, BLANK);
        frameTex = LoadTextureFromImage(blank);
        UnloadImage(blank);
    }

    std::atomic<bool> gameThreadFinished{false};

    const bool wantsVulkan = m_hostSettings.backend == ps2host::Backend::Vulkan;
    GSTexturePackOptions textures;
    if (!gameStorageKey().empty())
    {
        textures.directory = std::filesystem::path(m_hostSettings.textureRoot) / gameStorageKey();
    }
    textures.replace = m_hostSettings.textureReplace;
    textures.dump = m_hostSettings.textureDump;
    if (textures.directory.empty() && (textures.replace || textures.dump))
        std::cerr << "[texture-pack] No game storage key is available" << std::endl;

    if (!m_gameMenu.title.empty())
    {
        ps2host::menu().title = m_gameMenu.title;
        if (m_sdlHost)
            m_sdlHost->setTitle(m_gameMenu.title.c_str());
    }

    SDL_Window *nativeWindow = m_sdlHost ? m_sdlHost->vulkanWindow() : nullptr;
    const bool nativeVulkan = nativeWindow && m_gs.startVulkanRenderer(nativeWindow, textures);
    if (nativeWindow && !nativeVulkan)
    {
        std::cerr << "[sdl-vulkan] Native presentation unavailable, using the SDL texture presenter" << std::endl;
        if (!m_sdlHost->usePixelPresentation())
            throw std::runtime_error("Cannot create the SDL texture presenter");
    }
    const bool usingVulkan = nativeVulkan || (wantsVulkan && m_gs.startVulkanRenderer(nullptr, textures));
    if (wantsVulkan && !usingVulkan)
        std::cerr << "[vulkan-gs] backend unavailable, using the CPU rasterizer" << std::endl;
    if (!usingVulkan && (textures.replace || textures.dump))
        std::cerr << "[texture-pack] Texture packs require the Vulkan renderer" << std::endl;

    // The CPU backend can rasterize asynchronously unless PS2X_GS_ASYNC=0.
    if (!usingVulkan)
    {
        const char *asyncSetting = std::getenv("PS2X_GS_ASYNC");
        if (!asyncSetting || asyncSetting[0] != '0')
        {
            auto backend = std::make_unique<GSCpuBackend>();
            backend->SetAsync(true);
            backend->SetDisplayRegisters(&m_memory.gs());
            m_gs.setRasterBackend(std::move(backend));
        }
    }

    m_settingsApplied = false;
    applyHostSettings();
    if (const char *capture = std::getenv("PS2X_GS_CAPTURE"); capture && *capture)
        if (!m_gs.startCapture(capture))
            std::cerr << "[gs-capture] Cannot create " << capture << '\n';

    std::ofstream profile;
    if (const char *path = std::getenv("PS2X_PROFILE_FILE"); path && *path)
    {
        profile.open(path);
        if (profile)
            profile << "elapsed_ms,vblanks,host_updates,guest_pc,audio_frames,audio_underruns,audio_dropped_frames\n";
        else
            std::cerr << "[profile] Cannot open " << path << '\n';
    }
    const auto profileStart = std::chrono::steady_clock::now();
    auto nextSample = profileStart;
    uint64_t hostUpdates = 0;
    ps2host::ShortcutState shortcutState;
    const auto sampleProfile = [&](bool final)
    {
        const auto now = std::chrono::steady_clock::now();
        if (!profile.is_open() || !profile || (!final && now < nextSample))
            return;
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - profileStart).count();
        profile << elapsed << ',' << m_hostVBlankCount.load(std::memory_order_relaxed) << ',' << hostUpdates << ','
                << m_debugPc.load(std::memory_order_relaxed) << ',' << spu2AudioPushedFrames() << ','
                << spu2AudioUnderruns() << ',' << spu2AudioLatencyDroppedFrames() << '\n';
        nextSample = now + std::chrono::milliseconds(500);
    };

    ps2session::watchGame(&m_debugPc, &m_debugRa, &m_hostVBlankCount);
    if (m_gameIdentity && m_gameIdentity->crc32)
        ps2session::line("[game] %s, crc %08x", m_gameIdentity->elfName.c_str(), *m_gameIdentity->crc32);
    m_saveStates->begin();
    std::thread gameThread([&]()
                           {
        ThreadNaming::SetCurrentThreadName("GameThread");
        ps2session::protectThread();
        ps2stats::startProfiler();
        try
        {
            m_eeScheduler->reset(m_memory.getRDRAM(), m_cpuContext);
            m_eeScheduler->run();
            uint32_t pc = m_debugPc.load(std::memory_order_relaxed);
            RUNTIME_LOG("Game thread returned. PC=0x" << std::hex << pc
                      << " RA=0x" << static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[31], 0)) << std::dec << std::endl);
        }
        catch (const std::exception &e)
        {
            std::cerr << "Error during program execution: " << e.what() << std::endl;
            ps2session::writeGameState();
        }
        catch (...)
        {
            std::cerr << "Error during program execution: unknown exception" << std::endl;
        }
        gameThreadFinished.store(true, std::memory_order_release); });

    const auto handleShortcuts = [&](uint32_t pressed)
    {
        using namespace ps2host;
        const auto hit = [&](Action action) { return (pressed & (1u << action)) != 0; };
        if (!pressed)
            return;
        if (pressed & kEsc)
        {
            if (menu().open)
                menuBack();
            else
                openMenu(true);
        }
        else if (hit(ActMenu))
            openMenu(!menu().open);
        if (menu().open)
            return;
        bool changed = false;
        ps2host::setOverlayLanguage(m_hostSettings.language);
        if (hit(ActFast))
            toggleFastForward();
        if (hit(ActFullscreen))
            m_hostSettings.fullscreen = !m_hostSettings.fullscreen, changed = true;
        if (hit(ActScale))
            m_hostSettings.scale = m_hostSettings.scale >= 4 ? 1 : m_hostSettings.scale * 2, changed = true;
        if (hit(ActFps))
            m_hostSettings.showFps = !m_hostSettings.showFps, changed = true;
        if (hit(ActMute))
            m_hostSettings.mute = !m_hostSettings.mute, changed = true;
        if (hit(ActTextures))
            m_hostSettings.textureReplace = !m_hostSettings.textureReplace, changed = true;
        if (hit(ActDump))
            m_hostSettings.textureDump = !m_hostSettings.textureDump, changed = true;
        if (hit(ActScale))
            ps2host::notify(std::string(ps2host::overlayText("Internal resolution")) + ": " + std::to_string(m_hostSettings.scale) + "x");
        if (hit(ActMute))
            ps2host::notify(ps2host::overlayText(m_hostSettings.mute ? "Sound off" : "Sound on"));
        if (hit(ActTextures))
            ps2host::notify(ps2host::overlayText(m_hostSettings.textureReplace ? "Texture pack on" : "Texture pack off"));
        if (hit(ActDump))
            ps2host::notify(ps2host::overlayText(m_hostSettings.textureDump ? "Texture dump on" : "Texture dump off"));
        if (changed)
        {
            applyHostSettings();
            if (const std::string said = saveHostSettings(); said.rfind("Saved", 0) != 0)
                std::cerr << "[settings] " << said << '\n';
        }
        if (hit(ActNextSlot))
        {
            m_stateSlot = (m_stateSlot + 1u) % SaveStateManager::Slots;
            std::string said = "Slot " + std::to_string(m_stateSlot + 1u);
            const SaveStateManager::SlotInfo info = m_saveStates->slot(m_stateSlot);
            char when[40] = "";
            if (!info.occupied)
                said += std::string(" - ") + ps2host::overlayText("Empty");
            else if (const std::tm *t = info.timestamp ? std::localtime(&info.timestamp) : nullptr;
                     t && std::strftime(when, sizeof(when), "%d/%m/%Y %H:%M", t))
                said += std::string(" - ") + when;
            ps2host::notify(said);
        }
        if (hit(ActSaveState))
            m_saveStates->save(m_stateSlot);
        else if (hit(ActLoadState))
            m_saveStates->load(m_stateSlot);
    };

    const auto reportStateResult = [&]
    {
        const auto result = m_saveStates->takeResult();
        if (!result)
            return;
        using Status = SaveStateManager::Status;
        const char *message = "";
        const char *notice = "";
        switch (result->status)
        {
        case Status::Saved: message = "saved"; notice = "State saved"; break;
        case Status::Loaded: message = "loaded"; notice = "State loaded"; break;
        case Status::Busy: message = "a state operation is already running"; notice = "Not possible right now, try again"; break;
        case Status::Unavailable: message = "save states are unavailable"; notice = "Not possible right now, try again"; break;
        case Status::Missing: message = "empty"; notice = "Empty"; break;
        case Status::Incompatible: message = "incompatible with this game or runtime"; notice = "From another version"; break;
        case Status::Damaged: message = "damaged state"; notice = "The state could not be read"; break;
        case Status::Unsafe: message = "no safe checkpoint was available"; notice = "Not possible right now, try again"; break;
        case Status::DiskError: message = "file operation failed"; notice = "The state could not be written"; break;
        }
        m_saveStateStatus = "Slot " + std::to_string(result->slot + 1) + ": " + message;
        ps2session::line("[save-state] Slot %u: %s", result->slot + 1u, message);
        ps2session::gap();
        ps2host::setOverlayLanguage(m_hostSettings.language);
        ps2host::notify("Slot " + std::to_string(result->slot + 1) + " - " + ps2host::overlayText(notice));
    };

    auto statusStart = std::chrono::steady_clock::now();
    uint64_t statusVBlanks = 0;
    bool statusFast = false, statusFps = false;
    const auto updateStatusLines = [&]
    {
        const auto now = std::chrono::steady_clock::now();
        const double seconds = std::chrono::duration<double>(now - statusStart).count();
        const bool toggled = statusFast != m_fastForward || statusFps != m_hostSettings.showFps;
        if (!toggled && seconds < 0.5)
            return;
        const uint64_t vblanks = m_hostVBlankCount.load(std::memory_order_relaxed);
        const uint32_t frames = ps2host::takePresentedFrames();
        const double speed = seconds > 0.0 ? double(vblanks - statusVBlanks) / seconds / 59.94 * 100.0 : 0.0;
        statusStart = now;
        statusVBlanks = vblanks;
        statusFast = m_fastForward;
        statusFps = m_hostSettings.showFps;
        // Just after a toggle the interval is too short to measure.
        const std::string percent = toggled ? std::string() : " - " + std::to_string(int(speed + 0.5)) + "%";
        ps2host::setOverlayLanguage(m_hostSettings.language);
        ps2host::setStatusLine(ps2host::Corner::TopRight,
                               m_fastForward ? ">> " + std::string(ps2host::overlayText("Fast forward")) + percent : std::string());
        ps2host::setStatusLine(ps2host::Corner::TopLeft,
                               m_hostSettings.showFps && !toggled
                                   ? std::to_string(int(frames / seconds + 0.5)) + " fps" + percent : std::string());
    };

    uint64_t tick = 0;
    uint64_t lastHostTick = UINT64_MAX;
    uint64_t lastVulkanFrame = 0;
    std::vector<uint8_t> hostPixels;
    while (!isStopRequested() && !gameThreadFinished.load(std::memory_order_acquire))
    {
        reportStateResult();
        sampleProfile(false);
        updateStatusLines();
        ps2session::poll(m_eeScheduler->hostPaused(), spu2AudioUnderruns());
        if (m_headless)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }
        ++hostUpdates;
        if (m_sdlHost)
        {
            if (!m_sdlHost->pump())
                break;
            handleShortcuts(m_sdlHost->takeShortcuts());
            ImDrawData *ui = nullptr;
            if (m_sdlHost->drawUi(*this, ui) && nativeVulkan)
                m_gs.setVulkanUi(ui, ps2host::menu().open);
            if (ps2host::menu().quit)
                break;
            m_eeScheduler->setHostPaused(ps2host::menu().open ||
                                         (m_hostSettings.pauseUnfocused && !m_sdlHost->hasFocus()));
            if (nativeVulkan)
            {
                uint32_t width = 0, height = 0;
                m_sdlHost->drawableSize(width, height);
                m_gs.setVulkanWindowExtent(width, height);
                hostclock::sleepFor(std::chrono::milliseconds(1));
                continue;
            }
            const auto currentTick = m_memory.gs().vsyncTick.load(std::memory_order_acquire);
            bool haveFrame = false;
            uint32_t width = 0, height = 0;
            if (usingVulkan)
            {
                haveFrame = m_gs.copyLatchedHostPresentationFrame(hostPixels, width, height,
                                                                  nullptr, nullptr, nullptr, &lastVulkanFrame);
            }
            else if (lastHostTick != currentTick)
            {
                m_gs.latchHostPresentationFrame();
                haveFrame = m_gs.copyLatchedHostPresentationFrame(hostPixels, width, height);
                if (haveFrame)
                    lastHostTick = currentTick;
            }
            m_sdlHost->present(haveFrame ? hostPixels.data() : nullptr, width, height);
            hostclock::sleepFor(std::chrono::milliseconds(1));
            continue;
        }

        {
            uint32_t pad = 0;
            if (IsGamepadAvailable(0))
                for (const ps2host::PadId &p : ps2host::kPads)
                    if (IsGamepadButtonDown(0, p.raylib))
                        pad |= 1u << p.button;
            const uint32_t pressed = shortcutState.take(
                m_hostSettings,
                [](int code)
                {
                    for (const ps2host::KeyId &k : ps2host::kKeys)
                        if (k.scancode == code)
                            return IsKeyDown(k.raylib);
                    return false;
                },
                pad);
            if (!ps2host::menuCapturing())
                handleShortcuts(pressed);
        }
        if (ps2host::menu().quit)
        {
            requestStop();
            break;
        }
        m_eeScheduler->setHostPaused(ps2host::menu().open ||
                                     (m_hostSettings.pauseUnfocused && !IsWindowFocused()));
        PS2_IF_AGRESSIVE_LOGS({
            tick++;
            if ((tick % 120) == 0)
            {
                uint64_t curDma = m_memory.dmaStartCount();
                uint64_t curGif = m_memory.gifCopyCount();
                uint64_t curGs = m_memory.gsWriteCount();
                uint64_t curVif = m_memory.vifWriteCount();
                const GSRegisters &gs = m_memory.gs();
                const uint32_t dbgPc = m_debugPc.load(std::memory_order_relaxed);
                const uint32_t dbgRa = m_debugRa.load(std::memory_order_relaxed);
                const uint32_t dbgSp = m_debugSp.load(std::memory_order_relaxed);
                const uint32_t dbgGp = m_debugGp.load(std::memory_order_relaxed);
                const auto eeSnapshot = m_eeScheduler->snapshot();

                RUNTIME_LOG("[run:tick] tick=" << tick
                                               << " pc=0x" << std::hex << dbgPc
                                               << " ra=0x" << dbgRa
                                               << " sp=0x" << dbgSp
                                               << " gp=0x" << dbgGp
                                               << " dispfb1=0x" << gs.dispfb1
                                               << " display1=0x" << gs.display1
                                               << std::dec
                                               << " activeThreads=" << eeSnapshot.threads.size()
                                               << " dma=" << curDma
                                               << " gif=" << curGif
                                               << " gsw=" << curGs
                                               << " vif=" << curVif
                                               << std::endl);

            }
        });
        uint32_t presentWidth = FB_WIDTH;
        uint32_t presentHeight = DEFAULT_DISPLAY_HEIGHT;
        UploadFrame(frameTex, this, presentWidth, presentHeight);

        BeginDrawing();
        ClearBackground(BLACK);
        const float srcWidth = static_cast<float>(std::max<uint32_t>(1u, presentWidth));
        const float srcHeight = static_cast<float>(std::max<uint32_t>(1u, presentHeight));
        const float screenWidth = static_cast<float>(GetScreenWidth());
        const float screenHeight = static_cast<float>(GetScreenHeight());
        const auto fit = ps2host::fit(screenWidth, screenHeight, srcWidth, srcHeight, m_hostSettings.present.aspect);
        SetTextureFilter(frameTex, m_hostSettings.present.sharp ? TEXTURE_FILTER_POINT : TEXTURE_FILTER_BILINEAR);
        const Rectangle srcRect{0.0f, 0.0f, srcWidth, srcHeight};
        const Rectangle dstRect{fit.x, fit.y, fit.width, fit.height};
        DrawTexturePro(frameTex, srcRect, dstRect, Vector2{0.0f, 0.0f}, 0.0f, WHITE);
        if (m_hostSettings.showFps)
            DrawFPS(12, 12);
        if (m_debugUiInitialized && m_debugUiDrawCallback)
        {
            m_debugUiDrawCallback(*this, m_debugUiUserData);
        }
        EndDrawing();

        if (WindowShouldClose())
        {
            RUNTIME_LOG("[run] window close requested, breaking out of loop");
            requestStop();
            break;
        }
    }

    if (nativeVulkan)
        m_gs.setVulkanWindowExtent(0, 0);
    requestStop();
    if (gameThread.joinable())
    {
        gameThread.join();
    }
    ps2session::watchGame(nullptr, nullptr, nullptr);
    m_memory.stopGraphicsThread();
    m_gs.stopCapture();
    sampleProfile(true);
    if (const char *output = std::getenv("PS2X_HEADLESS_IMAGE"); m_headless && output && *output)
    {
        uint32_t width = 0, height = 0;
        if (!m_gs.readFinalFrame(hostPixels, width, height) || !ps2host::writePpm(output, width, height, hostPixels))
            std::cerr << "[headless] Cannot write final frame to " << output << '\n';
    }

    if (m_debugUiInitialized && m_debugUiShutdownCallback)
    {
        m_debugUiShutdownCallback(*this, m_debugUiUserData);
        m_debugUiInitialized = false;
    }
    m_saveStates->finish();
    reportStateResult();
    m_gs.stopVulkanRenderer();
    if (m_sdlHost)
    {
        m_padBackend.setSdlHost(nullptr);
        m_sdlHost.reset();
    }
    else
    {
        if (!m_headless)
        {
            UnloadTexture(frameTex);
            CloseWindow();
        }
    }

    RUNTIME_LOG("[run] exiting loop");
}

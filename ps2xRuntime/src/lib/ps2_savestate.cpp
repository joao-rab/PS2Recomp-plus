#include "runtime/savestate.h"

#include "ps2_runtime.h"
#include "ps2x/iop/state_archive.h"
#include "runtime/ee_scheduler.h"
#include "ThreadNaming.h"
#include "zstd.h"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <thread>

namespace
{
    using Clock = std::chrono::steady_clock;
    using Status = SaveStateManager::Status;
    namespace fs = std::filesystem;
    constexpr std::array<char, 8> kMagic{'P','S','2','X','S','T','A','T'};
    constexpr uint32_t kVersion = 1u;
    constexpr uint32_t kEndian = 0x01020304u;
    constexpr auto kWaitForBoundary = std::chrono::seconds(4);

    struct Identity
    {
        uint32_t elfCrc = 0, entry = 0;
        uint32_t backend = 0, abi = 0;
        uint64_t media = 0;
        std::array<char, 64> build{};
        bool operator==(const Identity &) const = default;
    };

    struct Header
    {
        std::array<char, 8> magic = kMagic;
        uint32_t version = kVersion, endian = kEndian;
        Identity identity{};
        int64_t timestamp = 0;
        uint64_t raw = 0, packed = 0;
    };
    static_assert(sizeof(Header) == 128 && std::is_trivially_copyable_v<Header>);
    static_assert(sizeof(PS2X_STATE_BUILD_ID) == 65);

    uint64_t mountedMediaId(const PS2Runtime::IoPaths &paths)
    {
        // The CRC of the boot ELF identifies the executable. Bind external media to its configured path and metadata.
        uint64_t hash = 14695981039346656037ull;
        const auto add = [&](std::string_view bytes)
        {
            for (const unsigned char byte : bytes)
                hash = (hash ^ byte) * 1099511628211ull;
            hash = (hash ^ 0xFFu) * 1099511628211ull;
        };
        for (const auto *path : {&paths.cdImage, &paths.cdRoot, &paths.hostRoot, &paths.mcRoot})
        {
            const auto utf8 = path->generic_u8string();
            add({reinterpret_cast<const char *>(utf8.data()), utf8.size()});
        }

        if (!paths.cdImage.empty())
        {
            std::error_code error;
            const auto size = fs::file_size(paths.cdImage, error);
            add(error ? "missing-size" : std::to_string(size));
            const auto modified = fs::last_write_time(paths.cdImage, error);
            add(error ? "missing-time" : std::to_string(modified.time_since_epoch().count()));
        }
        return hash;
    }

    Identity identityOf(const PS2Runtime &runtime, uint32_t backend)
    {
        const auto &game = runtime.gameIdentity();
        if (!game || !game->crc32 || !backend)
            return {};

        Identity result;
        result.elfCrc = *game->crc32;
        result.entry = game->entryPoint;
        result.backend = backend;
        uint32_t abi = 2166136261u;
        for (const size_t size : {sizeof(void *), sizeof(R5900Context), sizeof(VU1State), sizeof(GSContext),
                                  sizeof(GSVertex), sizeof(EeAlarm), sizeof(VIFRegisters), sizeof(DMARegisters)})
            abi = (abi ^ static_cast<uint32_t>(size)) * 16777619u;
        result.abi = abi;
        result.media = mountedMediaId(PS2Runtime::getIoPaths());
        std::memcpy(result.build.data(), PS2X_STATE_BUILD_ID, result.build.size());
        return result;
    }

    fs::path pathOf(const fs::path &folder, unsigned slot, bool backup)
    {
        return folder / ("slot_" + std::to_string(slot + 1u) + (backup ? ".state.backup" : ".state"));
    }

    Status readHeader(std::ifstream &file, const Identity &identity, Header &header, uint64_t size)
    {
        if (!file.read(header.magic.data(), static_cast<std::streamsize>(header.magic.size())))
            return Status::Damaged;
        constexpr std::array<char, 8> legacy{'R','A','D','S','T','A','T','E'};
        if (header.magic == legacy)
            return Status::Incompatible;
        auto *remaining = reinterpret_cast<char *>(&header) + header.magic.size();
        if (header.magic != kMagic ||
            !file.read(remaining, static_cast<std::streamsize>(sizeof(header) - header.magic.size())))
            return Status::Damaged;
        if (header.version != kVersion || header.endian != kEndian || !(header.identity == identity))
            return Status::Incompatible;
        if (!header.raw || header.raw > ps2x::StateArchive::MaxPayload ||
            !header.packed || header.packed > ZSTD_compressBound(ps2x::StateArchive::MaxPayload) ||
            size != sizeof(header) + header.packed)
            return Status::Damaged;
        return Status::Loaded;
    }

    Status readFile(const fs::path &path, const Identity &identity, std::vector<uint8_t> &raw)
    {
        std::error_code error;
        const auto size = fs::file_size(path, error);
        if (error)
            return error == std::errc::no_such_file_or_directory ? Status::Missing : Status::DiskError;
        std::ifstream file(path, std::ios::binary);
        if (!file)
            return Status::DiskError;
        Header header;
        const Status status = readHeader(file, identity, header, size);
        if (status != Status::Loaded)
            return status;
        std::vector<uint8_t> packed(static_cast<size_t>(header.packed));
        if (!file.read(reinterpret_cast<char *>(packed.data()), static_cast<std::streamsize>(packed.size())))
            return Status::Damaged;
        ZSTD_FrameHeader compressed{};
        if (ZSTD_getFrameHeader(&compressed, packed.data(), packed.size()) != 0 ||
            !compressed.checksumFlag || compressed.frameContentSize != header.raw ||
            compressed.windowSize > ps2x::StateArchive::MaxPayload ||
            ZSTD_findFrameCompressedSize(packed.data(), packed.size()) != packed.size())
            return Status::Damaged;
        raw.resize(static_cast<size_t>(header.raw));
        if (ZSTD_decompress(raw.data(), raw.size(), packed.data(), packed.size()) != raw.size())
            return Status::Damaged;
        return Status::Loaded;
    }

    Status writeFile(const fs::path &path, const Identity &identity, bool backup, const std::vector<uint8_t> &raw)
    {
        if (raw.empty() || raw.size() > ps2x::StateArchive::MaxPayload)
            return Status::DiskError;
        std::unique_ptr<ZSTD_CCtx, decltype(&ZSTD_freeCCtx)> compressor(ZSTD_createCCtx(), ZSTD_freeCCtx);
        if (!compressor || ZSTD_isError(ZSTD_CCtx_setParameter(compressor.get(), ZSTD_c_compressionLevel, 6)) ||
            ZSTD_isError(ZSTD_CCtx_setParameter(compressor.get(), ZSTD_c_checksumFlag, 1)))
            return Status::DiskError;
        std::vector<uint8_t> packed(ZSTD_compressBound(raw.size()));
        const size_t size = ZSTD_compress2(compressor.get(), packed.data(), packed.size(), raw.data(), raw.size());
        if (ZSTD_isError(size))
            return Status::DiskError;

        std::error_code error;
        fs::create_directories(path.parent_path(), error);
        if (error)
            return Status::DiskError;
        const fs::path staging = fs::path(path).concat(".lock");
        if (!fs::create_directory(staging, error))
            return Status::DiskError;
        struct Cleanup
        {
            fs::path directory;
            ~Cleanup()
            {
                std::error_code ignore;
                fs::remove(directory / "new", ignore);
                fs::remove(directory / "previous", ignore);
                fs::remove(directory, ignore);
            }
        } cleanup{staging};

        Header header{};
        header.identity = identity;
        header.timestamp = std::time(nullptr);
        header.raw = raw.size();
        header.packed = size;
        const auto fresh = staging / "new";
        std::ofstream file(fresh, std::ios::binary);
        if (!file.write(reinterpret_cast<const char *>(&header), sizeof(header)) ||
            !file.write(reinterpret_cast<const char *>(packed.data()), static_cast<std::streamsize>(size)))
            return Status::DiskError;
        file.close();
        if (!file)
            return Status::DiskError;

        const bool hasPrevious = fs::exists(path, error);
        if (error)
            return Status::DiskError;
        if (backup && hasPrevious)
        {
            const auto previous = staging / "previous";
            fs::copy_file(path, previous, fs::copy_options::none, error);
            if (error)
                return Status::DiskError;
            fs::rename(previous, fs::path(path).concat(".backup"), error);
            if (error)
                return Status::DiskError;
        }

        fs::rename(fresh, path, error);
        return error ? Status::DiskError : Status::Saved;
    }
}

struct SaveStateManager::Impl
{
    enum class Phase { Idle, Capture, Read, Apply, Write, Working };
    struct Job
    {
        unsigned slot = 0;
        bool backup = false;
        bool keepBackup = false;
        Clock::time_point deadline;
        std::vector<uint8_t> bytes;
    };

    explicit Impl(PS2Runtime &owner) : runtime(owner) {}

    bool request(unsigned slot, Phase next, bool backup)
    {
        {
            std::lock_guard lock(mutex);
            if (!active || slot >= Slots)
            {
                result = Result{Status::Unavailable, slot};
                return false;
            }
            if (phase != Phase::Idle)
            {
                result = Result{Status::Busy, slot};
                return false;
            }
            job = {slot, backup, keepBackup, Clock::now() + kWaitForBoundary, {}};
            phase = next;
            machineJob = next == Phase::Capture;
        }
        if (next == Phase::Capture)
            runtime.eeScheduler().wakeForState();
        else
            wake.notify_one();
        return true;
    }

    void report(Status status, unsigned slot)
    {
        phase = Phase::Idle;
        machineJob = false;
        result = Result{status, slot};
    }

    void diskWork()
    {
        ThreadNaming::SetCurrentThreadName("Save state files");
        for (;;)
        {
            Job next;
            bool writing = false;
            {
                std::unique_lock lock(mutex);
                wake.wait(lock, [&] { return closing || phase == Phase::Read || phase == Phase::Write; });
                if (closing && phase != Phase::Write)
                    return;
                writing = phase == Phase::Write;
                next = std::move(job);
                phase = Phase::Working;
            }
            Status status = Status::DiskError;
            try
            {
                const auto path = pathOf(directory, next.slot, next.backup);
                status = writing ? writeFile(path, identity, next.keepBackup, next.bytes)
                                 : readFile(path, identity, next.bytes);
            }
            catch (const std::exception &error)
            {
                std::cerr << "[save-state] " << error.what() << '\n';
            }

            bool ready = false;
            {
                std::lock_guard lock(mutex);
                if (!closing && !writing && status == Status::Loaded)
                {
                    next.deadline = Clock::now() + kWaitForBoundary;
                    job = std::move(next);
                    phase = Phase::Apply;
                    machineJob = true;
                    ready = true;
                }
                else if (!closing || writing)
                    report(status, next.slot);
            }
            if (ready)
                runtime.eeScheduler().wakeForState();
        }
    }

    PS2Runtime &runtime;
    mutable std::mutex mutex;
    std::condition_variable wake;
    std::thread worker;
    std::optional<Result> result;
    fs::path directory;
    Identity identity;
    Job job;
    Phase phase = Phase::Idle;
    std::atomic<bool> machineJob{false};
    bool active = false, closing = false, keepBackup = false;
};

SaveStateManager::SaveStateManager(PS2Runtime &runtime) : m_impl(std::make_unique<Impl>(runtime)) {}
SaveStateManager::~SaveStateManager() { finish(); }

void SaveStateManager::begin()
{
    auto &state = *m_impl;
    std::lock_guard lock(state.mutex);
    state.directory.clear();
    state.identity = identityOf(state.runtime, state.runtime.gs().stateBackend());
    state.result.reset();
    if (state.runtime.gameStorageKey().empty() || !state.identity.backend)
        return;

    const char *base = std::getenv("PS2X_STATE_ROOT");
    try
    {
        state.directory = fs::absolute(fs::path(base && *base ? base : "states") / state.runtime.gameStorageKey());
        state.closing = false;
        const char *backup = std::getenv("PS2X_STATE_BACKUP");
        if (backup)
            state.keepBackup = std::strcmp(backup, "1") == 0;
        state.worker = std::thread([impl = m_impl.get()] { impl->diskWork(); });
        state.active = true;
    }
    catch (const std::exception &error)
    {
        state.directory.clear();
        std::cerr << "[save-state] Setup failed: " << error.what() << '\n';
    }
}

void SaveStateManager::finish()
{
    auto &state = *m_impl;
    {
        std::lock_guard lock(state.mutex);
        state.active = false;
        state.closing = true;
    }
    state.wake.notify_one();
    if (state.worker.joinable())
        state.worker.join();
    std::lock_guard lock(state.mutex);
    state.job = {};
    state.phase = Impl::Phase::Idle;
    state.machineJob = false;
}

bool SaveStateManager::machineJobPending() const
{
    return m_impl->machineJob.load(std::memory_order_acquire);
}

bool SaveStateManager::save(unsigned slot) { return m_impl->request(slot, Impl::Phase::Capture, false); }
bool SaveStateManager::load(unsigned slot, bool backup) { return m_impl->request(slot, Impl::Phase::Read, backup); }

void SaveStateManager::setKeepBackup(bool enabled)
{
    std::lock_guard lock(m_impl->mutex);
    m_impl->keepBackup = enabled;
}

std::optional<SaveStateManager::Result> SaveStateManager::takeResult()
{
    std::lock_guard lock(m_impl->mutex);
    return std::exchange(m_impl->result, std::nullopt);
}

SaveStateManager::SlotInfo SaveStateManager::slot(unsigned slot, bool backup) const
{
    fs::path path;
    Identity identity;
    {
        std::lock_guard lock(m_impl->mutex);
        if (slot >= Slots || m_impl->directory.empty())
            return {};
        path = pathOf(m_impl->directory, slot, backup);
        identity = m_impl->identity;
    }
    std::error_code error;
    const auto size = fs::file_size(path, error);
    if (error)
        return {};
    std::ifstream file(path, std::ios::binary);
    Header header;
    const Status status = readHeader(file, identity, header, size);
    const auto timestamp = header.magic == kMagic && header.endian == kEndian ? static_cast<std::time_t>(header.timestamp) : 0;
    return {true, status == Status::Loaded, timestamp, size};
}

void SaveStateManager::service()
{
    auto &state = *m_impl;
    auto &runtime = state.runtime;
    Impl::Job job;
    bool capture;
    {
        std::lock_guard lock(state.mutex);
        if (state.phase != Impl::Phase::Capture && state.phase != Impl::Phase::Apply)
            return;
        if (!runtime.canSaveMachineState())
        {
            if (Clock::now() >= state.job.deadline)
                state.report(Status::Unsafe, state.job.slot);
            return;
        }
        capture = state.phase == Impl::Phase::Capture;
        job = std::move(state.job);
        state.phase = Impl::Phase::Working;
        state.machineJob = false;
    }

    std::vector<uint8_t> current;
    try
    {
        current.reserve(48u * 1024u * 1024u);
        ps2x::StateArchive outgoing(current, false);
        runtime.machineState(outgoing);
        outgoing.finish();
    }
    catch (const std::exception &error)
    {
        std::cerr << "[save-state] Capture failed: " << error.what() << '\n';
        std::lock_guard lock(state.mutex);
        state.report(Status::Unsafe, job.slot);
        return;
    }

    if (capture)
    {
        {
            std::lock_guard lock(state.mutex);
            job.bytes = std::move(current);
            state.job = std::move(job);
            state.phase = Impl::Phase::Write;
        }
        state.wake.notify_one();
        return;
    }

    Status status = Status::Loaded;
    try
    {
        ps2x::StateArchive incoming(job.bytes, true);
        runtime.machineState(incoming);
        incoming.finish();
        runtime.discardHostAudioAfterRestore();
    }
    catch (const std::exception &error)
    {
        std::cerr << "[save-state] Restore failed: " << error.what() << '\n';
        status = Status::Damaged;
        try
        {
            ps2x::StateArchive rollback(current, true);
            runtime.machineState(rollback);
            rollback.finish();
        }
        catch (...)
        {
            std::lock_guard lock(state.mutex);
            state.report(Status::Damaged, job.slot);
            throw std::runtime_error("Save-state restore and rollback both failed");
        }
    }

    std::lock_guard lock(state.mutex);
    state.report(status, job.slot);
}

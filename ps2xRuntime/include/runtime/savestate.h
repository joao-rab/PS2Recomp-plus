#pragma once

#include <cstdint>
#include <ctime>
#include <memory>
#include <optional>

class PS2Runtime;

class SaveStateManager
{
public:
    static constexpr unsigned Slots = 10;

    enum class Status
    {
        Saved,
        Loaded,
        Busy,
        Unavailable,
        Missing,
        Incompatible,
        Damaged,
        Unsafe,
        DiskError,
    };

    struct Result
    {
        Status status;
        unsigned slot;
    };

    struct SlotInfo
    {
        bool occupied = false;
        bool compatible = false;
        std::time_t timestamp = 0;
        uint64_t bytes = 0;
    };

    explicit SaveStateManager(PS2Runtime &runtime);
    ~SaveStateManager();

    SaveStateManager(const SaveStateManager &) = delete;
    SaveStateManager &operator=(const SaveStateManager &) = delete;

    bool save(unsigned slot);
    bool load(unsigned slot, bool backup = false);
    [[nodiscard]] SlotInfo slot(unsigned slot, bool backup = false) const;
    [[nodiscard]] std::optional<Result> takeResult();
    void setKeepBackup(bool enabled);

private:
    friend class PS2Runtime;
    friend class EeScheduler;

    void begin();
    void finish();
    void service();
    [[nodiscard]] bool machineJobPending() const;

    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

#pragma once

// With the option vu_thread (or PS2X_MTVU=1), VIF1, VU1 and the GIF paths run on a thread of their own, behind the EE.
// The work is done strictly in the order it was queued, so the renderer sees the same packets as without the
// thread. Whoever reads something the queued work can change has to call sync() first.
#include "ThreadNaming.h"
#include "ps2_cpu_stats.h"
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <functional>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

class GraphicsThread
{
public:
    using Buffer = std::vector<uint8_t>;

    struct Job
    {
        std::vector<Buffer> gif;    // PATH3 data, submitted before the VIF1 data is run
        std::vector<Buffer> vif1;
        std::function<void()> call; // or anything else that must keep its place in the order
        bool frame = false;         // ends a frame

        size_t bytes() const
        {
            size_t total = 0;
            for (const Buffer &data : gif)
                total += data.size();
            for (const Buffer &data : vif1)
                total += data.size();
            return total;
        }
    };

    explicit GraphicsThread(std::function<void(Job &)> run)
        : m_run(std::move(run)), m_thread([this] { loop(); })
    {
    }

    ~GraphicsThread() { finish(); }

    // Does what is still queued, then ends the thread.
    void finish()
    {
        if (!m_thread.joinable())
            return;
        {
            std::lock_guard lock(m_mutex);
            m_stopping = true;
        }
        m_work.notify_one();
        m_thread.join();
    }

    GraphicsThread(const GraphicsThread &) = delete;
    GraphicsThread &operator=(const GraphicsThread &) = delete;

    bool isCurrent() const noexcept { return std::this_thread::get_id() == m_thread.get_id(); }

    // Buffers of finished jobs go back to pool, up to limit of them.
    void post(Job job, std::vector<Buffer> &pool, size_t limit)
    {
        const size_t bytes = job.bytes();
        bool wake = false;
        {
            std::unique_lock lock(m_mutex);
            const auto fits = [&]
            {
                return m_failure || (m_pending < kMaxJobs && (m_bytes == 0u || m_bytes + bytes <= kMaxBytes) &&
                                     (!job.frame || m_frames < kMaxFrames));
            };
            if (!fits())
            {
                ps2stats::Timer waited{ps2stats::syncNs};
                waitFor(lock, fits);
            }
            if (m_failure)
                std::rethrow_exception(m_failure);

            while (!m_spares.empty() && pool.size() < limit)
            {
                pool.push_back(std::move(m_spares.back()));
                m_spares.pop_back();
            }
            m_bytes += bytes;
            m_frames += job.frame ? 1u : 0u;
            m_queue.push_back(std::move(job));
            m_pending.store(m_pending.load(std::memory_order_relaxed) + 1u, std::memory_order_release);
            wake = m_sleeping;
        }
        if (wake)
            m_work.notify_one();
    }

    // Returns once everything queued so far has been done. An error of the thread is thrown here.
    void sync()
    {
        if (isCurrent() || (m_pending.load(std::memory_order_acquire) == 0u && !m_failed.load(std::memory_order_acquire)))
            return;
        std::unique_lock lock(m_mutex);
        if (m_pending != 0u)
        {
            ps2stats::Timer waited{ps2stats::syncNs};
            if (ps2stats::enabled())
                ++ps2stats::syncs;
            waitFor(lock, [&] { return m_pending == 0u; });
        }
        if (m_failure)
            std::rethrow_exception(m_failure);
    }

private:
    static constexpr size_t kMaxJobs = 256u;
    static constexpr size_t kMaxBytes = 32u * 1024u * 1024u;
    static constexpr size_t kMaxFrames = 2u; // more would only add input delay
    static constexpr size_t kMaxSpares = 32u;

    template <typename Condition>
    void waitFor(std::unique_lock<std::mutex> &lock, Condition condition)
    {
        ++m_waiting;
        m_done.wait(lock, condition);
        --m_waiting;
    }

    void keep(std::vector<Buffer> &buffers)
    {
        for (Buffer &data : buffers)
            if (data.capacity() != 0u && m_spares.size() < kMaxSpares)
            {
                data.clear();
                m_spares.push_back(std::move(data));
            }
    }

    void loop()
    {
        ThreadNaming::SetCurrentThreadName("GraphicsThread");
        ps2stats::onGraphicsThread = true;
        std::unique_lock lock(m_mutex);
        while (true)
        {
            m_sleeping = true;
            m_work.wait(lock, [&] { return m_stopping || !m_queue.empty(); });
            m_sleeping = false;
            if (m_queue.empty())
                return;

            Job job = std::move(m_queue.front());
            m_queue.pop_front();
            const size_t bytes = job.bytes();
            lock.unlock();
            std::exception_ptr failure;
            try
            {
                m_run(job);
            }
            catch (...)
            {
                failure = std::current_exception();
            }
            job.call = {};
            lock.lock();

            if (failure)
            {
                // What follows would run on a broken state.
                m_failure = failure;
                m_queue.clear();
                m_bytes = m_frames = 0u;
                m_pending.store(0u, std::memory_order_release);
                m_failed.store(true, std::memory_order_release);
            }
            else
            {
                keep(job.gif);
                keep(job.vif1);
                m_bytes -= bytes;
                m_frames -= job.frame ? 1u : 0u;
                m_pending.store(m_pending.load(std::memory_order_relaxed) - 1u, std::memory_order_release);
            }
            if (m_waiting != 0u)
                m_done.notify_all();
        }
    }

    std::function<void(Job &)> m_run;
    std::mutex m_mutex;
    std::condition_variable m_work, m_done;
    std::deque<Job> m_queue;
    std::vector<Buffer> m_spares;
    std::exception_ptr m_failure;
    size_t m_bytes = 0u, m_frames = 0u, m_waiting = 0u;
    std::atomic<size_t> m_pending{0u}; // queued or running
    std::atomic<bool> m_failed{false};
    bool m_sleeping = false, m_stopping = false;
    std::thread m_thread; // last: it uses all of the above
};

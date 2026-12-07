#include "search/Parallel.h"

#include <algorithm>

namespace search {

ThreadPool::ThreadPool(unsigned threads)
{
    if (threads == 0)
    {
        const unsigned hw = std::thread::hardware_concurrency();
        threads = (hw > 1) ? hw - 1 : 0;
    }
    m_threads.reserve(threads);
    for (unsigned i = 0; i < threads; ++i)
        m_threads.emplace_back([this, i] { WorkerLoop(i + 1); });
}

ThreadPool::~ThreadPool()
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_stop = true;
        ++m_jobId;
    }
    m_wake.notify_all();
    for (std::thread& t : m_threads) t.join();
}

void ThreadPool::RunChunks(unsigned index)
{
    for (;;)
    {
        const std::size_t begin = m_cursor.fetch_add(m_chunk, std::memory_order_relaxed);
        if (begin >= m_count) break;
        const std::size_t end = std::min(begin + m_chunk, m_count);
        (*m_fn)(begin, end, index);
    }
}

void ThreadPool::WorkerLoop(unsigned index)
{
    std::uint64_t seen = 0;
    for (;;)
    {
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            m_wake.wait(lock, [this, seen] { return m_stop || m_jobId != seen; });
            if (m_stop) return;
            seen = m_jobId;
        }

        RunChunks(index);

        if (m_active.fetch_sub(1, std::memory_order_acq_rel) == 1)
        {
            // Notifying under the lock, not just after it: the submitting
            // thread checks m_active while holding m_mutex, and without the
            // lock this can slip between its check and its wait.
            std::lock_guard<std::mutex> lock(m_mutex);
            m_done.notify_all();
        }
    }
}

void ThreadPool::ForEachChunk(std::size_t count, std::size_t chunk,
                              const std::function<void(std::size_t, std::size_t, unsigned)>& fn)
{
    if (count == 0) return;
    if (chunk == 0) chunk = 1;

    if (m_threads.empty() || count <= chunk)
    {
        // Small scopes fit in a single chunk. Waking the pool costs more than scanning it.
        for (std::size_t begin = 0; begin < count; begin += chunk)
            fn(begin, std::min(begin + chunk, count), 0);
        return;
    }

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_fn    = &fn;
        m_count = count;
        m_chunk = chunk;
        m_cursor.store(0, std::memory_order_relaxed);
        m_active.store(static_cast<unsigned>(m_threads.size()), std::memory_order_relaxed);
        ++m_jobId;
    }
    m_wake.notify_all();

    // The submitting thread is worker 0 and takes chunks like any other, so a
    // core is not left idle waiting for the others to finish.
    RunChunks(0);

    std::unique_lock<std::mutex> lock(m_mutex);
    m_done.wait(lock, [this] { return m_active.load(std::memory_order_acquire) == 0; });
    m_fn = nullptr;
}

} // namespace search

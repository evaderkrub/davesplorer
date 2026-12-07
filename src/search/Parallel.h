// A reusable worker pool for the chunked passes over the index.
//
// Threads are created once and parked, because a search runs on every
// keystroke: spawning a fresh set each time would put thread creation on the
// critical path of a 20 ms operation.
#ifndef LADYBUG_PARALLEL_H
#define LADYBUG_PARALLEL_H

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace search {

class ThreadPool
{
public:
    // threads == 0 asks for one worker per hardware thread, minus the caller,
    // which also participates in every job.
    explicit ThreadPool(unsigned threads = 0);
    ~ThreadPool();

    ThreadPool(const ThreadPool&)            = delete;
    ThreadPool& operator=(const ThreadPool&) = delete;

    // Splits [0, count) into chunks and runs fn(begin, end, workerIndex) over
    // them. Blocks until every chunk is done. workerIndex is in [0, Workers()).
    void ForEachChunk(std::size_t count, std::size_t chunk,
                      const std::function<void(std::size_t, std::size_t, unsigned)>& fn);

    // Number of participants, including the calling thread.
    unsigned Workers() const { return static_cast<unsigned>(m_threads.size()) + 1u; }

private:
    void WorkerLoop(unsigned index);
    void RunChunks(unsigned index);

    std::vector<std::thread> m_threads;
    std::mutex               m_mutex;
    std::condition_variable  m_wake;
    std::condition_variable  m_done;

    // Job state, published under m_mutex and then read without it: the
    // handshake through the condition variable is the synchronisation point.
    const std::function<void(std::size_t, std::size_t, unsigned)>* m_fn = nullptr;
    std::size_t              m_count   = 0;
    std::size_t              m_chunk   = 1;
    std::atomic<std::size_t> m_cursor{ 0 };
    std::atomic<unsigned>    m_active{ 0 };
    std::uint64_t            m_jobId   = 0;
    bool                     m_stop    = false;
};

} // namespace search

#endif // LADYBUG_PARALLEL_H

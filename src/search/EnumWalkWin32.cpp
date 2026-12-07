// Recursive directory enumeration on Windows.
//
// Two details do most of the work here:
//
//   FindExInfoBasic         -- skips the 8.3 short-name lookup, which is a
//                              separate piece of work per entry that nothing
//                              in this application ever reads.
//   FIND_FIRST_EX_LARGE_FETCH -- asks the filesystem for bigger batches, so a
//                              directory of ten thousand files is a handful
//                              of transitions rather than ten thousand.
//
// Directories are handed to a small pool of threads because the syscalls are
// what dominate and they overlap well. The sink is only locked around the
// bookkeeping, never around a directory read.
#ifdef _WIN32

#include "search/Enumerator.h"

#include <windows.h>

#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

namespace search {
namespace {

// Windows FILETIME is 100 ns ticks from 1601-01-01; Unix time counts seconds
// from 1970-01-01. 11644473600 is the gap in seconds.
std::int64_t FileTimeToUnix(const FILETIME& ft)
{
    ULARGE_INTEGER v;
    v.LowPart  = ft.dwLowDateTime;
    v.HighPart = ft.dwHighDateTime;
    if (v.QuadPart == 0) return 0;
    return static_cast<std::int64_t>(v.QuadPart / 10000000ULL) - 11644473600LL;
}

bool IsDotDir(const wchar_t* name)
{
    return name[0] == L'.' && (name[1] == L'\0' || (name[1] == L'.' && name[2] == L'\0'));
}

std::wstring JoinW(const std::wstring& dir, const wchar_t* name)
{
    std::wstring out = dir;
    if (!out.empty() && out.back() != L'\\' && out.back() != L'/') out.push_back(L'\\');
    out.append(name);
    return out;
}

struct DirTask
{
    std::wstring  path;
    std::uint32_t id;
};

class WalkEnumerator final : public IEnumerator
{
public:
    const char* Name() const override { return "Walk"; }

    bool Enumerate(const EnumRoot& root, IEnumSink& sink,
                   const std::atomic<bool>& cancel, std::string& error) override
    {
        const DWORD attrs = GetFileAttributesW(root.path.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES)
        {
            error = "cannot open root directory (error " + std::to_string(GetLastError()) + ")";
            return false;
        }
        if ((attrs & FILE_ATTRIBUTE_DIRECTORY) == 0)
        {
            error = "root is not a directory";
            return false;
        }

        m_sink   = &sink;
        m_cancel = &cancel;
        m_pending.clear();
        m_outstanding = 0;
        m_stop        = false;

        // The root itself is an entry, so a scope can name it and a path can
        // be rebuilt all the way up.
        EnumItem rootItem;
        std::wstring rootName = root.path;
        rootItem.name        = rootName.c_str();
        rootItem.nameLen     = rootName.size();
        rootItem.parentId    = root.parentId;
        rootItem.isDirectory = true;
        const std::uint32_t rootId = sink.OnItem(rootItem);

        Push({ root.path, rootId });

        unsigned hw = std::thread::hardware_concurrency();
        if (hw == 0) hw = 4;
        const unsigned workers = (hw > 8) ? 8u : hw;   // past this the disk, not the CPU, is the limit

        std::vector<std::thread> threads;
        threads.reserve(workers > 1 ? workers - 1 : 0);
        for (unsigned i = 1; i < workers; ++i) threads.emplace_back([this] { WorkerLoop(); });
        WorkerLoop();
        for (std::thread& t : threads) t.join();

        m_sink   = nullptr;
        m_cancel = nullptr;
        return true;
    }

private:
    void Push(DirTask task)
    {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            ++m_outstanding;
            m_pending.push_back(std::move(task));
        }
        m_wake.notify_one();
    }

    bool Pop(DirTask& out)
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        m_wake.wait(lock, [this] { return m_stop || !m_pending.empty(); });
        if (m_stop && m_pending.empty()) return false;
        out = std::move(m_pending.back());   // depth-first: keeps the working set small
        m_pending.pop_back();
        return true;
    }

    void FinishTask()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (--m_outstanding == 0)
        {
            m_stop = true;
            m_wake.notify_all();
        }
    }

    void WorkerLoop()
    {
        DirTask task;
        while (Pop(task))
        {
            if (!m_cancel->load(std::memory_order_relaxed))
                ScanDirectory(task);
            FinishTask();
        }
    }

    void ScanDirectory(const DirTask& task)
    {
        const std::wstring pattern = JoinW(task.path, L"*");

        WIN32_FIND_DATAW fd;
        const HANDLE h = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &fd,
                                          FindExSearchNameMatch, nullptr,
                                          FIND_FIRST_EX_LARGE_FETCH);
        if (h == INVALID_HANDLE_VALUE)
        {
            m_sink->OnDirectorySkipped(task.path, GetLastError());
            return;
        }

        // Collected first, then handed to the sink in one locked burst: the
        // FindNextFileW calls are the expensive part and must not run with
        // the index lock held.
        struct Found { std::wstring name; std::uint64_t size; std::int64_t mtime; bool dir; };
        std::vector<Found> found;
        found.reserve(64);

        do
        {
            if (m_cancel->load(std::memory_order_relaxed)) break;
            if (IsDotDir(fd.cFileName)) continue;
            // Reparse points are followed nowhere: a junction that points at
            // its own ancestor turns a walk into an infinite loop, and a
            // symlinked folder would list the same files twice under two
            // different paths.
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) continue;

            const bool isDir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
            ULARGE_INTEGER size;
            size.LowPart  = fd.nFileSizeLow;
            size.HighPart = fd.nFileSizeHigh;
            found.push_back({ fd.cFileName,
                              isDir ? 0ULL : size.QuadPart,
                              FileTimeToUnix(fd.ftLastWriteTime),
                              isDir });
        } while (FindNextFileW(h, &fd) != 0);
        FindClose(h);
        if (m_cancel->load(std::memory_order_relaxed)) return;

        std::vector<DirTask> subdirs;
        subdirs.reserve(found.size());
        {
            std::lock_guard<std::mutex> lock(m_sinkMutex);
            for (const Found& f : found)
            {
                EnumItem item;
                item.name        = f.name.c_str();
                item.nameLen     = f.name.size();
                item.parentId    = task.id;
                item.size        = f.size;
                item.mtimeUnix   = f.mtime;
                item.isDirectory = f.dir;
                const std::uint32_t id = m_sink->OnItem(item);
                if (f.dir) subdirs.push_back({ JoinW(task.path, f.name.c_str()), id });
            }
        }
        for (DirTask& sub : subdirs) Push(std::move(sub));
    }

    IEnumSink*               m_sink   = nullptr;
    const std::atomic<bool>* m_cancel = nullptr;

    std::mutex               m_mutex;
    std::condition_variable  m_wake;
    std::deque<DirTask>      m_pending;
    std::size_t              m_outstanding = 0;
    bool                     m_stop        = false;

    // Separate from m_mutex so a thread adding entries to the index does not
    // block another thread from picking up its next directory.
    std::mutex               m_sinkMutex;
};

} // namespace

IEnumerator* CreateWalkEnumerator() { return new WalkEnumerator(); }

} // namespace search

#endif // _WIN32

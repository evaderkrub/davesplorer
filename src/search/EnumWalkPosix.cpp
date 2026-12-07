// Recursive directory enumeration on Linux and other POSIX systems.
//
// Structured like the Windows walker: a small pool of threads pulls
// directories off a shared stack, because the syscalls dominate and they
// overlap well. Three details are specific to this side:
//
//   fstatat against the open directory   -- one stat per entry without
//                                           re-resolving the whole path each
//                                           time, which is most of the cost
//                                           on a deep tree.
//   symlinks are listed, never followed  -- a link is a name the user can
//                                           search for, but following one
//                                           lists its target twice and turns
//                                           a self-referential link into an
//                                           infinite walk.
//   pseudo-filesystems are not entered   -- "/" is a perfectly ordinary root
//                                           to ask for, and a plain walk of
//                                           it falls into /proc and /sys,
//                                           which are generated on demand and
//                                           hold nothing a file search wants.
#ifndef _WIN32

#include "search/Enumerator.h"

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <cerrno>

#if defined(__linux__)
#  include <sys/vfs.h>
#endif

#include <condition_variable>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace search {
namespace {

bool IsDotDir(const char* name)
{
    return name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0'));
}

std::string JoinPosix(const std::string& dir, const char* name)
{
    std::string out = dir;
    if (!out.empty() && out.back() != '/') out.push_back('/');
    out.append(name);
    return out;
}

#if defined(__linux__)
// Mounts whose contents are either synthesised by the kernel or live on
// another machine. Checked only when a directory turns out to be a mount
// point, so the common case costs nothing.
bool IsSkippableFilesystem(const std::string& path)
{
    struct statfs fs;
    if (statfs(path.c_str(), &fs) != 0) return false;   // unreadable is the walk's problem, not ours

    switch (static_cast<unsigned long>(fs.f_type))
    {
    case 0x9fa0:        // proc
    case 0x62656572:    // sysfs
    case 0x64626720:    // debugfs
    case 0x74726163:    // tracefs
    case 0x73636673:    // securityfs
    case 0xf97cff8c:    // selinuxfs
    case 0x27e0eb:      // cgroup
    case 0x63677270:    // cgroup2
    case 0x1cd1:        // devpts
    case 0x42494e4d:    // binfmt_misc
    case 0x62656570:    // configfs
    case 0xcafe4a11:    // bpf
    case 0x6165676c:    // pstore
    case 0xde5e81e4:    // efivarfs
    case 0x0187:        // autofs -- entering it would trigger the mount
    case 0x6969:        // nfs
    case 0x517b:        // smb
    case 0xff534d42:    // cifs
    case 0xfe534d42:    // smb2
        return true;
    default:
        return false;
    }
}
#else
bool IsSkippableFilesystem(const std::string&) { return false; }
#endif

struct DirTask
{
    std::string   path;
    std::uint32_t id  = 0;
    dev_t         dev = 0;   // the device this directory sits on, to spot mount points
};

class PosixWalkEnumerator final : public IEnumerator
{
public:
    const char* Name() const override { return "Walk"; }

    bool Enumerate(const EnumRoot& root, IEnumSink& sink,
                   const std::atomic<bool>& cancel, std::string& error) override
    {
        const std::string rootUtf8 = root.path;

        struct stat st;
        if (stat(rootUtf8.c_str(), &st) != 0)
        {
            error = "cannot open root directory (errno " + std::to_string(errno) + ")";
            return false;
        }
        if (!S_ISDIR(st.st_mode))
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
        const std::string& rootName = root.path;
        rootItem.name        = rootName.c_str();
        rootItem.nameLen     = rootName.size();
        rootItem.parentId    = root.parentId;
        rootItem.isDirectory = true;
        const std::uint32_t rootId = sink.OnItem(rootItem);

        Push({ rootUtf8, rootId, st.st_dev });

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
        DIR* dir = opendir(task.path.c_str());
        if (dir == nullptr)
        {
            m_sink->OnDirectorySkipped(task.path,
                                       static_cast<unsigned long>(errno));
            return;
        }
        const int dirFd = dirfd(dir);

        // Collected first, then handed to the sink in one locked burst: the
        // readdir and stat calls are the expensive part and must not run with
        // the index lock held.
        struct Found
        {
            std::string   name;
            std::uint64_t size  = 0;
            std::int64_t  mtime = 0;
            bool          dir   = false;
            bool          descend = false;
            dev_t         dev   = 0;
        };
        std::vector<Found> found;
        found.reserve(64);

        while (const dirent* de = readdir(dir))
        {
            if (m_cancel->load(std::memory_order_relaxed)) break;
            if (IsDotDir(de->d_name)) continue;

            struct stat st;
            if (fstatat(dirFd, de->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) continue;

            const bool isLink = S_ISLNK(st.st_mode);
            const bool isDir  = S_ISDIR(st.st_mode);

            Found f;
            f.name       = de->d_name;
            f.size       = isDir ? 0ULL : static_cast<std::uint64_t>(st.st_size);
            f.mtime      = static_cast<std::int64_t>(st.st_mtime);
            f.dir        = isDir;
            f.descend    = isDir && !isLink;
            f.dev        = st.st_dev;
            found.push_back(std::move(f));
        }
        closedir(dir);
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
                if (f.descend)
                    subdirs.push_back({ JoinPosix(task.path, f.name.c_str()), id, f.dev });
            }
        }

        for (DirTask& sub : subdirs)
        {
            // A differing device number is the definition of a mount point.
            // The filesystem behind it is only inspected there, so an
            // ordinary directory never pays for the check.
            if (sub.dev != task.dev && IsSkippableFilesystem(sub.path)) continue;
            Push(std::move(sub));
        }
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

IEnumerator* CreateWalkEnumerator() { return new PosixWalkEnumerator(); }

IEnumerator* CreateMftEnumerator(const NativePath& volumeRoot, std::string& why)
{
    (void)volumeRoot;
    why = "the master file table is a Windows filesystem structure";
    return nullptr;
}

} // namespace search

#endif // !_WIN32

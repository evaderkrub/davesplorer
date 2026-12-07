#include "search/SearchEngine.h"

#include "platform/Strings.h"
#include "search/Enumerator.h"
#include "search/Matcher.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <unordered_map>
#ifdef _WIN32
#include <windows.h>
#endif

namespace search
{
namespace
{
using Clock = std::chrono::steady_clock;
double Elapsed(Clock::time_point start)
{
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

class IndexSink final : public IEnumSink
{
public:
    IndexSink(FileIndex& index, std::atomic<std::uint64_t>& progress) : index_(index), progress_(progress) {}
    std::uint32_t OnItem(const EnumItem& item) override
    {
#ifdef _WIN32
        const auto name = platform::WideToUtf8({item.name, item.nameLen});
#else
        const std::string_view name(item.name, item.nameLen);
#endif
        const auto id = index_.Add(item.parentId, name.data(), name.size(), item.size,
                                   item.mtimeUnix, item.isDirectory, needsStat);
        progress_.fetch_add(1, std::memory_order_relaxed);
        return id;
    }
    void OnDirectorySkipped(const NativePath&, unsigned long) override { ++skipped; }

    bool needsStat = false;
    std::atomic<std::uint64_t> skipped{0};
private:
    FileIndex& index_;
    std::atomic<std::uint64_t>& progress_;
};

struct Snapshot
{
    std::shared_ptr<FileIndex> index;
    std::vector<std::string> roots;
    std::uint64_t revision = 0;
    Status info;
};

Snapshot Build(const std::vector<std::string>& roots, std::atomic<bool>& cancel, std::atomic<std::uint64_t>& progress,
               const std::function<void(const char*)>& setMode)
{
    const auto start = Clock::now();
    Snapshot snap;
    snap.index = std::make_shared<FileIndex>();
    snap.roots = roots;
    IndexSink sink(*snap.index, progress);
    bool mft = false, walk = false;
    for (const auto& path : roots)
    {
        if (cancel.load()) break;
#ifdef _WIN32
        EnumRoot root{platform::Utf8ToWide(path)};
#else
        EnumRoot root{path};
#endif
        std::string error;
        std::unique_ptr<IEnumerator> scanner(CreateMftEnumerator(root.path, error));
        if (scanner)
        {
            setMode("MFT");
            sink.needsStat = true;
            if (scanner->Enumerate(root, sink, cancel, error)) { mft = true; continue; }
            // MFT enumeration can fail while reading the table, before emitting any entries.
            if (cancel.load()) break;
        }
        setMode("Walk");
        walk = true;
        sink.needsStat = false;
        scanner.reset(CreateWalkEnumerator());
        if (!scanner->Enumerate(root, sink, cancel, error))
        {
            if (!snap.info.error.empty()) snap.info.error += "\n";
            snap.info.error += path + ": " + error;
        }
    }
    if (!cancel.load()) snap.index->ComputeSubtreeIntervals();
    snap.info.mode = mft ? (walk ? "MFT + walk" : "MFT") : "Walk";
    snap.info.indexed = snap.index->Count();
    snap.info.skipped = sink.skipped.load();
    snap.info.buildMs = Elapsed(start);
    return snap;
}

struct Superseded {};
void SortRows(Results& results, Sort sort, const std::atomic<std::uint64_t>& generation, std::uint64_t expected)
{
    if (sort.column == Column::None) return;
    const FileIndex& index = *results.index;
    std::unordered_map<std::uint32_t, std::string> folders;
    std::unordered_map<std::uint32_t, Details> metadata;
    if (sort.column == Column::Folder || sort.column == Column::Size || sort.column == Column::Modified)
    {
        for (auto id : results.rows)
        {
            if (generation.load(std::memory_order_relaxed) != expected) throw Superseded{};
            const auto& entry = index.At(id);
            if (sort.column == Column::Folder)
            {
                if (!folders.contains(entry.parent)) folders.emplace(entry.parent, Fold(index.FullPath(entry.parent)));
            }
            else if (entry.flags & EntryFlag_NeedsStat) metadata.emplace(id, ReadDetails(index, id));
        }
    }
    auto numericKey = [&](std::uint32_t id) -> std::uint64_t {
        const auto& e = index.At(id);
        const Details d = (e.flags & EntryFlag_NeedsStat) ? metadata.at(id) : Details{e.size, e.mtimeUnix};
        if (sort.column == Column::Size) return d.size;
        return static_cast<std::uint64_t>(d.modified) ^ (std::uint64_t{1} << 63);
    };
    auto textKey = [&](std::uint32_t id) -> std::string_view {
        if (sort.column == Column::Folder) return folders.at(index.At(id).parent);
        if (sort.column == Column::Type) return Type(index, id);
        return index.Folded(id);
    };
    const bool numeric = sort.column == Column::Size || sort.column == Column::Modified;
    std::sort(results.rows.begin(), results.rows.end(), [&](auto a, auto b) {
        if (generation.load(std::memory_order_relaxed) != expected) throw Superseded{};
        if (!sort.ascending) std::swap(a, b);
        if (numeric)
        {
            const auto ka = numericKey(a), kb = numericKey(b);
            if (ka != kb) return ka < kb;
        }
        else
        {
            const int cmp = textKey(a).compare(textKey(b));
            if (cmp != 0) return cmp < 0;
        }
        return a < b;
    });
}
}

std::string_view Type(const FileIndex& index, std::uint32_t id)
{
    if (index.IsDirectory(id)) return "folder";
    const std::string_view name(index.Folded(id));
    const auto dot = name.rfind('.');
    return dot == name.npos || dot == 0 ? std::string_view{} : name.substr(dot + 1);
}

Details ReadDetails(const FileIndex& index, std::uint32_t id)
{
    const auto& e = index.At(id);
#ifdef _WIN32
    if (e.flags & EntryFlag_NeedsStat)
    {
        WIN32_FILE_ATTRIBUTE_DATA data{};
        if (!GetFileAttributesExW(platform::Utf8ToWide(index.FullPath(id)).c_str(), GetFileExInfoStandard, &data)) return {};
        ULARGE_INTEGER size{}, modified{};
        size.LowPart = data.nFileSizeLow;
        size.HighPart = data.nFileSizeHigh;
        modified.LowPart = data.ftLastWriteTime.dwLowDateTime;
        modified.HighPart = data.ftLastWriteTime.dwHighDateTime;
        return {index.IsDirectory(id) ? 0 : size.QuadPart,
                static_cast<std::int64_t>(modified.QuadPart / 10000000) - 11644473600LL};
    }
#endif
    return {e.size, e.mtimeUnix};
}

SearchEngine::SearchEngine() : pool(std::clamp(std::thread::hardware_concurrency(), 1u, 16u)), worker([this] { Run(); }) {}
SearchEngine::~SearchEngine()
{
    {
        std::lock_guard lock(mutex);
        stopping = true;
        ++generation;
        cancelBuild = true;
    }
    wake.notify_one();
    worker.join();
}

void SearchEngine::Submit(std::vector<std::string> roots, std::string query, Sort sort, bool rescan)
{
    {
        std::lock_guard lock(mutex);
        if (roots != request.roots || rescan || query.empty()) cancelBuild = true;
        if (rescan) ++request.revision;
        request.roots = std::move(roots);
        request.query = std::move(query);
        request.sort = sort;
        ++generation;
        status.results.reset();
        status.error.clear();
        status.busy = !request.query.empty();
        if (!status.busy) status.indexing = false;
    }
    wake.notify_one();
}

Status SearchEngine::Poll() const
{
    std::lock_guard lock(mutex);
    Status copy = status;
    if (copy.indexing) copy.indexed = progress.load(std::memory_order_relaxed);
    return copy;
}

void SearchEngine::Run()
{
    Snapshot snap;
    std::uint64_t seen = 0;
    for (;;)
    {
        Request job;
        {
            std::unique_lock lock(mutex);
            wake.wait(lock, [&] { return stopping || generation.load() != seen; });
            if (stopping) return;
            job = request;
            seen = generation.load();
            cancelBuild = false;
        }
        if (job.query.empty()) continue;
        try
        {
            std::uint32_t scope = kInvalidEntry;
            if (snap.index && job.roots.size() == 1) scope = snap.index->FindByPath(job.roots.front());
            if (!snap.index || job.revision != snap.revision || (snap.roots != job.roots && scope == kInvalidEntry))
            {
                {
                    std::lock_guard lock(mutex);
                    if (cancelBuild.load()) continue;
                    status.indexing = true;
                    progress = 0;
                }
                auto built = Build(job.roots, cancelBuild, progress, [&](const char* mode) {
                    std::lock_guard lock(mutex);
                    status.mode = mode;
                });
                if (cancelBuild.load()) continue;
                snap = std::move(built);
                snap.revision = job.revision;
                scope = kInvalidEntry;
            }
            {
                std::lock_guard lock(mutex);
                if (generation.load() != seen) continue;
                status = snap.info;
                status.busy = true;
            }
            const auto start = Clock::now();
            auto results = std::make_shared<Results>();
            results->index = snap.index;
            const Pattern pattern = Compile(job.query);
            const FileIndex& index = *snap.index;
            constexpr std::size_t chunk = 65536;
            std::vector<std::vector<std::uint32_t>> chunks((index.Count() + chunk - 1) / chunk);
            pool.ForEachChunk(index.Count(), chunk, [&](std::size_t begin, std::size_t end, unsigned) {
                if (generation.load() != seen) return;
                auto& rows = chunks[begin / chunk];
                for (auto i = begin; i < end; ++i)
                {
                    const auto id = static_cast<std::uint32_t>(i);
                    const auto& e = index.At(id);
                    if (e.parent == kInvalidEntry || id == scope) continue;
                    if (scope != kInvalidEntry && !index.IsUnder(id, scope)) continue;
                    if (Matches(pattern, index.Folded(id), e.nameLen)) rows.push_back(id);
                }
            });
            if (generation.load() != seen) continue;
            for (const auto& rows : chunks) results->rows.insert(results->rows.end(), rows.begin(), rows.end());
            SortRows(*results, job.sort, generation, seen);
            results->elapsedMs = Elapsed(start);
            std::lock_guard lock(mutex);
            if (generation.load() == seen)
            {
                status.busy = false;
                status.results = std::move(results);
            }
        }
        catch (const Superseded&) {}
        catch (const std::exception& ex)
        {
            std::lock_guard lock(mutex);
            if (generation.load() == seen)
            {
                status = {};
                status.error = ex.what();
            }
        }
    }
}
}

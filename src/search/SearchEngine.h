#pragma once

#include "search/FileIndex.h"
#include "search/Parallel.h"

#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>
#include <string_view>

namespace search
{
enum class Column { None, Name, Folder, Size, Modified, Type };
struct Sort { Column column = Column::None; bool ascending = true; };

struct Details { std::uint64_t size; std::int64_t modified; };
Details ReadDetails(const FileIndex& index, std::uint32_t id);
std::string_view Type(const FileIndex& index, std::uint32_t id);

struct Results
{
    std::shared_ptr<const FileIndex> index;
    std::vector<std::uint32_t> rows;
    double elapsedMs = 0;
};

struct Status
{
    bool busy = false;
    bool indexing = false;
    std::uint64_t indexed = 0;
    std::uint64_t skipped = 0;
    double buildMs = 0;
    std::string mode, error;
    std::shared_ptr<const Results> results;
};

// One worker owns the index under construction. The UI only receives immutable
// index/result pairs and can hold a pair while a new query runs or a list saves.
class SearchEngine
{
public:
    SearchEngine();
    ~SearchEngine();
    void Submit(std::vector<std::string> roots, std::string query, Sort sort = {}, bool rescan = false);
    Status Poll() const;

private:
    struct Request
    {
        std::vector<std::string> roots;
        std::string query;
        Sort sort;
        std::uint64_t revision = 0;
    };

    void Run();

    mutable std::mutex mutex;
    std::condition_variable wake;
    Request request;
    Status status;
    bool stopping = false;
    std::atomic<std::uint64_t> generation{0}, progress{0};
    std::atomic<bool> cancelBuild{false};
    ThreadPool pool;
    std::thread worker;
};
}

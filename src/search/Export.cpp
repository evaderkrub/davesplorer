#include "search/Export.h"

#include <cstdio>
#include <cstring>
#include <fstream>

#include "search/FileIndex.h"
#include "platform/Strings.h"

namespace search {
namespace {

// Entries per flush. Big enough that the write syscall is not the bottleneck,
// small enough that the buffer stays a few hundred kilobytes.
constexpr std::size_t kChunkEntries = 8192;

void AppendRange(std::string& out, const FileIndex& index,
                 const std::vector<std::uint32_t>& entries,
                 std::size_t begin, std::size_t end)
{
    const std::size_t endingLen = std::strlen(kExportLineEnding);
    for (std::size_t i = begin; i < end; ++i)
    {
        const std::uint32_t entry = entries[i];
        if (entry >= index.Count()) continue;   // a stale row; skip it rather than crash
        out += index.FullPath(entry);
        out.append(kExportLineEnding, endingLen);
    }
}

} // namespace

std::string BuildPathList(const FileIndex& index, const std::vector<std::uint32_t>& entries)
{
    std::string out;
    // Rough but useful: a typical Windows path plus its line ending.
    out.reserve(entries.size() * 64);
    AppendRange(out, index, entries, 0, entries.size());
    return out;
}

bool WritePathList(const std::string& filePath, const FileIndex& index,
                   const std::vector<std::uint32_t>& entries, std::string& error)
{
    // Binary: the line ending above is the one that must reach the file,
    // whatever the runtime would otherwise translate it into.
    //
    // Wide path on Windows so a folder whose name is not in the process ANSI
    // code page still opens -- the rest of the application speaks UTF-8, and
    // ofstream's char* constructor does not.
#ifdef _WIN32
    std::ofstream file(platform::Utf8ToWide(filePath).c_str(), std::ios::binary | std::ios::trunc);
#else
    std::ofstream file(filePath, std::ios::binary | std::ios::trunc);
#endif
    if (!file)
    {
        error = "could not open " + filePath + " for writing";
        return false;
    }

    std::string chunk;
    chunk.reserve(kChunkEntries * 64);
    for (std::size_t begin = 0; begin < entries.size(); begin += kChunkEntries)
    {
        const std::size_t end = begin + kChunkEntries < entries.size() ? begin + kChunkEntries
                                                                      : entries.size();
        chunk.clear();
        AppendRange(chunk, index, entries, begin, end);
        file.write(chunk.data(), static_cast<std::streamsize>(chunk.size()));
        if (!file)
        {
            error = "could not write to " + filePath;
            return false;
        }
    }

    file.close();
    if (!file)
    {
        error = "could not finish writing " + filePath;
        return false;
    }
    return true;
}

std::string SuggestedExportName(const std::string& query)
{
    std::string cleaned;
    cleaned.reserve(query.size());
    for (const char c : query)
    {
        // The Windows set is the stricter of the two, so applying it
        // everywhere keeps a name that works on one platform working on the
        // other -- these files get mailed around.
        const bool illegal = std::strchr("\\/:*?\"<>|", c) != nullptr ||
                             static_cast<unsigned char>(c) < 0x20;
        cleaned += illegal ? '_' : c;
    }
    while (!cleaned.empty() && (cleaned.back() == ' ' || cleaned.back() == '.')) cleaned.pop_back();

    if (cleaned.empty()) return "search-results.txt";
    return "search-" + cleaned + ".txt";
}

} // namespace search

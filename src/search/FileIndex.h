// A snapshot of file names, laid out for scanning rather than for traversal.
//
// The shape here is what makes the search fast, so it is worth being explicit
// about the trades:
//
//  - Entries are one flat array. A search is a linear pass over contiguous
//    memory, which is the access pattern a prefetcher is built for.
//  - Full paths are never stored. A million files at ~60 bytes of path each is
//    60 MB of mostly duplicated directory prefixes; parent links plus a name
//    cost a fraction of that and rebuild a path in microseconds when one of
//    the handful of visible rows actually needs it.
//  - Names are held twice, once as-is and once case-folded, in two blobs with
//    identical layout. Folding is length-preserving, so one offset indexes
//    both. Paying the fold once at build time takes it off the per-keystroke
//    path entirely.
//  - Each entry carries a depth-first interval, so "is this file inside the
//    selected folder" is two integer comparisons instead of an ancestor walk.
#ifndef LADYBUG_FILEINDEX_H
#define LADYBUG_FILEINDEX_H

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace search {

inline constexpr std::uint32_t kInvalidEntry = 0xFFFFFFFFu;

enum EntryFlags : std::uint32_t
{
    EntryFlag_Directory = 1u << 0,
    EntryFlag_NeedsStat = 1u << 1,
};

struct IndexEntry
{
    std::uint32_t parent       = kInvalidEntry;
    std::uint32_t nameOffset   = 0;
    std::uint32_t nameLen      = 0;
    std::uint32_t subtreeBegin = 0;   // valid after ComputeSubtreeIntervals()
    std::uint32_t subtreeEnd   = 0;
    std::uint64_t size         = 0;
    std::int64_t  mtimeUnix    = 0;
    std::uint32_t flags        = 0;
};

class FileIndex
{
public:
    // Returns the id of the new entry, which children pass back as parent.
    std::uint32_t Add(std::uint32_t parent, const char* name, std::size_t nameLen,
                      std::uint64_t size, std::int64_t mtimeUnix, bool isDirectory, bool needsStat = false);

    std::size_t       Count() const               { return m_entries.size(); }
    const IndexEntry& At(std::uint32_t i) const   { return m_entries[i]; }

    // Both are NUL-terminated, so a matcher can treat them as C strings.
    const char* Name(std::uint32_t i) const   { return m_names.data()   + m_entries[i].nameOffset; }
    const char* Folded(std::uint32_t i) const { return m_folded.data() + m_entries[i].nameOffset; }

    bool IsDirectory(std::uint32_t i) const { return (m_entries[i].flags & EntryFlag_Directory) != 0; }

    std::string FullPath(std::uint32_t i) const;
    std::string ParentPath(std::uint32_t i) const;

    // Assigns depth-first intervals and builds the child lists. Must be called
    // once after the last Add() and before any scope-restricted search.
    void ComputeSubtreeIntervals();

    // Two comparisons. Requires ComputeSubtreeIntervals().
    bool IsUnder(std::uint32_t entry, std::uint32_t ancestor) const
    {
        const IndexEntry& a = m_entries[ancestor];
        const std::uint32_t b = m_entries[entry].subtreeBegin;
        return b >= a.subtreeBegin && b < a.subtreeEnd;
    }

    // Native path lookup of an absolute path. kInvalidEntry when the
    // path is not covered by this index.
    std::uint32_t FindByPath(const std::string& path) const;

    // Child ids of an entry, valid after ComputeSubtreeIntervals().
    const std::uint32_t* ChildrenOf(std::uint32_t i, std::size_t& countOut) const;

private:
    std::vector<IndexEntry>    m_entries;
    std::string                m_names;
    std::string                m_folded;
    std::vector<std::uint32_t> m_roots;

    // Kept rather than discarded after the depth-first pass: path lookup walks
    // them, and rebuilding them for every scope change would cost more than
    // the 8 bytes an entry they occupy.
    std::vector<std::uint32_t> m_childStart;   // size Count()+1
    std::vector<std::uint32_t> m_children;     // size Count()
    bool                       m_intervalsValid = false;
};

} // namespace search

#endif // LADYBUG_FILEINDEX_H

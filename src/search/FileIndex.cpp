#include "search/FileIndex.h"

#include <cstring>

#include "search/Matcher.h"

namespace search {
namespace {

#ifdef _WIN32
bool IsSep(char c) { return c == '\\' || c == '/'; }
const char kSep = '\\';
#else
bool IsSep(char c) { return c == '/'; }
const char kSep = '/';
#endif

} // namespace

std::uint32_t FileIndex::Add(std::uint32_t parent, const char* name, std::size_t nameLen,
                             std::uint64_t size, std::int64_t mtimeUnix, bool isDirectory, bool needsStat)
{
    IndexEntry e;
    e.parent     = parent;
    e.nameOffset = static_cast<std::uint32_t>(m_names.size());
    e.nameLen    = static_cast<std::uint32_t>(nameLen);
    e.size       = size;
    e.mtimeUnix  = mtimeUnix;
    e.flags      = (isDirectory ? EntryFlag_Directory : 0u) | (needsStat ? EntryFlag_NeedsStat : 0u);

    // The trailing NUL is what lets the matcher and the UI treat a name as a
    // C string without copying it out first.
    m_names.append(name, nameLen);
    m_names.push_back('\0');

    const std::size_t foldedAt = m_folded.size();
    m_folded.resize(foldedAt + nameLen + 1);
    FoldInto(name, nameLen, m_folded.data() + foldedAt);
    m_folded[foldedAt + nameLen] = '\0';

    const std::uint32_t id = static_cast<std::uint32_t>(m_entries.size());
    m_entries.push_back(e);
    if (parent == kInvalidEntry) m_roots.push_back(id);
    m_intervalsValid = false;
    return id;
}

std::string FileIndex::FullPath(std::uint32_t i) const
{
    if (i >= m_entries.size()) return std::string();

    // Collect the chain first, then join downward. Prepending onto a string
    // would be quadratic in the depth for no reason.
    std::vector<std::uint32_t> chain;
    for (std::uint32_t cur = i; cur != kInvalidEntry; cur = m_entries[cur].parent)
        chain.push_back(cur);

    std::string out;
    for (auto d = chain.rbegin(); d != chain.rend(); ++d)
    {
        const IndexEntry& e = m_entries[*d];
        const char* name = m_names.data() + e.nameOffset;
        if (!out.empty() && !IsSep(out.back())) out.push_back(kSep);
        out.append(name, e.nameLen);
    }
    return out;
}

std::string FileIndex::ParentPath(std::uint32_t i) const
{
    if (i >= m_entries.size()) return std::string();
    const std::uint32_t parent = m_entries[i].parent;
    if (parent == kInvalidEntry) return std::string();
    return FullPath(parent);
}

void FileIndex::ComputeSubtreeIntervals()
{
    const std::size_t n = m_entries.size();
    m_childStart.assign(n + 1, 0);
    m_children.assign(n, 0);
    m_intervalsValid = true;
    if (n == 0) return;

    // Counting sort by parent: one pass to count, one to place. Building the
    // child lists with a vector-of-vectors would allocate once per directory.
    for (const IndexEntry& e : m_entries)
        if (e.parent != kInvalidEntry) ++m_childStart[e.parent + 1];
    for (std::size_t i = 0; i < n; ++i)
        m_childStart[i + 1] += m_childStart[i];

    std::vector<std::uint32_t> cursor(m_childStart.begin(), m_childStart.begin() + static_cast<std::ptrdiff_t>(n));
    for (std::size_t i = 0; i < n; ++i)
    {
        const std::uint32_t parent = m_entries[i].parent;
        if (parent != kInvalidEntry) m_children[cursor[parent]++] = static_cast<std::uint32_t>(i);
    }

    // Iterative depth-first numbering. Recursion here would blow the stack on
    // a deeply nested tree, which a user can produce by accident.
    struct Frame { std::uint32_t node; std::uint32_t next; };
    std::vector<Frame> stack;
    stack.reserve(64);

    std::uint32_t counter = 0;
    for (const std::uint32_t root : m_roots)
    {
        m_entries[root].subtreeBegin = counter++;
        stack.push_back({ root, m_childStart[root] });
        while (!stack.empty())
        {
            Frame& top = stack.back();
            if (top.next < m_childStart[top.node + 1])
            {
                const std::uint32_t child = m_children[top.next++];
                m_entries[child].subtreeBegin = counter++;
                stack.push_back({ child, m_childStart[child] });
            }
            else
            {
                m_entries[top.node].subtreeEnd = counter;
                stack.pop_back();
            }
        }
    }
}

const std::uint32_t* FileIndex::ChildrenOf(std::uint32_t i, std::size_t& countOut) const
{
    if (!m_intervalsValid || i >= m_entries.size()) { countOut = 0; return nullptr; }
    const std::uint32_t begin = m_childStart[i];
    const std::uint32_t end   = m_childStart[i + 1];
    countOut = end - begin;
    return countOut != 0 ? m_children.data() + begin : nullptr;
}

std::uint32_t FileIndex::FindByPath(const std::string& path) const
{
    if (path.empty() || !m_intervalsValid) return kInvalidEntry;

#ifdef _WIN32
    const std::string folded = Fold(path);
    const auto& names = m_folded;
#else
    const std::string& folded = path;
    const auto& names = m_names;
#endif

    // Roots carry a name like "C:\", so match the drive prefix rather than
    // splitting on separators first.
    std::uint32_t current = kInvalidEntry;
    std::size_t   pos     = 0;
    for (const std::uint32_t root : m_roots)
    {
        const IndexEntry& e = m_entries[root];
        const char* rootName = names.data() + e.nameOffset;
        std::size_t rootLen = e.nameLen;
        // Compare ignoring a trailing separator on either side, so "C:\" and
        // "C:" both find the C: root.
        while (rootLen > 0 && IsSep(rootName[rootLen - 1])) --rootLen;
        if (folded.size() >= rootLen && std::memcmp(folded.data(), rootName, rootLen) == 0 &&
            (folded.size() == rootLen || IsSep(folded[rootLen])))
        {
            current = root;
            pos     = rootLen;
            break;
        }
    }
    if (current == kInvalidEntry) return kInvalidEntry;

    while (pos < folded.size())
    {
        while (pos < folded.size() && IsSep(folded[pos])) ++pos;
        if (pos >= folded.size()) break;
        std::size_t end = pos;
        while (end < folded.size() && !IsSep(folded[end])) ++end;
        const std::size_t len = end - pos;

        std::size_t childCount = 0;
        const std::uint32_t* children = ChildrenOf(current, childCount);
        std::uint32_t found = kInvalidEntry;
        for (std::size_t c = 0; c < childCount; ++c)
        {
            const IndexEntry& e = m_entries[children[c]];
            if (e.nameLen == len &&
                std::memcmp(names.data() + e.nameOffset, folded.data() + pos, len) == 0)
            {
                found = children[c];
                break;
            }
        }
        if (found == kInvalidEntry) return kInvalidEntry;
        current = found;
        pos     = end;
    }
    return current;
}

} // namespace search

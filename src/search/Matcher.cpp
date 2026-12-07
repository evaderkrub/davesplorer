#include "search/Matcher.h"

#include <cstring>

namespace search {
namespace {

bool HasWildcard(const std::string& s)
{
    return s.find('*') != std::string::npos || s.find('?') != std::string::npos;
}

} // namespace

void FoldInto(const char* src, std::size_t len, char* dst)
{
    std::size_t i = 0;
    while (i < len)
    {
        const unsigned char c = static_cast<unsigned char>(src[i]);
        if (c < 0x80)
        {
            dst[i] = (c >= 'A' && c <= 'Z') ? static_cast<char>(c + 32) : static_cast<char>(c);
            ++i;
            continue;
        }
        // U+00C0..U+00DE encode as 0xC3 0x80..0x9E; the lowercase forms are
        // exactly 0x20 higher in the trailing byte. 0xC3 0x97 is the
        // multiplication sign, which is not a letter and has no pair.
        if (c == 0xC3 && i + 1 < len)
        {
            const unsigned char t = static_cast<unsigned char>(src[i + 1]);
            dst[i]     = static_cast<char>(c);
            dst[i + 1] = (t >= 0x80 && t <= 0x9E && t != 0x97)
                             ? static_cast<char>(t + 0x20)
                             : static_cast<char>(t);
            i += 2;
            continue;
        }
        dst[i] = static_cast<char>(c);
        ++i;
    }
}

std::string Fold(const std::string& s)
{
    std::string out(s.size(), '\0');
    if (!s.empty()) FoldInto(s.data(), s.size(), out.data());
    return out;
}

const char* FindSubstring(const char* haystack, std::size_t hlen,
                          const char* needle, std::size_t nlen)
{
    if (nlen == 0)    return haystack;
    if (nlen > hlen)  return nullptr;

    // memchr on the first byte, then memcmp on the rest: the first-byte scan
    // is the vectorised part and skips the overwhelming majority of positions
    // without ever touching the comparison.
    const char* p    = haystack;
    std::size_t left = hlen - nlen + 1;
    while (left > 0)
    {
        const char* hit = static_cast<const char*>(std::memchr(p, needle[0], left));
        if (hit == nullptr) return nullptr;
        if (std::memcmp(hit + 1, needle + 1, nlen - 1) == 0) return hit;
        left -= static_cast<std::size_t>(hit - p) + 1;
        p     = hit + 1;
    }
    return nullptr;
}

bool GlobMatch(const char* pattern, std::size_t plen, const char* text, std::size_t tlen)
{
    // Iterative backtracking rather than recursion: a pathological pattern
    // like "*a*a*a*a*" against a long name would otherwise be a stack
    // overflow rather than merely slow, and this runs on user input.
    std::size_t p = 0, t = 0;
    std::size_t starP = static_cast<std::size_t>(-1);
    std::size_t starT = 0;

    while (t < tlen)
    {
        if (p < plen && pattern[p] == '?')
        {
            ++p;
            ++t;
            while (t < tlen && (static_cast<unsigned char>(text[t]) & 0xc0) == 0x80) ++t;
        }
        else if (p < plen && pattern[p] != '*' && pattern[p] == text[t])
        {
            ++p;
            ++t;
        }
        else if (p < plen && pattern[p] == '*')
        {
            starP = p++;
            starT = t;
        }
        else if (starP != static_cast<std::size_t>(-1))
        {
            p = starP + 1;
            ++starT;
            while (starT < tlen && (static_cast<unsigned char>(text[starT]) & 0xc0) == 0x80) ++starT;
            t = starT;
        }
        else
        {
            return false;
        }
    }
    while (p < plen && pattern[p] == '*') ++p;
    return p == plen;
}

namespace {

Pattern CompileImpl(const std::string& query, bool anchorBareText)
{
    Pattern out;
    const std::string folded = Fold(query);

    if (folded.empty())
    {
        out.kind = anchorBareText ? MatchKind::Exact : MatchKind::All;
        return out;
    }

    if (!HasWildcard(folded))
    {
        out.kind = anchorBareText ? MatchKind::Exact : MatchKind::Substring;
        out.text = folded;
        return out;
    }

    // All stars: matches everything, and matching everything is free.
    if (folded.find_first_not_of('*') == std::string::npos)
    {
        out.kind = MatchKind::All;
        return out;
    }

    const bool leadStar  = folded.front() == '*';
    const bool trailStar = folded.back() == '*';
    const std::size_t innerBegin = leadStar ? 1u : 0u;
    const std::size_t innerEnd   = trailStar ? folded.size() - 1 : folded.size();

    if (innerBegin < innerEnd)
    {
        const std::string inner = folded.substr(innerBegin, innerEnd - innerBegin);
        if (!HasWildcard(inner))
        {
            if (leadStar && trailStar)       { out.kind = MatchKind::Substring; out.text = inner; return out; }
            if (trailStar)                   { out.kind = MatchKind::Prefix;    out.text = inner; return out; }
            if (leadStar)                    { out.kind = MatchKind::Suffix;    out.text = inner; return out; }
        }
    }

    out.kind = MatchKind::Glob;
    out.glob = folded;
    return out;
}

} // namespace

Pattern Compile(const std::string& query)         { return CompileImpl(query, false); }
Pattern CompileAnchored(const std::string& query) { return CompileImpl(query, true); }

bool Matches(const Pattern& pattern, const char* foldedName, std::size_t len)
{
    switch (pattern.kind)
    {
        case MatchKind::All:
            return true;

        case MatchKind::Substring:
            return FindSubstring(foldedName, len, pattern.text.data(), pattern.text.size()) != nullptr;

        case MatchKind::Prefix:
            return len >= pattern.text.size() &&
                   std::memcmp(foldedName, pattern.text.data(), pattern.text.size()) == 0;

        case MatchKind::Suffix:
            return len >= pattern.text.size() &&
                   std::memcmp(foldedName + (len - pattern.text.size()),
                               pattern.text.data(), pattern.text.size()) == 0;

        case MatchKind::Exact:
            return len == pattern.text.size() &&
                   std::memcmp(foldedName, pattern.text.data(), len) == 0;

        case MatchKind::Glob:
            return GlobMatch(pattern.glob.data(), pattern.glob.size(), foldedName, len);
    }
    return false;
}

} // namespace search

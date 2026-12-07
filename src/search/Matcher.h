// Wildcard matching against a file name.
//
// The pattern is compiled once per query and then run against every candidate
// name in the index, so the compile step exists to pick the cheapest matcher
// that can answer the question. The overwhelmingly common query is a bare
// substring; routing that through a general glob matcher would cost several
// times as much for no benefit.
#ifndef LADYBUG_MATCHER_H
#define LADYBUG_MATCHER_H

#include <cstddef>
#include <cstdint>
#include <string>

namespace search {

enum class MatchKind
{
    All = 0,     // "*" or nothing to filter by
    Substring,   // "dave" or "*dave*"
    Prefix,      // "dave*"
    Suffix,      // "*dave"
    Exact,       // no wildcards, anchored (only reachable via CompileAnchored)
    Glob,        // anything else: general '*' and '?' matching
};

struct Pattern
{
    MatchKind   kind = MatchKind::All;
    std::string text;    // case-folded literal, for every kind except Glob
    std::string glob;    // case-folded pattern, for Glob
};

// Case folding. ASCII plus the Latin-1 supplement, which is a UTF-8-aware
// operation rather than a byte-wise one but still length-preserving, so the
// folded blob can share the original's offsets. Anything beyond Latin-1 is
// left alone: full Unicode folding needs a case table this application does
// not carry, and a wrong fold is worse than no fold.
void FoldInto(const char* src, std::size_t len, char* dst);
std::string Fold(const std::string& s);

// Bare text with no wildcard compiles to a substring match, because a search
// box that returns nothing for "dave" is a worse search box. Pass the same
// text to CompileAnchored to get whole-name matching instead.
Pattern Compile(const std::string& query);
Pattern CompileAnchored(const std::string& query);

// foldedName must already be case-folded; the index stores it that way so the
// fold is paid once at build time rather than once per keystroke per file.
bool Matches(const Pattern& pattern, const char* foldedName, std::size_t len);

// Exposed for the tests: the substring scan the Substring kind uses.
const char* FindSubstring(const char* haystack, std::size_t hlen,
                          const char* needle, std::size_t nlen);

bool GlobMatch(const char* pattern, std::size_t plen, const char* text, std::size_t tlen);

} // namespace search

#endif // LADYBUG_MATCHER_H

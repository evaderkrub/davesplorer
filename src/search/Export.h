// Writing a result list out as plain text.
//
// Separate from the drawing code because the interesting parts -- what a line
// looks like, what a suggested file name looks like -- are rules worth
// asserting in a console test, and none of them need a window.
#ifndef LADYBUG_EXPORT_H
#define LADYBUG_EXPORT_H

#include <cstdint>
#include <string>
#include <vector>

namespace search {

class FileIndex;

// CRLF on Windows: the file is going to be opened in whatever text editor the
// user has, and plenty of them still show LF-only text as one long line.
inline constexpr const char* kExportLineEnding =
#ifdef _WIN32
    "\r\n";
#else
    "\n";
#endif

// One full path per line, in the order the rows are displayed. Kept apart from
// the file write so a test can assert on the text without touching a disk.
std::string BuildPathList(const FileIndex& index, const std::vector<std::uint32_t>& entries);

// Writes the same text to filePath, a chunk at a time rather than building the
// whole thing first: a million results is ~60 MB of path, and holding that
// twice to save it once is memory spent for nothing.
bool WritePathList(const std::string& filePath, const FileIndex& index,
                   const std::vector<std::uint32_t>& entries, std::string& error);

// A file name to open the save dialog on: the query, with anything a file name
// cannot carry replaced, so "*.dave?" does not produce a name the OS refuses.
std::string SuggestedExportName(const std::string& query);

} // namespace search

#endif // LADYBUG_EXPORT_H

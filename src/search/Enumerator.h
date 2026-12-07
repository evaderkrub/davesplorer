// How the index gets filled.
//
// Two implementations exist on Windows and they differ by an order of
// magnitude in speed, so the interface is the seam that lets the fast one be
// optional. Walking directories works for any user on any filesystem; reading
// the NTFS master file table needs a volume handle that in practice means an
// elevated process. Neither is allowed to be the only option.
#ifndef LADYBUG_ENUMERATOR_H
#define LADYBUG_ENUMERATOR_H

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace search {

#ifdef _WIN32
using NativeChar = wchar_t;
#else
using NativeChar = char;
#endif
using NativePath = std::basic_string<NativeChar>;

struct EnumItem
{
    const NativeChar* name        = nullptr;   // file name only, not a path
    std::size_t    nameLen     = 0;
    std::uint32_t  parentId    = 0;
    std::uint64_t  size        = 0;
    std::int64_t   mtimeUnix   = 0;
    bool           isDirectory = false;
};

class IEnumSink
{
public:
    virtual ~IEnumSink() = default;

    // Returns the id assigned to the item, which its children pass back as
    // parentId. Called from enumeration threads; implementations must be
    // prepared for that.
    virtual std::uint32_t OnItem(const EnumItem& item) = 0;

    // A directory that could not be read. Not an error for the run as a
    // whole: a machine always has folders the current user cannot open, and
    // aborting the index over one of them would make the feature useless.
    virtual void OnDirectorySkipped(const NativePath& path, unsigned long errorCode) = 0;
};

struct EnumRoot
{
    NativePath  path;                  // "C:\" or "C:\Users\dave"
    std::uint32_t parentId = 0xFFFFFFFFu; // kInvalidEntry: roots have no parent
};

class IEnumerator
{
public:
    virtual ~IEnumerator() = default;

    virtual const char* Name() const = 0;

    // Returns false with a reason only when nothing could be enumerated at
    // all. Individual unreadable directories go to OnDirectorySkipped.
    virtual bool Enumerate(const EnumRoot& root, IEnumSink& sink,
                           const std::atomic<bool>& cancel, std::string& error) = 0;
};

// The recursive directory walk. Always available.
IEnumerator* CreateWalkEnumerator();

// The NTFS master file table reader, or nullptr where it cannot be used --
// not NTFS, no permission, not Windows. Callers fall back to the walk.
IEnumerator* CreateMftEnumerator(const NativePath& volumeRoot, std::string& why);

} // namespace search

#endif // LADYBUG_ENUMERATOR_H

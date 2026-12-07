// NTFS master file table enumeration.
//
// Walking directories asks the filesystem one folder at a time. The master
// file table already holds every name and every parent link on the volume as
// one contiguous structure, and FSCTL_ENUM_USN_DATA hands it over in large
// batches. For a whole drive that is roughly an order of magnitude less work.
//
// Two things make it conditional rather than the default:
//
//   - It needs a handle on the raw volume, which Windows grants only to an
//     elevated process. Find files can open a new window through UAC.
//   - It is an NTFS structure. Other filesystems fall back too.
//
// What it does not carry is size and modification time; USN records have
// neither. Those are filled in for the rows actually on screen instead --
// see ReadDetails().
#ifdef _WIN32

#include "search/Enumerator.h"
#include "platform/Shell.h"

#include <windows.h>
#include <winioctl.h>

#include <string_view>
#include <vector>

namespace search {
namespace {

// The low 48 bits of a file reference number are the MFT record index, and
// those are dense from zero. That is what lets this use a flat vector where
// the obvious implementation reaches for a hash map -- and at two million
// files the difference is seconds.
constexpr std::uint64_t kRecordMask = 0x0000FFFFFFFFFFFFull;

// NTFS reserves the first sixteen records for its own metadata ($MFT,
// $LogFile and friends). Record five is the volume root directory.
constexpr std::uint64_t kRootRecord     = 5;
constexpr std::uint64_t kFirstUserRecord = 16;

// A volume with more records than this is not something to allocate a vector
// for on the strength of a number read out of a device.
constexpr std::size_t kMaxRecords = 64u * 1024u * 1024u;

struct Record
{
    std::uint64_t parent    = 0;
    std::uint32_t nameStart = 0;   // index into the shared name blob
    std::uint32_t nameLen   = 0;
    std::uint16_t sequence = 0;
    bool          isDir     = false;
    bool          present   = false;
};

class MftEnumerator final : public IEnumerator
{
public:
    MftEnumerator(HANDLE volume, std::uint64_t scopeRef) : m_volume(volume), m_scopeRef(scopeRef) {}
    ~MftEnumerator() override
    {
        if (m_volume != INVALID_HANDLE_VALUE) CloseHandle(m_volume);
    }

    const char* Name() const override { return "MFT"; }

    bool Enumerate(const EnumRoot& root, IEnumSink& sink,
                   const std::atomic<bool>& cancel, std::string& error) override
    {
        if (!ReadTable(cancel, error)) return false;
        if (cancel.load(std::memory_order_relaxed)) return true;

        const auto scope = m_scopeRef & kRecordMask;
        if (scope >= m_records.size() || (scope != kRootRecord &&
            (!m_records[scope].isDir || m_records[scope].sequence != (m_scopeRef >> 48))))
        {
            error = "The selected directory is missing from the NTFS snapshot.";
            return false;
        }
        BuildChildLists();

        // The root entry carries the whole path, exactly as the walk backend
        // does, because that is what full paths are rebuilt from.
        EnumItem rootItem;
        rootItem.name        = root.path.c_str();
        rootItem.nameLen     = root.path.size();
        rootItem.parentId    = root.parentId;
        rootItem.isDirectory = true;
        const std::uint32_t rootId = sink.OnItem(rootItem);

        EmitSubtree(scope, rootId, sink, cancel);
        return true;
    }

private:
    bool ReadTable(const std::atomic<bool>& cancel, std::string& error)
    {
        MFT_ENUM_DATA_V0 query = {};
        query.StartFileReferenceNumber = 0;
        query.LowUsn                   = 0;
        query.HighUsn                  = MAXLONGLONG;

        std::vector<BYTE> buffer(1024 * 1024);
        m_names.reserve(1u << 22);

        for (;;)
        {
            if (cancel.load(std::memory_order_relaxed)) return true;

            DWORD returned = 0;
            if (!DeviceIoControl(m_volume, FSCTL_ENUM_USN_DATA, &query, sizeof(query),
                                 buffer.data(), static_cast<DWORD>(buffer.size()),
                                 &returned, nullptr))
            {
                const DWORD code = GetLastError();
                if (code == ERROR_HANDLE_EOF) return true;   // the whole table has been read
                error = "FSCTL_ENUM_USN_DATA failed (error " + std::to_string(code) + ")";
                return false;
            }
            if (returned <= sizeof(USN)) return true;

            // The first eight bytes are where the next call should resume.
            query.StartFileReferenceNumber = *reinterpret_cast<USN*>(buffer.data());

            DWORD offset = sizeof(USN);
            while (offset + sizeof(USN_RECORD_V2) <= returned)
            {
                const USN_RECORD_V2* rec =
                    reinterpret_cast<const USN_RECORD_V2*>(buffer.data() + offset);
                if (rec->MajorVersion != 2 || rec->RecordLength < sizeof(USN_RECORD_V2) ||
                    rec->RecordLength > returned - offset ||
                    static_cast<DWORD>(rec->FileNameOffset) + rec->FileNameLength > rec->RecordLength)
                {
                    error = "The volume returned an unsupported NTFS record.";
                    return false;
                }
                Store(*rec);

                offset += rec->RecordLength;
            }
        }
    }

    void Store(const USN_RECORD_V2& rec)
    {
        const std::uint64_t index = rec.FileReferenceNumber & kRecordMask;
        if (index >= kMaxRecords) return;
        if (index >= m_records.size()) m_records.resize(index + 1024);

        const wchar_t* name = reinterpret_cast<const wchar_t*>(
            reinterpret_cast<const BYTE*>(&rec) + rec.FileNameOffset);
        const std::uint32_t chars = rec.FileNameLength / sizeof(wchar_t);

        Record& out  = m_records[static_cast<std::size_t>(index)];
        out.sequence = static_cast<std::uint16_t>(rec.FileReferenceNumber >> 48);
        out.parent   = rec.ParentFileReferenceNumber & kRecordMask;
        out.nameStart = static_cast<std::uint32_t>(m_names.size());
        out.nameLen  = chars;
        out.isDir    = (rec.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        out.present  = true;
        m_names.append(name, chars);
    }

    void BuildChildLists()
    {
        const std::size_t n = m_records.size();
        m_childStart.assign(n + 1, 0);
        m_children.clear();

        std::size_t total = 0;
        for (std::size_t i = kFirstUserRecord; i < n; ++i)
        {
            const Record& r = m_records[i];
            if (!r.present || r.parent >= n) continue;
            ++m_childStart[r.parent + 1];
            ++total;
        }
        for (std::size_t i = 0; i < n; ++i) m_childStart[i + 1] += m_childStart[i];

        m_children.assign(total, 0);
        std::vector<std::uint32_t> cursor(m_childStart.begin(),
                                          m_childStart.begin() + static_cast<std::ptrdiff_t>(n));
        for (std::size_t i = kFirstUserRecord; i < n; ++i)
        {
            const Record& r = m_records[i];
            if (!r.present || r.parent >= n) continue;
            m_children[cursor[r.parent]++] = static_cast<std::uint32_t>(i);
        }
    }

    // Depth-first so a parent always has an id before its children need one.
    // Iterative because a deep tree would otherwise be a stack overflow, and
    // a volume can be nested far deeper than anyone intends.
    void EmitSubtree(std::uint64_t rootRecord, std::uint32_t rootId, IEnumSink& sink,
                     const std::atomic<bool>& cancel)
    {
        struct Frame { std::uint64_t record; std::uint32_t id; std::uint32_t next; };
        std::vector<Frame> stack;
        stack.reserve(64);
        stack.push_back({ rootRecord, rootId, m_childStart[static_cast<std::size_t>(rootRecord)] });

        std::size_t sinceCheck = 0;
        while (!stack.empty())
        {
            if (++sinceCheck >= 4096)
            {
                sinceCheck = 0;
                if (cancel.load(std::memory_order_relaxed)) return;
            }

            Frame& top = stack.back();
            if (top.next >= m_childStart[static_cast<std::size_t>(top.record) + 1])
            {
                stack.pop_back();
                continue;
            }

            const std::uint32_t child = m_children[top.next++];
            const Record& r = m_records[child];

            EnumItem item;
            item.name        = m_names.data() + r.nameStart;
            item.nameLen     = r.nameLen;
            item.parentId    = top.id;
            item.isDirectory = r.isDir;
            // Size and timestamp are absent from USN records; they are filled
            // in for visible rows rather than guessed at here.
            const std::uint32_t id = sink.OnItem(item);

            if (r.isDir)
                stack.push_back({ child, id, m_childStart[child] });
        }
    }

    HANDLE                     m_volume = INVALID_HANDLE_VALUE;
    const std::uint64_t        m_scopeRef;
    std::vector<Record>        m_records;
    std::wstring               m_names;
    std::vector<std::uint32_t> m_childStart;
    std::vector<std::uint32_t> m_children;
};

// Resolve the device and file ID from the same open folder. This matters for
// junctions and volumes mounted below a drive root: a drive letter alone can
// identify a different disk. A network share has no local volume GUID.
bool ResolveScope(const std::wstring& folder, std::wstring& device, std::uint64_t& scopeRef)
{
    HANDLE dir = CreateFileW(folder.c_str(), FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
        OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (dir == INVALID_HANDLE_VALUE) return false;
    BY_HANDLE_FILE_INFORMATION info{};
    wchar_t fs[32]{};
    const bool ntfsDir = GetFileInformationByHandle(dir, &info) &&
        (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
        GetVolumeInformationByHandleW(dir, nullptr, 0, nullptr, nullptr, nullptr, fs, static_cast<DWORD>(std::size(fs))) &&
        wcscmp(fs, L"NTFS") == 0;
    // Only the volume prefix is needed, even for a deeply nested path.
    constexpr DWORD flags = FILE_NAME_OPENED | VOLUME_NAME_GUID;
    const DWORD required = ntfsDir ? GetFinalPathNameByHandleW(dir, nullptr, 0, flags) : 0;
    std::wstring resolved(required, L'\0');
    const DWORD length = required ? GetFinalPathNameByHandleW(dir, resolved.data(), required, flags) : 0;
    CloseHandle(dir);
    if (!length || length >= required) return false;
    resolved.resize(length);
    constexpr std::wstring_view prefix = L"\\\\?\\Volume{";
    const auto end = resolved.find(L'}', prefix.size());
    if (!resolved.starts_with(prefix) || end == std::wstring::npos) return false;
    device = resolved.substr(0, end + 1); // volume handle takes no trailing separator
    scopeRef = (static_cast<std::uint64_t>(info.nFileIndexHigh) << 32) | info.nFileIndexLow;
    return true;
}

} // namespace

IEnumerator* CreateMftEnumerator(const std::wstring& folder, std::string& why)
{
    const bool driveRoot = folder.size() == 3 && folder[1] == L':' &&
                           (folder[2] == L'\\' || folder[2] == L'/');
    if (!driveRoot && !platform::IsElevated())
    {
        why = "NTFS indexing requires an administrator window";
        return nullptr;
    }
    std::wstring device;
    std::uint64_t scopeRef;
    if (!ResolveScope(folder, device, scopeRef))
    {
        why = "not a local NTFS directory";
        return nullptr;
    }
    HANDLE volume = CreateFileW(device.c_str(), GENERIC_READ,
                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                OPEN_EXISTING, 0, nullptr);
    if (volume == INVALID_HANDLE_VALUE)
    {
        why = "cannot open the volume (error " + std::to_string(GetLastError()) + ")";
        return nullptr;
    }
    return new MftEnumerator(volume, scopeRef);
}

} // namespace search

#endif // _WIN32

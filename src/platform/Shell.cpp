#include "platform/Shell.h"
#include "platform/FileSystem.h"
#include "platform/Paths.h"
#include "platform/Strings.h"

#include <windows.h>
#include <shellapi.h>
#include <shlwapi.h>
#include <shobjidl.h>

#include <cstdlib>
#include <utility>

namespace platform
{

namespace
{

bool Execute(const wchar_t* verb, const std::wstring& file, const std::wstring& args,
             const std::wstring& dir, std::string& error)
{
    // ShellExecute returns an HINSTANCE-shaped integer; anything above 32 is
    // success and the small values are error codes.
    const INT_PTR rc = (INT_PTR)ShellExecuteW(nullptr, verb, file.c_str(),
                                              args.empty() ? nullptr : args.c_str(),
                                              dir.empty() ? nullptr : dir.c_str(), SW_SHOWNORMAL);
    if (rc > 32) return true;
    switch (rc)
        {
        case SE_ERR_NOASSOC:   error = "No program is associated with this file type."; break;
        case SE_ERR_ACCESSDENIED: error = "Access denied."; break;
        case ERROR_FILE_NOT_FOUND: error = "The file could not be found."; break;
        case ERROR_PATH_NOT_FOUND: error = "The path could not be found."; break;
        default:               error = WinErrorMessage((unsigned long)rc); break;
        }
    return false;
}

// The Explorer to launch for "show me the real thing". Normally just
// explorer.exe; but once the interceptor shim is installed as the IFEO
// Debugger for explorer.exe, launching it by name lands right back in
// Davesplorer. The shim keeps a private copy of the real Explorer under a
// different name beside itself (winexplorer_real.exe) for its own
// pass-through; we use the same copy.
std::wstring RealExplorer()
{
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE,
                      L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\Image File Execution Options\\explorer.exe",
                      0, KEY_QUERY_VALUE, &key) != ERROR_SUCCESS)
        return L"explorer.exe";
    wchar_t buf[2048] = {};
    DWORD size = sizeof(buf);
    DWORD type = 0;
    const LONG rc = RegQueryValueExW(key, L"Debugger", nullptr, &type, reinterpret_cast<BYTE*>(buf), &size);
    RegCloseKey(key);
    if (rc != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ) || !buf[0]) return L"explorer.exe";

    // The value is `"C:\...\explorer_shim.exe"`, possibly unquoted. Only the
    // directory matters; the copy lives beside the shim.
    std::wstring shim(buf);
    if (shim.front() == L'"')
        {
        const size_t close = shim.find(L'"', 1);
        shim = close == std::wstring::npos ? shim.substr(1) : shim.substr(1, close - 1);
        }
    const size_t slash = shim.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return L"explorer.exe";

    const std::wstring copy = shim.substr(0, slash) + L"\\winexplorer_real.exe";
    if (!PathFileExistsW(copy.c_str()))
        {
        // The shim re-creates a missing copy the same way; do it here too so
        // the button works even before the shim has run once.
        wchar_t win[MAX_PATH] = {};
        GetWindowsDirectoryW(win, MAX_PATH);
        CopyFileW((std::wstring(win) + L"\\explorer.exe").c_str(), copy.c_str(), FALSE);
        if (!PathFileExistsW(copy.c_str())) return L"explorer.exe";
        }
    return copy;
}

} // namespace

bool IsElevated()
{
    static const bool elevated = [] {
        HANDLE token;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
        TOKEN_ELEVATION info{};
        DWORD bytes = 0;
        const BOOL ok = GetTokenInformation(token, TokenElevation, &info, sizeof(info), &bytes);
        CloseHandle(token);
        return ok && info.TokenIsElevated != 0;
    }();
    return elevated;
}

std::wstring FindFilesArguments(const std::string& folder, const std::string& query)
{
    // Windows passes one command line. Backslashes before a quote (including
    // the closing quote of a drive root) must be doubled to survive argv parsing.
    auto quote = [](const std::wstring& text) {
        std::wstring result(1, L'"');
        size_t slashes = 0;
        for (const wchar_t c : text)
        {
            if (c == L'\\') { ++slashes; continue; }
            result.append(c == L'"' ? 2 * slashes + 1 : slashes, L'\\');
            result += c;
            slashes = 0;
        }
        result.append(2 * slashes, L'\\');
        result += L'"';
        return result;
    };
    return L"--find-files " + quote(Utf8ToWide(folder)) + L" " + quote(Utf8ToWide(query));
}

bool OpenElevatedSearch(const std::string& folder, const std::string& query, std::string& message)
{
    const std::wstring exe = ExecutablePath();
    if (exe.empty()) { message = "Could not locate the running executable."; return false; }
    const std::wstring args = FindFilesArguments(folder, query);
    SHELLEXECUTEINFOW launch{};
    launch.cbSize = sizeof(launch);
    launch.fMask = SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
    launch.hwnd = GetActiveWindow();
    launch.lpVerb = L"runas";
    launch.lpFile = exe.c_str();
    launch.lpParameters = args.c_str();
    launch.nShow = SW_SHOWNORMAL;
    if (ShellExecuteExW(&launch)) return true;
    const DWORD code = GetLastError();
    message = code == ERROR_CANCELLED ? "Elevation canceled." : WinErrorMessage(code);
    return false;
}

bool OpenWithShell(const std::string& path, std::string& error)
{
    return Execute(L"open", Utf8ToWide(path), L"", L"", error);
}

bool ShowInExplorer(const std::string& path, std::string& error)
{
    return Execute(nullptr, RealExplorer(), L"/select,\"" + Utf8ToWide(path) + L"\"", L"", error);
}

bool OpenFolderInExplorer(const std::string& folder, std::string& error)
{
    const std::wstring arg = folder.empty() ? L"shell:MyComputerFolder" : L"\"" + Utf8ToWide(folder) + L"\"";
    return Execute(nullptr, RealExplorer(), arg, L"", error);
}

bool OpenTerminalAt(const std::string& dir, std::string& error)
{
    // Windows Terminal when installed, otherwise the classic prompt.
    std::string ignored;
    if (Execute(nullptr, L"wt.exe", L"-d \"" + Utf8ToWide(dir) + L"\"", L"", ignored)) return true;
    return Execute(nullptr, L"cmd.exe", L"", Utf8ToWide(dir), error);
}


bool ShellThumbnail(const std::string& path, int maxDim, int& width, int& height,
                    std::vector<uint8_t>& rgba, std::string& error)
{
    // Thumbnail handlers are COM objects. The calling thread joins an
    // apartment on first use and leaves it when the thread ends, rather
    // than per call, which would unload the handlers every time.
    struct Apartment
        {
        HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        ~Apartment() { if (SUCCEEDED(hr)) CoUninitialize(); }
        };
    thread_local Apartment apartment;

    IShellItemImageFactory* factory = nullptr;
    HRESULT hr = SHCreateItemFromParsingName(Utf8ToWide(path).c_str(), nullptr, IID_PPV_ARGS(&factory));
    if (FAILED(hr))
        {
        error = WinErrorMessage((unsigned long)hr);
        return false;
        }
    // THUMBNAILONLY: without it a file with no thumbnail comes back as its
    // type's icon, and the grid draws its own icons. The shell keeps the
    // aspect ratio within the requested square, and caches the result as
    // Explorer does.
    HBITMAP bitmap = nullptr;
    hr = factory->GetImage(SIZE{ maxDim, maxDim }, SIIGBF_THUMBNAILONLY, &bitmap);
    factory->Release();
    if (FAILED(hr) || !bitmap)
        {
        error = WinErrorMessage((unsigned long)hr);
        return false;
        }

    BITMAP info{};
    GetObjectW(bitmap, sizeof(info), &info);
    width = info.bmWidth;
    height = std::abs(info.bmHeight);
    bool ok = width > 0 && height > 0;
    if (ok)
        {
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth = width;
        bi.bmiHeader.biHeight = -height;   // top-down
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        rgba.assign((size_t)width * height * 4, 0);
        HDC dc = GetDC(nullptr);
        ok = GetDIBits(dc, bitmap, 0, (UINT)height, rgba.data(), &bi, DIB_RGB_COLORS) == height;
        ReleaseDC(nullptr, dc);
        }
    DeleteObject(bitmap);
    if (!ok)
        {
        error = "Could not read the thumbnail of " + path;
        return false;
        }

    // BGRA to RGBA. A bitmap with no alpha in it at all (all zero) is
    // opaque, not invisible.
    bool anyAlpha = false;
    for (size_t i = 0; i < rgba.size(); i += 4)
        {
        std::swap(rgba[i], rgba[i + 2]);
        anyAlpha = anyAlpha || rgba[i + 3] != 0;
        }
    if (!anyAlpha)
        for (size_t i = 3; i < rgba.size(); i += 4) rgba[i] = 255;
    return true;
}

} // namespace platform

#include "stdafx.h"
#include "platform.h"
#include "dll_redirect.h"
#include <windows.h>
#include <funchook.h>

// where the mod keeps its dlls, relative to the game directory
#define MOD_BIN_DIR_NARROW "cs2go\\bin"
#define MOD_BIN_DIR L"cs2go\\bin"

// dlls that something imports statically. the loader resolves static imports
// internally (never through LoadLibrary), so we can't hook those. loading them
// ourselves from the mod directory before the engine starts makes the loader
// reuse them by name when the import comes up later
static const wchar_t *const PreloadDlls[] = {
    L"panorama.dll",
};

// the mod's stdshader_dx9.dll wraps the original, which used to be renamed to
// stdshader_dx9_5.dll. if nobody provides that file, hand out the untouched
// original instead so the renamed copy isn't needed anywhere
struct DllAlias
{
    const wchar_t *request;
    const wchar_t *original;
};

static const DllAlias Aliases[] = {
    { L"stdshader_dx9_5.dll", L"stdshader_dx9.dll" },
};

// flags that can't be combined with LOAD_WITH_ALTERED_SEARCH_PATH
constexpr DWORD SearchFlagsMask =
    LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR
    | LOAD_LIBRARY_SEARCH_APPLICATION_DIR
    | LOAD_LIBRARY_SEARCH_USER_DIRS
    | LOAD_LIBRARY_SEARCH_SYSTEM32
    | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS;

// loads that aren't actually loading code, don't touch those
constexpr DWORD NoRedirectFlags =
    LOAD_LIBRARY_AS_DATAFILE
    | LOAD_LIBRARY_AS_DATAFILE_EXCLUSIVE
    | LOAD_LIBRARY_AS_IMAGE_RESOURCE;

using LoadLibraryExW_t = HMODULE (WINAPI *)(LPCWSTR, HANDLE, DWORD);
static LoadLibraryExW_t Og_LoadLibraryExW;

static std::wstring s_binDir;    // <game>\bin
static std::wstring s_modBinDir; // <game>\cs2go\bin

static bool EqualsNoCase(const std::wstring &a, const std::wstring &b)
{
    return a.size() == b.size() && _wcsicmp(a.c_str(), b.c_str()) == 0;
}

static bool FileExists(const std::wstring &path)
{
    DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_DIRECTORY);
}

static bool DirectoryExists(const std::wstring &path)
{
    DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY);
}

static std::string ToUtf8(const std::wstring &wide)
{
    if (wide.empty())
    {
        return {};
    }

    int size = WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
    if (size <= 0)
    {
        return {};
    }

    std::string result(size, '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), result.data(), size, nullptr, nullptr);
    return result;
}

static bool FullPath(const wchar_t *path, std::wstring &result)
{
    DWORD size = GetFullPathNameW(path, 0, nullptr, nullptr);
    if (!size)
    {
        return false;
    }

    result.assign(size, L'\0');

    DWORD length = GetFullPathNameW(path, size, result.data(), nullptr);
    if (!length || length >= size)
    {
        return false;
    }

    result.resize(length);
    return true;
}

// returns true and the path to load instead if this request should be redirected
static bool ResolveRedirect(const wchar_t *request, std::wstring &redirect)
{
    const size_t requestLength = wcslen(request);
    if (requestLength < 5 || _wcsicmp(request + requestLength - 4, L".dll") != 0)
    {
        return false;
    }

    // split into directory and file name. a request without a directory
    // is a search by name, which for our purposes is the same as bin
    std::wstring directory;
    std::wstring file;

    if (wcspbrk(request, L"\\/"))
    {
        std::wstring full;
        if (!FullPath(request, full))
        {
            return false;
        }

        size_t slash = full.find_last_of(L'\\');
        if (slash == std::wstring::npos)
        {
            return false;
        }

        directory = full.substr(0, slash);
        file = full.substr(slash + 1);
    }
    else
    {
        file = request;
    }

    const bool anywhere = directory.empty();
    const bool inBin = !anywhere && EqualsNoCase(directory, s_binDir);
    const bool inModBin = !anywhere && EqualsNoCase(directory, s_modBinDir);

    // 1. the mod has its own copy of this dll, use it instead of the game's one
    if (anywhere || inBin)
    {
        std::wstring modPath = s_modBinDir + L"\\" + file;
        if (FileExists(modPath))
        {
            redirect = std::move(modPath);
            return true;
        }
    }

    // 2. aliases, i.e. "the original that was renamed" requests
    if (anywhere || inBin || inModBin)
    {
        for (const DllAlias &alias : Aliases)
        {
            if (_wcsicmp(file.c_str(), alias.request) != 0)
            {
                continue;
            }

            // a real file with that name exists where it was asked for, leave it be
            if (FileExists(s_modBinDir + L"\\" + file) || FileExists(s_binDir + L"\\" + file))
            {
                return false;
            }

            std::wstring originalPath = s_binDir + L"\\" + alias.original;
            if (FileExists(originalPath))
            {
                redirect = std::move(originalPath);
                return true;
            }
        }
    }

    return false;
}

static HMODULE WINAPI Hk_LoadLibraryExW(LPCWSTR fileName, HANDLE file, DWORD flags)
{
    if (fileName && !file && !(flags & NoRedirectFlags))
    {
        std::wstring redirect;
        if (ResolveRedirect(fileName, redirect))
        {
            // this is an absolute path, so make sure the dll's own dependencies
            // are looked up next to it (can't be combined with the other search flags)
            DWORD redirectFlags = flags;
            if (!(redirectFlags & SearchFlagsMask))
            {
                redirectFlags |= LOAD_WITH_ALTERED_SEARCH_PATH;
            }

            HMODULE module = Og_LoadLibraryExW(redirect.c_str(), file, redirectFlags);
            if (module)
            {
                Platform::Print("Redirected '{}' to '{}'\n", ToUtf8(fileName), ToUtf8(redirect));
                return module;
            }

            // don't make the game fail to start over this, just use whatever it asked for
            DWORD error = GetLastError();
            Platform::Print("Could not load redirected '{}' (error {}), falling back to '{}'\n",
                ToUtf8(redirect), error, ToUtf8(fileName));
            SetLastError(error);
        }
    }

    return Og_LoadLibraryExW(fileName, file, flags);
}

static void WarnBox(const char *format, ...)
{
    va_list ap;
    char buffer[2048];

    va_start(ap, format);
    vsnprintf(buffer, sizeof(buffer), format, ap);
    va_end(ap);

    MessageBoxA(nullptr, buffer, "csgo_gc", MB_OK | MB_ICONWARNING);
}

void InstallDllRedirects()
{
    wchar_t exePath[MAX_PATH];
    DWORD length = GetModuleFileNameW(nullptr, exePath, static_cast<DWORD>(std::size(exePath)));
    if (!length || length >= std::size(exePath))
    {
        return;
    }

    std::wstring gameDir(exePath, length);
    size_t slash = gameDir.find_last_of(L'\\');
    if (slash == std::wstring::npos)
    {
        return;
    }

    gameDir.resize(slash);

    s_binDir = gameDir + L"\\bin";
    s_modBinDir = gameDir + L"\\" MOD_BIN_DIR;

    // nothing to redirect to, so don't hook anything
    if (!DirectoryExists(s_modBinDir))
    {
        return;
    }

    // kernelbase is where the real implementation lives, kernel32 only forwards to it.
    // LoadLibraryA/W/ExA all end up calling this one
    HMODULE kernelbase = GetModuleHandleW(L"kernelbase.dll");
    if (!kernelbase)
    {
        kernelbase = GetModuleHandleW(L"kernel32.dll");
    }

    void *target = kernelbase ? reinterpret_cast<void *>(GetProcAddress(kernelbase, "LoadLibraryExW")) : nullptr;
    if (!target)
    {
        WarnBox("Could not find LoadLibraryExW, dlls in " MOD_BIN_DIR_NARROW " will not be used.");
        return;
    }

    funchook_t *funchook = funchook_create();
    if (!funchook)
    {
        WarnBox("funchook_create failed, dlls in " MOD_BIN_DIR_NARROW " will not be used.");
        return;
    }

    void *bridge = target;
    int result = funchook_prepare(funchook, &bridge, reinterpret_cast<void *>(Hk_LoadLibraryExW));
    if (result != 0)
    {
        WarnBox("funchook_prepare failed for LoadLibraryExW: %s\ndlls in " MOD_BIN_DIR_NARROW " will not be used.",
            funchook_error_message(funchook));
        return;
    }

    Og_LoadLibraryExW = reinterpret_cast<LoadLibraryExW_t>(bridge);

    result = funchook_install(funchook, 0);
    if (result != 0)
    {
        WarnBox("funchook_install failed for LoadLibraryExW: %s\ndlls in " MOD_BIN_DIR_NARROW " will not be used.",
            funchook_error_message(funchook));
        return;
    }

    for (const wchar_t *name : PreloadDlls)
    {
        std::wstring path = s_modBinDir + L"\\" + name;
        if (!FileExists(path))
        {
            continue;
        }

        if (LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH))
        {
            Platform::Print("Preloaded '{}'\n", ToUtf8(path));
        }
        else
        {
            Platform::Print("Could not preload '{}' (error {})\n", ToUtf8(path), GetLastError());
        }
    }
}

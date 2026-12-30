#include "stdafx.h"
#include "platform.h"
#include "config.h" // yuck
#include <dlfcn.h>
#include <unistd.h>
#include <stdio.h>
#include <stdarg.h>
#include <sys/mman.h>

#include <link.h>

namespace Platform
{

using ConColorMsg_t = void (*)(const uint8_t *, const char *, ...);
static ConColorMsg_t s_ConColorMsg;

void Initialize()
{
    // remove the old log file
    unlink("gc_log.txt");

    // try client first
    void *tier0 = dlopen("libtier0_client.so", RTLD_LAZY);
    if (!tier0)
    {
        // try dedicated
        tier0 = dlopen("libtier0.so", RTLD_LAZY);
    }

    if (tier0)
    {
        s_ConColorMsg = (ConColorMsg_t)dlsym(tier0, "_Z11ConColorMsgRK5ColorPKcz");
        dlclose(tier0);
    }
}

void PrintV(std::string_view fmt, std::format_args args)
{
    LogOutput logOutput = GetConfig().m_logOutput;
    if (logOutput <= LogOutputNone)
    {
        // no logging
        return;
    }

    std::string buffer = std::vformat(fmt, args);

    if (s_ConColorMsg)
    {
        uint8_t color[4] = { 0, 255, 128, 255 };
        s_ConColorMsg(color, "[GC] %s", buffer.c_str());
    }

    // optionally also log to file
    if (logOutput >= LogOutputFile)
    {
        // timestamp it
        auto now = std::chrono::system_clock::now();
        std::string nowString = std::format("{:%H:%M:%S}", now);

        FILE *f = fopen("gc_log.txt", "a");
        fprintf(f, "[%s] %s", nowString.c_str(), buffer.c_str());
        fclose(f);
    }
}

void Error(const char *format, ...)
{
    va_list ap;
    char message[4096];

    va_start(ap, format);
    vsnprintf(message, sizeof(message), format, ap);
    va_end(ap);

    fprintf(stderr, "csgo_gc: %s\n", message);

    // display a message box if we can
    // i don't want to link to sdl2 directly nor do i want it as a build dependency
    void *libSDL2 = dlopen("libSDL2.so", RTLD_LAZY);
    if (libSDL2)
    {
        using SDL_ShowSimpleMessageBox_t = int (*)(unsigned, const char *, const char *, void *);
        SDL_ShowSimpleMessageBox_t fuction = reinterpret_cast<SDL_ShowSimpleMessageBox_t>(dlsym(libSDL2, "SDL_ShowSimpleMessageBox"));
        if (fuction)
        {
            fuction(0, "csgo_gc", message, nullptr);
        }

        dlclose(libSDL2);
    }

    exit(1);
}

struct ModuleInfo
{
    std::string fullPath;
    void *baseAddress;
    size_t size;
};

static bool GetModuleInfo(std::string_view moduleName, ModuleInfo &info)
{
    // abuse the fullPath field for searching
    info.fullPath.assign("/"); // so that client won't return results for steamclient for example
    info.fullPath.append(moduleName);

    auto callback = [](dl_phdr_info *info, size_t, void *data)
    {
        ModuleInfo *moduleInfo = static_cast<ModuleInfo *>(data);

        if (strstr(info->dlpi_name, moduleInfo->fullPath.c_str()))
        {
            moduleInfo->fullPath.assign(info->dlpi_name);
            moduleInfo->baseAddress = reinterpret_cast<void *>(info->dlpi_addr + info->dlpi_phdr[0].p_vaddr);
            moduleInfo->size = info->dlpi_phdr[0].p_memsz;
            return 1;
        }

        return 0;
    };

    return dl_iterate_phdr(callback, &info) ? true : false;
}

bool SteamClientPath(void *buffer, size_t bufferSize)
{
    ModuleInfo moduleInfo;
    if (!GetModuleInfo("steamclient.so", moduleInfo))
    {
        return false;
    }

    if (moduleInfo.fullPath.size() >= bufferSize)
    {
        return false;
    }

    memcpy(buffer, moduleInfo.fullPath.data(), moduleInfo.fullPath.size() + 1);
    return true;
}

void *LoadDynamicLibrary(const void *pathBuffer)
{
    return dlopen(reinterpret_cast<const char *>(pathBuffer), RTLD_NOW);
}

void *GetSymbol(void *handle, const char *symbol)
{
    return dlsym(handle, symbol);
}

void SetEnvVar(const char *name, const char *value)
{
    setenv(name, value, 1);
}

static void CopyToReadOnly(void *dest, const void *src, size_t size, int oldFlags)
{
    size_t pageSize = sysconf(_SC_PAGESIZE);
    void *alignedAddress = (void *)((size_t)dest & ~(pageSize - 1));

    size_t alignedSize = ((size_t)dest + size) - (size_t)alignedAddress;

    assert(alignedAddress <= dest);
    assert(alignedSize >= size);

    [[maybe_unused]] int result = mprotect(alignedAddress, alignedSize, oldFlags | PROT_WRITE);
    assert(result == 0);

    memcpy(dest, src, size);

    result = mprotect(alignedAddress, alignedSize, oldFlags);
    assert(result == 0);
}

bool PatchGraffitiPublicKey(std::string_view moduleName, const void *original, const void *replacement, size_t size)
{
    std::string actualModuleName;

    // try client library first
    actualModuleName.assign(moduleName);
    actualModuleName.append("_client.so");

    ModuleInfo moduleInfo;
    if (!GetModuleInfo(actualModuleName, moduleInfo))
    {
        // try server library
        actualModuleName.assign(moduleName);
        actualModuleName.append(".so");

        if (!GetModuleInfo(actualModuleName, moduleInfo))
        {
            return false;
        }
    }

    void *address = memmem(moduleInfo.baseAddress, moduleInfo.size, original, size);
    if (!address)
    {
        return false;
    }

    CopyToReadOnly(address, replacement, size, PROT_READ);
    return true;
}

// FIXME: generalize and use for graffiti public key as well
static bool GetCodeSection(const char *name, uint8_t **pstart, uint8_t **pend)
{
    struct SectionInfo
    {
        const char *searchName;
        uint8_t *start, *end;
    };

    SectionInfo info{};
    info.searchName = name;

    auto callback = [](dl_phdr_info *info, size_t, void *data)
    {
        SectionInfo *sectionInfo = static_cast<SectionInfo *>(data);

        if (strstr(info->dlpi_name, sectionInfo->searchName))
        {
            for (int i = 0; i < info->dlpi_phnum; i++)
            {
                if (info->dlpi_phdr[i].p_type == PT_LOAD && (info->dlpi_phdr[i].p_flags & PF_X))
                {
                    sectionInfo->start = reinterpret_cast<uint8_t *>(info->dlpi_addr + info->dlpi_phdr[i].p_vaddr);
                    sectionInfo->end = sectionInfo->start + info->dlpi_phdr[i].p_memsz;
                    return 1;
                }
            }
        }

        return 0;
    };

    if (dl_iterate_phdr(callback, &info))
    {
        *pstart = info.start;
        *pend = info.end;
        return true;
    }

    return false;
}

static uint8_t *FindUint32FromCode(uint8_t *start, uint8_t *end, uint32_t value)
{
    void *result = memmem(start, end - start, &value, sizeof(value));
    return static_cast<uint8_t *>(result);
}

// the server browser filters out servers with appid < 200 or > 900 unless it's garry's mod,
// so replace gmod appid (4000) with the requested one
bool PatchServerBrowserAppId(uint32_t appId)
{
    uint8_t *codeStart, *codeEnd;

    bool success = GetCodeSection("serverbrowser_client.so", &codeStart, &codeEnd);
    if (!success)
    {
        success = GetCodeSection("serverbrowser.so", &codeStart, &codeEnd);
    }

    if (!success)
    {
        // shouldn't happen
        return false;
    }

    // FIXME: what would be an actually suitable delta? 64 is an overkill
    constexpr size_t MaxDelta = 64;
    uint8_t *searchStart = codeStart;

    while (searchStart < codeEnd)
    {
        // look for gmod first
        uint8_t *ptr4000 = FindUint32FromCode(searchStart, codeEnd, 4000);
        if (!ptr4000)
        {
            break;
        }

        // look up min and max addresses for 200 and 900
        // this is effectively always an overkill, but we want to make sure
        uint8_t *rangeStart = (ptr4000 >= codeStart + MaxDelta) ? (ptr4000 - MaxDelta) : codeStart;
        uint8_t *rangeEnd = (ptr4000 + MaxDelta <= codeEnd) ? (ptr4000 + MaxDelta) : codeEnd;

        // might compile to 199 or 901, so check all 4 and patch if 2 are found (bruh)
        bool foundLow = FindUint32FromCode(rangeStart, rangeEnd, 200);
        if (!foundLow)
        {
            foundLow = FindUint32FromCode(rangeStart, rangeEnd, 199);
        }

        bool foundHigh = FindUint32FromCode(rangeStart, rangeEnd, 900);
        if (!foundHigh)
        {
            foundHigh = FindUint32FromCode(rangeStart, rangeEnd, 901);
        }

        if (foundLow && foundHigh)
        {
            CopyToReadOnly(ptr4000, &appId, sizeof(uint32_t), PROT_READ | PROT_EXEC);

            // might want to do this since we're patching so late
            __builtin___clear_cache((char *)ptr4000, (char *)ptr4000 + sizeof(uint32_t));

            return true;
        }

        searchStart = ptr4000 + 1;
    }

    return false;
}

bool RemoveFile(const char *path)
{
    return (remove(path) == 0);
}

} // namespace Platform

#include "stdafx.h"
#include "fplegs_cvar.h"

#include <cstdint>
#include <cstdlib>
#include <cstring>

#if defined(_WIN32) && !defined(_WIN64) && defined(_MSC_VER)

#include <windows.h>

namespace FpCvar
{

// ---------------------------------------------------------------------------
// Engine layout (32-bit csgo). Everything the code relies on is in this block.
// ---------------------------------------------------------------------------

// vstdlib.dll CreateInterface("VEngineCvar007") -> ICvar
constexpr const char *kCvarInterface = "VEngineCvar007";

// ICvar vtable slots, from the layout of the public sdk's ICvar after IAppSystem (0-8):
// AllocateDLLIdentifier (9), RegisterConCommand (10), UnregisterConCommand (11), UnregisterConCommands (12),
// GetCommandLineValue (13), FindCommandBase (14), FindVar (15).
// FindVar is verified before anything is registered (a donor convar has to come back from it),
// RegisterConCommand is verified afterwards (our convar has to be findable). If either of these
// numbers is wrong for the game build, the registration is skipped and the log says which.
constexpr int kSlotRegisterConCommand = 10;
constexpr int kSlotFindVar = 15;

// ConVar field offsets
constexpr size_t kOffNext = 0x04;       // ConCommandBase::m_pNext
constexpr size_t kOffRegistered = 0x08; // m_bRegistered
constexpr size_t kOffName = 0x0C;       // m_pszName
constexpr size_t kOffHelp = 0x10;       // m_pszHelpString
constexpr size_t kOffFlags = 0x14;      // m_nFlags
// 0x18: IConVar vtable
constexpr size_t kOffParent = 0x1C;     // m_pParent (points to itself)
constexpr size_t kOffDefault = 0x20;    // m_pszDefaultValue
constexpr size_t kOffString = 0x24;     // m_pszString
constexpr size_t kOffStringLen = 0x28;  // m_StringLength (capacity of m_pszString)
constexpr size_t kOffFloat = 0x2C;      // m_fValue
constexpr size_t kOffInt = 0x30;        // m_nValue
constexpr size_t kOffHasMin = 0x34;
constexpr size_t kOffMin = 0x38;
constexpr size_t kOffHasMax = 0x3C;
constexpr size_t kOffMax = 0x40;
constexpr size_t kOffCallbacks = 0x44;  // CUtlVector<FnChangeCallback_t>, 0x14 bytes
constexpr size_t kCallbacksSize = 0x14;
constexpr size_t kCloneSize = 0x58;     // bytes copied from the donor
constexpr size_t kAllocSize = 0x80;

// capacity of every value string. the engine reallocates (and frees ours!) if a value is
// ever longer than this, so it's well above the console's command length limit
constexpr size_t kStringBuffer = 1024;

// plain engine convars to use as a donor, any one of them will do
constexpr const char *kDonors[] = { "developer", "cl_showpos", "cl_showfps", "fps_max", "r_drawviewmodel" };

// registered by the client dll's own init, so if it exists the client dll is done
constexpr const char *kClientCvar = "cl_righthand";

// ---------------------------------------------------------------------------
// SEH wrapped engine calls, a wrong guess about the layout must not take the game down
// ---------------------------------------------------------------------------

using FindVar_t = void *(__thiscall *)(void *, const char *);
using RegisterConCommand_t = void(__thiscall *)(void *, void *);
using CreateInterface_t = void *(*)(const char *, int *);

static void *SafeCreateInterface(CreateInterface_t function, const char *name)
{
    __try
    {
        return function(name, nullptr);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return nullptr;
    }
}

static void *SafeFindVar(void *cvar, const char *name)
{
    __try
    {
        void **vtable = *reinterpret_cast<void ***>(cvar);
        return reinterpret_cast<FindVar_t>(vtable[kSlotFindVar])(cvar, name);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return nullptr;
    }
}

static bool SafeRegister(void *cvar, void *object)
{
    __try
    {
        void **vtable = *reinterpret_cast<void ***>(cvar);
        reinterpret_cast<RegisterConCommand_t>(vtable[kSlotRegisterConCommand])(cvar, object);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

// does this look like a top level engine ConVar called 'name'?
static bool LooksLikeConVar(const void *object, const char *name)
{
    __try
    {
        const uint8_t *p = static_cast<const uint8_t *>(object);

        const char *objectName = *reinterpret_cast<const char *const *>(p + kOffName);
        const void *parent = *reinterpret_cast<void *const *>(p + kOffParent);
        const char *string = *reinterpret_cast<const char *const *>(p + kOffString);
        const char *defaultValue = *reinterpret_cast<const char *const *>(p + kOffDefault);

        return objectName && strcmp(objectName, name) == 0 && parent == object && string && defaultValue;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

template<typename T>
static void Put(uint8_t *object, size_t offset, T value)
{
    memcpy(object + offset, &value, sizeof(T));
}

static char *DupString(const char *source, size_t capacity)
{
    char *result = static_cast<char *>(calloc(1, capacity));
    strncpy(result, source, capacity - 1);
    return result;
}

static void *GetCvarInterface()
{
    HMODULE vstdlib = GetModuleHandleA("vstdlib.dll");
    if (!vstdlib)
    {
        return nullptr;
    }

    auto createInterface = reinterpret_cast<CreateInterface_t>(GetProcAddress(vstdlib, "CreateInterface"));
    return createInterface ? SafeCreateInterface(createInterface, kCvarInterface) : nullptr;
}

// ---------------------------------------------------------------------------

const char *Var::String() const
{
    if (!object)
    {
        return defaultValue;
    }

    const char *string = *reinterpret_cast<const char *const *>(static_cast<const uint8_t *>(object) + kOffString);
    return string ? string : defaultValue;
}

float Var::Float() const
{
    return static_cast<float>(atof(String()));
}

static void *CreateClone(const void *donor, const Var &var)
{
    uint8_t *object = static_cast<uint8_t *>(calloc(1, kAllocSize));
    memcpy(object, donor, kCloneSize); // vtables included

    constexpr size_t capacity = kStringBuffer;

    Put<void *>(object, kOffNext, nullptr);
    Put<uint32_t>(object, kOffRegistered, 0);
    Put<const char *>(object, kOffName, var.name);
    Put<const char *>(object, kOffHelp, var.help);
    Put<uint32_t>(object, kOffFlags, 0);
    Put<void *>(object, kOffParent, object);
    Put<const char *>(object, kOffDefault, DupString(var.defaultValue, strlen(var.defaultValue) + 1));
    Put<char *>(object, kOffString, DupString(var.defaultValue, capacity));
    Put<int>(object, kOffStringLen, static_cast<int>(capacity));
    Put<float>(object, kOffFloat, static_cast<float>(atof(var.defaultValue)));
    Put<int>(object, kOffInt, atoi(var.defaultValue));
    Put<uint32_t>(object, kOffHasMin, var.hasMin ? 1 : 0);
    Put<float>(object, kOffMin, var.minValue);
    Put<uint32_t>(object, kOffHasMax, var.hasMax ? 1 : 0);
    Put<float>(object, kOffMax, var.maxValue);
    memset(object + kOffCallbacks, 0, kCallbacksSize); // no change callbacks

    return object;
}

bool Register(Var *const *vars, int count)
{
    // wait until the engine has a cvar system and the client dll has registered its own convars
    void *cvar = nullptr;
    for (int i = 0; i < 600; ++i)
    {
        cvar = GetCvarInterface();
        if (cvar && SafeFindVar(cvar, kClientCvar))
        {
            break;
        }

        cvar = nullptr;
        Sleep(100);
    }

    if (!cvar)
    {
        Platform::Print("[fplegs] ICvar not available ({} not found)\n", kClientCvar);
        return false;
    }

    // give the client dll a moment to finish whatever it's doing
    Sleep(250);

    // the FindVar slot is what everything else hangs on, make sure it behaves
    void *donor = nullptr;
    for (const char *donorName : kDonors)
    {
        void *candidate = SafeFindVar(cvar, donorName);
        if (candidate && LooksLikeConVar(candidate, donorName))
        {
            donor = candidate;
            Platform::Print("[fplegs] cloning convar '{}' for the console variables\n", donorName);
            break;
        }
    }

    if (!donor)
    {
        Platform::Print("[fplegs] ICvar layout check failed (FindVar slot {}, no donor convar looked right), not registering\n",
            kSlotFindVar);
        return false;
    }

    int registered = 0;
    for (int i = 0; i < count; ++i)
    {
        Var &var = *vars[i];

        void *existing = SafeFindVar(cvar, var.name);
        if (existing)
        {
            // already there, don't register twice
            if (LooksLikeConVar(existing, var.name))
            {
                var.object = existing;
                ++registered;
            }

            continue;
        }

        void *object = CreateClone(donor, var);
        if (!SafeRegister(cvar, object))
        {
            Platform::Print("[fplegs] RegisterConCommand slot {} faulted, stopping\n", kSlotRegisterConCommand);
            return false;
        }

        // it has to be findable afterwards or the slot was wrong
        if (SafeFindVar(cvar, var.name) != object)
        {
            Platform::Print("[fplegs] '{}' did not show up after registering (RegisterConCommand slot {} wrong?), stopping\n",
                var.name, kSlotRegisterConCommand);
            return false;
        }

        var.object = object;
        ++registered;
    }

    return registered == count;
}

} // namespace FpCvar

#else

namespace FpCvar
{

const char *Var::String() const { return defaultValue; }
float Var::Float() const { return static_cast<float>(atof(defaultValue)); }
bool Register(Var *const *, int) { return false; }

} // namespace FpCvar

#endif

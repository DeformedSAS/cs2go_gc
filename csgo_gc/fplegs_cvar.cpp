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

// ICvar vtable slots. Both were checked against the client.dll this was written for (12 Oct 2023):
//  - RegisterConCommand (10): the client's CDefaultAccessor calls it as (pCommand, 0) -- TWO
//    arguments, the callee pops 8 bytes, so calling it with one argument wrecks the stack.
//    UnregisterConCommand (11) is what ~ConCommandBase calls.
//  - FindVar (17): ConVarRef::Init calls it. (15 is FindCommandBase, MSVC puts the const
//    overloads first: 14/15 FindCommandBase, 16/17 FindVar.)
// FindVar is verified before anything is registered (a donor convar has to come back from it),
// RegisterConCommand is verified afterwards (our convar has to be findable).
constexpr int kSlotRegisterConCommand = 10;
constexpr int kSlotFindVar = 17;

// ConVar field offsets, from ConVar::Create in that client.dll (sizeof(ConVar) == 0x68)
constexpr size_t kOffNext = 0x04;       // ConCommandBase::m_pNext
constexpr size_t kOffRegistered = 0x08; // bit 0 = m_bRegistered, the other bits mirror m_nFlags (integrity check!)
constexpr size_t kOffName = 0x0C;       // m_pszName
constexpr size_t kOffHelp = 0x10;       // m_pszHelpString
constexpr size_t kOffFlags = 0x14;      // m_nFlags
// 0x18: IConVar vtable
constexpr size_t kOffParent = 0x1C;     // m_pParent (points to itself)
constexpr size_t kOffDefault = 0x20;    // m_pszDefaultValue
constexpr size_t kOffString = 0x24;     // m_pszString
constexpr size_t kOffStringLen = 0x28;  // m_StringLength (capacity of m_pszString)
constexpr size_t kOffFloat = 0x2C;      // m_fValue, stored XOR the object's address
constexpr size_t kOffInt = 0x30;        // m_nValue, stored XOR the object's address
constexpr size_t kOffBackup = 0x34;     // 16 byte copy of 0x24..0x33, GetFloat/GetInt compare against it
constexpr size_t kBackupSize = 0x10;
constexpr size_t kOffHasMin = 0x44;     // byte
constexpr size_t kOffMin = 0x48;
constexpr size_t kOffHasMax = 0x4C;     // byte
constexpr size_t kOffMax = 0x50;
constexpr size_t kOffCallbacks = 0x54;  // CUtlVector<FnChangeCallback_t>, 0x14 bytes (count at +0x0C)
constexpr size_t kCallbacksSize = 0x14;
constexpr size_t kCloneSize = 0x68;     // sizeof(ConVar), copied from the donor
constexpr size_t kAllocSize = 0x70;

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
using RegisterConCommand_t = void(__thiscall *)(void *, void *, int); // (ConCommandBase *, int iDefaultValue)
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
        reinterpret_cast<RegisterConCommand_t>(vtable[kSlotRegisterConCommand])(cvar, object, 0);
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
        return savedValue ? savedValue : defaultValue;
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
    const uint32_t self = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(object));

    const char *initial = var.savedValue ? var.savedValue : var.defaultValue;
    const double number = atof(initial);
    const float floatValue = static_cast<float>(number);
    uint32_t floatBits;
    memcpy(&floatBits, &floatValue, sizeof(floatBits));

    Put<void *>(object, kOffNext, nullptr);
    Put<uint32_t>(object, kOffRegistered, 0); // not registered, flags mirror (0)
    Put<const char *>(object, kOffName, var.name);
    Put<const char *>(object, kOffHelp, var.help);
    Put<uint32_t>(object, kOffFlags, 0);
    Put<void *>(object, kOffParent, object);
    Put<const char *>(object, kOffDefault, DupString(var.defaultValue, strlen(var.defaultValue) + 1));
    Put<char *>(object, kOffString, DupString(initial, capacity));
    Put<int>(object, kOffStringLen, static_cast<int>(capacity));

    // the engine keeps both values XORed with the object's address and compares them against a
    // backup copy of 0x24..0x33 whenever somebody calls GetFloat/GetInt
    Put<uint32_t>(object, kOffFloat, floatBits ^ self);
    Put<uint32_t>(object, kOffInt, static_cast<uint32_t>(static_cast<int>(number)) ^ self);
    memcpy(object + kOffBackup, object + kOffString, kBackupSize);

    // everything after the backup copy: min/max and an empty callback vector
    memset(object + kOffHasMin, 0, kCloneSize - kOffHasMin);
    Put<uint8_t>(object, kOffHasMin, var.hasMin ? 1 : 0);
    Put<float>(object, kOffMin, var.minValue);
    Put<uint8_t>(object, kOffHasMax, var.hasMax ? 1 : 0);
    Put<float>(object, kOffMax, var.maxValue);
    // kOffCallbacks .. +kCallbacksSize stays zero: no change callbacks

    return object;
}

Result Register(Var *const *vars, int count)
{
    // Single attempt, never waits. Call it from the game's main thread (see fplegs.cpp).
    // NotReady means "try again later".
    void *cvar = GetCvarInterface();
    if (!cvar)
    {
        return Result::NotReady;
    }

    void *client = SafeFindVar(cvar, kClientCvar);
    if (!client)
    {
        // the client dll hasn't registered its convars yet, try again later
        return Result::NotReady;
    }

    Platform::Print("[fplegs] cvar: ICvar {}, {} = {}\n", cvar, kClientCvar, client);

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
        return Result::Failed;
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
        Platform::Print("[fplegs] cvar: registering {} (object {})\n", var.name, object);
        if (!SafeRegister(cvar, object))
        {
            Platform::Print("[fplegs] RegisterConCommand slot {} faulted, stopping\n", kSlotRegisterConCommand);
            return Result::Failed;
        }

        // it has to be findable afterwards or the slot was wrong
        if (SafeFindVar(cvar, var.name) != object)
        {
            Platform::Print("[fplegs] '{}' did not show up after registering (RegisterConCommand slot {} wrong?), stopping\n",
                var.name, kSlotRegisterConCommand);
            return Result::Failed;
        }

        var.object = object;
        ++registered;
    }

    return registered == count ? Result::Ok : Result::Failed;
}

} // namespace FpCvar

#else

namespace FpCvar
{

const char *Var::String() const { return savedValue ? savedValue : defaultValue; }
float Var::Float() const { return static_cast<float>(atof(String())); }
Result Register(Var *const *, int) { return Result::Failed; }

} // namespace FpCvar

#endif

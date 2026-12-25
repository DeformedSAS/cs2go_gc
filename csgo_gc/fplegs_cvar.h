#pragma once

#include <string>

// Minimal console variable support for fplegs, without the source sdk.
//
// The engine's ICvar wants ConVar objects. Instead of reimplementing the class (and
// guessing its vtable), we find a real, plain engine convar and clone it: the clone
// shares the engine's own vtables, so SetValue/GetFloat/toggle/archiving behave like any
// other convar, and we only fill in the fields (name, help, default, string, min, max).
//
// Everything that depends on the engine's layout is a named constant in fplegs_cvar.cpp
// and is verified before use. If a check fails nothing is registered, the Var keeps
// working on its default value and Register() returns false.
namespace FpCvar
{

struct Var
{
    Var(const char *name, const char *defaultValue, const char *help)
        : name(name), defaultValue(defaultValue), help(help)
    {
    }

    Var(const char *name, const char *defaultValue, const char *help, float minValue, float maxValue)
        : name(name), defaultValue(defaultValue), help(help), hasMin(true), hasMax(true), minValue(minValue), maxValue(maxValue)
    {
    }

    const char *name;
    const char *defaultValue; // can be changed until Register is called
    const char *help;
    const char *savedValue{}; // value from the last session, set before Register; null = use the default
    bool hasMin{};
    bool hasMax{};
    float minValue{};
    float maxValue{};

    // the engine-side ConVar, null until registered
    void *object{};

    // current value. the engine rewrites the string whenever the value changes
    const char *String() const;
    float Float() const;
    int Int() const { return static_cast<int>(Float()); }
    bool Bool() const { return Float() != 0.0f; }
};

enum class Result
{
    Ok,       // registered
    NotReady, // the engine / client dll isn't far enough yet, call again later
    Failed,   // something looked wrong, nothing (more) was registered
};

// Registers all of them in one non-blocking attempt. Call it from the game's main thread
// once the game has booted (never from a startup thread: that races with the engine
// registering its own convars).
Result Register(Var *const *vars, int count);

} // namespace FpCvar

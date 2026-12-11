#pragma once
#include <windows.h>
#include "MinHook.h"

static inline void InitDetoursCompat()
{
    MH_Initialize();
}

static inline PVOID DetourFunction(PVOID target, PVOID detour)
{
    PVOID orig = nullptr;
    if (!target || !detour)
        return nullptr;
    if (MH_CreateHook(target, detour, &orig) != MH_OK)
        return nullptr;
    MH_EnableHook(target);
    return orig;
}

static inline BOOL DetourRemove(PVOID target)
{
    if (!target)
        return FALSE;
    MH_DisableHook(target);
    return TRUE;
}

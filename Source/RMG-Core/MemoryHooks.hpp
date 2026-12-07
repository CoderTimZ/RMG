/*
 * Rosalie's Mupen GUI - https://github.com/Rosalie241/RMG
 *  Copyright (C) 2020-2026 Rosalie Wanders <rosalie@mailbox.org>
 *
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License version 3.
 *  You should have received a copy of the GNU General Public License
 *  along with this program. If not, see <https://www.gnu.org/licenses/>.
 */
#ifndef CORE_MEMORYHOOKS_HPP
#define CORE_MEMORYHOOKS_HPP

// The core's memory hooks for the frontend (DebugSetMemoryHooks in
// m64p_debugger.h), shared by the Lua scripts (Lua.cpp) and the Game Mods
// (GameMods.cpp): each has its own functions and hooks, and gets the calls
// for its own hooks (the Game Mods' first, so the scripts see what they
// changed). On the emulation thread.

#ifdef CORE_INTERNAL
#include "m64p/api/m64p_types.h"

#include <cstdint>

enum class CoreMemoryHookOwner
{
    GameMods = 0,
    Lua,
};

// sets an owner's functions (nullptr: none) and forgets its hooks: call it as
// a game starts or ends (the core clears the hooks then)
void CoreSetMemoryHookFunctions(CoreMemoryHookOwner owner, const m64p_memory_hooks* functions);

// turns an owner's hook of a kind (M64HOOK_*) on the word at addr (modulo
// 8 MB, like the core's) on or off
void CoreSetMemoryHook(CoreMemoryHookOwner owner, uint32_t addr, int kind, bool on);
#endif // CORE_INTERNAL

#endif // CORE_MEMORYHOOKS_HPP

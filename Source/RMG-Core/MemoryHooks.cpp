/*
 * Rosalie's Mupen GUI - https://github.com/Rosalie241/RMG
 *  Copyright (C) 2020-2026 Rosalie Wanders <rosalie@mailbox.org>
 *
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License version 3.
 *  You should have received a copy of the GNU General Public License
 *  along with this program. If not, see <https://www.gnu.org/licenses/>.
 */
#define CORE_INTERNAL
#include "MemoryHooks.hpp"
#include "Library.hpp"

#include "m64p/Api.hpp"
#include "m64p/api/m64p_debugger.h"

#include <vector>

//
// Local Variables
//

static constexpr uint32_t l_Words = 0x800000 / 4;

struct l_Owner
{
    m64p_memory_hooks Functions{};
    std::vector<uint8_t> Hooks[3]; // a bit for each word, by kind (empty: none)
};
static l_Owner l_Owners[2];
static ptr_DebugSetMemoryHook l_DebugSetMemoryHook = nullptr;

//
// Local Functions
//

static uint32_t word_of(uint32_t addr)
{
    return (addr >> 2) & (l_Words - 1);
}

static bool has_hook(const l_Owner& owner, int kind, uint32_t addr)
{
    const std::vector<uint8_t>& hooks = owner.Hooks[kind];
    uint32_t word = word_of(addr);
    return !hooks.empty() && ((hooks[word >> 3] >> (word & 7)) & 1);
}

static void hook_execute(uint32_t pc)
{
    for (const l_Owner& owner : l_Owners)
    {
        if (owner.Functions.execute != nullptr && has_hook(owner, 0, pc))
        {
            owner.Functions.execute(pc);
        }
    }
}

static void hook_execute_done(uint32_t pc)
{
    for (const l_Owner& owner : l_Owners)
    {
        if (owner.Functions.execute_done != nullptr && has_hook(owner, 0, pc))
        {
            owner.Functions.execute_done(pc);
        }
    }
}

static void hook_read(uint32_t pc, uint32_t addr, uint32_t size, uint64_t* value)
{
    for (const l_Owner& owner : l_Owners)
    {
        if (owner.Functions.read != nullptr && (has_hook(owner, 1, addr) || (size == 8 && has_hook(owner, 1, addr + 4))))
        {
            owner.Functions.read(pc, addr, size, value);
        }
    }
}

static void hook_write(uint32_t pc, uint32_t addr, uint32_t size, uint64_t* value)
{
    for (const l_Owner& owner : l_Owners)
    {
        if (owner.Functions.write != nullptr && (has_hook(owner, 2, addr) || (size == 8 && has_hook(owner, 2, addr + 4))))
        {
            owner.Functions.write(pc, addr, size, value);
        }
    }
}

static void* core_symbol(const char* name)
{
    return reinterpret_cast<void*>(CoreGetLibrarySymbol(m64p::Core.GetHandle(), name));
}

//
// Exported Functions
//

void CoreSetMemoryHookFunctions(CoreMemoryHookOwner owner, const m64p_memory_hooks* functions)
{
    l_Owner& o = l_Owners[static_cast<int>(owner)];
    o.Functions = functions != nullptr ? *functions : m64p_memory_hooks{};
    for (std::vector<uint8_t>& hooks : o.Hooks)
    {
        hooks.clear();
    }

    bool any = false;
    for (const l_Owner& other : l_Owners)
    {
        const m64p_memory_hooks& f = other.Functions;
        any = any || f.execute != nullptr || f.execute_done != nullptr || f.read != nullptr || f.write != nullptr;
    }

    l_DebugSetMemoryHook = reinterpret_cast<ptr_DebugSetMemoryHook>(core_symbol("DebugSetMemoryHook"));
    static const m64p_memory_hooks dispatch = {hook_execute, hook_execute_done, hook_read, hook_write};
    auto setHooks = reinterpret_cast<ptr_DebugSetMemoryHooks>(core_symbol("DebugSetMemoryHooks"));
    if (setHooks != nullptr)
    {
        setHooks(any ? &dispatch : nullptr);
    }
}

void CoreSetMemoryHook(CoreMemoryHookOwner owner, uint32_t addr, int kind, bool on)
{
    if (kind < 0 || kind > 2)
    {
        return;
    }

    std::vector<uint8_t>& hooks = l_Owners[static_cast<int>(owner)].Hooks[kind];
    if (hooks.empty())
    {
        if (!on)
        {
            return;
        }
        hooks.assign(l_Words / 8, 0);
    }

    uint32_t word = word_of(addr);
    if (on)
    {
        hooks[word >> 3] |= static_cast<uint8_t>(1 << (word & 7));
    }
    else
    {
        hooks[word >> 3] &= static_cast<uint8_t>(~(1 << (word & 7)));
    }

    bool any = false;
    for (const l_Owner& o : l_Owners)
    {
        any = any || has_hook(o, kind, addr);
    }

    if (l_DebugSetMemoryHook != nullptr)
    {
        l_DebugSetMemoryHook(addr, kind, any ? 1 : 0);
    }
}

/*
 * RMG-GameMods - what the scripts can use of Lua, and the rules that keep every netplay machine's scripts the same
 *
 * The scripts get Lua's base functions, string, table, utf8 and math, minus what reaches outside the game or depends on
 * the machine: no files, OS, clock, debug library, coroutines, loading code, garbage collector, __gc or weak tables.
 * Three things differ from plain Lua:
 *
 * - pairs() goes through a table's keys in sorted order (numbers in increasing order, then strings in byte order), and
 *   raises an error for keys of other types. Plain Lua's order depends on where tables are in memory. next() is gone:
 *   empty(t) tells whether a table has anything in it.
 * - (Not enforced, as in plain Lua: # of a table with holes, like {1, nil, 3}, can be any of its borders, and which one
 *   depends on how the table was built, so it can differ after a rollback. Use # only on sequences.)
 * - math's sin, cos, tan, asin, acos, atan, exp and log (and the ^ operator: 3rdParty/lua-config/LuaConfig.h) are
 *   CORE-MATH's, which give the same results everywhere. math.random is gone (the host's random.* instead).
 * - tostring() of a table or function doesn't show its address, and string.format has no %p.
 *
 * Freeze() then makes everything the scripts can reach read-only, except their `state` table: once the game started,
 * a change anywhere else (which a rollback or a save state wouldn't bring back) raises an error, or, for a local
 * variable of a module that a function changes (an upvalue, which Lua has no way to make read-only), is found at the
 * end of the frame (CheckFrozen).
 */
#ifndef RMG_GAMEMODS_SANDBOX_HPP
#define RMG_GAMEMODS_SANDBOX_HPP

#include <string>

struct lua_State;

namespace Sandbox
{
// Set by the host while it stops a script that ran too long, so pcall and xpcall don't catch that error
extern bool LimitReached;

// Opens the libraries the scripts have, as globals
void OpenLibraries(lua_State* L);

// Makes every table reachable from the globals and from the table at rootsIndex (the modules, by name), and the
// upvalues of the functions there, read-only, except `state` (the value at stateIndex) and the host's own objects
// (tables whose metatable is locked by a __metatable field). Returns false, with why, if something can't be frozen
// (like a table with a metatable of the script's, or `state` kept somewhere other than where the host keeps it).
bool Freeze(lua_State* L, int stateIndex, int rootsIndex, std::string& error);

// Whether every upvalue Freeze found still has its value (false, naming the first one that changed, if not)
bool CheckFrozen(lua_State* L, std::string& error);

// Whether a table is one Freeze made read-only (or a host object whose metatable's __frozen is a function that gives
// its contents); if so, pushes the table that has its contents
bool PushFrozenContents(lua_State* L, int index);
} // namespace Sandbox

#endif

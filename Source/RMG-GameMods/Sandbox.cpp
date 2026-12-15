/*
 * RMG-GameMods - what the scripts can use of Lua (see Sandbox.hpp)
 */
#include "Sandbox.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <unordered_set>
#include <vector>

#include "core_math.h"
#include "lauxlib.h"
#include "lua.h"
#include "lualib.h"
#include "lstate.h"
#include "ltable.h"
#include "lvm.h"

namespace Sandbox
{
bool LimitReached = false;
}

namespace
{
const char* const CHECKS = "RMG-GameMods frozen upvalues"; // (the registry's list of {function, n, value})

// --- Sorted pairs ---

struct Key
{
    bool isString;
    bool isInteger;
    lua_Integer i;
    double f;
    const char* s;
    size_t length;
    int index; // In the keys table
};

// Whether an integer is less than a float (no NaN: a table can't have one as a key), exactly (as Serializer.cpp)
bool integerLess(lua_Integer i, double f)
{
    if (f >= 9223372036854775808.0) // 2^63
        return true;
    if (f <= -9223372036854775808.0)
        return false;
    return i < static_cast<lua_Integer>(std::ceil(f));
}

bool floatLess(double f, lua_Integer i)
{
    if (f >= 9223372036854775808.0)
        return false;
    if (f < -9223372036854775808.0)
        return true;
    return static_cast<lua_Integer>(std::floor(f)) < i;
}

bool keyLess(const Key& a, const Key& b)
{
    if (a.isString != b.isString)
        return !a.isString;
    if (a.isString)
    {
        int c = std::memcmp(a.s, b.s, std::min(a.length, b.length));
        return c != 0 ? c < 0 : a.length < b.length;
    }
    if (a.isInteger && b.isInteger)
        return a.i < b.i;
    if (!a.isInteger && !b.isInteger)
        return a.f < b.f;
    return a.isInteger ? integerLess(a.i, b.f) : floatLess(a.f, b.i);
}

int pairsNext(lua_State* L)
{
    lua_Integer i = lua_tointeger(L, lua_upvalueindex(3));
    while (true)
    {
        ++i;
        if (lua_rawgeti(L, lua_upvalueindex(1), i) == LUA_TNIL)
            return 1;
        lua_pushvalue(L, -1);
        if (lua_rawget(L, lua_upvalueindex(2)) != LUA_TNIL) // (a key whose value was removed meanwhile is skipped)
        {
            lua_pushinteger(L, i);
            lua_replace(L, lua_upvalueindex(3));
            return 2;
        }
        lua_pop(L, 2);
    }
}

// pairs(t): its keys in sorted order (numbers, then strings), with their values
int sandboxPairs(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TTABLE);
    if (!Sandbox::PushFrozenContents(L, 1))
        lua_pushvalue(L, 1);
    int source = lua_gettop(L);

    lua_newtable(L);
    int keyTable = lua_gettop(L);
    std::vector<Key> keys;
    lua_pushnil(L);
    while (lua_next(L, source) != 0)
    {
        lua_pop(L, 1);
        Key k{};
        int type = lua_type(L, -1);
        if (type == LUA_TSTRING)
        {
            k.isString = true;
        }
        else if (type == LUA_TNUMBER)
        {
            k.isInteger = lua_isinteger(L, -1);
            if (k.isInteger)
                k.i = lua_tointeger(L, -1);
            else
                k.f = lua_tonumber(L, -1);
        }
        else
        {
            return luaL_error(L, "pairs() goes through tables whose keys are numbers or strings (this one has a %s "
                                 "key), so it's the same on every netplay machine",
                              lua_typename(L, type));
        }
        k.index = static_cast<int>(keys.size()) + 1;
        lua_pushvalue(L, -1);
        lua_rawseti(L, keyTable, k.index);
        keys.push_back(k);
    }
    // (the strings stay alive in keyTable)
    for (Key& k : keys)
    {
        if (!k.isString)
            continue;
        lua_rawgeti(L, keyTable, k.index);
        k.s = lua_tolstring(L, -1, &k.length);
        lua_pop(L, 1);
    }
    std::sort(keys.begin(), keys.end(), keyLess);

    lua_createtable(L, static_cast<int>(keys.size()), 0);
    int sorted = lua_gettop(L);
    for (size_t i = 0; i < keys.size(); ++i)
    {
        lua_rawgeti(L, keyTable, keys[i].index);
        lua_rawseti(L, sorted, static_cast<lua_Integer>(i) + 1);
    }
    lua_pushvalue(L, sorted);
    lua_pushvalue(L, source);
    lua_pushinteger(L, 0);
    lua_pushcclosure(L, pairsNext, 3);
    lua_pushvalue(L, 1);
    lua_pushnil(L);
    return 3;
}

// empty(t): whether a table has nothing in it (what next(t) == nil was for)
int sandboxEmpty(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TTABLE);
    if (!Sandbox::PushFrozenContents(L, 1))
        lua_pushvalue(L, 1);
    lua_pushnil(L);
    bool empty = lua_next(L, -2) == 0;
    lua_pushboolean(L, empty);
    return 1;
}

// --- Replacements ---

// tostring(v): without a table's or function's address
int sandboxToString(lua_State* L)
{
    luaL_checkany(L, 1);
    int type = lua_type(L, 1);
    if ((type == LUA_TTABLE || type == LUA_TFUNCTION || type == LUA_TUSERDATA || type == LUA_TTHREAD) &&
        luaL_getmetafield(L, 1, "__tostring") == LUA_TNIL)
    {
        lua_pushstring(L, lua_typename(L, type));
        return 1;
    }
    lua_settop(L, 1);
    luaL_tolstring(L, 1, nullptr);
    return 1;
}

// string.format, without %p (an address)
int sandboxFormat(lua_State* L)
{
    size_t length = 0;
    const char* format = luaL_checklstring(L, 1, &length);
    for (size_t i = 0; i + 1 < length; ++i)
    {
        if (format[i] != '%')
            continue;
        size_t j = i + 1;
        while (j < length && std::strchr("-+ #0123456789.", format[j]) != nullptr)
            ++j;
        if (j < length && format[j] == 'p')
            return luaL_error(L, "string.format has no %%p here (an address differs between machines)");
        i = j;
    }
    // (a table or function for %s is written as tostring() writes it: without its address)
    int n = lua_gettop(L);
    for (int i = 2; i <= n; ++i)
    {
        int type = lua_type(L, i);
        if ((type == LUA_TTABLE || type == LUA_TFUNCTION || type == LUA_TUSERDATA || type == LUA_TTHREAD) &&
            luaL_getmetafield(L, i, "__tostring") == LUA_TNIL)
        {
            lua_pushstring(L, lua_typename(L, type));
            lua_replace(L, i);
        }
        else if (lua_gettop(L) > n)
        {
            lua_pop(L, 1);
        }
    }
    lua_pushvalue(L, lua_upvalueindex(1));
    lua_insert(L, 1);
    lua_call(L, lua_gettop(L) - 1, 1);
    return 1;
}

// setmetatable(t, mt): not on a read-only table, and no __gc or __mode (garbage collection runs at different times on
// different machines)
int sandboxSetMetatable(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TTABLE);
    if (lua_type(L, 2) == LUA_TTABLE)
    {
        for (const char* field : {"__gc", "__mode", "__close"})
        {
            lua_pushstring(L, field);
            if (lua_rawget(L, 2) != LUA_TNIL)
                return luaL_error(L, "a metatable can't have %s here (garbage collection runs at different times on "
                                     "different machines)",
                                  field);
            lua_pop(L, 1);
        }
    }
    lua_pushvalue(L, lua_upvalueindex(1));
    lua_insert(L, 1);
    lua_call(L, lua_gettop(L) - 1, 1);
    return 1;
}

// pcall and xpcall, which don't catch the error that stops a script that runs too long (the host's limit). As Lua's
// own, a hook can wait for the game in them (call_game): extra is how many values are under the results.
int finishPcall(lua_State* L, int status, lua_KContext extra)
{
    if (status != LUA_OK && status != LUA_YIELD)
    {
        if (Sandbox::LimitReached || status == LUA_ERRMEM)
            return lua_error(L);
        lua_pushboolean(L, 0);
        lua_pushvalue(L, -2);
        return 2;
    }
    return lua_gettop(L) - static_cast<int>(extra);
}

int sandboxPcall(lua_State* L)
{
    luaL_checkany(L, 1);
    lua_pushboolean(L, 1);
    lua_insert(L, 1);
    int status = lua_pcallk(L, lua_gettop(L) - 2, LUA_MULTRET, 0, 0, finishPcall);
    return finishPcall(L, status, 0);
}

int sandboxXpcall(lua_State* L)
{
    int n = lua_gettop(L);
    luaL_checktype(L, 2, LUA_TFUNCTION);
    lua_pushboolean(L, 1); // (the first result)
    lua_pushvalue(L, 1);   // the function, then its arguments above the handler
    lua_rotate(L, 3, 2);
    int status = lua_pcallk(L, n - 2, LUA_MULTRET, 2, 2, finishPcall);
    return finishPcall(L, status, 2);
}

// CORE-MATH's functions for the math library
int mathSin(lua_State* L) { lua_pushnumber(L, cr_sin(luaL_checknumber(L, 1))); return 1; }
int mathCos(lua_State* L) { lua_pushnumber(L, cr_cos(luaL_checknumber(L, 1))); return 1; }
int mathTan(lua_State* L) { lua_pushnumber(L, cr_tan(luaL_checknumber(L, 1))); return 1; }
int mathAsin(lua_State* L) { lua_pushnumber(L, cr_asin(luaL_checknumber(L, 1))); return 1; }
int mathAcos(lua_State* L) { lua_pushnumber(L, cr_acos(luaL_checknumber(L, 1))); return 1; }
int mathAtan(lua_State* L)
{
    lua_pushnumber(L, cr_atan2(luaL_checknumber(L, 1), luaL_optnumber(L, 2, 1)));
    return 1;
}
int mathExp(lua_State* L) { lua_pushnumber(L, cr_exp(luaL_checknumber(L, 1))); return 1; }
int mathLog(lua_State* L)
{
    double x = luaL_checknumber(L, 1);
    if (lua_isnoneornil(L, 2))
    {
        lua_pushnumber(L, cr_log(x));
    }
    else
    {
        double base = luaL_checknumber(L, 2);
        lua_pushnumber(L, base == 2.0 ? cr_log2(x) : base == 10.0 ? cr_log10(x) : cr_log(x) / cr_log(base));
    }
    return 1;
}

void setField(lua_State* L, const char* table, const char* field, lua_CFunction f)
{
    lua_getglobal(L, table);
    if (f != nullptr)
        lua_pushcfunction(L, f);
    else
        lua_pushnil(L);
    lua_setfield(L, -2, field);
    lua_pop(L, 1);
}

// A function that wraps the original one (its upvalue)
void wrap(lua_State* L, const char* table, const char* field, lua_CFunction f)
{
    if (table != nullptr)
        lua_getglobal(L, table);
    else
        lua_pushglobaltable(L);
    lua_getfield(L, -1, field);
    lua_pushcclosure(L, f, 1);
    lua_setfield(L, -2, field);
    lua_pop(L, 1);
}

// --- Freezing ---

int frozenNewIndex(lua_State* L)
{
    const char* where = "a table";
    if (lua_getmetatable(L, 1))
    {
        lua_getfield(L, -1, "__frozen_name");
        if (lua_isstring(L, -1))
            where = lua_tostring(L, -1);
    }
    return luaL_error(L, "%s can't change once the game started (only the scripts' state can: a rollback or a save "
                         "state wouldn't bring anything else back)",
                      where);
}

int frozenLength(lua_State* L)
{
    if (!Sandbox::PushFrozenContents(L, 1))
        return luaL_error(L, "not a read-only table");
    lua_pushinteger(L, static_cast<lua_Integer>(lua_rawlen(L, -1)));
    return 1;
}

class Freezer
{
  public:
    Freezer(lua_State* L, int stateIndex) : L(L), stateIndex(lua_absindex(L, stateIndex)) {}

    bool value(int index, const std::string& name, std::string& error)
    {
        index = lua_absindex(L, index);
        int type = lua_type(L, index);
        if (type == LUA_TTABLE)
            return table(index, name, error);
        if (type == LUA_TFUNCTION)
            return function(index, name, error);
        return true;
    }

  private:
    bool table(int index, const std::string& name, std::string& error)
    {
        if (lua_rawequal(L, index, stateIndex))
        {
            error = "the scripts' state is kept in " + name + " (only the host keeps it: a module's state{...} reaches its part)";
            return false;
        }
        if (!seen.insert(lua_topointer(L, index)).second)
            return true;
        if (!lua_checkstack(L, 8))
        {
            error = name + " is nested too deep";
            return false;
        }
        if (lua_getmetatable(L, index))
        {
            // the host's objects (locked metatables, like views of the game's memory) can't change anyway
            bool locked = lua_getfield(L, -1, "__metatable") != LUA_TNIL;
            lua_pop(L, 2);
            if (locked)
                return true;
            error = name + " is a table with a metatable, which can't be made read-only (keep such tables in the "
                           "scripts' state, or make them as they're needed)";
            return false;
        }

        // its contents move to a table of their own, and it gets a metatable that reads them and refuses changes
        lua_newtable(L);
        int contents = lua_gettop(L);
        std::vector<int> keys; // (refs of the keys, in the registry, to clear them afterwards)
        lua_pushnil(L);
        while (lua_next(L, index) != 0)
        {
            lua_pushvalue(L, -2);
            lua_insert(L, -2);
            lua_rawset(L, contents);
        }
        lua_pushnil(L);
        while (lua_next(L, contents) != 0)
        {
            lua_pop(L, 1);
            lua_pushvalue(L, -1);
            lua_pushnil(L);
            lua_rawset(L, index);
        }
        lua_createtable(L, 0, 6);
        lua_pushvalue(L, contents);
        lua_setfield(L, -2, "__index");
        lua_pushcfunction(L, frozenNewIndex);
        lua_setfield(L, -2, "__newindex");
        lua_pushcfunction(L, frozenLength);
        lua_setfield(L, -2, "__len");
        lua_pushvalue(L, contents);
        lua_setfield(L, -2, "__frozen");
        lua_pushstring(L, name.c_str());
        lua_setfield(L, -2, "__frozen_name");
        lua_pushstring(L, "read-only");
        lua_setfield(L, -2, "__metatable");
        lua_setmetatable(L, index);

        // and what's in it
        lua_pushnil(L);
        while (lua_next(L, contents) != 0)
        {
            std::string inner = name;
            if (lua_type(L, -2) == LUA_TSTRING)
                inner += "." + std::string(lua_tostring(L, -2));
            else if (lua_type(L, -2) == LUA_TNUMBER)
                inner += "[" + std::to_string(lua_tointeger(L, -2)) + "]";
            else
                inner += "[...]";
            if (!value(-2, inner + " (a key)", error) || !value(-1, inner, error))
            {
                lua_pop(L, 3);
                return false;
            }
            lua_pop(L, 1);
        }
        lua_pop(L, 1);
        return true;
    }

    bool function(int index, const std::string& name, std::string& error)
    {
        if (lua_iscfunction(L, index) || !seen.insert(lua_topointer(L, index)).second)
            return true;
        if (!lua_checkstack(L, 8))
        {
            error = name + " is nested too deep";
            return false;
        }
        lua_Debug ar;
        lua_pushvalue(L, index);
        lua_getinfo(L, ">S", &ar);
        if (std::strcmp(ar.source, "=library") == 0)
            return true; // (the host's own Lua code, whose internals the scripts can't reach)
        for (int n = 1;; ++n)
        {
            const char* upvalue = lua_getupvalue(L, index, n);
            if (upvalue == nullptr)
                break;
            std::string inner = std::string("the local ") + (*upvalue ? upvalue : "?") + " of " + name + " (" +
                                ar.short_src + ")";
            int type = lua_type(L, -1);
            bool ok = true;
            if (type == LUA_TTABLE || type == LUA_TFUNCTION)
            {
                ok = value(-1, inner, error);
            }
            else if (std::strcmp(upvalue, "_ENV") != 0 && checked.insert(lua_upvalueid(L, index, n)).second)
            {
                // a number, string, boolean or nil: Lua can't make it read-only, so its value is checked later
                lua_getfield(L, LUA_REGISTRYINDEX, CHECKS);
                lua_createtable(L, 4, 0);
                lua_pushvalue(L, index);
                lua_rawseti(L, -2, 1);
                lua_pushinteger(L, n);
                lua_rawseti(L, -2, 2);
                lua_pushvalue(L, -3);
                lua_rawseti(L, -2, 3);
                lua_pushstring(L, inner.c_str());
                lua_rawseti(L, -2, 4);
                lua_rawseti(L, -2, static_cast<lua_Integer>(lua_rawlen(L, -2)) + 1);
                lua_pop(L, 1);
            }
            lua_pop(L, 1);
            if (!ok)
                return false;
        }
        return true;
    }

    lua_State* L;
    int stateIndex;
    std::unordered_set<const void*> seen;
    std::unordered_set<void*> checked;
};
} // namespace

namespace Sandbox
{
void OpenLibraries(lua_State* L)
{
    luaL_requiref(L, LUA_GNAME, luaopen_base, 1);
    luaL_requiref(L, LUA_TABLIBNAME, luaopen_table, 1);
    luaL_requiref(L, LUA_STRLIBNAME, luaopen_string, 1);
    luaL_requiref(L, LUA_MATHLIBNAME, luaopen_math, 1);
    luaL_requiref(L, LUA_UTF8LIBNAME, luaopen_utf8, 1);
    lua_settop(L, 0);

    for (const char* name : {"dofile", "loadfile", "load", "collectgarbage", "warn", "next", "rawset", "print",
                             "require"})
    {
        lua_pushnil(L);
        lua_setglobal(L, name);
    }
    lua_pushcfunction(L, sandboxPairs);
    lua_setglobal(L, "pairs");
    lua_pushcfunction(L, sandboxEmpty);
    lua_setglobal(L, "empty");
    lua_pushcfunction(L, sandboxToString);
    lua_setglobal(L, "tostring");
    lua_pushcfunction(L, sandboxPcall);
    lua_setglobal(L, "pcall");
    lua_pushcfunction(L, sandboxXpcall);
    lua_setglobal(L, "xpcall");
    wrap(L, nullptr, "setmetatable", sandboxSetMetatable);

    setField(L, LUA_STRLIBNAME, "dump", nullptr);
    wrap(L, LUA_STRLIBNAME, "format", sandboxFormat);

    setField(L, LUA_MATHLIBNAME, "random", nullptr);
    setField(L, LUA_MATHLIBNAME, "randomseed", nullptr);
    setField(L, LUA_MATHLIBNAME, "sin", mathSin);
    setField(L, LUA_MATHLIBNAME, "cos", mathCos);
    setField(L, LUA_MATHLIBNAME, "tan", mathTan);
    setField(L, LUA_MATHLIBNAME, "asin", mathAsin);
    setField(L, LUA_MATHLIBNAME, "acos", mathAcos);
    setField(L, LUA_MATHLIBNAME, "atan", mathAtan);
    setField(L, LUA_MATHLIBNAME, "exp", mathExp);
    setField(L, LUA_MATHLIBNAME, "log", mathLog);

    // strings' metatable (its __index is the string library) can't be changed by the scripts
    lua_pushliteral(L, "");
    lua_getmetatable(L, -1);
    lua_pushliteral(L, "string");
    lua_setfield(L, -2, "__metatable");
    lua_pop(L, 2);

    lua_newtable(L);
    lua_setfield(L, LUA_REGISTRYINDEX, CHECKS);
}

bool Freeze(lua_State* L, int stateIndex, int rootsIndex, std::string& error)
{
    int top = lua_gettop(L);
    rootsIndex = lua_absindex(L, rootsIndex);
    Freezer freezer(L, stateIndex);
    bool ok = true;
    lua_pushglobaltable(L);
    ok = freezer.value(-1, "_G", error);
    lua_pop(L, 1);
    if (ok)
    {
        lua_pushnil(L);
        while (lua_next(L, rootsIndex) != 0)
        {
            std::string name = lua_isstring(L, -2) ? lua_tostring(L, -2) : "?";
            if (!freezer.value(-1, name, error))
            {
                ok = false;
                break;
            }
            lua_pop(L, 1);
        }
    }
    lua_settop(L, top);
    return ok;
}

bool CheckFrozen(lua_State* L, std::string& error)
{
    int top = lua_gettop(L);
    lua_getfield(L, LUA_REGISTRYINDEX, CHECKS);
    lua_Integer n = static_cast<lua_Integer>(lua_rawlen(L, -1));
    for (lua_Integer i = 1; i <= n; ++i)
    {
        // Only Freezer populates these private records. Inspect the live
        // Lua closure without pushing four stack values per upvalue per VI.
        // No allocations or Lua calls while the pointers are in use.
        Table* check = hvalue(luaH_getint(hvalue(s2v(L->top.p - 1)), i));
        const LClosure* fn = clLvalue(luaH_getint(check, 1));
        int up = static_cast<int>(ivalue(luaH_getint(check, 2)));
        const TValue* actual = fn->upvals[up - 1]->v.p;
        const TValue* expected = luaH_getint(check, 3);
        if (!(ttisnil(expected) ? ttisnil(actual) : luaV_rawequalobj(actual, expected)))
        {
            error = std::string(getstr(tsvalue(luaH_getint(check, 4)))) + " changed after the game started (keep what changes in state{...}: "
                                                        "a rollback or a save state wouldn't bring it back)";
            lua_settop(L, top);
            return false;
        }
    }
    lua_settop(L, top);
    return true;
}

bool PushFrozenContents(lua_State* L, int index)
{
    index = lua_absindex(L, index);
    if (!lua_getmetatable(L, index))
        return false;
    int type = lua_getfield(L, -1, "__frozen");
    if (type == LUA_TFUNCTION)
    {
        // (a host object whose contents depend on who reads it, like config: the function gives them)
        lua_pushvalue(L, index);
        lua_call(L, 1, 1);
        type = lua_type(L, -1);
    }
    if (type != LUA_TTABLE)
    {
        lua_pop(L, 2);
        return false;
    }
    lua_remove(L, -2);
    return true;
}
} // namespace Sandbox

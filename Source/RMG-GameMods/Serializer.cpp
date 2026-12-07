/*
 * RMG-GameMods - the scripts' data as bytes, and back (see Serializer.hpp)
 *
 * A value is a tag byte and what follows it:
 *   0 nil, 1 false, 2 true
 *   3 an integer: zigzag-encoded, in 7-bit groups
 *   4 a float: its 8 bytes (IEEE 754, little-endian)
 *   5 a string: its length (7-bit groups), then its bytes
 *   6 a table: how many keys it has (7-bit groups), then each key and its value, keys in order (numbers in increasing
 *     order, then strings in byte order)
 */
#include "Serializer.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <unordered_set>

#include "lua.h"

namespace Serializer
{
namespace
{
enum Tag : uint8_t
{
    T_NIL = 0,
    T_FALSE = 1,
    T_TRUE = 2,
    T_INTEGER = 3,
    T_FLOAT = 4,
    T_STRING = 5,
    T_TABLE = 6,
};

// A table's key, for sorting
struct Key
{
    int type; // LUA_TNUMBER or LUA_TSTRING
    bool isInteger;
    lua_Integer i;
    double f;
    std::string s;
};

// Whether an integer is less than a float (which is no NaN), exactly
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
    if (a.type != b.type)
        return a.type == LUA_TNUMBER;
    if (a.type == LUA_TSTRING)
        return a.s < b.s; // (byte order: std::string compares as unsigned char)
    if (a.isInteger && b.isInteger)
        return a.i < b.i;
    if (!a.isInteger && !b.isInteger)
        return a.f < b.f;
    return a.isInteger ? integerLess(a.i, b.f) : floatLess(a.f, b.i);
}

std::string describeKey(const Key& k)
{
    if (k.type == LUA_TSTRING)
        return "." + k.s;
    char buffer[64];
    if (k.isInteger)
        std::snprintf(buffer, sizeof(buffer), "[%lld]", static_cast<long long>(k.i));
    else
        std::snprintf(buffer, sizeof(buffer), "[%.17g]", k.f);
    return buffer;
}

class Writer
{
  public:
    Writer(lua_State* L, std::vector<uint8_t>& out) : L(L), out(out) {}

    bool value(int index, const std::string& path, int depth, std::string& error)
    {
        index = lua_absindex(L, index);
        switch (lua_type(L, index))
        {
        case LUA_TNIL:
            out.push_back(T_NIL);
            return true;
        case LUA_TBOOLEAN:
            out.push_back(lua_toboolean(L, index) ? T_TRUE : T_FALSE);
            return true;
        case LUA_TNUMBER:
            if (lua_isinteger(L, index))
            {
                lua_Integer i = lua_tointeger(L, index);
                out.push_back(T_INTEGER);
                uint64_t u = static_cast<uint64_t>(i);
                PutLength(out, (u << 1) ^ (i < 0 ? ~uint64_t(0) : 0));
            }
            else
            {
                double f = lua_tonumber(L, index);
                uint64_t bits;
                std::memcpy(&bits, &f, sizeof(bits));
                out.push_back(T_FLOAT);
                PutU64(out, bits);
            }
            return true;
        case LUA_TSTRING:
        {
            size_t length = 0;
            const char* s = lua_tolstring(L, index, &length);
            out.push_back(T_STRING);
            PutLength(out, length);
            out.insert(out.end(), s, s + length);
            return true;
        }
        case LUA_TTABLE:
            return table(index, path, depth, error);
        default:
            error = path + " is a " + lua_typename(L, lua_type(L, index)) +
                    ", which can't be kept (only numbers, strings, booleans and tables of them)";
            return false;
        }
    }

  private:
    bool table(int index, const std::string& path, int depth, std::string& error)
    {
        if (depth >= MaxDepth)
        {
            error = path + " is nested more than " + std::to_string(MaxDepth) + " tables deep";
            return false;
        }
        if (!lua_checkstack(L, 6))
        {
            error = "no room on Lua's stack for " + path;
            return false;
        }
        if (lua_getmetatable(L, index))
        {
            lua_pop(L, 1);
            error = path + " is a table with a metatable (like a view of the game's memory), which can't be kept";
            return false;
        }
        if (!seen.insert(lua_topointer(L, index)).second)
        {
            error = path + " is a table that's in it twice (it would come back as two tables)";
            return false;
        }

        std::vector<Key> keys;
        lua_pushnil(L);
        while (lua_next(L, index) != 0)
        {
            lua_pop(L, 1);
            Key k{lua_type(L, -1), false, 0, 0, std::string()};
            if (k.type == LUA_TNUMBER)
            {
                k.isInteger = lua_isinteger(L, -1);
                if (k.isInteger)
                    k.i = lua_tointeger(L, -1);
                else
                    k.f = lua_tonumber(L, -1);
            }
            else if (k.type == LUA_TSTRING)
            {
                size_t length = 0;
                const char* s = lua_tolstring(L, -1, &length);
                k.s.assign(s, length);
            }
            else
            {
                lua_pop(L, 1);
                error = path + " has a key that's a " + lua_typename(L, k.type) + " (keys can only be numbers or strings)";
                return false;
            }
            keys.push_back(std::move(k));
        }
        std::sort(keys.begin(), keys.end(), keyLess);

        out.push_back(T_TABLE);
        PutLength(out, keys.size());
        for (const Key& k : keys)
        {
            if (k.type == LUA_TSTRING)
            {
                lua_pushlstring(L, k.s.data(), k.s.size());
            }
            else if (k.isInteger)
            {
                lua_pushinteger(L, k.i);
            }
            else
            {
                lua_pushnumber(L, k.f);
            }
            int key = lua_gettop(L);
            bool ok = value(key, path, depth + 1, error);
            if (ok)
            {
                lua_pushvalue(L, key);
                lua_rawget(L, index);
                ok = value(-1, path + describeKey(k), depth + 1, error);
                lua_pop(L, 1);
            }
            lua_pop(L, 1);
            if (!ok)
                return false;
        }
        return true;
    }

    lua_State* L;
    std::vector<uint8_t>& out;
    std::unordered_set<const void*> seen; // (only to find a table that's there twice: it decides nothing in the bytes)
};

bool readValue(lua_State* L, Reader& r, int depth, bool isKey, std::string& error)
{
    if (r.at >= r.end)
    {
        error = "the data ends in the middle of a value";
        return false;
    }
    if (!lua_checkstack(L, 4))
    {
        error = "no room on Lua's stack";
        return false;
    }
    uint8_t tag = *r.at++;
    if (isKey && tag != T_INTEGER && tag != T_FLOAT && tag != T_STRING)
    {
        error = "a key that isn't a number or a string";
        return false;
    }
    switch (tag)
    {
    case T_NIL:
        lua_pushnil(L);
        return true;
    case T_FALSE:
    case T_TRUE:
        lua_pushboolean(L, tag == T_TRUE);
        return true;
    case T_INTEGER:
    {
        uint64_t u;
        if (!r.Length(u))
            break;
        lua_pushinteger(L, static_cast<lua_Integer>((u >> 1) ^ (~(u & 1) + 1)));
        return true;
    }
    case T_FLOAT:
    {
        uint64_t bits;
        if (!r.U64(bits))
            break;
        double f;
        std::memcpy(&f, &bits, sizeof(f));
        if (isKey && std::isnan(f))
        {
            error = "a key that's NaN";
            return false;
        }
        lua_pushnumber(L, f);
        return true;
    }
    case T_STRING:
    {
        std::string s;
        if (!r.Bytes(s))
            break;
        lua_pushlstring(L, s.data(), s.size());
        return true;
    }
    case T_TABLE:
    {
        if (depth >= MaxDepth)
        {
            error = "tables nested more than " + std::to_string(MaxDepth) + " deep";
            return false;
        }
        uint64_t count;
        if (!r.Length(count) || count > static_cast<uint64_t>(r.end - r.at))
            break;
        lua_createtable(L, 0, 0);
        for (uint64_t i = 0; i < count; ++i)
        {
            if (!readValue(L, r, depth + 1, true, error))
            {
                lua_pop(L, 1);
                return false;
            }
            if (!readValue(L, r, depth + 1, false, error))
            {
                lua_pop(L, 2);
                return false;
            }
            lua_rawset(L, -3);
        }
        return true;
    }
    default:
        error = "an unknown kind of value (" + std::to_string(tag) + ")";
        return false;
    }
    error = "the data ends in the middle of a value";
    return false;
}
} // namespace

void PutU64(std::vector<uint8_t>& out, uint64_t v)
{
    for (int i = 0; i < 8; ++i)
        out.push_back(static_cast<uint8_t>(v >> (8 * i)));
}

void PutU32(std::vector<uint8_t>& out, uint32_t v)
{
    for (int i = 0; i < 4; ++i)
        out.push_back(static_cast<uint8_t>(v >> (8 * i)));
}

void PutLength(std::vector<uint8_t>& out, uint64_t v)
{
    while (v >= 0x80)
    {
        out.push_back(static_cast<uint8_t>(v | 0x80));
        v >>= 7;
    }
    out.push_back(static_cast<uint8_t>(v));
}

void PutBytes(std::vector<uint8_t>& out, const std::string& bytes)
{
    PutLength(out, bytes.size());
    out.insert(out.end(), bytes.begin(), bytes.end());
}

bool Reader::U64(uint64_t& v)
{
    if (end - at < 8)
    {
        at = end;
        return false;
    }
    v = 0;
    for (int i = 0; i < 8; ++i)
        v |= static_cast<uint64_t>(at[i]) << (8 * i);
    at += 8;
    return true;
}

bool Reader::U32(uint32_t& v)
{
    if (end - at < 4)
    {
        at = end;
        return false;
    }
    v = 0;
    for (int i = 0; i < 4; ++i)
        v |= static_cast<uint32_t>(at[i]) << (8 * i);
    at += 4;
    return true;
}

bool Reader::Length(uint64_t& v)
{
    v = 0;
    for (int shift = 0; shift < 64; shift += 7)
    {
        if (at >= end)
            return false;
        uint8_t b = *at++;
        v |= static_cast<uint64_t>(b & 0x7F) << shift;
        if (!(b & 0x80))
            return true;
    }
    at = end;
    return false;
}

bool Reader::Bytes(std::string& v)
{
    uint64_t length;
    if (!Length(length) || length > static_cast<uint64_t>(end - at))
    {
        at = end;
        return false;
    }
    v.assign(reinterpret_cast<const char*>(at), static_cast<size_t>(length));
    at += length;
    return true;
}

bool Reader::Value(lua_State* L, std::string& error)
{
    return readValue(L, *this, 0, false, error);
}

bool Write(lua_State* L, int index, std::vector<uint8_t>& out, std::string& error, const char* name)
{
    Writer w(L, out);
    int top = lua_gettop(L);
    bool ok = w.value(index, name, 0, error);
    lua_settop(L, top);
    return ok;
}

size_t Read(lua_State* L, const uint8_t* data, size_t size, std::string& error)
{
    Reader r(data, size);
    if (!r.Value(L, error))
        return 0;
    return static_cast<size_t>(r.at - data);
}
} // namespace Serializer

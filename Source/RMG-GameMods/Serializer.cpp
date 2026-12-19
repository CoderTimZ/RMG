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
 *   7 a reference to a table already started in this value, numbered from 1 in tag-6 order (7-bit groups).
 *     IDs are implicit, so values without references keep their original encoding.
 */
#include "Serializer.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <unordered_map>
#include <unordered_set>

#include <string_view>

#include "lua.h"
#include "lstate.h"
#include "ltable.h"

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
    T_REFERENCE = 7,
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

// Walk the bundled Lua 5.4 tables directly. There are no Lua calls or GC
// steps during the walk. All pointers are rooted by the original stack
// value, and none survive the call. In particular, a save during rollback
// must see edits at any depth, including keys added to a sparse array.
struct Field
{
    TValue key;
    const TValue* value;
};

bool fieldLess(const Field& a, const Field& b)
{
    const TValue* x = &a.key;
    const TValue* y = &b.key;
    if (ttype(x) != ttype(y))
        return ttisnumber(x);
    if (ttisstring(x))
        return std::string_view(getstr(tsvalue(x)), tsslen(tsvalue(x))) <
               std::string_view(getstr(tsvalue(y)), tsslen(tsvalue(y)));
    if (ttisinteger(x))
        return ttisinteger(y) ? ivalue(x) < ivalue(y) : integerLess(ivalue(x), fltvalue(y));
    return ttisinteger(y) ? floatLess(fltvalue(x), ivalue(y)) : fltvalue(x) < fltvalue(y);
}

std::string describeKey(const TValue* k)
{
    if (ttisstring(k))
        return "." + std::string(getstr(tsvalue(k)), tsslen(tsvalue(k)));
    char buffer[64];
    if (ttisinteger(k))
        std::snprintf(buffer, sizeof(buffer), "[%lld]", static_cast<long long>(ivalue(k)));
    else
        std::snprintf(buffer, sizeof(buffer), "[%.17g]", fltvalue(k));
    return buffer;
}

class Writer
{
  public:
    Writer(lua_State* L, std::vector<uint8_t>& out) : L(L), out(out) {}
    bool hasReferences = false;

    bool value(const TValue* v, int depth, std::string& error)
    {
        switch (ttypetag(v))
        {
        case LUA_VNIL: out.push_back(T_NIL); break;
        case LUA_VFALSE: out.push_back(T_FALSE); break;
        case LUA_VTRUE: out.push_back(T_TRUE); break;
        case LUA_VNUMINT: integer(ivalue(v)); break;
        case LUA_VNUMFLT:
        {
            double f = fltvalue(v);
            uint64_t bits;
            std::memcpy(&bits, &f, sizeof(bits));
            out.push_back(T_FLOAT);
            PutU64(out, bits);
            break;
        }
        case LUA_VSHRSTR:
        case LUA_VLNGSTR:
        {
            const TString* s = tsvalue(v);
            out.push_back(T_STRING);
            PutLength(out, tsslen(s));
            out.insert(out.end(), getstr(s), getstr(s) + tsslen(s));
            break;
        }
        case LUA_VTABLE:
            return table(hvalue(v), depth, error);
        default:
            error = std::string(" is a ") + lua_typename(L, ttype(v)) +
                    ", which can't be kept (only numbers, strings, booleans and tables of them)";
            return false;
        }
        return true;
    }

  private:
    void integer(lua_Integer i)
    {
        uint64_t u = static_cast<uint64_t>(i);
        out.push_back(T_INTEGER);
        PutLength(out, (u << 1) ^ (i < 0 ? ~uint64_t(0) : 0));
    }

    bool table(const Table* t, int depth, std::string& error)
    {
        // The sorted traversal determines IDs. Register before visiting children so they can refer back.
        auto [entry, inserted] = ids.emplace(t, ids.size() + 1);
        if (!inserted)
        {
            hasReferences = true;
            out.push_back(T_REFERENCE);
            PutLength(out, entry->second);
            return true;
        }
        if (depth >= MaxDepth)
        {
            error = " is nested more than " + std::to_string(MaxDepth) + " tables deep";
            return false;
        }
        if (t->metatable)
        {
            error = " is a table with a metatable (like a view of the game's memory), which can't be kept";
            return false;
        }
        // The array is already in order. Merge it with the sorted hash part
        // (which can also have negative, fractional and sparse numeric keys).
        size_t first = fields.size();
        for (int i = 0; i < allocsizenode(t); ++i)
        {
            const Node* node = gnode(t, i);
            if (isempty(gval(node)))
                continue;
            Field field;
            getnodekey(L, &field.key, node);
            if (!ttisnumber(&field.key) && !ttisstring(&field.key))
            {
                error = std::string(" has a key that's a ") + lua_typename(L, ttype(&field.key)) +
                        " (keys can only be numbers or strings)";
                return false;
            }
            field.value = gval(node);
            fields.push_back(field);
        }
        size_t end = fields.size();
        std::sort(fields.begin() + first, fields.end(), fieldLess);
        unsigned n = luaH_realasize(t);
        size_t count = end - first;
        for (unsigned i = 0; i < n; ++i)
            count += !isempty(&t->array[i]);
        out.push_back(T_TABLE);
        PutLength(out, count);

        unsigned i = 0;
        size_t j = first;
        while (i < n || j < end)
        {
            // Copy the descriptor before descending: a child may grow fields.
            if (i < n && isempty(&t->array[i]))
            {
                ++i;
                continue;
            }
            Field item;
            if (i < n)
            {
                setivalue(&item.key, i + 1);
                item.value = &t->array[i];
            }
            if (i == n || (j < end && fieldLess(fields[j], item)))
                item = fields[j++];
            else
                ++i;
            if (!value(&item.key, depth + 1, error) || !value(item.value, depth + 1, error))
            {
                error = describeKey(&item.key) + error;
                return false;
            }
        }
        fields.resize(first);
        return true;
    }

    lua_State* L;
    std::vector<uint8_t>& out;
    std::vector<Field> fields;
    std::unordered_map<const Table*, size_t> ids;
};
// A hit avoids sorting and encoding the same tree on consecutive VIs.
// The comparison is exact. Walk *live* objects from the stack, never
// dereference a pointer from the previous write. A changed layout simply
// misses. Compare string contents too, since Lua can recycle addresses.
// Parent regions include child pointers, so a new alias misses before
// we descend. Only graphs with references need a visited set. The layout
// order can go deeper than sorted order, so bound this walk separately.
class Comparison
{
  public:
    Comparison(std::vector<uint8_t>& bytes, bool saving, bool hasReferences)
        : bytes(bytes), saving(saving), hasReferences(hasReferences) {}

    bool table(const Table* t, int depth = 0)
    {
        if (hasReferences && !seen.insert(t).second)
            return true;
        if (depth >= MaxDepth || t->metatable)
            return false;
        unsigned n = luaH_realasize(t);
        int m = allocsizenode(t);
        if (!region(&t, sizeof(t)) || !region(&n, sizeof(n)) || !region(&m, sizeof(m)) ||
            !region(t->array, sizeof(TValue) * n) || !region(t->node, sizeof(Node) * m))
            return false;
        for (unsigned i = 0; i < n; ++i)
            if (!child(&t->array[i], depth + 1))
                return false;
        for (int i = 0; i < m; ++i)
        {
            const Node* node = gnode(t, i);
            if (isempty(gval(node)))
                continue;
            if (keyiscollectable(node) && !string(keystrval(node)))
                return false;
            if (!child(gval(node), depth + 1))
                return false;
        }
        return true;
    }

  private:
    bool child(const TValue* v, int depth)
    {
        if (ttistable(v))
            return table(hvalue(v), depth);
        return !ttisstring(v) || string(tsvalue(v));
    }

    bool string(const TString* s)
    {
        size_t len = tsslen(s);
        return region(&len, sizeof(len)) && region(getstr(s), len);
    }

    bool region(const void* data, size_t size)
    {
        if (size == 0)
            return true;
        if (saving)
        {
            if (size > (1u << 20) - bytes.size())
                return false;
            auto* start = static_cast<const uint8_t*>(data);
            bytes.insert(bytes.end(), start, start + size);
        }
        else
        {
            if (size > bytes.size() - pos || std::memcmp(bytes.data() + pos, data, size))
                return false;
            pos += size;
        }
        return true;
    }

    std::vector<uint8_t>& bytes;
    bool saving;
    bool hasReferences;
    std::unordered_set<const Table*> seen;
    size_t pos = 0;
};

bool readValue(lua_State* L, Reader& r, int tables, int depth, bool isKey, std::string& error)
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
    case T_REFERENCE:
    {
        uint64_t id;
        if (!r.Length(id) || id == 0 || id > lua_rawlen(L, tables))
        {
            error = "an invalid table reference";
            return false;
        }
        lua_rawgeti(L, tables, static_cast<lua_Integer>(id));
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
        lua_pushvalue(L, -1);
        lua_rawseti(L, tables, lua_rawlen(L, tables) + 1);
        for (uint64_t i = 0; i < count; ++i)
        {
            if (!readValue(L, r, tables, depth + 1, true, error))
            {
                lua_pop(L, 1);
                return false;
            }
            if (!readValue(L, r, tables, depth + 1, false, error))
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
        if (shift == 63 && b > 1)
            break;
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
    // Keep tables alive while decoding, including unfinished parents. Each value owns its own IDs.
    if (!lua_checkstack(L, 1))
    {
        error = "no room on Lua's stack";
        return false;
    }
    lua_newtable(L);
    int tables = lua_gettop(L);
    bool ok = readValue(L, *this, tables, 0, false, error);
    lua_remove(L, tables);
    return ok;
}

bool Write(lua_State* L, int index, std::vector<uint8_t>& out, std::string& error, const char* name)
{
    Writer w(L, out);
    lua_pushvalue(L, index);
    bool ok = w.value(s2v(L->top.p - 1), 0, error);
    lua_pop(L, 1);
    if (!ok)
        error = name + error;
    return ok;
}

bool Cache::Append(lua_State* L, std::vector<uint8_t>& out, std::string& error, const char* name)
{
    const TValue* root = s2v(L->top.p - 1);
    if (!ttistable(root))
        return Write(L, -1, out, error, name);
    const Table* table = hvalue(root);
    if (!layout.empty() && Comparison(layout, false, hasReferences).table(table))
    {
        out.insert(out.end(), encoded.begin(), encoded.end());
        return true;
    }
    layout.clear();
    size_t start = out.size();
    Writer writer(L, out);
    if (!writer.value(root, 0, error))
    {
        error = name + error;
        return false;
    }
    hasReferences = writer.hasReferences;
    if (Comparison(layout, true, hasReferences).table(table))
        encoded.assign(out.begin() + start, out.end());
    else
        layout.clear();
    return true;
}

size_t Read(lua_State* L, const uint8_t* data, size_t size, std::string& error)
{
    Reader r(data, size);
    if (!r.Value(L, error))
        return 0;
    return static_cast<size_t>(r.at - data);
}
} // namespace Serializer

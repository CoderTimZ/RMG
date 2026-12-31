/*
 * The Game Mods' unit tests (GAME_MODS_TESTS=ON builds RMG-GameMods-Tests): the serializer, the sandbox and freezing,
 * the random numbers, the math, and the host, through the runtime's functions (Runtime.hpp) with a fake emulator. Prints each failed
 * check and a summary; the exit code is the number of failures (0: all passed).
 */
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>
#include <random>
#include <clocale>

#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#define TEST_X86 1
#endif

#include "m64p_types.h"

#include "lauxlib.h"
#include "lua.h"
#include "lualib.h"

#include "Image.hpp"
#include "Random.hpp"
#include "Manifest.hpp"
#include "Runtime.hpp"
#include "Sandbox.hpp"
#include "Serializer.hpp"
#include "Updates.hpp"
#include "core_math.h"

using namespace GameMods;

namespace
{
int g_Checks = 0, g_Failures = 0, g_Skipped = 0;
std::string g_Section;

#define CHECK(condition) check((condition), #condition, __LINE__)
#define CHECK_EQ(a, b) checkEqual((a), (b), #a " == " #b, __LINE__)

void check(bool ok, const char* what, int line)
{
    ++g_Checks;
    if (!ok)
    {
        ++g_Failures;
        std::printf("FAIL [%s] line %d: %s\n", g_Section.c_str(), line, what);
    }
}

template <typename A, typename B> void checkEqual(const A& a, const B& b, const char* what, int line)
{
    ++g_Checks;
    if (!(a == b))
    {
        ++g_Failures;
        std::printf("FAIL [%s] line %d: %s\n", g_Section.c_str(), line, what);
    }
}

void section(const char* name)
{
    g_Section = name;
    std::printf("-- %s\n", name);
}

uint64_t bitsOf(double d)
{
    uint64_t u;
    std::memcpy(&u, &d, 8);
    return u;
}

double fromBits(uint64_t u)
{
    double d;
    std::memcpy(&d, &u, 8);
    return d;
}

// --- A Lua state with the sandbox, and helpers ---

lua_State* newSandbox()
{
    lua_State* L = luaL_newstate();
    Sandbox::OpenLibraries(L);
    return L;
}

// Runs Lua code; returns its error, or "" (results stay on the stack)
std::string run(lua_State* L, const std::string& code, int results = 0)
{
    if (luaL_loadbufferx(L, code.data(), code.size(), "=test", "t") != LUA_OK || lua_pcall(L, 0, results, 0) != LUA_OK)
    {
        std::string error = lua_tostring(L, -1) != nullptr ? lua_tostring(L, -1) : "?";
        lua_pop(L, 1);
        return error.empty() ? "(empty error)" : error;
    }
    return "";
}

std::string runString(lua_State* L, const std::string& code)
{
    std::string error = run(L, code, 1);
    if (!error.empty())
        return "ERROR: " + error;
    size_t length = 0;
    const char* s = lua_tolstring(L, -1, &length);
    std::string result = s != nullptr ? std::string(s, length) : "(not a string)";
    lua_pop(L, 1);
    return result;
}

bool contains(const std::string& s, const std::string& part)
{
    return s.find(part) != std::string::npos;
}

std::vector<uint8_t> serialize(lua_State* L, const std::string& expression, std::string& error)
{
    std::vector<uint8_t> out;
    error = run(L, "return " + expression, 1);
    if (!error.empty())
        return out;
    Serializer::Write(L, -1, out, error);
    lua_pop(L, 1);
    return out;
}

// --- The serializer ---

void testSerializer()
{
    section("serializer");
    lua_State* L = newSandbox();
    std::string error;

    // the same data in a different order makes the same bytes
    std::vector<uint8_t> a = serialize(L, "{z = 1, a = {3, 2, 1}, [5] = 'x', [2.5] = true, [-1] = false, m = 1.5}", error);
    CHECK(error.empty());
    std::vector<uint8_t> b = serialize(L, R"((function()
        local t = {}; t.m = 1.5; t[-1] = false; t[2.5] = true; t[5] = 'x'; t.a = {}; t.a[3] = 1; t.a[1] = 3; t.a[2] = 2
        t.z = 1; return t end)())", error);
    CHECK(error.empty());
    CHECK(!a.empty() && a == b);

    // Reusing bytes must see edits several levels down, sparse keys,
    // removals and aliases. Compare each hit and miss to a fresh traversal.
    Serializer::Cache cache;
    for (const char* change : {"cached = {child = {{1, 2, 3}}, word = 'abc'}", "", "cached.child[1][2] = 4",
                               "cached.child[1][2] = nil", "cached.child[1][10000] = 'x'",
                               "cached.child[1][1.5] = true", "cached.word = string.rep('b', 300)",
                               "cached.child = {{1, 2, 3}}", "", "cached.alias = cached.child",
                               "", "cached.alias[1][2] = 5", "cached.child.parent = cached", "",
                               "cached.alias = {{1, 5, 3}}", "cached.child.parent = nil",
                               "cached.alias = nil", "cached.child[1][false] = 1", "cached.child[1][false] = nil"})
    {
        CHECK(run(L, change, 0).empty());
        lua_getglobal(L, "cached");
        std::vector<uint8_t> fresh, reused;
        std::string err1, err2;
        bool valid = Serializer::Write(L, -1, fresh, err1);
        CHECK(cache.Append(L, reused, err2, "state") == valid);
        CHECK(err1 == err2 && reused == fresh);
        lua_pop(L, 1);
    }

    // and comes back as the same data
    CHECK(run(L, "return {z = 1, a = {3, 2, 1}, [5] = 'x', [2.5] = true, [-1] = false, m = 1.5, s = 'a\\0b'}", 1).empty());
    std::vector<uint8_t> bytes;
    CHECK(Serializer::Write(L, -1, bytes, error));
    lua_pop(L, 1);
    size_t used = Serializer::Read(L, bytes.data(), bytes.size(), error);
    CHECK_EQ(used, bytes.size());
    lua_setglobal(L, "copy");
    CHECK_EQ(runString(L, R"(local t = copy
        return table.concat({t.z, t.a[1], t.a[2], t.a[3], t[5], tostring(t[2.5]), tostring(t[-1]), t.m, #t.s,
                             math.type(t.z), math.type(t.m)}, ","))"),
             std::string("1,3,2,1,x,true,false,1.5,3,integer,float"));

    // numbers: keys in order (exactly, between integers and floats), and values bit for bit
    const char* labels = "{[-1e300] = 'A', [math.mininteger] = 'B', [-0.5] = 'C', [1] = 'D', [2.5] = 'E', [3] = 'F', "
                         "[2^53] = 'G', [1e300] = 'H', a = 'I'}";
    std::vector<uint8_t> keys = serialize(L, labels, error);
    CHECK(error.empty());
    std::vector<uint8_t> reversed = serialize(L, R"((function() local t = {} t.a = 'I' t[1e300] = 'H' t[2^53] = 'G'
        t[3] = 'F' t[2.5] = 'E' t[1] = 'D' t[-0.5] = 'C' t[math.mininteger] = 'B' t[-1e300] = 'A' return t end)())", error);
    CHECK(keys == reversed);
    lua_State* R = newSandbox();
    CHECK(Serializer::Read(R, keys.data(), keys.size(), error) == keys.size());
    lua_setglobal(R, "t");
    CHECK_EQ(runString(R, "local s = '' for k, v in pairs(t) do s = s .. v end return s"), std::string("ABCDEFGHI"));
    lua_close(R);
    for (double d : {0.0, -0.0, 1.0 / 3.0, -1e308, 5e-324, HUGE_VAL, -HUGE_VAL, std::nan("")})
    {
        lua_pushnumber(L, d);
        std::vector<uint8_t> one;
        CHECK(Serializer::Write(L, -1, one, error));
        lua_pop(L, 1);
        CHECK(Serializer::Read(L, one.data(), one.size(), error) == one.size());
        CHECK_EQ(bitsOf(lua_tonumber(L, -1)), bitsOf(d));
        lua_pop(L, 1);
    }
    for (lua_Integer i : {(lua_Integer)0, (lua_Integer)-1, (lua_Integer)1, LUA_MININTEGER, LUA_MAXINTEGER,
                          (lua_Integer)-64, (lua_Integer)63, (lua_Integer)64})
    {
        lua_pushinteger(L, i);
        std::vector<uint8_t> one;
        CHECK(Serializer::Write(L, -1, one, error));
        lua_pop(L, 1);
        CHECK(Serializer::Read(L, one.data(), one.size(), error) == one.size());
        CHECK(lua_isinteger(L, -1) && lua_tointeger(L, -1) == i);
        lua_pop(L, 1);
    }

    // Reference IDs follow sorted keys, independent of allocation and insertion order.
    auto graph = serialize(L, "(function() local t, w = {}, {3}; t.w = w; t.q = {w}; w.parent = t; return t end)()", error);
    CHECK(error.empty());
    CHECK(graph == serialize(L, "(function() local w = {3}; w.parent = {q = {w}, w = w}; return w.parent end)()", error));
    CHECK(error.empty());
    CHECK_EQ(Serializer::Read(L, graph.data(), graph.size(), error), graph.size());
    lua_setglobal(L, "graph");
    CHECK(run(L, "graph.q[1][1] = 9; assert(graph.w[1] == 9 and graph.w.parent == graph)", 0).empty());
    auto shared = serialize(L, "(function() local t = {} return {t,t} end)()", error);
    CHECK(error.empty());
    // Legacy bytes for {{}, {}} still read as two distinct tables and write back identically.
    const std::vector<uint8_t> legacy = {6, 2, 3, 2, 6, 0, 3, 4, 6, 0};
    CHECK(shared != legacy);
    CHECK_EQ(Serializer::Read(L, legacy.data(), legacy.size(), error), legacy.size());
    lua_setglobal(L, "legacy");
    CHECK(run(L, "assert(legacy[1] ~= legacy[2])", 0).empty());
    CHECK(serialize(L, "legacy", error) == legacy);
    for (const auto& invalid : std::vector<std::vector<uint8_t>>{
             {7, 1}, {6, 1, 3, 2, 7, 0}, {6, 1, 3, 2, 7, 2}, {6, 1, 3, 2, 7, 128}, {6, 1, 7, 1, 2},
             {6, 1, 3, 2, 7, 129, 128, 128, 128, 128, 128, 128, 128, 128, 2}})
    {
        int top = lua_gettop(L);
        CHECK_EQ(Serializer::Read(L, invalid.data(), invalid.size(), error), (size_t)0);
        CHECK_EQ(lua_gettop(L), top);
    }

    // what can't be in it, with where it is
    serialize(L, "{a = {b = {tostring}}}", error);
    CHECK(contains(error, "state.a.b[1]") && contains(error, "function"));
    serialize(L, "setmetatable({}, {})", error);
    CHECK(contains(error, "metatable"));
    serialize(L, "{[{}] = 1}", error);
    CHECK(contains(error, "key"));
    serialize(L, "{[true] = 1}", error);
    CHECK(contains(error, "key"));
    serialize(L, "(function() local t = {} for i = 1, 70 do t = {t} end return t end)()", error);
    CHECK(contains(error, "deep"));
    serialize(L, "(function() local t = {} for i = 1, 60 do t = {t} end return t end)()", error);
    CHECK(error.empty());

    // a cut-off copy is never read as something (and doesn't crash)
    int failures = 0;
    for (size_t n = 0; n < bytes.size(); ++n)
    {
        std::string e;
        int top = lua_gettop(L);
        if (Serializer::Read(L, bytes.data(), n, e) != 0 || lua_gettop(L) != top)
            ++failures;
        lua_settop(L, top);
    }
    CHECK_EQ(failures, 0);
    uint8_t garbage[] = {6, 0xFF, 0xFF, 0xFF, 0xFF, 0x0F};
    CHECK_EQ(Serializer::Read(L, garbage, sizeof(garbage), error), (size_t)0);
    lua_close(L);
}

// --- The sandbox ---

void testSandbox()
{
    section("sandbox");
    lua_State* L = newSandbox();

    // pairs: numbers, then strings, whatever order they went in
    CHECK_EQ(runString(L, R"(local t = {}
        for _, k in ipairs({"b", 10, "a", 2, 1.5, "ab", -3, ""}) do t[k] = true end
        local s = {} for k in pairs(t) do s[#s + 1] = tostring(k) end return table.concat(s, ","))"),
             std::string("-3,1.5,2,10,,a,ab,b"));
    CHECK(contains(runString(L, "for k in pairs({[true] = 1}) do end return 'no error'"), "pairs()"));
    CHECK_EQ(runString(L, "local n = 0 for k, v in pairs({1, 2, 3}) do n = n + k * v end return tostring(n)"),
             std::string("14"));
    // (a value removed while pairs runs is skipped)
    CHECK_EQ(runString(L, R"(local t = {a = 1, b = 2, c = 3} local s = {}
        for k, v in pairs(t) do s[#s + 1] = k; t.b = nil end return table.concat(s))"), std::string("ac"));

    // what's gone
    CHECK_EQ(runString(L, R"(return table.concat({type(next), type(load), type(dofile), type(loadfile),
        type(collectgarbage), type(rawset), type(coroutine), type(string.dump), type(math.random),
        type(math.randomseed), type(io), type(os), type(debug), type(package), type(require), type(print)}, ","))"),
             std::string("nil,nil,nil,nil,nil,nil,nil,nil,nil,nil,nil,nil,nil,nil,nil,nil"));

    // no addresses
    CHECK_EQ(runString(L, "return tostring({}) .. ' ' .. tostring(tostring)"), std::string("table function"));
    CHECK_EQ(runString(L, "return string.format('%s %s %d', {}, tostring, 3)"), std::string("table function 3"));
    CHECK(contains(runString(L, "return string.format('%p', {})"), "%p"));
    CHECK(contains(runString(L, "return string.format('%-5p', {})"), "%p"));
    CHECK_EQ(runString(L, "return string.format('%5.1f%%', 12.26)"), std::string(" 12.3%"));
    CHECK_EQ(runString(L, "return tostring(setmetatable({}, {__tostring = function() return 'me' end}))"),
             std::string("me"));

    // metatables
    CHECK(contains(runString(L, "setmetatable({}, {__gc = function() end}) return 'no error'"), "__gc"));
    CHECK(contains(runString(L, "setmetatable({}, {__mode = 'k'}) return 'no error'"), "__mode"));
    CHECK_EQ(runString(L, "return getmetatable('')"), std::string("string"));
    CHECK(contains(runString(L, "setmetatable(getmetatable(''), {}) return 'no error'"), "ERROR"));
    CHECK_EQ(runString(L, "return ('abc'):upper()"), std::string("ABC"));

    // empty()
    CHECK_EQ(runString(L, "return tostring(empty({})) .. tostring(empty({1})) .. tostring(empty({a = 1}))"),
             std::string("truefalsefalse"));

    // math: CORE-MATH's
    CHECK(run(L, "return math.sin(1), math.cos(1), math.tan(1), math.asin(0.5), math.acos(0.5), math.atan(1, 2), "
                 "math.exp(1), math.log(10), math.log(8, 2), math.log(1000, 10), math.log(9, 3), 3 ^ 0.5, 3 ^ 2", 13)
              .empty());
    const double expected[] = {cr_sin(1), cr_cos(1), cr_tan(1), cr_asin(0.5), cr_acos(0.5), cr_atan2(1, 2), cr_exp(1),
                               cr_log(10), 3.0, 3.0, cr_log(9) / cr_log(3), cr_pow(3, 0.5), 9.0};
    for (int i = 0; i < 13; ++i)
        CHECK_EQ(bitsOf(lua_tonumber(L, -13 + i)), bitsOf(expected[i]));
    lua_pop(L, 13);

    // pcall and xpcall don't catch the instruction limit's error
    lua_pushcfunction(L, [](lua_State* T) -> int {
        Sandbox::LimitReached = true;
        return luaL_error(T, "too long");
    });
    lua_setglobal(L, "limit");
    CHECK(contains(runString(L, "pcall(limit) return 'caught'"), "too long"));
    Sandbox::LimitReached = false;
    CHECK_EQ(runString(L, "return tostring(pcall(error, 'x'))"), std::string("false"));
    CHECK_EQ(runString(L, "local ok, a, b = pcall(function(x) return x, 2 end, 1) return tostring(ok) .. a .. b"),
             std::string("true12"));
    CHECK_EQ(runString(L, R"(local ok, e = xpcall(function(x) error("e" .. x, 0) end, function(m) return "h:" .. m end, 5)
        return tostring(ok) .. e)"), std::string("falseh:e5"));
    CHECK_EQ(runString(L, "local ok, a, b = xpcall(function(x, y) return x + y, 'z' end, tostring, 1, 2) "
                          "return tostring(ok) .. a .. b"), std::string("true3z"));
    Sandbox::LimitReached = true;
    CHECK(contains(runString(L, "xpcall(limit, function(m) return m end) return 'caught'"), "too long"));
    Sandbox::LimitReached = false;
    lua_close(L);
}

void testFreeze()
{
    section("freeze");
    std::string error;
    // state can't be anywhere but where the host keeps it
    lua_State* L = newSandbox();
    CHECK(run(L, "state = {s = 1}").empty());
    lua_newtable(L);
    lua_getglobal(L, "state");
    CHECK(!Sandbox::Freeze(L, -1, -2, error) && contains(error, "state"));
    lua_close(L);

    L = newSandbox();
    CHECK(run(L, R"(
        M = {list = {1, 2, 3}, sub = {x = 1}, f = function() end}
        local counter = 0
        local name = "n"
        function M.count() counter = counter + 1 return counter end
        function M.read() return name end
        view = setmetatable({}, {__metatable = "locked", __index = function() return 7 end})
    )").empty());
    lua_newtable(L);
    lua_getglobal(L, "M");
    lua_setfield(L, -2, "M");
    int roots = lua_gettop(L);
    lua_newtable(L);
    int state = lua_gettop(L);
    error.clear();
    CHECK(Sandbox::Freeze(L, state, roots, error));
    CHECK(error.empty());

    CHECK(contains(runString(L, "M.list[1] = 5 return 'changed'"), "can't change"));
    CHECK(contains(runString(L, "M.new = 1 return 'changed'"), "can't change"));
    CHECK(contains(runString(L, "x = 1 return 'changed'"), "can't change"));
    CHECK(contains(runString(L, "table.insert(M.list, 4) return 'changed'"), "can't change"));
    CHECK(contains(runString(L, "math.pi = 3 return 'changed'"), "can't change"));
    CHECK(contains(runString(L, "rawset = nil return 'changed'"), "can't change"));
    CHECK_EQ(runString(L, R"(local s = {} for i, v in ipairs(M.list) do s[#s + 1] = v end
        for k in pairs(M) do s[#s + 1] = k end return #M.list .. table.concat(s, ","))"),
             std::string("31,2,3,count,f,list,read,sub"));
    CHECK_EQ(runString(L, "return tostring(getmetatable(M))"), std::string("read-only"));
    CHECK_EQ(runString(L, "return tostring(view.anything)"), std::string("7")); // (a locked metatable: left alone)
    CHECK_EQ(runString(L, "return tostring(empty(M)) .. tostring(empty(M.sub))"), std::string("falsefalse"));
    // the state stays writable
    lua_pushinteger(L, 2);
    lua_setfield(L, state, "s");

    // upvalues: checked
    CHECK(Sandbox::CheckFrozen(L, error));
    CHECK_EQ(runString(L, "return M.read()"), std::string("n"));
    CHECK(Sandbox::CheckFrozen(L, error));
    CHECK_EQ(runString(L, "return tostring(M.count())"), std::string("1"));
    CHECK(!Sandbox::CheckFrozen(L, error) && contains(error, "counter"));
    lua_close(L);

    // a table with the script's own metatable can't be frozen
    L = newSandbox();
    CHECK(run(L, "M = {t = setmetatable({}, {})}").empty());
    lua_newtable(L);
    lua_newtable(L);
    error.clear();
    CHECK(!Sandbox::Freeze(L, -1, -2, error) && contains(error, "metatable"));
    lua_close(L);
}

// --- Random numbers ---

void testRandom()
{
    section("random");
    Random::Xoshiro256pp r;
    r.s[0] = 1;
    r.s[1] = 2;
    r.s[2] = 3;
    r.s[3] = 4;
    const uint64_t reference[] = {41943041ull, 58720359ull, 3588806011781223ull, 3591011842654386ull,
                                  9228616714210784205ull, 9973669472204895162ull};
    for (uint64_t v : reference)
        CHECK_EQ(r.Next(), v);
    uint64_t sm = 0;
    CHECK_EQ(Random::SplitMix64(sm), 0xE220A8397B1DCDAFull);
    CHECK_EQ(Random::SplitMix64(sm), 0x6E789E6AA1B965F4ull);
    CHECK_EQ(Random::SplitMix64(sm), 0x06C45D188009454Full);

    // the same seed, the same numbers; another module, other numbers
    Random::Xoshiro256pp a = Random::Stream(1234, "auto_swing"), b = Random::Stream(1234, "auto_swing"),
                         c = Random::Stream(1234, "Other"), d = Random::Stream(1235, "auto_swing");
    bool same = true, differ = false, differSeed = false;
    for (int i = 0; i < 100; ++i)
    {
        uint64_t x = a.Next(), y = b.Next(), z = c.Next(), w = d.Next();
        same = same && x == y;
        differ = differ || x != z;
        differSeed = differSeed || x != w;
    }
    CHECK(same && differ && differSeed);

    // ranges: every value equally likely (a chi-squared test: 5 degrees of freedom, p = 0.001 is at 20.5)
    Random::Xoshiro256pp g = Random::Stream(99, "test");
    const int N = 600000;
    int counts[6] = {};
    bool inRange = true;
    for (int i = 0; i < N; ++i)
    {
        int64_t v = g.Range(-2, 3);
        inRange = inRange && v >= -2 && v <= 3;
        if (v >= -2 && v <= 3)
            counts[v + 2]++;
    }
    CHECK(inRange);
    double chi = 0;
    for (int n : counts)
        chi += (n - N / 6.0) * (n - N / 6.0) / (N / 6.0);
    CHECK(chi < 20.5);
    // a range that doesn't divide 2^64 evenly: 3 * 2^62 (folding would make the low third twice as likely)
    uint64_t n3 = 3ull << 62;
    int low = 0;
    for (int i = 0; i < 300000; ++i)
        low += g.Below(n3) < (1ull << 62);
    CHECK(std::abs(low - 100000) < 1500);
    // the extremes
    bool extremes = true;
    for (int i = 0; i < 1000; ++i)
    {
        extremes = extremes && g.Range(5, 5) == 5;
        int64_t v = g.Range(INT64_MIN, INT64_MAX);
        (void)v;
        extremes = extremes && g.Below(1) == 0;
    }
    CHECK(extremes);

    // floats in [0, 1), normal numbers with mean 0 and standard deviation 1
    double sum = 0, sum2 = 0, minF = 1, maxF = 0;
    for (int i = 0; i < N; ++i)
    {
        double f = g.Float();
        minF = std::min(minF, f);
        maxF = std::max(maxF, f);
        double z = g.Normal();
        sum += z;
        sum2 += z * z;
    }
    CHECK(minF >= 0 && maxF < 1);
    CHECK(std::abs(sum / N) < 0.01);
    CHECK(std::abs(std::sqrt(sum2 / N) - 1) < 0.01);
}

// --- Math ---

#ifdef TEST_X86
__attribute__((target("fma"))) double hardwareFma(double x, double y, double z)
{
    return __builtin_fma(x, y, z);
}
#endif

void testMath()
{
    section("math");
    // known correctly rounded results
    CHECK_EQ(bitsOf(cr_exp(1)), 0x4005BF0A8B145769ull);
    CHECK_EQ(bitsOf(cr_log(2)), 0x3FE62E42FEFA39EFull);
    CHECK_EQ(bitsOf(cr_pow(2, 0.5)), bitsOf(std::sqrt(2.0)));
    CHECK_EQ(cr_log10(1000), 3.0);
    CHECK_EQ(cr_log2(1024), 10.0);
    CHECK_EQ(cr_pow(2, 10), 1024.0);
    CHECK_EQ(bitsOf(cr_atan2(1, 1)), 0x3FE921FB54442D18ull); // pi/4
    CHECK_EQ(bitsOf(cr_asin(1)), 0x3FF921FB54442D18ull);     // pi/2
    CHECK_EQ(bitsOf(cr_acos(-1)), 0x400921FB54442D18ull);    // pi
    CHECK_EQ(cr_sin(0), 0.0);
    CHECK_EQ(cr_cos(0), 1.0);
    CHECK(std::isnan(cr_log(-1)));
    CHECK_EQ(cr_exp(-1000), 0.0);
    CHECK(std::isinf(cr_exp(1000)));

    // the software fma is exact: the same as the CPU's FMA instruction
#ifdef TEST_X86
    if (__builtin_cpu_supports("fma"))
    {
        Random::Xoshiro256pp g = Random::Stream(7, "fma");
        int mismatches = 0;
        const double special[] = {0.0, -0.0, 1.0, -1.0, 0x1p-1074, 0x1p-1022, 0x1.fffffffffffffp1023, HUGE_VAL,
                                  1.0 + 0x1p-52, 1.0 - 0x1p-53, 3.0, 1e308, 1e-308};
        for (double x : special)
            for (double y : special)
                for (double z : special)
                    if (bitsOf(core_math_fma(x, y, z)) != bitsOf(hardwareFma(x, y, z)) &&
                        !(std::isnan(core_math_fma(x, y, z)) && std::isnan(hardwareFma(x, y, z))))
                        ++mismatches;
        for (int i = 0; i < 200000; ++i)
        {
            // random bits (all exponents), and products that nearly cancel the addend
            double x = fromBits(g.Next()), y = fromBits(g.Next()), z = fromBits(g.Next());
            if (i % 2)
            {
                x = 1 + g.Float();
                y = 1 + g.Float();
                z = -(x * y) * (1 + (g.Float() - 0.5) * 0x1p-50);
            }
            double s = core_math_fma(x, y, z), h = hardwareFma(x, y, z);
            if (bitsOf(s) != bitsOf(h) && !(std::isnan(s) && std::isnan(h)))
                ++mismatches;
        }
        CHECK_EQ(mismatches, 0);
    }
    else
    {
        std::printf("   (this CPU has no FMA instructions: the software fma isn't compared)\n");
    }
#endif

    // roundeven: to the nearest integer, ties to even
    const double cases[][2] = {{0.5, 0}, {1.5, 2}, {2.5, 2}, {-0.5, -0.0}, {-1.5, -2}, {-2.5, -2}, {0.49999999999999994, 0},
                               {0.7, 1}, {-0.7, -1}, {1e300, 1e300}, {4503599627370495.5, 4503599627370496},
                               {4503599627370494.5, 4503599627370494}, {3.0, 3.0}, {-0.0, -0.0}, {2.4, 2}, {2.6, 3}};
    for (auto& c : cases)
        CHECK_EQ(bitsOf(core_math_roundeven(c[0])), bitsOf(c[1]));
    CHECK(std::isnan(core_math_roundeven(std::nan(""))));
    CHECK(std::isinf(core_math_roundeven(HUGE_VAL)));
}

// --- The host, through the runtime's functions, with a fake emulator ---

std::vector<uint8_t> g_Rdram(8 << 20);
int64_t g_Gpr[32];
double g_Fpr[32];
uint32_t g_Pc = 0;
uint32_t g_JumpedTo = 0;
std::map<std::pair<int, uint32_t>, int> g_CoreHooks; // (kind, word address) -> on
std::vector<std::string> g_Messages;

void fakeSetHook(uint32_t addr, int kind, int on)
{
    g_CoreHooks[{kind, addr & ~3u}] = on;
}
uint32_t fakePc() { return g_Pc; }
void fakeJump(uint32_t addr) { g_JumpedTo = addr; }
std::vector<int> g_SavedSlots;
void fakeSaveState(int slot) { g_SavedSlots.push_back(slot); }
std::vector<std::pair<uint32_t, uint32_t>> g_Invalidated;
std::vector<std::string> g_Sent;
// (a named server's message as "<name>|<text>")
void fakeServerSend(const std::string& server, const char* text, uint32_t size)
{
    g_Sent.push_back((server.empty() ? "" : server + "|") + std::string(text, size));
}
void fakeInvalidateCode(uint32_t addr, uint32_t size) { g_Invalidated.push_back({addr, size}); }
// (test mode's)
std::vector<std::string> g_TestLog;
std::string g_RestartNames, g_RestartConfig;
void fakeRestart(const char* names, const char* config)
{
    g_RestartNames = names;
    g_RestartConfig = config;
}
std::string g_LoadPath, g_SavePath;
int g_Screenshots = 0, g_Stops = 0;
bool g_SpeedLimiter = true;
bool fakeLoadStateFile(const char* path) { g_LoadPath = path; return true; }
bool fakeExists(const char*) { return true; } // (every state file is there)
bool fakeSaveStateFile(const char* path) { g_SavePath = path; return true; }
void fakeScreenshot() { ++g_Screenshots; }
std::string fakeNewestScreenshot()
{
    return g_Screenshots == 0 ? "" : "shot" + std::to_string(g_Screenshots) + ".png";
}
void fakeSpeedLimiter(bool on) { g_SpeedLimiter = on; }
void fakeStop() { ++g_Stops; }
void fakeTestLog(const char* line) { g_TestLog.push_back(line); }

void fakeMessage(int level, const char* text)
{
    g_Messages.push_back(std::string(level == M64MSG_ERROR ? "E: " : level == M64MSG_WARNING ? "W: " : "I: ") + text);
}

bool hookOn(int kind, uint32_t addr)
{
    auto found = g_CoreHooks.find({kind, (0x80000000u | (addr & 0x7FFFFF)) & ~3u});
    return found != g_CoreHooks.end() && found->second != 0;
}

uint32_t ram32(uint32_t addr) { return *reinterpret_cast<uint32_t*>(&g_Rdram[addr & 0x7FFFFF]); }
void setRam32(uint32_t addr, uint32_t v) { *reinterpret_cast<uint32_t*>(&g_Rdram[addr & 0x7FFFFF]) = v; }

std::string messagesWith(const std::string& part)
{
    for (const std::string& m : g_Messages)
        if (contains(m, part))
            return m;
    return "";
}

// A game's mods from the tests' files: name.lua modules, and config.txt's "name = value" lines (in order: true turns on
// the feature of that name, if it has a module; # starts a comment)
void gameOf(const std::map<std::string, std::string>& files, Game& game)
{
    auto trim = [](std::string s) {
        size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n");
        return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
    };
    for (auto& [name, text] : files)
        if (name.size() > 4 && name.compare(name.size() - 4, 4, ".lua") == 0)
            game.modules[name.substr(0, name.size() - 4)] = text;
    auto config = files.find("config.txt");
    std::istringstream lines(config != files.end() ? config->second : std::string());
    std::string line;
    while (std::getline(lines, line))
    {
        line = trim(line.substr(0, line.find('#')));
        size_t equals = line.find('=');
        if (equals == std::string::npos)
            continue;
        std::string name = trim(line.substr(0, equals)), value = trim(line.substr(equals + 1));
        Setting setting;
        char* end = nullptr;
        double number = std::strtod(value.c_str(), &end);
        if (value == "true" || value == "false")
            setting.on = value == "true";
        else if (!value.empty() && *end == '\0')
        {
            setting.type = value.find_first_of(".eE") == std::string::npos ? Setting::Type::Integer : Setting::Type::Number;
            setting.number = number;
        }
        else
        {
            setting.type = Setting::Type::Text;
            setting.text = value;
        }
        game.config[name] = setting;
        if (value == "true" && game.modules.count(name))
            game.features.push_back(name);
        if (value == "false" && game.modules.count(name))
            game.featuresOff.insert(name);
    }
}

// Starts a game with these scripts (each game gets another seed, unless one is given)
uint64_t g_Seed = 0x5EED0000;

void startGameWith(const Game& game, bool clearMessages = true)
{
    std::fill(g_Rdram.begin(), g_Rdram.end(), 0);
    std::memset(g_Gpr, 0, sizeof(g_Gpr));
    std::memset(g_Fpr, 0, sizeof(g_Fpr));
    g_CoreHooks.clear();
    if (clearMessages)
        g_Messages.clear();
    g_SavedSlots.clear();
    g_Invalidated.clear();
    g_Sent.clear();
    Emulator emulator{};
    emulator.serverSend = fakeServerSend;
    emulator.setHook = fakeSetHook;
    emulator.pc = fakePc;
    emulator.jump = fakeJump;
    emulator.saveState = fakeSaveState;
    emulator.invalidateCode = fakeInvalidateCode;
    emulator.test.loadState = fakeLoadStateFile;
    emulator.test.saveState = fakeSaveStateFile;
    emulator.test.screenshot = fakeScreenshot;
    emulator.test.newestScreenshot = fakeNewestScreenshot;
    emulator.test.speedLimiter = fakeSpeedLimiter;
    emulator.test.stop = fakeStop;
    emulator.test.restart = fakeRestart;
    emulator.test.log = fakeTestLog;
    emulator.test.exists = fakeExists;
    emulator.gpr = g_Gpr;
    emulator.fpr = reinterpret_cast<uint8_t*>(g_Fpr);
    emulator.rdram = g_Rdram.data();
    emulator.rdramSize = static_cast<uint32_t>(g_Rdram.size());
    emulator.message = fakeMessage;
    Start(emulator, game);
}

void startGame(const std::string& rom, const std::map<std::string, std::string>& files, bool clearMessages = true,
               const char* md5 = "00000000000000000000000000000000", uint64_t seed = 0)
{
    Game game;
    game.romName = rom;
    game.romMd5 = md5;
    gameOf(files, game);
    game.seed = seed != 0 ? seed : ++g_Seed;
    startGameWith(game, clearMessages);
}

template <typename T> void readHook(T* value, uint32_t addr, uint32_t pc = 0)
{
    uint64_t v = *value;
    Read(pc, addr, sizeof(T), &v);
    *value = static_cast<T>(v);
}

template <typename T> void writeHook(T* value, uint32_t addr, uint32_t pc = 0)
{
    uint64_t v = *value;
    Write(pc, addr, sizeof(T), &v);
    *value = static_cast<T>(v);
}

void execute(uint32_t pc)
{
    g_Pc = pc;
    Execute(pc);
    ExecuteDone(pc);
}

void printMessages()
{
    for (const std::string& m : g_Messages)
        std::printf("   %s\n", m.c_str());
}

const char* const HOOKS_CONFIG = "Test = true\nOff = false\n";

const char* const HOOKS_MODULE = R"(
local M = {}
local RESULTS = 0x80100000
local S = state {exec = 0, done = 0, frames = 0, once = 0, dynamic = 0, input = 0, randoms = {}, a = 0.1, b = 0.2}
function M.setup()
  on_exec(0x80001000, M.on_exec, "x", 2)
  on_exec_done(0x80001000, M.on_done)
  on_read(0x80002000, "s16", M.on_read, 3)
  on_read(0x80002010, "f32", M.on_read_float)
  on_write(0x80002004, "u8", M.on_write)
  on_frame(M.on_frame)
  on_input(M.on_input, 0x10)
  on_exec(0x80001100, M.set_once)
  on_exec(0x80001200, M.add_dynamic)
  on_exec(0x80001300, M.remove)
end
function M.on_exec(s, n)
  assert(s == "x" and n == 2)
  S.exec = S.exec + n
  mem.set_u32(RESULTS, S.exec)
  gpr.v0 = 0xDEADBEEF
end
function M.on_done() S.done = S.done + 1 mem.set_u32(RESULTS + 4, S.done) end
function M.on_read(value, add) return value + add end
function M.on_read_float(value) return value * 2 end
function M.on_write(value) return value + 300 end -- (cut to 8 bits)
function M.on_frame()
  S.frames = S.frames + 1
  S.randoms[#S.randoms + 1] = random.int(1, 1000000)
  mem.set_u32(RESULTS + 8, S.frames)
  mem.set_u32(RESULTS + 12, mem.f32_bits(S.a + S.b)) -- (the scripts' rounding: see the FP test)
  mem.set_u32(RESULTS + 16, (string.unpack("<I4", string.pack("<d", S.a + S.b)))) -- (the double's low bits)
end
function M.on_input(port, buttons, bit) S.input = S.input + 1 if port == 1 then return buttons | bit end end
function M.set_once() on_exec_once(0x80001400, M.once, 5) end
function M.once(n) S.once = S.once + n mem.set_u32(RESULTS + 20, S.once) end
function M.add_dynamic() S.dynamicId = on_exec(0x80001500, M.dynamic, 4) end
function M.dynamic(n) S.dynamic = S.dynamic + n mem.set_u32(RESULTS + 24, S.dynamic) end
function M.remove() mem.set_u32(RESULTS + 28, remove_hook(S.dynamicId) and 1 or 2) end
function M.on_state_loaded(restored) mem.set_u32(RESULTS + 32, restored and 1 or 2) end
return M
)";

const char* const OFF_MODULE = "error('a feature that is off is not loaded')";

void testHostHooks()
{
    section("host: hooks");
    startGame("T_HOOKS", {{"config.txt", HOOKS_CONFIG}, {"Test.lua", HOOKS_MODULE}, {"Off.lua", OFF_MODULE}});
    const uint32_t R = 0x80100000;
    CHECK(messagesWith("E:").empty());
    CHECK(hookOn(M64HOOK_EXECUTE, 0x80001000));
    CHECK(hookOn(M64HOOK_READ, 0x80002000));
    CHECK(hookOn(M64HOOK_WRITE, 0x80002004));
    CHECK(!hookOn(M64HOOK_EXECUTE, 0x80001400));

    execute(0x80001000);
    execute(0x80001000);
    CHECK_EQ(ram32(R), 4u);
    CHECK_EQ(ram32(R + 4), 2u);
    CHECK_EQ(static_cast<uint32_t>(g_Gpr[2]), 0xDEADBEEFu);
    CHECK_EQ(g_Gpr[2], (int64_t)(int32_t)0xDEADBEEF); // (sign-extended)

    uint16_t v16 = static_cast<uint16_t>(-10);
    readHook(&v16, 0x80002000);
    CHECK_EQ(static_cast<int16_t>(v16), (int16_t)-7);
    uint32_t v32 = 0;
    readHook(&v32, 0x80002000); // (another size: not this hook)
    CHECK_EQ(v32, 0u);
    float f = 1.25f;
    uint32_t fbits;
    std::memcpy(&fbits, &f, 4);
    readHook(&fbits, 0x80002010);
    std::memcpy(&f, &fbits, 4);
    CHECK_EQ(f, 2.5f);
    uint8_t v8 = 10;
    writeHook(&v8, 0x80002004);
    CHECK_EQ(v8, (uint8_t)((10 + 300) & 0xFF));

    unsigned int b = 1;
    Input(1, &b);
    CHECK_EQ(b, 0x11u);
    b = 1;
    Input(0, &b);
    CHECK_EQ(b, 1u);

    // on_exec_once: the next time only
    execute(0x80001100);
    CHECK(hookOn(M64HOOK_EXECUTE, 0x80001400));
    execute(0x80001400);
    execute(0x80001400);
    CHECK_EQ(ram32(R + 20), 5u);
    CHECK(!hookOn(M64HOOK_EXECUTE, 0x80001400));

    // remove_hook: a dynamic hook runs until it's removed, and then it isn't there to remove
    execute(0x80001200);
    execute(0x80001500);
    CHECK_EQ(ram32(R + 24), 4u);
    execute(0x80001300);
    CHECK_EQ(ram32(R + 28), 1u);
    execute(0x80001500);
    CHECK_EQ(ram32(R + 24), 4u);
    CHECK(!hookOn(M64HOOK_EXECUTE, 0x80001500));
    execute(0x80001300);
    CHECK_EQ(ram32(R + 28), 2u);

    if (g_Failures)
        printMessages();
}

void testHostFloatingPoint()
{
    section("host: floating point");
    startGame("T_FP", {{"config.txt", HOOKS_CONFIG}, {"Test.lua", HOOKS_MODULE}});
    const uint32_t R = 0x80100000;
    Frame();
    uint32_t nearest = ram32(R + 16);
#ifdef TEST_X86
    // the core sets the host's rounding mode from the game's: the scripts still round to nearest
    unsigned int csr = _mm_getcsr();
    _mm_setcsr((csr & ~0x6000u) | 0x6000u); // (round towards zero)
    volatile double a = 0.1, b = 0.2;
    double towardZero = a + b;
    Frame();
    unsigned int after = _mm_getcsr();
    _mm_setcsr(csr);
    CHECK(bitsOf(towardZero) != bitsOf(0.1 + 0.2)); // (the test means something)
    CHECK_EQ(ram32(R + 16), nearest);
    CHECK_EQ((after & 0x6000u), 0x6000u); // (and the game's mode is back afterwards)
#endif
    CHECK_EQ(nearest, static_cast<uint32_t>(bitsOf(0.1 + 0.2)));
}

void testHostRollback()
{
    section("host: rollback and save states");
    startGame("T_ROLLBACK", {{"config.txt", HOOKS_CONFIG}, {"Test.lua", HOOKS_MODULE}});
    const uint32_t R = 0x80100000;
    std::vector<uint64_t> hashes;
    auto runFrame = [&](int f) {
        execute(0x80001000);
        if (f == 2)
            execute(0x80001200); // (a dynamic hook: saved)
        execute(0x80001500);
        if (f == 4)
            execute(0x80001100); // (an on_exec_once)
        if (f == 6)
            execute(0x80001400);
        Frame();
    };
    for (int f = 0; f < 10; ++f)
    {
        if (f == 3)
            NetplaySaveState(3);
        runFrame(f);
        hashes.push_back(NetplayStateHash());
    }
    CHECK(hashes[3] != hashes[4]);
    NetplayLoadState(3);
    std::vector<uint64_t> again;
    for (int f = 3; f < 10; ++f)
    {
        runFrame(f);
        again.push_back(NetplayStateHash());
    }
    CHECK(std::equal(again.begin(), again.end(), hashes.begin() + 3));
    // (the hooks the core has on are brought back too: the on_exec_once at 0x80001400 is gone at the end of both runs)
    CHECK(!hookOn(M64HOOK_EXECUTE, 0x80001400));
    NetplayLoadState(3);
    CHECK(!hookOn(M64HOOK_EXECUTE, 0x80001400));
    runFrame(3);
    runFrame(4);
    CHECK(hookOn(M64HOOK_EXECUTE, 0x80001400));
    NetplayDropState(3);

    // a save state: the same state when it's loaded, and on_state_loaded(true)
    const void* data = nullptr;
    uint32_t size = 0;
    StateSave(&data, &size);
    CHECK(size > 0);
    std::vector<uint8_t> saved(static_cast<const uint8_t*>(data), static_cast<const uint8_t*>(data) + size);
    uint64_t savedHash = NetplayStateHash();
    CHECK(hookOn(M64HOOK_EXECUTE, 0x80001400));
    execute(0x80001400);
    // A hook changed the state since the last hash, within the same VI.
    NetplaySaveState(4);
    uint64_t afterHook = NetplayStateHash();
    CHECK(afterHook != savedHash);
    Frame();
    NetplayLoadState(4);
    CHECK_EQ(NetplayStateHash(), afterHook);
    NetplayDropState(4);
    Frame();
    CHECK(NetplayStateHash() != savedHash);
    CHECK(!hookOn(M64HOOK_EXECUTE, 0x80001400));
    StateLoad(saved.data(), static_cast<uint32_t>(saved.size()));
    CHECK_EQ(NetplayStateHash(), savedHash);
    CHECK_EQ(ram32(R + 32), 1u);
    CHECK(hookOn(M64HOOK_EXECUTE, 0x80001400));

    // a save state without it: the scripts start over (their state{...} defaults), and on_state_loaded(false)
    StateLoad(nullptr, 0);
    CHECK_EQ(ram32(R + 32), 2u);
    CHECK(!hookOn(M64HOOK_EXECUTE, 0x80001400));
    CHECK(hookOn(M64HOOK_EXECUTE, 0x80001000)); // (a static hook stays)
    execute(0x80001000);
    CHECK_EQ(ram32(R), 2u);

    // the state in another run of the game (the save state loaded after a restart) is the same state
    startGame("T_ROLLBACK", {{"config.txt", HOOKS_CONFIG}, {"Test.lua", HOOKS_MODULE}});
    StateLoad(saved.data(), static_cast<uint32_t>(saved.size()));
    CHECK_EQ(NetplayStateHash(), savedHash);
    CHECK(hookOn(M64HOOK_EXECUTE, 0x80001400));

    // a save state from scripts that had a hook these don't: dropped, with a warning
    std::string changed = HOOKS_MODULE;
    changed.replace(changed.find("function M.once("), std::strlen("function M.once("), "function M.once2(");
    startGame("T_ROLLBACK", {{"config.txt", HOOKS_CONFIG}, {"Test.lua", changed}});
    StateLoad(saved.data(), static_cast<uint32_t>(saved.size()));
    CHECK(!messagesWith("Test.once").empty());
    CHECK(!hookOn(M64HOOK_EXECUTE, 0x80001400));

    // damaged data: the scripts start over
    startGame("T_ROLLBACK", {{"config.txt", HOOKS_CONFIG}, {"Test.lua", HOOKS_MODULE}});
    std::vector<uint8_t> damaged(saved.begin(), saved.begin() + saved.size() / 2);
    StateLoad(damaged.data(), static_cast<uint32_t>(damaged.size()));
    CHECK_EQ(ram32(R + 32), 2u);
    CHECK(!messagesWith("can't be loaded").empty());

    if (g_Failures)
        printMessages();
}

// Two runs of the same game with the same seed (a netplay guest gets the host's) are the same
void testHostSameEverywhere()
{
    section("host: the same on every machine");
    std::vector<uint64_t> runs[2];
    for (int run = 0; run < 2; ++run)
    {
        Stop();
        startGame(run == 0 ? "T_SAME" : "T_SAME_GUEST", {{"config.txt", HOOKS_CONFIG}, {"Test.lua", HOOKS_MODULE}}, true,
                  "00000000000000000000000000000000", 0x5A3E);
        for (int f = 0; f < 20; ++f)
        {
            NetplayFrame(f, f, 0);
            execute(0x80001000);
            Frame();
            runs[run].push_back(NetplayStateHash());
        }
    }
    CHECK(runs[0] == runs[1]);
    Stop();
}

const char* const CALLS_MODULE = R"(
local M = {}
local R = 0x80100000
function M.setup()
  on_exec(0x80001000, M.start)
end
function M.start()
  mem.set_u32(R, mem.u32(R) + 1)
  start_call(0x80005000, {1, 2, 3, 4, 5, 6}, M.after, "x")
  start_call(0x80006000, {7}, M.after2)
end
function M.after(result, tag)
  assert(tag == "x")
  mem.set_u32(R + 4, result)
  mem.set_u32(R + 8, gpr.a0)
end
function M.after2(result)
  mem.set_u32(R + 12, result)
  start_call(0x80007000, nil, M.after3)
end
function M.after3(result) mem.set_u32(R + 16, result) end
return M
)";

void testHostGameCalls()
{
    section("host: game calls");
    startGame("T_CALLS", {{"config.txt", "Calls = true\n"}, {"Calls.lua", CALLS_MODULE}});
    const uint32_t R = 0x80100000, AT = 0x80001000;
    for (int r = 16; r < 24; ++r)
        g_Gpr[r] = 0x1000 + r;
    g_Gpr[29] = (int32_t)0x801FFF00;
    g_Gpr[31] = (int32_t)0x80000500;
    g_Gpr[4] = 0xAAAA;
    g_Fpr[12] = 1.5;
    int64_t before[32];
    std::memcpy(before, g_Gpr, sizeof(before));

    execute(AT);
    CHECK_EQ(ram32(R), 1u);
    CHECK_EQ(g_JumpedTo, 0x80005000u);
    CHECK_EQ(g_Gpr[4], 1);
    CHECK_EQ(g_Gpr[7], 4);
    CHECK_EQ(g_Gpr[29], (int64_t)(int32_t)(0x801FFF00 - 24));
    CHECK_EQ(g_Gpr[31], (int64_t)(int32_t)AT);
    CHECK_EQ(ram32(0x801FFF00 - 24 + 16), 5u);
    CHECK_EQ(ram32(0x801FFF00 - 24 + 20), 6u);

    // a save state in the middle of the call has it
    const void* data = nullptr;
    uint32_t size = 0;
    StateSave(&data, &size);
    CHECK(size > 0);
    std::vector<uint8_t> saved(static_cast<const uint8_t*>(data), static_cast<const uint8_t*>(data) + size);
    int64_t inCall[32];
    std::memcpy(inCall, g_Gpr, sizeof(inCall));

    // the game's function runs and returns (to the same address, with the registers it keeps)
    auto returnFrom = [&](uint32_t result) {
        g_Gpr[2] = result;
        g_Gpr[4] = 0x5555; // (a register it doesn't keep)
        g_Fpr[12] = 9.0;
        g_JumpedTo = 0;
        execute(AT);
    };
    returnFrom(123);
    CHECK_EQ(ram32(R), 1u); // (the exec hook doesn't run again: the game was there already)
    CHECK_EQ(ram32(R + 4), 123u);
    CHECK_EQ(ram32(R + 8), 0xAAAAu); // (the registers were back when the handler ran)
    CHECK_EQ(g_JumpedTo, 0x80006000u); // (the queued call)
    CHECK_EQ(g_Gpr[4], 7);
    returnFrom(456);
    CHECK_EQ(ram32(R + 12), 456u);
    CHECK_EQ(g_JumpedTo, 0x80007000u); // (a call from a handler)
    returnFrom(789);
    CHECK_EQ(ram32(R + 16), 789u);
    CHECK_EQ(g_JumpedTo, 0u);
    CHECK(std::memcmp(before, g_Gpr, sizeof(before)) == 0);
    CHECK_EQ(g_Fpr[12], 1.5);
    CHECK(hookOn(M64HOOK_EXECUTE, AT)); // (the static hook)

    // not back yet: another stack pointer (a recursive call reaching the address) isn't the return
    execute(AT);
    CHECK_EQ(ram32(R), 2u);
    g_Gpr[29] -= 64;
    g_Gpr[2] = 1;
    execute(AT);
    CHECK_EQ(ram32(R), 3u); // (that's a new visit: the hook runs, and calls again)
    CHECK_EQ(ram32(R + 4), 123u);

    // loading the save state made during the call carries on from there
    startGame("T_CALLS", {{"config.txt", "Calls = true\n"}, {"Calls.lua", CALLS_MODULE}});
    std::memcpy(g_Gpr, inCall, sizeof(inCall));
    StateLoad(saved.data(), static_cast<uint32_t>(saved.size()));
    CHECK(hookOn(M64HOOK_EXECUTE, AT));
    g_Fpr[12] = 1.5;
    returnFrom(321);
    CHECK_EQ(ram32(R + 4), 321u);
    CHECK_EQ(g_JumpedTo, 0x80006000u);

    if (g_Failures)
        printMessages();
}

const char* const WAITS_MODULE = R"(
local M = {}
local S = state {}
local R = 0x80100000
function M.setup()
  on_exec(0x80001000, M.calls)
  on_exec(0x80003000, M.long)
  on_exec(0x80004000, M.mixedUp)
  on_exec(0x80008000, M.handlerWaits)
  on_frame(M.frame)
end
function M.calls()
  mem.set_u32(R, mem.u32(R) + 1)
  local a = call_game(0x80005000, {1, 2})
  mem.set_u32(R + 4, a)
  -- (in a pcall, and through call())
  local ok, b = pcall(function() return call("Waits", "helper", 3) end)
  mem.set_u32(R + 8, ok and b or 0)
  S.n = (S.n or 0) + 1
  mem.set_u32(R + 32, S.n)
end
function M.helper(x)
  return call_game(0x80006000, {x}) + 1
end
function M.long()
  mem.set_u32(R + 36, emu.frame())
  call_game(0x80003100, {})
  mem.set_u32(R + 16, 1)
end
function M.mixedUp()
  call_game(0x80005000, {}, M.helper)
end
function M.handlerWaits()
  start_call(0x80007000, nil, M.handler)
end
function M.handler(result)
  mem.set_u32(R + 20, result + call_game(0x80005000, {9}))
end
function M.frame()
  mem.set_u32(R + 40, emu.frame())
  if mem.u32(R + 24) == 1 then call_game(0x80005000, {}) end
end
return M
)";

const char* const MORE_MODULE = R"(
local M = {}
local R = 0x80100000
local S = state {n = 0}
function M.setup()
  on_exec(0x80001000, M.jumper)
  on_exec_done(0x80002000, M.doneCall)
  on_read(0x80003000, "u32", M.read)
  on_write(0x80003004, "u16", M.write)
  on_exec(0x80004000, M.save)
  on_exec(0x80005000, M.bytes)
  on_exec(0x80008000, M.bump)
  on_frame(M.frame)
end
function M.jumper() emu.jump(0x80001234) end
function M.doneCall()
  mem.set_u32(R, call_game(0x80006000, {7}))
  start_call(0x80007000, {8}, M.handler)
end
function M.handler(result)
  mem.set_u32(R + 4, result)
  emu.jump(0x80001238)
end
function M.read(value) mem.set_u32(R + 8, emu.pc()) return value end
function M.write(value) mem.set_u32(R + 12, emu.pc()) end
function M.save() emu.save_state(3) end
function M.bytes()
  local saved = gpr.ra
  local values = {[0] = 0xDEADBEEF}
  gpr.ra = values[gpr.r0]
  assert(gpr[31] == 0xDEADBEEF and gpr.ra == gpr[31])
  gpr[31] = saved
  assert(gpr.ra == saved and not pcall(function() return gpr.unknown end))
  local old = fpr.f1
  fpr[1] = 2.25
  assert(fpr.f1 == 2.25 and fpr.f01 == 2.25)
  fpr.f1 = old
  mem.set_u32(0x80200000, 0x01020000)
  mem.set_u16(0x80200004, 0x0506)
  local b = mem.bytes(0x80200000, 6)
  mem.set_u32(R + 16, (b == "\1\2\0\0\5\6" and #mem.bytes(0x80200000, 0) == 0) and 1 or 2)
  local matches = mem.word_check({{0x80200000, 0x01020000}, {0xA0200004, mem.u32(0x80200004)}})
  local read = mem.reader({{0x80200004, 2}, {0xA0200001, 3}})
  assert(matches() and read() == "\5\6\2\0\0")
  assert(mem.hex(0x80200000, 6) == "010200000506")
  assert(mem.column(0x80200001, 3, 2) == "\2\0\6" and mem.column(0, 0, 1) == "")
  mem.set_u8(0x80200001, 0xab)
  assert(not matches() and read() == "\5\6\171\0\0" and mem.hex(0x80200001, 1) == "AB")
  assert(not pcall(mem.word_check, {{0x80000003, 0}}))
  assert(not pcall(mem.reader, {{0x807FFFFF, 2}}))
  assert(not pcall(mem.column, 0x807FFFFE, 2, 2))
  assert(not pcall(mem.hex, 0x80000000, -1))
  mem.set_u8(0x80200001, 2)
  mem.write_bytes(0x80200010, b)
  mem.invalidate_code(0x80200010, 8)
  mem.set_u32(R + 20, pcall(mem.bytes, 0x807FFFFE, 4) and 2 or 1)
end
function M.bump()
  S.n = S.n + 1
  M.show()
end
function M.show() mem.set_u32(R + 24, S.n) end
function M.on_state_loaded() M.show() end
function M.frame()
  if mem.u32(R + 32) == 1 then
    local ok, e = pcall(emu.jump, 0x80001000)
    log.info("jump from on_frame: " .. tostring(e))
    ok, e = pcall(call_game, 0x80006000, {})
    log.info("call from on_frame: " .. tostring(e))
  end
end
return M
)";

// Jumps, game calls from on_exec_done hooks, the pc of memory accesses, bytes, save states, and the state
void testHostMore()
{
    section("host: jumps, on_exec_done calls, access pcs, bytes, save states, state");
    const std::map<std::string, std::string> files = {{"config.txt", "More = true\n"}, {"More.lua", MORE_MODULE}};
    startGame("T_MORE", files);
    const uint32_t R = 0x80100000;

    // a jump from an exec hook
    execute(0x80001000);
    CHECK_EQ(g_JumpedTo, 0x80001234u);
    // not from on_frame
    setRam32(R + 32, 1);
    Frame();
    setRam32(R + 32, 0);
    CHECK(contains(messagesWith("jump from on_frame"), "emu.jump is for on_exec hooks"));
    CHECK(contains(messagesWith("call from on_frame"), "call_game is for on_exec hooks"));

    // a game call from an on_exec_done hook: it returns to the instruction after (where the core's pc is), and its
    // handler's jump goes on from there
    for (int r = 16; r < 24; ++r)
        g_Gpr[r] = 0x2000 + r;
    g_Gpr[4] = 0x4444;
    g_Gpr[29] = (int32_t)0x801FFF00;
    g_Gpr[31] = (int32_t)0x80000700;
    int64_t before[32];
    std::memcpy(before, g_Gpr, sizeof(before));
    g_JumpedTo = 0;
    g_Pc = 0x80002000;
    Execute(0x80002000);
    g_Pc = 0x80002004;
    ExecuteDone(0x80002000);
    CHECK_EQ(g_JumpedTo, 0x80006000u);
    CHECK_EQ(g_Gpr[31], (int64_t)(int32_t)0x80002004);
    CHECK_EQ(g_Gpr[4], 7);
    CHECK(hookOn(M64HOOK_EXECUTE, 0x80002004));
    CHECK(!StateReady()); // (the hook waits)
    g_Gpr[2] = 11;
    g_Gpr[4] = 0;
    g_JumpedTo = 0;
    Execute(0x80002004);
    CHECK_EQ(ram32(R), 11u);
    CHECK_EQ(g_JumpedTo, 0x80007000u);
    CHECK_EQ(g_Gpr[4], 8);
    CHECK(StateReady());
    g_Gpr[2] = 22;
    g_JumpedTo = 0;
    Execute(0x80002004);
    CHECK_EQ(ram32(R + 4), 22u);
    CHECK_EQ(g_JumpedTo, 0x80001238u);
    CHECK(std::memcmp(before, g_Gpr, sizeof(before)) == 0);
    CHECK(!hookOn(M64HOOK_EXECUTE, 0x80002004));

    // the pc of the instruction that reads or writes
    g_Pc = 0x80000100;
    uint32_t word = 5;
    readHook(&word, 0x80003000, 0x80000ABC);
    CHECK_EQ(ram32(R + 8), 0x80000ABCu);
    uint16_t half = 6;
    writeHook(&half, 0x80003004, 0x80000DEF);
    CHECK_EQ(ram32(R + 12), 0x80000DEFu);
    CHECK_EQ(half, 6);

    // bytes, and the code they replace
    execute(0x80005000);
    CHECK_EQ(ram32(R + 16), 1u);
    CHECK_EQ(ram32(R + 20), 1u);
    CHECK_EQ(ram32(0x80200010), 0x01020000u);
    CHECK(g_Invalidated.size() == 1 && g_Invalidated[0] == std::make_pair(0x80200010u, 8u));

    // a save state in a slot: at once, alone
    execute(0x80004000);
    CHECK(g_SavedSlots == std::vector<int>{3});

    // the state: rollback brings it back, and so does loading a save state, also in a new run of the game
    execute(0x80008000);
    CHECK_EQ(ram32(R + 24), 1u);
    const void* data = nullptr;
    uint32_t size = 0;
    StateSave(&data, &size);
    std::vector<uint8_t> saved(static_cast<const uint8_t*>(data), static_cast<const uint8_t*>(data) + size);
    NetplaySaveState(1);
    execute(0x80008000);
    CHECK_EQ(ram32(R + 24), 2u);
    NetplayLoadState(1);
    execute(0x80008000);
    CHECK_EQ(ram32(R + 24), 2u); // (back to 1, then 2 again)
    execute(0x80008000);
    CHECK_EQ(ram32(R + 24), 3u);
    StateLoad(saved.data(), static_cast<uint32_t>(saved.size()));
    CHECK_EQ(ram32(R + 24), 1u);
    startGame("T_MORE", files);
    StateLoad(saved.data(), static_cast<uint32_t>(saved.size()));
    CHECK_EQ(ram32(R + 24), 1u);

    // netplay: the host saves once the frame is final (once, also when rollback runs the frame again); a guest never
    for (bool host : {true, false})
    {
        Game game;
        game.romName = "T_MORE";
        game.romMd5 = "00000000000000000000000000000000";
        gameOf(files, game);
        game.seed = 0x77;
        game.netplay = true;
        game.host = host;
        startGameWith(game);
        NetplayFrame(5, 5, 0);
        NetplaySaveState(5);
        execute(0x80004000);
        CHECK(g_SavedSlots.empty());
        NetplayLoadState(5);
        execute(0x80004000); // (the frame run again)
        NetplayFrame(6, 5, 0);
        CHECK(g_SavedSlots.empty());
        NetplayFrame(7, 6, 0);
        CHECK(g_SavedSlots == (host ? std::vector<int>{3} : std::vector<int>{}));
        // (none as the game stops, either)
        NetplayFrame(7, 7, 0);
        execute(0x80004000);
        Stop();
        CHECK(g_SavedSlots == (host ? std::vector<int>{3} : std::vector<int>{}));
    }

    if (g_Failures)
        printMessages();
}

// A server: what the scripts send it, and what it sends them
const char* const SERVER_MODULE = R"(
local M = {}
local R = 0x80100000
local S = state {got = {}, n = 0}
function M.setup()
  on_message(M.got, "x")
  server.send("hello")
  on_exec(0x80001000, M.send)
end
function M.got(text, extra)
  S.n = S.n + 1
  S.got[S.n] = text .. ":" .. extra
  mem.set_u32(R, S.n)
  mem.set_u32(R + 4, #text)
end
function M.send() server.send("turn " .. S.n) end
return M
)";

void testHostServer()
{
    section("host: a server");
    const std::map<std::string, std::string> files = {{"config.txt", "Server = true\n"}, {"Server.lua", SERVER_MODULE}};
    const uint32_t R = 0x80100000;
    auto gameWith = [&](const std::string& server, bool netplay) {
        Game game;
        game.romName = "T_SERVER";
        game.romMd5 = "00000000000000000000000000000000";
        gameOf(files, game);
        game.seed = 0x77;
        game.netplay = netplay;
        game.server = server;
        return game;
    };

    // alone: what it sends goes at once; what the server sends, the on_message handlers get
    startGameWith(gameWith("ws://localhost:1/", false));
    CHECK(g_Sent == std::vector<std::string>{"hello"});
    execute(0x80001000);
    CHECK(g_Sent == (std::vector<std::string>{"hello", "turn 0"}));
    const std::string text = "{\"cards\": []}";
    ServerMessage(text.data(), static_cast<uint32_t>(text.size()));
    CHECK_EQ(ram32(R), 1u);
    CHECK_EQ(ram32(R + 4), static_cast<uint32_t>(text.size()));
    ServerMessage("a\0b", 3); // (bytes, zeros too)
    CHECK_EQ(ram32(R), 2u);
    CHECK_EQ(ram32(R + 4), 3u);
    CHECK(!messagesWith("the server's message at frame").empty());
    // (a save state keeps what it got, as the scripts' state)
    const void* data = nullptr;
    uint32_t size = 0;
    StateSave(&data, &size);
    std::vector<uint8_t> saved(static_cast<const uint8_t*>(data), static_cast<const uint8_t*>(data) + size);
    ServerMessage("c", 1);
    CHECK_EQ(ram32(R), 3u);
    StateLoad(saved.data(), static_cast<uint32_t>(saved.size()));
    ServerMessage("d", 1);
    CHECK_EQ(ram32(R), 3u);
    execute(0x80001000);
    CHECK_EQ(g_Sent.back(), std::string("turn 3"));

    // no server: nothing is sent
    startGameWith(gameWith("", false));
    execute(0x80001000);
    CHECK(g_Sent.empty());

    // netplay: only the speaker sends, once the frame is final (and once, also when rollback runs the frame again);
    // every machine's scripts get the messages (NetplayMessage), and rollback brings back what they had then
    for (bool speaker : {true, false})
    {
        const int flags = speaker ? NETPLAY_FRAME_SPEAKER : 0;
        // (the speaker flag comes with the first NetplayFrame, after setup: setup's message isn't sent)
        startGameWith(gameWith("ws://localhost:1/", true));
        NetplayFrame(5, 5, flags);
        CHECK(g_Sent.empty());
        NetplaySaveState(5);
        execute(0x80001000);
        NetplayMessage("m", 1);
        CHECK_EQ(ram32(R), 1u);
        NetplayLoadState(5);
        NetplayFrame(5, 5, flags | NETPLAY_FRAME_RERUN);
        execute(0x80001000); // (the frame run again)
        NetplayMessage("m", 1);
        CHECK_EQ(ram32(R), 1u); // (back to none, then the one message again)
        NetplayFrame(6, 5, flags);
        CHECK(g_Sent.empty());
        NetplayFrame(7, 6, flags);
        CHECK(g_Sent == (speaker ? std::vector<std::string>{"turn 0"} : std::vector<std::string>{}));
        // (nothing that isn't final is sent as the game stops)
        execute(0x80001000);
        Stop();
        CHECK(g_Sent == (speaker ? std::vector<std::string>{"turn 0"} : std::vector<std::string>{}));
    }

    // on_message is for setup, and server.send isn't for loading
    const std::map<std::string, std::string> late = {
        {"config.txt", "Late = true\n"},
        {"Late.lua", "local M = {}\nserver.send('x')\nreturn M\n"}};
    startGame("T_SERVER", late);
    CHECK(contains(messagesWith("E:"), "server.send is for setup and once the game runs"));
    const std::map<std::string, std::string> late2 = {
        {"config.txt", "Late2 = true\n"},
        {"Late2.lua", "local M = {}\nfunction M.setup() on_exec(0x80001000, M.add) end\n"
                      "function M.add() on_message(M.add) end\nreturn M\n"}};
    startGame("T_SERVER", late2);
    execute(0x80001000);
    CHECK(contains(messagesWith("E:"), "on_message is for M.setup()"));

    // named servers: each one's sends and messages are its own, and the game's server's stay on_message's
    const std::map<std::string, std::string> named = {
        {"config.txt", "Named = true\n"},
        {"Named.lua", "local M = {}\nlocal S = state {n = 0}\n"
                      "function M.setup()\n"
                      "  on_server_message('ai', M.got, 'ai')\n  on_message(M.got, 'game')\n"
                      "  on_exec(0x80001000, M.send)\nend\n"
                      "function M.got(text, from) S.n = S.n + 1; mem.set_u32(0x80100000, S.n)\n"
                      "  mem.set_u32(0x80100004, from == 'ai' and #text or 1000 + #text) end\n"
                      "function M.send() server.send('to ai', 'ai'); server.send('to game'); server.send('off', 'log') end\n"
                      "return M\n"}};
    auto freshGame = [&](const std::map<std::string, std::string>& modules, const std::string& server) {
        Game game;
        game.romName = "T_SERVER";
        game.romMd5 = "00000000000000000000000000000000";
        gameOf(modules, game);
        game.seed = 0x77;
        game.server = server;
        return game;
    };
    Game game = freshGame(named, "ws://localhost:1/");
    game.servers = {{"ai", "ws://localhost:2/"}, {"log", ""}};
    startGameWith(game);
    CHECK(messagesWith("E:").empty());
    execute(0x80001000);
    CHECK(g_Sent == (std::vector<std::string>{"ai|to ai", "to game"})); // (log's address is empty: not sent)
    ServerMessage("ai", "abc", 3);
    CHECK_EQ(ram32(R), 1u);
    CHECK_EQ(ram32(R + 4), 3u);
    ServerMessage("de", 2);
    CHECK_EQ(ram32(R), 2u);
    CHECK_EQ(ram32(R + 4), 1002u);
    ServerMessage("log", "x", 1); // (no handlers)
    CHECK_EQ(ram32(R), 2u);
    CHECK(!messagesWith("the ai server's message at frame").empty());
    // (netplay: the speaker passes a named server's message on with its name)
    CHECK_EQ(NetplayServerMessage("", "t"), std::string("t"));
    const std::string passed = NetplayServerMessage("ai", "wxyz");
    CHECK_EQ(passed, std::string("\xFF" "ai\nwxyz"));
    NetplayMessage(passed.data(), static_cast<uint32_t>(passed.size()));
    CHECK_EQ(ram32(R), 3u);
    CHECK_EQ(ram32(R + 4), 4u);
    NetplayMessage("u", 1);
    CHECK_EQ(ram32(R + 4), 1001u);
    // a name no manifest has is an error
    const std::map<std::string, std::string> unknown = {
        {"config.txt", "Unknown = true\n"},
        {"Unknown.lua", "local M = {}\nfunction M.setup() on_exec(0x80001000, M.send) end\n"
                        "function M.send() server.send('x', 'nope') end\nreturn M\n"}};
    game = freshGame(unknown, "");
    startGameWith(game);
    execute(0x80001000);
    CHECK(contains(messagesWith("E:"), "no manifest has a server named nope"));
    const std::map<std::string, std::string> unknown2 = {
        {"config.txt", "Unknown2 = true\n"},
        {"Unknown2.lua", "local M = {}\nfunction M.setup() on_server_message('nope', M.got) end\n"
                         "function M.got() end\nreturn M\n"}};
    game = freshGame(unknown2, "");
    startGameWith(game);
    CHECK(contains(messagesWith("E:"), "no manifest has a server named nope"));

    if (g_Failures)
        printMessages();
    Stop();
}

// --- state{...} ---

const char* const SAVED_MODULE = R"(
local M = {}
local S = state {n = 0, list = {3, 1, 2}, map = {b = 2, a = 1}}
local early = pcall(function() return S.n end) -- (no data while the modules load)
local twice = pcall(state, {})
local R = 0x80100000
function M.setup()
  on_exec(0x80001000, M.count)
  on_exec(0x80001004, M.check)
  on_exec(0x80001008, M.late)
end
function M.count()
  if S.n == 0 then
    S.question = {wheel = S.list}
    S.question.self = S.question
  end
  assert(S.question.self == S.question and S.question.wheel == S.list)
  S.question.wheel[1] = S.question.wheel[1] + 1
  assert(S.list[1] == S.n + 4)
  S.n = S.n + 1
  mem.set_u32(R, S.n)
end
function M.check()
  local keys = {}
  for k in pairs(S.map) do keys[#keys + 1] = k end
  local top = {}
  for k in pairs(S) do top[#top + 1] = k end
  mem.set_u32(R + 4, (not early and not twice) and 1 or 0)
  mem.set_u32(R + 8, #S.list == 3 and table.concat(keys) == "ab" and table.concat(top, ",") == "list,map,n" and 1 or 0)
  mem.set_u32(R + 12, (state_of("Other").x == 7 and state_of("Saved") == S and state_of("Nobody") == nil and
    session == nil and saved == nil) and 1 or 0)
  mem.set_u32(R + 16, (not empty(S) and #S == 0) and 1 or 0)
end
function M.late() state {} end
return M
)";

void testSaved()
{
    section("state{...}");
    const uint32_t R = 0x80100000;
    startGame("T_SAVED", {{"config.txt", "Saved = true\nOther = true\n"}, {"Saved.lua", SAVED_MODULE},
                          {"Other.lua", "local S = state {x = 7} return {}"}});
    CHECK(messagesWith("E:").empty());
    execute(0x80001004);
    CHECK_EQ(ram32(R + 4), 1u);
    CHECK_EQ(ram32(R + 8), 1u);
    CHECK_EQ(ram32(R + 12), 1u);
    CHECK_EQ(ram32(R + 16), 1u);
    // S is the data of the state loaded (a save state, a rollback), not the one it was before
    execute(0x80001000);
    const void* data = nullptr;
    uint32_t size = 0;
    StateSave(&data, &size);
    std::vector<uint8_t> saved(static_cast<const uint8_t*>(data), static_cast<const uint8_t*>(data) + size);
    uint64_t graphHash = NetplayStateHash();
    CHECK(graphHash != 0);
    NetplaySaveState(1);
    execute(0x80001000);
    execute(0x80001000);
    CHECK_EQ(ram32(R), 3u);
    NetplayLoadState(1);
    CHECK_EQ(NetplayStateHash(), graphHash);
    execute(0x80001000);
    CHECK_EQ(ram32(R), 2u);
    execute(0x80001000);
    CHECK_EQ(ram32(R), 3u);
    StateLoad(saved.data(), static_cast<uint32_t>(saved.size()));
    execute(0x80001000);
    CHECK_EQ(ram32(R), 2u);
    CHECK(messagesWith("E:").empty());
    // declared only as a module loads
    g_Messages.clear();
    execute(0x80001008);
    CHECK(contains(messagesWith("E:"), "declares its state at its top"));
    if (g_Failures)
        printMessages();
    Stop();
}

// --- Images and the cache ---

// D's shrink (mp3map.d), straight: each new pixel's sum over the source pixels it covers, weighted by both spans
std::string referenceShrink(const std::string& pixels, int w, int h, int newW, int newH, int bytes)
{
    auto spans = [](int size, int newSize) {
        std::vector<std::pair<int, std::vector<uint64_t>>> result(newSize);
        for (int i = 0; i < newSize; ++i)
        {
            uint64_t start = (uint64_t)i * size, end = (uint64_t)(i + 1) * size;
            result[i].first = (int)(start / newSize);
            for (uint64_t p = start / newSize; p * newSize < end; ++p)
                result[i].second.push_back(std::min(end, (p + 1) * newSize) - std::max(start, p * newSize));
        }
        return result;
    };
    auto xs = spans(w, newW), ys = spans(h, newH);
    const uint64_t total = (uint64_t)w * h;
    std::string out;
    for (int y = 0; y < newH; ++y)
        for (int x = 0; x < newW; ++x)
        {
            uint64_t sum[4] = {};
            for (size_t j = 0; j < ys[y].second.size(); ++j)
                for (size_t i = 0; i < xs[x].second.size(); ++i)
                {
                    size_t k = ((size_t)(ys[y].first + j) * w + xs[x].first + i) * bytes;
                    uint64_t weight = xs[x].second[i] * ys[y].second[j];
                    uint32_t c[4];
                    if (bytes == 2)
                    {
                        uint32_t v = (uint8_t)pixels[k] << 8 | (uint8_t)pixels[k + 1];
                        c[0] = v >> 11 & 31, c[1] = v >> 6 & 31, c[2] = v >> 1 & 31, c[3] = v & 1;
                    }
                    else
                    {
                        for (int n = 0; n < 4; ++n)
                            c[n] = (uint8_t)pixels[k + n];
                    }
                    for (int n = 0; n < 4; ++n)
                        sum[n] += c[n] * weight;
                }
            uint32_t c[4];
            for (int n = 0; n < 4; ++n)
                c[n] = (uint32_t)((sum[n] + total / 2) / total);
            if (bytes == 2)
            {
                uint32_t v = c[0] << 11 | c[1] << 6 | c[2] << 1 | c[3];
                out += (char)(v >> 8);
                out += (char)v;
            }
            else
            {
                for (int n = 0; n < 4; ++n)
                    out += (char)c[n];
            }
        }
    return out;
}

const char* const IMAGE_MODULE = R"(
local M = {}
local R = 0x80100000
function M.setup()
  on_exec(0x80001000, M.make)
  on_exec(0x80001004, M.check)
  on_exec(0x80001008, M.forget)
  on_exec(0x8000100C, M.bad)
end
-- 3x1 pixels, red 0, 3 and 30: two new pixels, (0*2 + 3*1) / 3 and (3*1 + 30*2) / 3, rounded
function M.make()
  local px = string.pack(">I2I2I2", 0 << 11 | 1, 3 << 11 | 1, 30 << 11 | 1)
  local small = image.shrink(px, 3, 1, 2, 1)
  local a, b = string.unpack(">I2I2", small)
  mem.set_u32(R, a >> 11)
  mem.set_u32(R + 4, b >> 11)
  -- 4-bit pixels (3x2: 1 2 3 / 4 5 6), mirrored and the rows swapped: 3 2 1 / 6 5 4, packed with a zero at the end
  local remapped = image.remap("\x12\x34\x56", 4, 3, 2, {2, 1, 0}, {1, 0})
  mem.set_u32(R + 8, #remapped == 3 and remapped == "\x65\x43\x21" and 1 or 0)
  -- (rows: all by default)
  mem.set_u32(R + 12, image.remap("abcdef", 8, 3, 2, {0, 0}) == "aadd" and 1 or 0)
  cache.set("small", small)
  cache.set("gone", "x")
  cache.set("gone", nil)
end
function M.check()
  local small = cache.get("small")
  mem.set_u32(R + 16, small and #small or 0)
  mem.set_u32(R + 20, cache.get("gone") == nil and 1 or 0)
end
function M.forget() cache.set("small", nil) end
function M.bad()
  local ok, e1 = pcall(image.shrink, "\0\0", 1, 1, 2, 1)
  local _, e2 = pcall(image.shrink, "\0\0\0", 2, 1, 1, 1)
  local _, e3 = pcall(image.shrink, "\0\0", 1, 1, 1, 1, "rgb565")
  local _, e4 = pcall(image.remap, "ab", 8, 2, 1, {2})
  local _, e5 = pcall(image.remap, "ab", 12, 2, 1, {0})
  local _, e6 = pcall(cache.set, "k", {})
  log.info("ERRORS " .. tostring(ok) .. " | " .. e1 .. " | " .. e2 .. " | " .. e3 .. " | " .. e4 .. " | " .. e5 .. " | " .. e6)
end
return M
)";

const char* const HASH_MODULE = R"(
local M = {}
local R = 0x80100000
function M.setup() on_exec(0x80001000, M.run) end
function M.run()
  -- the standard check value, a CRC carried on over pieces, nothing, and zeros
  mem.set_u32(R, hash.crc32("123456789"))
  mem.set_u32(R + 4, hash.crc32("6789", hash.crc32("12345")))
  mem.set_u32(R + 8, hash.crc32(""))
  mem.set_u32(R + 12, hash.crc32(string.rep("\0", 4)))
  -- addresses: in RDRAM (cached and uncached), aligned, and past its end
  local checks = {mem.valid(0x80000000), mem.valid(0xA0000004, 4), mem.valid(0x807FFFFC, 4), mem.valid(0x807FFFFE, 4),
                  mem.valid(0x80800000), mem.valid(0x7FFFFFFF), mem.valid(0x80000002, 2), mem.valid(0x80000001, 2),
                  mem.valid(-1), mem.valid(1.5)}
  local bits = 0
  for i, ok in ipairs(checks) do if ok then bits = bits | (1 << (i - 1)) end end
  mem.set_u32(R + 16, bits)
  local ok = pcall(hash.crc32, "x", -1)
  mem.set_u32(R + 20, ok and 1 or 0)
end
return M
)";

void testHash()
{
    section("hash.crc32 and mem.valid");
    const uint32_t R = 0x80100000;
    startGame("T_HASH", {{"config.txt", "Hash = true\n"}, {"Hash.lua", HASH_MODULE}});
    execute(0x80001000);
    CHECK_EQ(ram32(R), 0xCBF43926u);
    CHECK_EQ(ram32(R + 4), 0xCBF43926u);
    CHECK_EQ(ram32(R + 8), 0u);
    CHECK_EQ(ram32(R + 12), 0x2144DF1Cu);
    // valid: 0x80000000, 0xA0000004 (4), 0x807FFFFC (4), 0x80000002 (2); not the others
    CHECK_EQ(ram32(R + 16), 0x47u);
    CHECK_EQ(ram32(R + 20), 0u);
    if (g_Failures)
        printMessages();
    Stop();
}

void testImages()
{
    section("images and the cache");
    // the native shrink, as D's straight loop, on random images of both formats and many sizes
    std::mt19937 rng(7);
    for (int bytes : {2, 4})
    {
        for (int round = 0; round < 40; ++round)
        {
            int w = 1 + (int)(rng() % 70), h = 1 + (int)(rng() % 50);
            int newW = 1 + (int)(rng() % w), newH = 1 + (int)(rng() % h);
            if (round == 0)
                newW = w, newH = h; // (the same size: the same image)
            std::string pixels((size_t)w * h * bytes, '\0');
            for (char& c : pixels)
                c = (char)rng();
            std::string result, error;
            CHECK(Image::Shrink((const uint8_t*)pixels.data(), pixels.size(), w, h, newW, newH,
                                bytes == 2 ? "rgba5551" : "rgba8888", result, error));
            CHECK(result == referenceShrink(pixels, w, h, newW, newH, bytes));
            if (round == 0)
                CHECK(result == pixels);
        }
    }
    // D's size: 1152x864 to 640x480 (each new pixel covers 1.8 x 1.8 source pixels)
    {
        std::string pixels(1152 * 864 * 2, '\0');
        for (char& c : pixels)
            c = (char)rng();
        std::string result, error;
        CHECK(Image::Shrink((const uint8_t*)pixels.data(), pixels.size(), 1152, 864, 640, 480, "rgba5551", result, error));
        CHECK(result == referenceShrink(pixels, 1152, 864, 640, 480, 2));
    }
    {
        std::string result, error;
        const std::string pixels(16 * 16 * 4, '\x01');
        CHECK(!Image::Shrink((const uint8_t*)pixels.data(), pixels.size(), 16, 16, 17, 16, "rgba8888", result, error));
        CHECK(contains(error, "up to the image's"));
        CHECK(!Image::Remap((const uint8_t*)pixels.data(), pixels.size(), 32, 16, 16, {0, 16}, {0}, result, error));
        CHECK(contains(error, "a column (16) isn't in the image"));
        CHECK(Image::Remap((const uint8_t*)pixels.data(), pixels.size(), 32, 16, 16, {15, 0}, {3}, result, error));
        CHECK_EQ(result.size(), (size_t)8);
    }

    // from the scripts; the cache stays through save states and rollback, and goes with the game
    const std::map<std::string, std::string> files = {{"config.txt", "Img = true\n"}, {"Img.lua", IMAGE_MODULE}};
    const uint32_t R = 0x80100000;
    startGame("T_IMAGE", files);
    execute(0x80001000);
    CHECK_EQ(ram32(R), 1u);
    CHECK_EQ(ram32(R + 4), 21u);
    CHECK_EQ(ram32(R + 8), 1u);
    CHECK_EQ(ram32(R + 12), 1u);
    const void* data = nullptr;
    uint32_t size = 0;
    StateSave(&data, &size);
    std::vector<uint8_t> saved((const uint8_t*)data, (const uint8_t*)data + size);
    NetplaySaveState(1);
    NetplayLoadState(1);
    StateLoad(saved.data(), (uint32_t)saved.size());
    execute(0x80001004);
    CHECK_EQ(ram32(R + 16), 4u);
    CHECK_EQ(ram32(R + 20), 1u);
    execute(0x80001008);
    execute(0x80001004);
    CHECK_EQ(ram32(R + 16), 0u);
    execute(0x80001000);
    startGame("T_IMAGE", files);
    execute(0x80001004);
    CHECK_EQ(ram32(R + 16), 0u); // (a new game: an empty cache)
    execute(0x8000100C);
    const std::string errors = messagesWith("ERRORS");
    CHECK(contains(errors, "ERRORS false"));
    CHECK(contains(errors, "image.shrink: the new size isn't 1 pixel a side up to the image's"));
    CHECK(contains(errors, "image.shrink: the pixels aren't 4 bytes"));
    CHECK(contains(errors, "image.shrink: no format rgb565"));
    CHECK(contains(errors, "image.remap: a column (2) isn't in the image"));
    CHECK(contains(errors, "image.remap: the pixels' bits aren't 4, 8, 16 or 32"));
    CHECK(contains(errors, "bad argument #2 to '?' (string expected, got table)"));
    if (g_Failures)
        printMessages();
    Stop();
}

// Numbers as text don't follow the process's locale (a German one writes "1,5")
void testLocale()
{
    section("numbers as text in a locale with a decimal comma");
    const char* names[] = {"de_DE.UTF-8", "de_DE.utf8", "de_DE", "German_Germany.1252", "de-DE"};
    bool set = false;
    for (const char* name : names)
    {
        if (std::setlocale(LC_ALL, name) != nullptr && std::localeconv()->decimal_point[0] == ',')
        {
            set = true;
            break;
        }
    }
    if (!set)
    {
        std::setlocale(LC_ALL, "C");
        std::printf("   (skipped: no locale with a decimal comma)\n");
        return;
    }
    const std::map<std::string, std::string> files = {
        {"config.txt", "Num = true\n"},
        {"Num.lua", R"(
local M = {}
function M.setup() on_exec(0x80001000, M.go) end
function M.go()
  mem.set_u32(0x80100000, tostring(1.5) == "1.5" and 1 or 0)
  mem.set_u32(0x80100004, string.format("%.2f", 1.5) == "1.50" and 1 or 0)
  mem.set_u32(0x80100008, tonumber("1.5") == 1.5 and 1 or 0)
  mem.set_u32(0x8010000C, (2.25 .. "") == "2.25" and 1 or 0)
end
return M
)"}};
    startGame("T_LOCALE", files);
    execute(0x80001000);
    CHECK_EQ(ram32(0x80100000), 1u);
    CHECK_EQ(ram32(0x80100004), 1u);
    CHECK_EQ(ram32(0x80100008), 1u);
    CHECK_EQ(ram32(0x8010000C), 1u);
    CHECK(std::localeconv()->decimal_point[0] == ','); // (the rest of the program keeps its locale)
    if (g_Failures)
        printMessages();
    Stop();
    std::setlocale(LC_ALL, "C");
}

// A feature that's off loads if another module requires it, but isn't set up: its hooks don't run
void testFeatureOff()
{
    section("a feature that's off, required by another module");
    const std::map<std::string, std::string> files = {
        {"config.txt", "On = true\nOff = false\n"},
        {"On.lua", R"(
local off = require "Off"
local M = {}
function M.setup() on_exec(0x80001000, M.go) end
function M.go() mem.set_u32(0x80100000, off.value()) end
return M
)"},
        {"Off.lua", R"(
local M = {}
function M.value() return 7 end
function M.setup() on_exec(0x80001000, M.go) end
function M.go() mem.set_u32(0x80100004, 1) end
return M
)"}};
    startGame("T_OFF", files);
    execute(0x80001000);
    CHECK_EQ(ram32(0x80100000), 7u);
    CHECK_EQ(ram32(0x80100004), 0u);
    if (g_Failures)
        printMessages();
    Stop();
}

// Short waits: a hook waits for the game on a coroutine (call_game), within the frame
void testHostWaits()
{
    section("host: short waits");
    auto start = [] {
        startGame("T_WAITS", {{"config.txt", "Waits = true\n"}, {"Waits.lua", WAITS_MODULE}}, true,
                  "00000000000000000000000000000000", 0x77);
        g_Gpr[29] = (int32_t)0x801FFF00;
        g_Gpr[31] = (int32_t)0x80000500;
    };
    start();
    const uint32_t R = 0x80100000;
    auto returnFrom = [&](uint32_t at, uint32_t result) {
        g_Gpr[2] = result;
        g_JumpedTo = 0;
        execute(at);
    };

    // call_game: the hook goes on with the result, a call after another, in a pcall and through call()
    execute(0x80001000);
    CHECK_EQ(ram32(R), 1u);
    CHECK_EQ(g_JumpedTo, 0x80005000u);
    CHECK_EQ(g_Gpr[4], 1);
    CHECK_EQ(g_Gpr[5], 2);
    CHECK(!StateReady());
    returnFrom(0x80001000, 11);
    CHECK_EQ(ram32(R), 1u);
    CHECK_EQ(ram32(R + 4), 11u);
    CHECK_EQ(g_JumpedTo, 0x80006000u);
    CHECK_EQ(g_Gpr[4], 3);
    CHECK(!StateReady());
    returnFrom(0x80001000, 22);
    CHECK_EQ(ram32(R + 8), 23u);
    CHECK_EQ(ram32(R + 32), 1u);
    CHECK_EQ(g_JumpedTo, 0u);
    CHECK(StateReady());
    CHECK(messagesWith("E:").empty());

    // a game call's handler waits too
    execute(0x80008000);
    CHECK_EQ(g_JumpedTo, 0x80007000u);
    returnFrom(0x80008000, 100);
    CHECK_EQ(g_JumpedTo, 0x80005000u);
    CHECK(!StateReady());
    Frame(); // the handler can still resume during the next frame
    CHECK(!StateReady());
    returnFrom(0x80008000, 5);
    CHECK_EQ(ram32(R + 20), 105u);
    CHECK(StateReady());

    // a wait into the next frame is fine; one that lasts longer is an error, and it's dropped
    execute(0x80003000);
    Frame();
    CHECK_EQ(ram32(R + 40), ram32(R + 36)); // on_frame sees the same frame as the hook
    CHECK(!StateReady());
    CHECK(messagesWith("E:").empty());
    Frame();
    CHECK_EQ(ram32(R + 40), ram32(R + 36) + 1);
    CHECK(StateReady());
    CHECK(contains(messagesWith("E:"), "more than a frame"));
    returnFrom(0x80003000, 0); // (the call returns to nothing)
    CHECK_EQ(ram32(R + 16), 0u);
    CHECK_EQ(g_JumpedTo, 0u);
    g_Messages.clear();

    // a dropped call_game: the call returns to nothing
    execute(0x80001000);
    CHECK_EQ(g_JumpedTo, 0x80005000u);
    Frame();
    Frame();
    CHECK(StateReady());
    returnFrom(0x80001000, 77);
    CHECK_EQ(ram32(R + 4), 11u);
    CHECK_EQ(g_JumpedTo, 0u);
    g_Messages.clear();

    // loading a state drops every wait
    const void* data = nullptr;
    uint32_t size = 0;
    StateSave(&data, &size);
    std::vector<uint8_t> saved(static_cast<const uint8_t*>(data), static_cast<const uint8_t*>(data) + size);
    execute(0x80003000);
    CHECK(!StateReady());
    StateLoad(saved.data(), static_cast<uint32_t>(saved.size()));
    CHECK(StateReady());
    CHECK_EQ(ram32(R + 16), 0u);

    // what can't wait
    execute(0x80004000);
    CHECK(contains(messagesWith("E:"), "start_call(function"));
    CHECK(StateReady());
    g_Messages.clear();
    *reinterpret_cast<uint32_t*>(&g_Rdram[(R + 24) & 0x7FFFFF]) = 1;
    Frame();
    CHECK(contains(messagesWith("E:"), "is for on_exec hooks"));
    CHECK(StateReady());
    *reinterpret_cast<uint32_t*>(&g_Rdram[(R + 24) & 0x7FFFFF]) = 0;

    if (g_Failures)
        printMessages();
    Stop();
}

void testHostRules()
{
    section("host: the rules");
    const char* config = "Bad = true\n";
    // changing something other than state is an error (and the scripts go on)
    startGame("T_RULES", {{"config.txt", config}, {"Bad.lua", R"(
local M = {list = {}}
local S = state {}
local count = 0
function M.setup() on_exec(0x80001000, M.change) on_exec(0x80001100, M.global) on_exec(0x80001200, M.loop)
  on_exec(0x80001300, M.memory) on_exec(0x80001400, M.ok) on_exec(0x80001500, M.upvalue)
  on_exec(0x80001600, M.closure) end
function M.change() M.list[1] = 1 end
function M.global() newGlobal = 1 end
function M.loop() while true do pcall(function() while true do end end) end end
function M.memory() local t = {} for i = 1, 1e9 do t[i] = string.rep("x", 1000) .. i end end
function M.ok() S.ok = (S.ok or 0) + 1 mem.set_u32(0x80100000, S.ok) end
function M.upvalue() count = count + 1 end
function M.closure() on_exec(0x80001700, function() end) end
return M
)"}});
    CHECK(messagesWith("E:").empty());
    execute(0x80001000);
    CHECK(contains(messagesWith("E:"), "can't change"));
    g_Messages.clear();
    execute(0x80001100);
    CHECK(contains(messagesWith("E:"), "can't change"));
    g_Messages.clear();
    execute(0x80001200);
    CHECK(contains(messagesWith("E:"), "too long"));
    g_Messages.clear();
    execute(0x80001300);
    CHECK(contains(messagesWith("E:"), "memory"));
    g_Messages.clear();
    g_Messages.clear();
    execute(0x80001600);
    CHECK(contains(messagesWith("E:"), "handler has to be a function of a module"));
    execute(0x80001400);
    CHECK_EQ(ram32(0x80100000), 1u);
    // a module's local changed: found at the end of the frame, and the scripts stop
    g_Messages.clear();
    execute(0x80001500);
    Frame();
    CHECK(contains(messagesWith("E:"), "local count"));
    execute(0x80001400);
    CHECK_EQ(ram32(0x80100000), 1u);

    // a feature whose state can't be kept, and hooks set up while loading
    startGame("T_RULES2", {{"config.txt", "A = true\nB = true\nC = true\n"},
                           {"A.lua", "local M = {} local S = state {f = print} return M"},
                           {"B.lua", "local M = {} function M.x() end on_exec(0x80001000, M.x) return M"},
                           {"C.lua", "local M = {} local S = state {} function M.setup() S.ok = true end "
                                     "function M.x() mem.set_u32(0x80100000, S.ok and 1 or 2) end "
                                     "function M.setup() on_exec(0x80001000, M.x) end return M"}});
    CHECK(contains(messagesWith("state{...} of A"), "function"));
    CHECK(contains(messagesWith("B:"), "M.setup"));
    execute(0x80001000);
    CHECK_EQ(ram32(0x80100000), 2u);

    // modules: required ones load once, in order; one that requires itself is an error
    startGame("T_RULES3", {{"config.txt", "A = true\nB = true\n"},
                           {"A.lua", "local shared = require 'shared' local M = {} function M.setup() "
                                     "mem.set_u32(0x80100000, shared.loads) end return M"},
                           {"B.lua", "require 'shared' require 'loop' return {}"},
                           {"shared.lua", "return {loads = 1}"},
                           {"loop.lua", "require 'loop2' return {}"},
                           {"loop2.lua", "require 'loop' return {}"}});
    CHECK_EQ(ram32(0x80100000), 1u);
    CHECK(contains(messagesWith("B:"), "requires itself"));

    if (g_Failures)
        printMessages();
}

// --- The real mods (a checkout of CoderTimZ/N64-Game-Mods: GAME_MODS_REPO, which CMake passes as GAME_MODS_DATA) ---

#ifndef GAME_MODS_DATA
#define GAME_MODS_DATA ""
#endif

// whether the tests that read the real mods can run; if not, says they're skipped
bool realMods(const char* tests)
{
    if (*GAME_MODS_DATA != 0)
        return true;
    std::printf("SKIPPED %s: no GAME_MODS_REPO (a checkout of CoderTimZ/N64-Game-Mods)\n", tests);
    ++g_Skipped;
    return false;
}

// --- Mario Golf's scripts (mariogolf64), as the D plugin's mariogolf.d did it ---

std::map<std::string, std::string> scriptsOf(const std::string& game, const std::string& config)
{
    std::map<std::string, std::string> files;
    for (auto& entry : std::filesystem::directory_iterator(std::filesystem::path(GAME_MODS_DATA) / game))
    {
        if (!entry.is_regular_file())
            continue; // (its tests and assets folders)
        std::ifstream in(entry.path(), std::ios::binary);
        std::string name = entry.path().filename().string();
        files[name == "init.lua" ? game + ".lua" : name] = std::string(std::istreambuf_iterator<char>(in), {});
    }
    for (auto& entry : std::filesystem::directory_iterator(std::filesystem::path(GAME_MODS_DATA) / "lib"))
    {
        std::ifstream in(entry.path(), std::ios::binary);
        files["rmg." + entry.path().filename().string()] = std::string(std::istreambuf_iterator<char>(in), {});
    }
    files["config.txt"] = config;
    return files;
}

void setRam8(uint32_t addr, uint8_t v) { g_Rdram[(addr & 0x7FFFFF) ^ 3] = v; }
void setRamString(uint32_t addr, const std::string& text)
{
    for (size_t i = 0; i <= text.size(); ++i)
        setRam8(addr + static_cast<uint32_t>(i), i < text.size() ? static_cast<uint8_t>(text[i]) : 0);
}
std::string ramString(uint32_t addr)
{
    std::string text;
    for (uint8_t c; (c = g_Rdram[(addr++ & 0x7FFFFF) ^ 3]) != 0;)
        text += static_cast<char>(c);
    return text;
}
uint32_t gpr32(int i) { return static_cast<uint32_t>(g_Gpr[i]); }

const char* const MG_ALL = "percentages = true\nexpand_meet_area = true\nimprove_maple = true\nauto_swing = true\n"
                           "imperfect_cpu_meet_area = true\n";
const char* const MG_MD5 = "903E6929666531D72D05D1E4C522E305";

// A ROM's addresses, as the scripts' layout has them
struct MgLayout
{
    uint32_t g_Clubs, g_Players, g_CurrentShot, g_HoleSetup, f_ChosenPowerFill, lieText, lieTextDone, lieTextDraw,
        impact, impactInstruction, impactRegister;
    std::vector<uint32_t> shotDistance;
};
const MgLayout MG_US = {0x800BB258, 0x801B71D0, 0x800FBE48, 0x800BA9D8, 0x80224B24, 0x8008B908, 0x8008B910,
                        0x8008B934, 0x8020AB78, 0x8C42BE88, 2, {0x8008B9BC, 0x8008B9E4}};
const MgLayout MG_DECOMP = {0x800BC258, 0x801B81D0, 0x800FCE48, 0x800BB9D8, 0x80225B24, 0x8008C908, 0x8008C910,
                            0x8008C934, 0x8020BB78, 0x8C43BE88, 3, {0x8008C9BC, 0x8008C9E4, 0x8008CA00}};

uint32_t clubAddr(const MgLayout& l, int i) { return l.g_Clubs + 0xC + i * 0x34; }

// The decomp's plugin layout table (its include/system/plugin_layout.h), at addr
void writeLayoutTable(uint32_t addr, const MgLayout& l)
{
    std::vector<uint32_t> w = {0x4D473634, 0x504C5547, 0x494E4C41, 0x594F5554, 1, 62,
                               0x80050000, 0x80050100, 0x80050200, 0x80030000, l.g_Clubs, l.g_Players, 0x800B77F0,
                               l.g_CurrentShot, 0x801B7088, l.g_HoleSetup, l.f_ChosenPowerFill, 0x80225928, 0x80225A9C,
                               l.lieText, l.lieTextDone, l.lieTextDraw, l.impact, l.impactInstruction, l.impactRegister,
                               static_cast<uint32_t>(l.shotDistance.size())};
    for (size_t i = 0; i < 4; ++i)
        w.push_back(i < l.shotDistance.size() ? l.shotDistance[i] : 0);
    w.resize(62, 0);
    for (size_t i = 0; i < w.size(); ++i)
        setRam32(addr + static_cast<uint32_t>(4 * i), w[i]);
    setRamString(addr + 30 * 4, "test build");
}

// Each feature, as mariogolf.d's does it, at a layout's addresses
void checkMarioGolfFeatures(const MgLayout& l)
{
    // percentages: the lie's percentages, with a format of its own until sprintf returned
    const uint32_t format = 0x80200000;
    auto lie = [&](uint32_t clubType, bool rain, uint32_t a2, uint32_t a3) {
        setRam32(l.g_CurrentShot + 0x10, clubType);
        setRam32(l.g_HoleSetup + 0x20, rain ? 1 : 0);
        setRamString(format, "%3d-%3d");
        g_Gpr[5] = static_cast<int32_t>(format);
        g_Gpr[6] = a2;
        g_Gpr[7] = a3;
        execute(l.lieText);
        uint32_t shown = gpr32(6);
        CHECK_EQ(ramString(format), std::string("%3d%%"));
        CHECK(hookOn(M64HOOK_EXECUTE, l.lieTextDone));
        execute(l.lieTextDone);
        CHECK_EQ(ramString(format), std::string("%3d-%3d"));
        return shown;
    };
    CHECK_EQ(lie(1, false, 80, 100), 95u);  // 0.25 * 80 + 0.75 * 100
    CHECK_EQ(lie(1, true, 80, 100), 90u);   // x 0.95 = 90.25
    CHECK_EQ(lie(1, false, 81, 100), 95u);  // 95.25
    CHECK_EQ(lie(1, false, 82, 100), 96u);  // 95.5: half away from zero
    CHECK_EQ(lie(0xD, true, 80, 100), 80u); // a putt in the rain
    CHECK_EQ(lie(0xD, false, 10, 20), 100u);
    CHECK(!hookOn(M64HOOK_EXECUTE, l.lieTextDone));

    g_Gpr[5] = 100;
    execute(l.lieTextDraw);
    CHECK_EQ(gpr32(5), 115u);

    for (uint32_t at : l.shotDistance)
    {
        setRam32(l.f_ChosenPowerFill, 20);
        g_Gpr[2] = 300;
        execute(at);
        CHECK_EQ(gpr32(2), 200u);
        g_Gpr[2] = 0x10000000; // (x 32: cut to 32 bits, as the D plugin's uint did)
        setRam32(l.f_ChosenPowerFill, 32);
        execute(at);
        CHECK_EQ(gpr32(2), 0u);
        setRam32(l.f_ChosenPowerFill, 0);
        g_Gpr[2] = 300;
        execute(at);
        CHECK_EQ(gpr32(2), 300u);
    }

    // expand_meet_area: every club's meet area halfway to the same size
    int wrong = 0;
    for (int i = 0; i < 192; ++i)
    {
        uint16_t v = static_cast<uint16_t>(i * 3);
        readHook(&v, clubAddr(l, i) + 8);
        wrong += v != i * 3 / 2 + 59;
    }
    CHECK_EQ(wrong, 0);

    // improve_maple: Maple's clubs (28 to 41) 8% further and 12.5% faster
    for (int i = 26; i < 44; ++i)
    {
        bool maple = i >= 28 && i <= 41;
        uint16_t distance = 230;
        uint32_t power = 1001, normal = 2001;
        readHook(&distance, clubAddr(l, i));
        readHook(&power, clubAddr(l, i) + 0xC);
        readHook(&normal, clubAddr(l, i) + 0x10);
        CHECK_EQ(distance, static_cast<uint16_t>(maple ? 248 : 230)); // 248.4
        CHECK_EQ(power, maple ? 1126u : 1001u);                       // 1126.125
        CHECK_EQ(normal, maple ? 2251u : 2001u);                      // 2251.125
    }

    // auto_swing and imperfect_cpu_meet_area: the impact near the perfect one
    const uint32_t cursor = l.g_CurrentShot + 0x40, gauge = l.g_CurrentShot + 0x08;
    auto impacts = [&](bool cpu, uint32_t start, uint8_t player, int count) {
        std::map<int, int> frames;
        setRam8(l.g_CurrentShot + 0x2F, player);
        setRam8(l.g_Players + 0x1C + 0 * 0xB8 + 2, cpu ? 1 : 0);
        int mismatched = 0;
        for (int i = 0; i < count; ++i)
        {
            setRam32(cursor, start);
            setRam32(gauge, 0);
            g_Gpr[l.impactRegister] = start;
            execute(l.impact);
            uint32_t frame = ram32(cursor);
            if (frame != start)
                mismatched += ram32(gauge) != frame || gpr32(l.impactRegister) != frame;
            frames[static_cast<int>(frame)]++;
        }
        CHECK_EQ(mismatched, 0);
        return frames;
    };
    setRam32(l.impact, l.impactInstruction);
    auto human = impacts(false, 69, 0, 4000);
    std::printf("   auto_swing at 60: %d of 4000, 59/61: %d, 58/62: %d, others: %d\n", human[60], human[59] + human[61],
                human[58] + human[62], 4000 - human[60] - human[59] - human[61] - human[58] - human[62]);
    CHECK(human[60] > 1800 && human[60] < 2160); // 49.5%
    CHECK(human[59] + human[61] > 1680 && human[59] + human[61] < 2000); // 46%
    CHECK(human.begin()->first >= 56 && human.rbegin()->first <= 64);
    CHECK_EQ(impacts(false, 30, 0, 10)[30], 10); // (pressed: the game's own impact)
    auto cpu = impacts(true, 30, 0, 4000);
    std::printf("   imperfect_cpu_meet_area at 60: %d of 4000, 59/61: %d\n", cpu[60], cpu[59] + cpu[61]);
    CHECK(cpu[60] > 2580 && cpu[60] < 2880); // 68.3%
    CHECK(cpu.begin()->first >= 57 && cpu.rbegin()->first <= 63);
    CHECK_EQ(impacts(true, 30, 4, 10)[30], 10); // (no player 4)
    setRam32(l.impact, 0);                      // another overlay
    CHECK_EQ(impacts(false, 69, 0, 10)[69], 10);
    CHECK_EQ(impacts(true, 30, 0, 10)[30], 10);
}

// Microseconds a frame's snapshot (NetplaySaveState) and hash take
void timeSnapshots(const char* what)
{
    const void* data = nullptr;
    uint32_t size = 0;
    StateSave(&data, &size);
    auto start = std::chrono::steady_clock::now();
    const int N = 2000;
    for (int i = 0; i < N; ++i)
    {
        NetplaySaveState(i);
        NetplayDropState(i);
    }
    auto saved = std::chrono::steady_clock::now();
    uint64_t hash = 0;
    for (int i = 0; i < N; ++i)
        hash ^= NetplayStateHash();
    auto hashed = std::chrono::steady_clock::now();
    auto us = [&](auto a, auto b) { return std::chrono::duration<double, std::micro>(b - a).count() / N; };
    std::printf("   %s: %u bytes, snapshot %.1f us, hash %.1f us (%llx)\n", what, size, us(start, saved),
                us(saved, hashed), static_cast<unsigned long long>(hash & 0xF));
}

void testMarioGolf()
{
    if (!realMods("Mario Golf's scripts"))
        return;
    section("Mario Golf: the original US ROM");
    startGame("MARIOGOLF64", scriptsOf("mariogolf64", MG_ALL), true, MG_MD5);
    CHECK(messagesWith("E:").empty());
    CHECK(messagesWith("W:").empty());
    CHECK(!messagesWith("Mario Golf (U)").empty());
    CHECK(hookOn(M64HOOK_EXECUTE, MG_US.lieText));
    CHECK(hookOn(M64HOOK_EXECUTE, MG_US.impact));
    CHECK(!hookOn(M64HOOK_EXECUTE, 0x80025C00)); // (no layout to look for)
    CHECK(hookOn(M64HOOK_READ, clubAddr(MG_US, 191) + 8));
    checkMarioGolfFeatures(MG_US);
    Frame();
    timeSnapshots("US, every feature");
    // the restored format is part of the state: rollback in the middle of the HUD's sprintf brings it back
    setRamString(0x80200000, "%3d-%3d");
    g_Gpr[5] = 0x80200000;
    execute(MG_US.lieText);
    NetplaySaveState(1);
    execute(MG_US.lieTextDone);
    CHECK(!hookOn(M64HOOK_EXECUTE, MG_US.lieTextDone));
    NetplayLoadState(1);
    NetplayDropState(1);
    CHECK(hookOn(M64HOOK_EXECUTE, MG_US.lieTextDone));
    setRamString(0x80200000, "%3d%%");
    execute(MG_US.lieTextDone);
    CHECK_EQ(ramString(0x80200000), std::string("%3d-%3d"));
    if (g_Failures)
        printMessages();

    section("Mario Golf: features off");
    startGame("MARIOGOLF64", scriptsOf("mariogolf64", "percentages = true\n"), true, MG_MD5);
    CHECK(messagesWith("E:").empty());
    CHECK(hookOn(M64HOOK_EXECUTE, MG_US.lieText));
    CHECK(!hookOn(M64HOOK_EXECUTE, MG_US.impact));
    CHECK(!hookOn(M64HOOK_READ, clubAddr(MG_US, 0) + 8));
    uint16_t meet = 100;
    readHook(&meet, clubAddr(MG_US, 0) + 8);
    CHECK_EQ(meet, (uint16_t)100);
    Frame();
    timeSnapshots("US, percentages");

    section("Mario Golf: a build of the decomp");
    const char* md5 = "0123456789ABCDEF0123456789ABCDEF";
    startGame("MARIOGOLF64", scriptsOf("mariogolf64", MG_ALL), true, md5);
    CHECK(messagesWith("E:").empty());
    CHECK(hookOn(M64HOOK_EXECUTE, 0x80025C00));
    CHECK(!hookOn(M64HOOK_EXECUTE, MG_DECOMP.lieText));
    Frame(); // (searched on the first frame: no table yet)
    CHECK(!messagesWith("no plugin layout table").empty());
    writeLayoutTable(0x80300000, MG_DECOMP);
    Frame();
    CHECK(!hookOn(M64HOOK_EXECUTE, MG_DECOMP.lieText));
    execute(0x80025C00); // the game starts
    CHECK(!messagesWith("built from the decomp (test build)").empty());
    CHECK(hookOn(M64HOOK_EXECUTE, MG_DECOMP.lieText));
    CHECK(hookOn(M64HOOK_EXECUTE, MG_DECOMP.shotDistance[2]));
    CHECK(!hookOn(M64HOOK_EXECUTE, MG_US.lieText));
    checkMarioGolfFeatures(MG_DECOMP);
    g_Messages.clear();
    execute(0x80025C00); // (again, as after a reset: started already)
    CHECK(messagesWith("Mario Golf").empty());
    Frame();
    timeSnapshots("decomp, every feature (dynamic hooks)");

    // a save state has the layout and the features' hooks
    const void* data = nullptr;
    uint32_t size = 0;
    StateSave(&data, &size);
    CHECK(size > 0);
    std::vector<uint8_t> saved(static_cast<const uint8_t*>(data), static_cast<const uint8_t*>(data) + size);
    startGame("MARIOGOLF64", scriptsOf("mariogolf64", MG_ALL), true, md5);
    CHECK(!hookOn(M64HOOK_EXECUTE, MG_DECOMP.lieText));
    StateLoad(saved.data(), size);
    CHECK(messagesWith("W:").empty());
    CHECK(hookOn(M64HOOK_EXECUTE, MG_DECOMP.lieText));
    CHECK(hookOn(M64HOOK_READ, clubAddr(MG_DECOMP, 5) + 8));
    checkMarioGolfFeatures(MG_DECOMP);

    // a save state made with fewer features on starts the others
    startGame("MARIOGOLF64", scriptsOf("mariogolf64", "percentages = true\n"), true, md5);
    writeLayoutTable(0x80300000, MG_DECOMP);
    execute(0x80025C00);
    CHECK(!hookOn(M64HOOK_READ, clubAddr(MG_DECOMP, 5) + 8));
    StateSave(&data, &size);
    CHECK(size > 0);
    saved.assign(static_cast<const uint8_t*>(data), static_cast<const uint8_t*>(data) + size);
    startGame("MARIOGOLF64", scriptsOf("mariogolf64", MG_ALL), true, md5);
    StateLoad(saved.data(), size);
    CHECK(hookOn(M64HOOK_READ, clubAddr(MG_DECOMP, 5) + 8));
    CHECK(hookOn(M64HOOK_EXECUTE, MG_DECOMP.impact));
    checkMarioGolfFeatures(MG_DECOMP);

    // a save state without the scripts' data (made without them), after the entry point: found in RDRAM
    startGame("MARIOGOLF64", scriptsOf("mariogolf64", MG_ALL), true, md5);
    writeLayoutTable(0x80300000, MG_DECOMP);
    StateLoad(nullptr, 0);
    CHECK(hookOn(M64HOOK_EXECUTE, MG_DECOMP.lieText));
    checkMarioGolfFeatures(MG_DECOMP);
    if (g_Failures)
        printMessages();
}

// --- Packages: manifests, assets, and save states from an earlier version of the scripts ---

std::string readText(const std::filesystem::path& path)
{
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
}

std::string manifestError(const std::string& text)
{
    Manifest m;
    std::string error;
    return ReadManifest(text, m, error) ? "" : error;
}

void testManifestServer()
{
    section("manifest: a server");
    const std::string base = "return {api = 1, name = 'S', games = {{name = 'X'}}, settings = {"
                             "{id = 'url', type = 'text', default = 'ws://a/'}, {id = 'n', type = 'number', min = 0, max = 1}}";
    Manifest manifest;
    std::string error;
    CHECK(ReadManifest(base + ", server = 'url'}", manifest, error));
    CHECK_EQ(manifest.server, std::string("url"));
    CHECK(!ReadManifest(base + ", server = 'n'}", manifest, error));
    CHECK(contains(error, "manifest.server: n isn't one of its text settings"));
    CHECK(!ReadManifest(base + ", server = 'none'}", manifest, error));
    // the game's server: the setting's value (the host's: every machine has it)
    Package package;
    package.manifests = {{"s", base + ", server = 'url'}"}};
    Game game;
    CHECK(GameOfPackage(package, {}, game, error));
    CHECK_EQ(game.server, std::string("ws://a/"));
    Setting other;
    other.type = Setting::Type::Text;
    other.text = "ws://b/";
    package.settings["s/url"] = other;
    CHECK(GameOfPackage(package, {}, game, error));
    CHECK_EQ(game.server, std::string("ws://b/"));
    package.manifests = {{"s", base + "}"}};
    CHECK(GameOfPackage(package, {}, game, error));
    CHECK(game.server.empty());
    // a feature's address: only while the feature is on
    package.settings.clear();
    package.manifests = {{"s", "return {api = 1, name = 'S', games = {{name = 'X'}}, features = {{id = 'connect', settings = {"
                       "{id = 'url', type = 'text', default = 'ws://a/'}}}}, server = 'url'}"}};
    CHECK(GameOfPackage(package, {}, game, error));
    CHECK(game.server.empty());
    Setting on;
    on.type = Setting::Type::Bool;
    on.on = true;
    package.settings["s/connect"] = on;
    CHECK(GameOfPackage(package, {}, game, error));
    CHECK_EQ(game.server, std::string("ws://a/"));
    // one server: a second package's whose is on doesn't talk to it
    package.manifests.push_back({"t", base + ", server = 'url'}"});
    std::vector<std::string> warnings;
    CHECK(GameOfPackage(package, {}, game, error, &warnings));
    CHECK_EQ(game.server, std::string("ws://a/"));
    CHECK(warnings.size() == 1 && contains(warnings[0], "t doesn't talk to its server"));

    // named servers: each a text setting; a name is the game's, the first package's
    CHECK(ReadManifest(base + ", servers = {ai = 'url', log = 'url'}}", manifest, error));
    CHECK(manifest.servers == (std::map<std::string, std::string>{{"ai", "url"}, {"log", "url"}}));
    CHECK(!ReadManifest(base + ", servers = {ai = 'n'}}", manifest, error));
    CHECK(contains(error, "manifest.servers.ai: n isn't one of its text settings"));
    CHECK(!ReadManifest(base + ", servers = {['a-b'] = 'url'}}", manifest, error));
    CHECK(contains(error, "a server's name is letters, digits and _"));
    CHECK(!ReadManifest(base + ", servers = {'url'}}", manifest, error));
    package.settings.clear();
    package.manifests = {{"s", base + ", server = 'url', servers = {ai = 'url'}}"},
                         {"t", "return {api = 1, name = 'T', games = {{name = 'X'}}, features = {{id = 'connect', "
                               "settings = {{id = 'u', type = 'text', default = 'ws://t/'}}}}, servers = {ai = 'u', "
                               "log = 'u'}}"}};
    warnings.clear();
    CHECK(GameOfPackage(package, {}, game, error, &warnings));
    CHECK_EQ(game.server, std::string("ws://a/"));
    CHECK(game.servers == (std::map<std::string, std::string>{{"ai", "ws://a/"}, {"log", ""}})); // (t's feature: off)
    CHECK(warnings.size() == 1 && contains(warnings[0], "t doesn't talk to its server ai: s has a server of that name"));
    package.settings["t/connect"] = on;
    CHECK(GameOfPackage(package, {}, game, error));
    CHECK_EQ(game.servers["log"], std::string("ws://t/"));

    CHECK(!ReadManifest(base + ", servers = {ai = 'missing/url/decide'}}", manifest, error));
    const std::string shared = "return {api = 8, name = 'S', games = {{name = 'X'}}, "
                               "features = {{id = 'connect'}, {id = 'play'}}, "
                               "servers = {log = 'connect/url', decide = 'play/url'}, "
                               "settings = {{id = 'url', type = 'text', default = 'ws://a/'";
    CHECK(!ReadManifest(shared + ", sensitive = true}}}", manifest, error));
    package.manifests = {{"s", shared + "}}}"}};
    package.settings.clear();
    CHECK(GameOfPackage(package, {}, game, error));
    CHECK(game.servers["log"].empty() && game.servers["decide"].empty());
    package.settings["s/connect"] = on;
    CHECK(GameOfPackage(package, {}, game, error));
    CHECK_EQ(game.servers["log"], std::string("ws://a/log"));
    CHECK(game.servers["decide"].empty());
    package.settings["s/play"] = on;
    auto& address = package.settings["s/url"];
    address.type = Setting::Type::Text;
    address.text = "host:8770";
    CHECK(GameOfPackage(package, {}, game, error));
    CHECK_EQ(game.servers["log"], std::string("ws://host:8770/log"));
    CHECK_EQ(game.servers["decide"], std::string("ws://host:8770/decide"));
    address.text = "https://host/path/";
    package.settings.erase("s/connect");
    CHECK(GameOfPackage(package, {}, game, error));
    CHECK(game.servers["log"].empty());
    CHECK_EQ(game.servers["decide"], std::string("wss://host/path/decide"));
    address.text.clear();
    CHECK(GameOfPackage(package, {}, game, error));
    CHECK(game.servers["decide"].empty());

    const std::string group = "return {api=9,name='Nested',games={{name='X'}},features={{id='play',on=true},"
                              "{id='connect',children={'play'},on=true},{id='server',children={'connect'},"
                              "settings={{id='url',type='text',default='host:8770'}}}},servers={decide='play/url'},"
                              "sections={{name='Bingo',items={'server'}}}}";
    CHECK(ReadManifest(group, manifest, error));
    DefaultConfig(manifest, game);
    CHECK(game.features.empty() && !game.config.at("play").on);
    const auto merged = MergeManifests({{"s", manifest}});
    CHECK_EQ(merged.features[0].parent, std::string("s/connect"));
    CHECK_EQ(merged.features[2].children.front(), std::string("s/connect"));
    package.manifests = {{"s", group}};
    package.settings.clear();
    package.settings["s/play"] = on;
    CHECK(GameOfPackage(package, {}, game, error));
    CHECK(game.features.empty() && game.servers["decide"].empty());
    CHECK(!game.packageConfig.at("s").at("play").on && package.settings.at("s/play").on);
    package.settings["s/server"] = on;
    CHECK(GameOfPackage(package, {}, game, error));
    CHECK(game.features.size() == 3 && game.features.front() == "s.play");
    CHECK_EQ(game.servers["decide"], std::string("ws://host:8770/decide"));
    package.settings["s/connect"].on = false;
    CHECK(GameOfPackage(package, {}, game, error));
    CHECK(game.features.size() == 1 && game.servers["decide"].empty());
    for (const std::string child : {"missing", "play", "server"})
    {
        auto bad = group;
        bad.replace(bad.find("{'connect'}"), 11, "{'" + child + "'}");
        CHECK(!ReadManifest(bad, manifest, error));
    }
}

void testManifestPercent()
{
    section("manifest: percentages");
    const std::string base = "return {api = 1, name = 'P', games = {{name = 'X'}}, settings = {";
    Manifest manifest;
    std::string error;
    // (in percent in the manifest; fractions to the scripts)
    CHECK(ReadManifest(base + "{id = 'f', type = 'number', min = 0, max = 100, step = 1, default = 25, percent = true}}}",
                       manifest, error));
    CHECK(manifest.settings.size() == 1 && manifest.settings[0].percent);
    CHECK(manifest.settings[0].min == 0 && manifest.settings[0].max == 1 && manifest.settings[0].step == 0.01);
    CHECK(manifest.settings[0].value.number == 0.25);
    CHECK(!ReadManifest(base + "{id = 'f', type = 'number', min = 0, max = 100, default = 101, percent = true}}}",
                        manifest, error));
    // (min and max are optional: no limit on a side without one; the default's default is 0, or the nearest limit)
    CHECK(ReadManifest(base + "{id = 'f', type = 'number', default = 150, percent = true}}}", manifest, error));
    CHECK(std::isinf(manifest.settings[0].min) && manifest.settings[0].min < 0 && std::isinf(manifest.settings[0].max));
    CHECK(manifest.settings[0].value.number == 1.5);
    CHECK(CheckedSetting(manifest.settings[0], manifest.settings[0].value).number == 1.5);
    CHECK(ReadManifest(base + "{id = 'f', type = 'number', min = 5}}}", manifest, error));
    CHECK(manifest.settings[0].min == 5 && std::isinf(manifest.settings[0].max) && manifest.settings[0].value.number == 5);
    CHECK(!ReadManifest(base + "{id = 'f', type = 'number', min = 5, max = 1}}}", manifest, error));
    CHECK(ReadManifest(base + "{id = 'f', type = 'number', min = 0, max = 1}}}", manifest, error));
    CHECK(!manifest.settings[0].percent);
    CHECK(!ReadManifest(base + "{id = 'f', type = 'number', min = 0, max = 100, integer = true, percent = true}}}",
                        manifest, error));
    CHECK(contains(error, "a whole number can't be a percentage"));
}

void testManifestSections()
{
    section("manifest: sections and option headings");
    const std::string head = "return {api = 2, name = 'S', games = {{name = 'X'}}, features = {{id = 'a'}, {id = 'b', "
                             "settings = {{id = 'b1', type = 'toggle'}}}}, settings = {{id = 'url', type = 'text'}, "
                             "{id = 'teams', type = 'group', name = 'Teams', settings = {{id = 't1', type = 'toggle'}}}}";
    Manifest m;
    std::string error;
    CHECK(ReadManifest(head + ", sections = {{name = 'One', description = 'd', items = {'url', 'b'}}, "
                              "{name = 'Two', items = {'teams', 'a'}}}}", m, error));
    CHECK_EQ(error, std::string());
    CHECK_EQ(m.sections.size(), 2u);
    CHECK_EQ(m.sections[0].name, std::string("One"));
    CHECK_EQ(m.sections[0].description, std::string("d"));
    CHECK(m.sections[0].items == (std::vector<std::string>{"url", "b"}));
    CHECK(m.sections[1].items == (std::vector<std::string>{"teams", "a"}));
    // (a group's id is only its place: it has no value)
    Game game;
    DefaultConfig(m, game);
    CHECK(game.config.count("teams") == 0 && game.config.count("t1") == 1);
    // without sections: as before
    CHECK(ReadManifest(head + "}", m, error) && m.sections.empty());
    // each feature and package setting in one section, and only those
    CHECK(contains(manifestError(head + ", sections = {{name = 'One', items = {'url', 'b', 'teams'}}}}"),
                   "\"a\" isn't in a section"));
    CHECK(contains(manifestError(head + ", sections = {{name = 'One', items = {'url', 'b', 'teams', 'a', 'a'}}}}"),
                   "in a section already"));
    CHECK(contains(manifestError(head + ", sections = {{name = 'One', items = {'url', 'b', 'teams', 'a', 'b1'}}}}"),
                   "isn't a feature or one of the package's settings"));
    CHECK(contains(manifestError(head + ", sections = {{items = {'url', 'b', 'teams', 'a'}}}}"), ".name"));
    // a group without an id can't be placed (but is fine without sections)
    const std::string noId = "return {api = 2, name = 'S', games = {{name = 'X'}}, settings = {{type = 'group', "
                             "settings = {{id = 't1', type = 'toggle'}}}}";
    CHECK(ReadManifest(noId + "}", m, error));
    CHECK(contains(manifestError(noId + ", sections = {{name = 'One', items = {}}}}"), "needs an id"));

    // a choices setting's options under headings: one list of options, each with its heading
    CHECK(ReadManifest("return {api = 2, name = 'S', games = {{name = 'X'}}, settings = {{id = 'c', type = 'choices', "
                       "options = {'z', {name = 'H1', options = {'a', 'b'}}, {name = 'H2', options = {'c'}}}, "
                       "default = {'c', 'z'}}}}",
                       m, error));
    CHECK_EQ(error, std::string());
    CHECK(m.settings[0].options == (std::vector<std::string>{"z", "a", "b", "c"}));
    CHECK(m.settings[0].headings == (std::vector<std::string>{"", "H1", "H1", "H2"}));
    CHECK(m.settings[0].value.list == (std::vector<std::string>{"c", "z"}));
    CHECK(contains(manifestError("return {api = 2, name = 'S', games = {{name = 'X'}}, settings = {{id = 'c', "
                                 "type = 'choices', options = {{name = 'H1', options = {'a'}}, {name = 'H2', options = {'a'}}}}}}"),
                   "there twice"));
    CHECK(contains(manifestError("return {api = 2, name = 'S', games = {{name = 'X'}}, settings = {{id = 'c', "
                                 "type = 'choice', options = {{name = 'H1', options = {'a'}}}}}}"),
                   "only a choices setting's options"));
}

void testManifest()
{
    section("manifests");
    Manifest m;
    std::string error;
    CHECK(ReadManifest(R"(
return {
  api = 1,
  name = "Test",
  games = {{md5 = "00112233445566778899aabbccddeeff"}, {crc = "0123abcd-4567ef89"}, {name = "TESTGAME"}},
  requires = {"Common"},
  features = {
    {id = "A", on = true, name = "Feature A", settings = {
      {id = "ratio", type = "number", min = 0, max = 1, default = 0.25},
      {type = "group", name = "More", settings = {{id = "turns", type = "number", integer = true, min = 0, max = 50, default = 20}}},
    }},
    {id = "B", description = "Off by default"},
  },
  settings = {
    {id = "url", type = "text", host = false},
    {id = "mode", type = "choice", options = {"x", "y"}, default = "y"},
    {id = "picks", type = "choices", options = {"p", "q", "r"}, default = {"r", "p"}},
    {id = "flag", type = "toggle", default = true},
  },
}
)", m, error));
    CHECK_EQ(error, std::string());
    CHECK_EQ(m.name, std::string("Test"));
    CHECK_EQ(m.games.size(), 3u);
    CHECK(ManifestMatches(m, "00112233445566778899AABBCCDDEEFF", "", ""));
    CHECK(ManifestMatches(m, "", "0123ABCD-4567EF89", ""));
    CHECK(ManifestMatches(m, "", "", "TESTGAME"));
    CHECK(!ManifestMatches(m, "ffff", "0000-0000", "OTHER"));
    CHECK_EQ(m.required.size(), 1u);
    CHECK_EQ(m.features.size(), 2u);
    CHECK_EQ(m.features[0].name, std::string("Feature A"));
    CHECK_EQ(m.features[1].name, std::string("B"));
    CHECK(!m.settings[0].host);
    CHECK(!m.settings[0].sensitive);
    Manifest labeled;
    CHECK(ReadManifest(R"(return {api=5,name="Labels",settings={{type="group",settings={
        {id="service",type="choice",options={"a","b"},labels={"One","Two"}},
        {id="size",type="choice",options={"L","S"},show_if="service",show_values={"b"},labels_by="service",variants={{value="b",labels={"Big","Little"}}}}
    }}}})", labeled, error));
    if (!labeled.settings.empty()) {
        const auto& group = labeled.settings[0].settings;
        auto merged = MergeManifests({{"test", labeled}});
        CHECK(merged.settings[0].settings[1].labelsBy == merged.settings[0].settings[0].id);
        CHECK(merged.settings[0].settings[1].showIf == merged.settings[0].settings[0].id);
        CHECK(group[1].showValues[0] == "b");
        CHECK(group[0].labels[1] == "Two" && group[0].value.text == "a");
        CHECK(group[1].variants.at("b")[0] == "Big" && group[1].value.text == "L");
    }
    CHECK(contains(manifestError("return {api=5,name='Bad',settings={{id='x',type='choice',options={'a'},labels={'a','b'}}}}"), "labels"));
    CHECK(contains(manifestError("return {api=5,name='Bad',settings={{id='x',type='choice',options={'a'},labels_by='y'}}}"), "labels_by"));
    CHECK(contains(manifestError("return {api=5,name='Bad',settings={{id='x',type='toggle',show_if='missing'}}}"), "show_if"));
    Manifest privateFields;
    CHECK(ReadManifest(R"(return {api = 5, name = "Private", settings = {
        {id = "key", type = "text", sensitive = true, host = false},
        {id = "address", type = "text", sensitive = true}
    }})", privateFields, error));
    CHECK(privateFields.settings[0].sensitive && !privateFields.settings[0].host);
    CHECK(privateFields.settings[1].sensitive && privateFields.settings[1].host);
    CHECK(contains(manifestError("return {api=5,name='Bad',settings={{id='x',type='toggle',sensitive=true}}}"), "sensitive"));
    CHECK(contains(manifestError("return {api=5,name='Bad',settings={{id='x',type='text',sensitive=1}}}"), "sensitive"));
    CHECK(m.settings[1].host);

    Game game;
    DefaultConfig(m, game);
    CHECK(game.features == std::vector<std::string>{"A"});
    CHECK(game.config["A"].on);
    CHECK(!game.config["B"].on);
    CHECK(game.config["ratio"].type == Setting::Type::Number && game.config["ratio"].number == 0.25);
    CHECK(game.config["turns"].type == Setting::Type::Integer && game.config["turns"].number == 20);
    CHECK(game.config["url"].type == Setting::Type::Text && game.config["url"].text.empty());
    CHECK_EQ(game.config["mode"].text, std::string("y"));
    CHECK(game.config["picks"].list == (std::vector<std::string>{"r", "p"}));
    CHECK(game.config["flag"].on);

    // what isn't a manifest
    CHECK(contains(manifestError("return 5"), "not a table"));
    CHECK(contains(manifestError("return {games = {{md5 = \"a\"}}}"), "manifest.name"));
    // the Game Mods API it needs: a whole number, 1 or more
    CHECK(contains(manifestError("return {name = \"x\"}"), "manifest.api"));
    CHECK(contains(manifestError("return {api = 0, name = \"x\"}"), "manifest.api"));
    CHECK(contains(manifestError("return {api = 1.5, name = \"x\"}"), "manifest.api"));
    CHECK(contains(manifestError("return {api = '1', name = \"x\"}"), "manifest.api"));
    CHECK(ReadManifest("return {api = 7, name = \"x\"}", m, error) && m.api == 7);
    // (no games: a library, which matches no game)
    CHECK(ReadManifest("return {api = 1, name = \"lib\"}", m, error));
    CHECK(m.games.empty() && !ManifestMatches(m, "00112233445566778899AABBCCDDEEFF", "0123ABCD-4567EF89", "TESTGAME"));
    CHECK(contains(manifestError("return {api = 1, name = \"x\", games = {{md5 = \"a\", crc = \"b\"}}}"), "one of md5"));
    CHECK(contains(manifestError("return {api = 1, name = \"x\", games = {{name = \"G\"}}, features = {{id = \"A\"}, {id = \"A\"}}}"),
                   "used twice"));
    CHECK(contains(manifestError("return {api = 1, name = \"x\", games = {{name = \"G\"}}, settings = {{id = \"n\", type = \"number\", min = 2, max = 1}}}"),
                   "min <= max"));
    CHECK(contains(manifestError("return {api = 1, name = \"x\", games = {{name = \"G\"}}, settings = {{id = \"c\", type = \"choice\", "
                                 "options = {\"a\"}, default = \"b\"}}}"),
                   "not one of the options"));
    CHECK(contains(manifestError("return {api = 1, name = \"x\", games = {{name = \"G\"}}, settings = {{id = \"t\", type = \"slider\"}}}"),
                   "isn't a type"));
    CHECK(contains(manifestError("while true do end"), "too long"));
    CHECK(!manifestError("local t = {} for i = 1, 1e8 do t[i] = i end return t").empty()); // (memory or time)
    CHECK(!manifestError("return {api = 1, name = string.rep('x', 3), games = {{name = 'G'}}}").empty()); // (no libraries)
    CHECK(!manifestError("return {api = 1, name = \"x\", games = {{name = \"G\"}}, features = {{id = \"9a\"}}}").empty());

    // Mario Golf's
    if (!realMods("Mario Golf's manifest"))
        return;
    CHECK(ReadManifest(readText(std::filesystem::path(GAME_MODS_DATA) / "mariogolf64" / "manifest.lua"), m, error));
    CHECK_EQ(error, std::string());
    CHECK(ManifestMatches(m, "903e6929666531d72d05d1e4c522e305", "", ""));
    CHECK(ManifestMatches(m, "", "", "MarioGolf64"));
    DefaultConfig(m, game);
    CHECK(game.features == std::vector<std::string>{"percentages"});
    CHECK_EQ(m.features.size(), 5u);
    // (every package's manifest reads: each feature and setting in one of its sections, if it has any)
    for (const auto& entry : std::filesystem::directory_iterator(GAME_MODS_DATA))
    {
        const std::filesystem::path path = entry.path() / "manifest.lua";
        if (std::filesystem::exists(path) && !ReadManifest(readText(path), m, error))
            CHECK_EQ(entry.path().filename().string() + ": " + error, std::string());
    }
}

const char* const ASSETS_MODULE = R"(
local shared = require "shared"
local M = {}
function M.setup()
  local bytes = asset("tex.bin")
  mem.write_bytes(0x80300001, bytes)
  log.info("asset " .. #bytes)
  local ok, e = pcall(asset, "missing.bin")
  log.info("missing: " .. tostring(e))
  ok, e = pcall(mem.write_bytes, 0x807FFFFF, "ab")
  log.info("past the end: " .. tostring(ok))
  -- a required package's module gets its own package's asset of the same name; this one can name it
  log.info("shared's: " .. #shared.texture() .. " " .. #asset("shared/tex.bin") .. " " .. #asset("shared/only.bin"))
  ok, e = pcall(asset, "only.bin")
  log.info("not ours: " .. tostring(ok))
end
return M
)";

const char* const ASSETS_SHARED = R"(
local M = {}
function M.texture() return asset("tex.bin") end
return M
)";

void testAssets()
{
    section("assets");
    Emulator emulator{};
    emulator.setHook = fakeSetHook;
    emulator.pc = fakePc;
    emulator.jump = fakeJump;
    emulator.gpr = g_Gpr;
    emulator.fpr = reinterpret_cast<uint8_t*>(g_Fpr);
    emulator.rdram = g_Rdram.data();
    emulator.rdramSize = static_cast<uint32_t>(g_Rdram.size());
    emulator.message = fakeMessage;
    g_Messages.clear();
    std::fill(g_Rdram.begin(), g_Rdram.end(), 0);
    Game game;
    gameOf({{"config.txt", "Assets = true"}, {"Assets.lua", ASSETS_MODULE}, {"shared.lua", ASSETS_SHARED}}, game);
    // (as RMG-Core makes it: each package's assets under its folder's name, and each module's package)
    game.assets["game/tex.bin"] = std::string("\x01\x02\x03\x04\x05", 5);
    game.assets["shared/tex.bin"] = std::string("\x09\x09", 2);
    game.assets["shared/only.bin"] = std::string("\x07", 1);
    game.packages = {{"Assets", "game"}, {"shared", "shared"}};
    game.seed = 1;
    Start(emulator, game);
    CHECK(!messagesWith("asset 5").empty());
    CHECK(contains(messagesWith("missing:"), "game has no asset missing.bin"));
    CHECK(!messagesWith("past the end: false").empty());
    CHECK(!messagesWith("shared's: 2 2 1").empty());
    CHECK(!messagesWith("not ours: false").empty());
    // (RDRAM is 32-bit words in the host's order: byte a is at a ^ 3)
    for (uint32_t i = 0; i < 5; ++i)
        CHECK_EQ(g_Rdram[(0x300001 + i) ^ 3], static_cast<uint8_t>(i + 1));
    CHECK_EQ(g_Rdram[0x300000 ^ 3], 0);
    CHECK_EQ(g_Rdram[0x300006 ^ 3], 0);
    if (g_Failures)
        printMessages();
    Stop();
}

// A save state made with an earlier version of a module (V1), loaded with a later one (V2)
const char* const MERGE_V1 = R"(
local M = {}
local S = state {count = 0, mode = "a", nested = {x = 1, y = 2}, list = {}, removed = 1, map = {}}
function M.setup() on_exec(0x80001000, M.tick) end
function M.tick()
  S.count = S.count + 1
  S.mode = "b"
  S.nested.x = 10
  S.list[#S.list + 1] = 7
  S.map.k = "v"
  S.later = 5
  on_exec_once(0x80009000, M.later_hook)
end
function M.later_hook() end
return M
)";

const char* const MERGE_V2 = R"(
local M = {}
local S = state {count = 0, mode = 1, nested = {x = 1, z = 3}, list = {1, 2, 3}, added = "new", map = {}}
function M.setup() end
function M.on_state_loaded(restored)
  log.info(string.format("merged %s %d %s %d %s %d %s %s %s %s %s", tostring(restored), S.count, tostring(S.mode),
    S.nested.x, tostring(S.nested.y), S.nested.z, #S.list .. ":" .. S.list[1], S.added, tostring(S.removed),
    tostring(S.map.k), tostring(S.later)))
  log.info("gone: " .. tostring(state_of("Gone")))
end
return M
)";

void testStateMerge()
{
    section("save states from an earlier version");
    startGame("T_MERGE", {{"config.txt", "Merge = true\nGone = true"}, {"Merge.lua", MERGE_V1},
                          {"Gone.lua", "local S = state {g = 1} return {}"}});
    execute(0x80001000);
    Frame();
    const void* data = nullptr;
    uint32_t size = 0;
    StateSave(&data, &size);
    std::vector<uint8_t> saved(static_cast<const uint8_t*>(data), static_cast<const uint8_t*>(data) + size);

    startGame("T_MERGE", {{"config.txt", "Merge = true"}, {"Merge.lua", MERGE_V2}});
    StateLoad(saved.data(), static_cast<uint32_t>(saved.size()));
    // count from the save; mode's type changed (the new default); nested merged (x saved, y kept, z new); the list the
    // saved one; added new; a field the new version doesn't declare (removed, later: it may start as nil) kept
    CHECK(!messagesWith("merged true 1 1 10 2 3 1:7 new 1 v 5").empty());
    CHECK(!messagesWith("gone: nil").empty());
    CHECK(!messagesWith("these scripts don't have").empty()); // (the on_exec_once's handler is gone: dropped)
    if (g_Failures)
        printMessages();
    Stop();
}

} // namespace

// --- The standard library (the mods repository's lib): rmg.random and rmg.json ---

const char* const LIB_MODULE = R"(
local rr = require "rmg.random"
local json = require "rmg.json"
local M = {}
local S = state {}

local function permutationOf(t, n)
  local seen = {}
  for _, v in ipairs(t) do
    if v < 1 or v > n or seen[v] then return false end
    seen[v] = true
  end
  return #t == n
end

local function moves(t)
  local most = 0
  for i, v in ipairs(t) do most = math.max(most, math.abs(i - v)) end
  return most
end

function M.setup()
  -- weighted: the odds of the weights, keys in sorted order
  local counts = {a = 0, b = 0}
  for i = 1, 8000 do
    local k = rr.weighted({a = 1, b = 3})
    counts[k] = counts[k] + 1
  end
  assert(counts.a > 1800 and counts.a < 2200, "weighted a " .. counts.a)
  assert(rr.weighted({x = 5}) == "x")
  local n = {[2] = 0, [10] = 0}
  for i = 1, 1000 do
    local k = rr.weighted({[2] = 1, [10] = 0})
    n[k] = n[k] + 1
  end
  assert(n[2] == 1000 and n[10] == 0, "a weight of 0 is never picked")

  -- shuffle: a permutation, every order about as likely (3 elements: 6 orders)
  local orders = {}
  for i = 1, 3000 do
    local t = rr.shuffle({1, 2, 3})
    assert(permutationOf(t, 3))
    local key = table.concat(t)
    orders[key] = (orders[key] or 0) + 1
  end
  local kinds = 0
  for _, c in pairs(orders) do
    kinds = kinds + 1
    assert(c > 400 and c < 600, "shuffle order " .. c)
  end
  assert(kinds == 6)

  -- distance shuffles: every element at most d places away (the uniform one, under 50 elements, starts over at a dead
  -- end, as D's did: with a small d on many elements that takes long, so it's used with d = (n - 1) / 2, as streams do)
  for _, case in ipairs({{2, {0, 1}}, {5, {0, 1, 2, 4}}, {10, {1, 2, 5, 9}}, {49, {24, 48}}, {50, {1, 2, 5, 24}},
                         {120, {1, 3, 59}}}) do
    local size = case[1]
    for _, d in ipairs(case[2]) do
      for i = 1, 6 do
        local t = {}
        for k = 1, size do t[k] = k end
        rr.distance_shuffle(t, d)
        assert(permutationOf(t, size), "distance shuffle: not a permutation")
        assert(moves(t) <= d, "distance shuffle of " .. size .. " by " .. d .. " moved " .. moves(t))
      end
    end
  end
  -- the uniform one: 4 elements, 1 place: the 5 orders it can make, equally likely
  orders = {}
  for i = 1, 3000 do
    local key = table.concat(rr.distance_shuffle_uniform({1, 2, 3, 4}, 1))
    orders[key] = (orders[key] or 0) + 1
  end
  kinds = 0
  for _, c in pairs(orders) do
    kinds = kinds + 1
    assert(c > 480 and c < 720, "uniform distance shuffle order " .. c)
  end
  assert(kinds == 5, "uniform distance shuffle orders " .. kinds)
  -- the fast one moves elements too (not only full shuffles or none)
  local t = {}
  for k = 1, 100 do t[k] = k end
  rr.distance_shuffle_fast(t, 3)
  assert(permutationOf(t, 100) and moves(t) <= 3 and moves(t) > 0)

  -- streams: whole cycles in order; a skipped element is taken later; plain data
  local s = rr.stream({1, 2, 3, 4, 5, 6})
  local seen = {}
  for i = 1, 18 do
    local e = rr.stream_next(s)
    seen[e] = (seen[e] or 0) + 1
    if i % 6 == 0 then
      for k = 1, 6 do assert(seen[k] == i // 6, "stream cycle " .. i) end
    end
  end
  assert(#s.cycles == 1)
  local evens = {}
  for i = 1, 3 do evens[i] = rr.stream_next(s, function(e) return e % 2 == 0 end) end
  for _, e in ipairs(evens) do assert(e % 2 == 0) end
  local rest = {}
  for i = 1, 3 do rest[rr.stream_next(s)] = true end
  assert(rest[1] and rest[3] and rest[5], "the skipped odd ones come first")
  assert(rr.stream_next(s, function(e) return e > 100 end) ~= nil) -- (none can: pred is ignored)
  S.stream = s
  assert(not rr.stream_empty(s) and rr.stream_empty(rr.stream({})))
  -- a stream of 49 (the uniform distance shuffle, as mini-game lists are): many cycles
  local list = {}
  for k = 1, 49 do list[k] = k end
  local big = rr.stream(list)
  for i = 1, 49 * 6 do rr.stream_next(big, function(e) return e % 7 ~= i % 7 end) end

  -- json
  assert(json.encode({b = 1, a = {1, 2.5, "x\n\"/"}, c = true, d = json.null}) ==
         '{"a":[1,2.5,"x\\n\\"/"],"b":1,"c":true,"d":null}', json.encode({b = 1, a = {1, 2.5, "x\n\"/"}, c = true}))
  assert(json.encode({}) == "[]" and json.encode(json.object()) == "{}")
  assert(json.encode(0.1) == "0.1" and json.encode(2.0) == "2" and json.encode(-7) == "-7")
  assert(json.decode(json.encode(1 / 3)) == 1 / 3 and json.decode(json.encode(0.1 + 0.2)) == 0.1 + 0.2)
  assert(json.encode("\1") == '"\\u0001"')
  local v = json.decode(' {"a": [1, 2.5, -3e2, "\\u00e9\\n", true, false, null], "b": {}, "c": ""} ')
  assert(v.a[1] == 1 and math.type(v.a[1]) == "integer" and v.a[2] == 2.5 and v.a[3] == -300.0)
  assert(v.a[4] == "\u{e9}\n" and v.a[5] == true and v.a[6] == false and v.a[7] == json.null and v.c == "")
  assert(#v.b == 0 and json.encode(v.b) == "[]") -- (plain data)
  local bad, why = json.decode('{"a": }')
  assert(bad == nil and why:find("value expected"), why)
  bad, why = json.decode('[1] x')
  assert(bad == nil and why:find("after the value"))
  log.info("LIB OK")
end

return M
)";

void testLibrary()
{
    if (!realMods("the standard library"))
        return;
    section("the standard library: rmg.random, rmg.json");
    std::map<std::string, std::string> files = {{"config.txt", "Lib = true\n"}, {"Lib.lua", LIB_MODULE}};
    for (auto& entry : std::filesystem::directory_iterator(std::filesystem::path(GAME_MODS_DATA) / "lib"))
        files["rmg." + entry.path().filename().string()] = readText(entry.path());
    // (a fixed seed: the uniform distance shuffle's time varies a lot with it, and this runs many in one call)
    startGame("T_LIB", files, true, "00000000000000000000000000000000", 1592590365);
    CHECK(messagesWith("E:").empty());
    CHECK(!messagesWith("LIB OK").empty());
    // (the stream in state is saved with it)
    const void* data = nullptr;
    uint32_t size = 0;
    StateSave(&data, &size);
    CHECK(size > 0);
    if (g_Failures)
        printMessages();
    Stop();
}

const char* const TESTS_MODULE = R"(
local t = require "rmg.test"
local M = {}
local R = 0x80100000
M.tests = {
  {name = "first", run = function()
    local hits = {n = 0}
    test.on_exec(0x80001000, function() hits.n = hits.n + 1 mem.set_u32(R, hits.n) end)
    test.on_read(0x80003000, "u32", function(v) return v + 1 end)
    t.wait(2)
    t.check(test.frame() == 3, "the frame: " .. test.frame())
    t.hold(1, t.PAD.A, 5, -5)
    t.wait()
    t.release(1)
    t.check(test.polls(1) == 1, "polls: " .. test.polls(1))
    t.load_state("x.st")
    t.check(mem.u32(R) == 2, "the hook ran " .. mem.u32(R) .. " times, and stayed when the state loaded")
    test.seed("rmg.test", 5)
    local a = random.int(1000000)
    test.seed("rmg.test", 5)
    t.check(random.int(1000000) == a, "reseeded")
    test.vars().first = true
    server.send("from a test")
    local sent = test.sent()
    t.check(#sent == 1 and sent[1] == "from a test" and #test.sent() == 0, "sent: " .. #sent)
    test.message("hi")
    t.wait()
    t.check(test.vars().got == "hi", "the message")
    t.screenshot("done")
  end},
  {name = "second", config = {example = true}, run = function()
    t.check(test.frame() == 1 and not test.vars().first, "expected a fresh driver")
    t.fail("on purpose")
  end},
  {name = "third", run = function() t.wait(100) end, frames = 10},
  {name = "skipped", run = function() end},
}
function M.setup() on_message(M.got) end
function M.got(text) test.vars().got = text end
return M
)";

// Test mode: a package's tests run on a coroutine of their own, across frames, with hooks that aren't saved
void testTestMode()
{
    if (!realMods("test mode (rmg.test)"))
        return;
    section("test mode");
    std::map<std::string, std::string> files = {{"t_tests.lua", TESTS_MODULE}};
    for (auto& entry : std::filesystem::directory_iterator(std::filesystem::path(GAME_MODS_DATA) / "lib"))
        files["rmg." + entry.path().filename().string()] = readText(entry.path());
    Game game;
    game.romName = "T_TESTS";
    game.romMd5 = "00000000000000000000000000000000";
    gameOf(files, game);
    game.seed = 0x77;
    game.test = true;
    game.testModules = {"t_tests"};
    game.features = {"t_tests"};
    game.testNames = "fi*,second,third"; // exercise queue expansion and skip the unselected test
    g_RestartNames.clear();
    g_RestartConfig.clear();
    g_TestLog.clear();
    g_LoadPath.clear();
    g_Screenshots = g_Stops = 0;
    startGameWith(game);
    CHECK(messagesWith("E:").empty());
    const uint32_t R = 0x80100000;

    Frame(); // (1: the first test starts, and waits)
    CHECK(!g_SpeedLimiter);
    execute(0x80001000);
    CHECK_EQ(ram32(R), 1u);
    uint32_t v = 7;
    readHook(&v, 0x80003000);
    CHECK_EQ(v, 8u);
    // (a save state doesn't have the tests' hooks)
    const void* data = nullptr;
    uint32_t size = 0;
    StateSave(&data, &size);
    std::vector<uint8_t> saved(static_cast<const uint8_t*>(data), static_cast<const uint8_t*>(data) + size);
    Frame();
    Frame(); // (3: it holds A)
    unsigned int buttons = 0x10;
    Input(1, &buttons);
    CHECK_EQ(buttons, 0x0080u | (5u << 16) | (0xFBu << 24));
    buttons = 0x10;
    Input(2, &buttons);
    CHECK_EQ(buttons, 0u); // test mode suppresses physical input even on unheld ports
    Frame(); // (4: it asks for a state)
    CHECK_EQ(g_LoadPath, std::string("x.st"));
    StateLoad(saved.data(), static_cast<uint32_t>(saved.size()));
    CHECK(hookOn(M64HOOK_EXECUTE, 0x80001000));
    execute(0x80001000);
    buttons = 0x10;
    Input(1, &buttons);
    CHECK_EQ(buttons, 0u); // released, before any restart

    // Like RMG-Core, restart the scripts after Frame returns, keeping the emulator running.
    int restarts = 0;
    for (int i = 0; i < 130 && g_Stops == 0; ++i)
    {
        Frame();
        if (g_RestartNames.empty())
            continue;
        CHECK(!hookOn(M64HOOK_EXECUTE, 0x80001000)); // test.clear ran before the restart
        CHECK(!hookOn(M64HOOK_READ, 0x80003000));
        game.testNames = g_RestartNames;
        game.testConfig = g_RestartConfig;
        g_RestartNames.clear();
        g_RestartConfig.clear();
        CHECK_EQ(game.testNames, std::string(restarts == 0 ? "second,third" : "third"));
        CHECK_EQ(game.testConfig, std::string(restarts == 0 ? "example=true" : ""));
        ++restarts;
        Restart(game);
        CHECK(Running());
    }
    CHECK_EQ(restarts, 2);
    CHECK(!hookOn(M64HOOK_EXECUTE, 0x80001000)); // (the tests' hooks are gone after them)
    CHECK_EQ(g_Stops, 1);
    auto logged = [](const std::string& part) {
        for (const std::string& line : g_TestLog)
            if (contains(line, part))
                return line;
        return std::string();
    };
    CHECK(!logged("QUEUE first,second,third").empty());
    CHECK(!logged("START first").empty());
    CHECK(!logged("PASS first").empty());
    CHECK(!logged("SCREENSHOT done: shot1.png").empty());
    CHECK(contains(logged("FAIL second"), "on purpose"));
    CHECK(contains(logged("FAIL third"), "ran out of game time (11 frames)"));
    CHECK(!logged("SCREENSHOT at the failure: shot2.png").empty());
    CHECK(!logged("SCREENSHOT at the failure: shot3.png").empty());
    CHECK(logged("skipped").empty());
    CHECK(logged("ABORT").empty());
    CHECK_EQ(g_TestLog.size(), 11u); // QUEUE, three START/result/screenshot groups, DONE
    CHECK(!g_TestLog.empty() && g_TestLog.back() == "DONE");
    CHECK(g_Screenshots == 3); // (one asked for, one for each failure)
    if (g_Failures)
    {
        for (const std::string& line : g_TestLog)
            std::printf("   %s\n", line.c_str());
        printMessages();
    }
    Stop();
}

// Several packages for one game: qualified names, require from a module's own package first, config as each package
// sees it
void testSeveralPackages()
{
    section("several packages");
    Package p;
    p.manifests = {
        {"a", "return {api = 3, name = 'A', games = {{name = 'G'}}, features = {{id = 'fa', on = true}}, settings = {"
              "{id = 'x', type = 'number', integer = true, min = 0, max = 9, default = 1}}}"},
        {"b", "return {api = 3, name = 'B', games = {{name = 'G'}}, requires = {'a'}, features = {{id = 'fb', on = true}},"
              " settings = {{id = 'x', type = 'number', integer = true, min = 0, max = 9, default = 2},"
              " {id = 'y', type = 'number', integer = true, min = 0, max = 9, default = 3}}}"}};
    p.modules["a.helper"] = "return {v = 10}";
    p.modules["b.helper"] = "return {v = 20}";
    p.modules["a.util"] = "return {v = 30, x = function() return config.x end}";
    p.modules["a.fa"] = R"(
local h, u = require "helper", require "util"
local M = {}
function M.setup() on_exec(0x80001000, M.go) end
function M.go()
  mem.set_u32(0x80100000, h.v + u.v)
  mem.set_u32(0x80100004, config.x)
  mem.set_u32(0x80100008, config.y == nil and 1 or 0)
end
return M
)";
    p.modules["b.fb"] = R"(
local h, u = require "helper", require "a.util"
local M = {}
function M.setup() on_exec(0x80001000, M.go) end
function M.go()
  mem.set_u32(0x8010000C, h.v + u.v)
  mem.set_u32(0x80100010, config.x)
  mem.set_u32(0x80100014, config_of("a").x)
  local n = 0
  for _ in pairs(config) do n = n + 1 end
  mem.set_u32(0x80100018, n)
  mem.set_u32(0x8010001C, pcall(function() config.x = 5 end) and 1 or 0)
  mem.set_u32(0x80100020, config_of("none") == nil and 1 or 0)
  mem.set_u32(0x80100024, u.x())
  mem.set_u32(0x80100028, pcall(require, "util") and 1 or 0)
end
return M
)";
    for (auto& [name, text] : p.modules)
        p.packages[name] = name.substr(0, 1);
    Setting seven;
    seven.type = Setting::Type::Integer;
    seven.number = 7;
    p.settings["b/y"] = seven;

    // the manifests together: every setting by its package
    Manifest merged;
    std::string error;
    CHECK(ManifestOfPackage(p, merged, error));
    const auto infos = SettingsOf(merged);
    CHECK(infos.count("a/x") && infos.count("b/x") && infos.count("b/y") && infos.count("a/fa") && infos.count("b/fb"));
    CHECK_EQ(infos.size(), 5u);
    CHECK(merged.packageNames == (std::map<std::string, std::string>{{"a", "A"}, {"b", "B"}})); // (for the dialog's labels)

    Game game;
    CHECK(GameOfPackage(p, {}, game, error));
    CHECK(game.features == (std::vector<std::string>{"a.fa", "b.fb"}));
    CHECK_EQ(game.package, std::string("A + B"));
    CHECK_EQ(game.packageConfig["b"]["y"].number, 7.0);
    game.romName = "T_SEVERAL";
    game.romMd5 = "00000000000000000000000000000000";
    startGameWith(game);
    CHECK(messagesWith("E:").empty());
    execute(0x80001000);
    CHECK_EQ(ram32(0x80100000), 40u); // a: its own helper, its own util
    CHECK_EQ(ram32(0x80100004), 1u);  // a: its own x
    CHECK_EQ(ram32(0x80100008), 1u);  // a: no y (only b has one: config is a's own)
    CHECK_EQ(ram32(0x8010000C), 50u); // b: its own helper, and a's util by its full name
    CHECK_EQ(ram32(0x80100010), 2u);  // b: its own x
    CHECK_EQ(ram32(0x80100014), 1u);  // config_of("a")
    CHECK_EQ(ram32(0x80100018), 3u);  // pairs(config): fb, x, y (b's own)
    CHECK_EQ(ram32(0x8010001C), 0u);  // read-only
    CHECK_EQ(ram32(0x80100020), 1u);
    CHECK_EQ(ram32(0x80100024), 1u);  // a's function, called by b: a's config (the code's package, not the handler's)
    CHECK_EQ(ram32(0x80100028), 0u);  // b: another package's module by its short name isn't found
    if (g_Failures)
        printMessages();
    Stop();

    // versions: a package's own (1 if it says none), and the version a package needs of one it requires
    Manifest v;
    CHECK(ReadManifest("return {api = 3, name = 'V', version = 4, requires = {'a', {'b', version = 2}}}", v, error));
    CHECK_EQ(v.version, 4);
    CHECK(v.required == (std::vector<std::string>{"a", "b"}));
    CHECK(v.requiredVersion == (std::map<std::string, int>{{"b", 2}}));
    CHECK(ReadManifest("return {api = 3, name = 'V'}", v, error) && v.version == 1 && v.requiredVersion.empty());
    CHECK(contains(manifestError("return {api = 3, name = 'V', version = 0}"), "manifest.version"));
    CHECK(contains(manifestError("return {api = 3, name = 'V', version = 1.5}"), "manifest.version"));
    CHECK(contains(manifestError("return {api = 3, name = 'V', requires = {{'b'}}}"), "requires[1].version"));
    CHECK(contains(manifestError("return {api = 3, name = 'V', requires = {{version = 2}}}"), "requires[1][1]: not a text"));
}

// --- What a netplay host sends: the package as bytes ---

void testPackage()
{
    if (!realMods("packages as bytes (Mario Golf's)"))
        return;
    section("packages as bytes");
    Package p;
    p.manifests = {{"mariogolf64", readText(std::filesystem::path(GAME_MODS_DATA) / "mariogolf64" / "manifest.lua")}};
    // (as RMG-Core names them: the package's init.lua after its folder, its other modules "<folder>.<file>")
    for (auto& [name, text] : scriptsOf("mariogolf64", ""))
        if (name != "manifest.lua" && name.size() > 4 && name.compare(name.size() - 4, 4, ".lua") == 0)
        {
            std::string module = name.substr(0, name.size() - 4);
            if (module.compare(0, 4, "rmg.") != 0 && module != "mariogolf64")
                module = "mariogolf64." + module;
            p.modules[module] = text;
        }
    // (a required package's assets too, each package's under its folder's name)
    p.assets["mariogolf64/textures/a.bin"] = std::string("\0\1\2", 3);
    p.assets["mariogolf64/b.bin"] = std::string();
    p.assets["shared/b.bin"] = std::string("\5", 1);
    for (auto& [name, text] : p.modules)
        if (name.compare(0, 4, "rmg.") != 0)
            p.packages[name] = "mariogolf64";
    p.packages["shared"] = "shared";
    Setting on;
    on.on = true;
    p.settings["mariogolf64/auto_swing"] = on;    // a feature switched on
    Setting text;
    text.type = Setting::Type::Text;
    text.text = "x";
    p.settings["mariogolf64/percentages"] = text; // not the manifest's type: its default stays
    p.settings["mariogolf64/Unknown"] = on;       // not the manifest's: left out
    Setting list;
    list.type = Setting::Type::List;
    list.list = {"a", ""};
    p.settings["L"] = list;
    Setting number;
    number.type = Setting::Type::Number;
    number.number = -0.5;
    p.settings["N"] = number;
    Setting whole;
    whole.type = Setting::Type::Integer;
    whole.number = 12;
    p.settings["W"] = whole;

    std::vector<uint8_t> bytes = WritePackage(p);
    Package q;
    std::string error;
    CHECK(ReadPackage(bytes.data(), bytes.size(), q, error));
    CHECK(q.manifests.size() == 1 && q.manifests[0].folder == "mariogolf64" &&
          q.manifests[0].manifest == p.manifests[0].manifest);
    CHECK(q.modules == p.modules && q.assets == p.assets && q.packages == p.packages);
    CHECK_EQ(q.assets.size(), 3u);
    CHECK_EQ(q.settings.size(), p.settings.size());
    CHECK(q.settings["L"].type == Setting::Type::List && q.settings["L"].list == list.list);
    CHECK(q.settings["N"].type == Setting::Type::Number && q.settings["N"].number == -0.5);
    CHECK(q.settings["W"].type == Setting::Type::Integer && q.settings["W"].number == 12);
    CHECK(q.settings["mariogolf64/percentages"].text == "x" && q.settings["mariogolf64/auto_swing"].on);
    CHECK(WritePackage(q) == bytes); // (the same bytes)

    // a piece of it isn't one, nor is it with more after it
    int accepted = 0;
    for (size_t n = 0; n < bytes.size(); n += n < 300 ? 1 : 97)
        accepted += ReadPackage(bytes.data(), n, q, error) ? 1 : 0;
    CHECK_EQ(accepted, 0);
    CHECK(contains(error, "damaged") || contains(error, "isn't"));
    bytes.push_back(0);
    CHECK(!ReadPackage(bytes.data(), bytes.size(), q, error));
    bytes.pop_back();
    // damaged anywhere, it's refused or read, never read past its end
    for (size_t i = 0; i < bytes.size(); i += 7)
    {
        std::vector<uint8_t> damaged = bytes;
        damaged[i] ^= 0xFF;
        ReadPackage(damaged.data(), damaged.size(), q, error);
    }
    std::vector<uint8_t> setting = WritePackage(Package());
    CHECK(ReadPackage(setting.data(), setting.size(), q, error) && q.modules.empty() && q.settings.empty());
    // a whole number that isn't, and one that's no number, are damaged
    Package bad;
    whole.number = 1.5;
    bad.settings["W"] = whole;
    setting = WritePackage(bad);
    CHECK(!ReadPackage(setting.data(), setting.size(), q, error));
    number.number = std::numeric_limits<double>::infinity();
    bad.settings["W"] = number;
    setting = WritePackage(bad);
    CHECK(!ReadPackage(setting.data(), setting.size(), q, error));

    // the game it is: the manifest's defaults with the package's settings, and the features that are on
    Game game;
    CHECK(GameOfPackage(p, {}, game, error));
    CHECK_EQ(game.package, std::string("Mario Golf"));
    CHECK(game.features == (std::vector<std::string>{"mariogolf64.percentages", "mariogolf64.auto_swing"}));
    auto& golf = game.packageConfig["mariogolf64"];
    CHECK(golf["percentages"].type == Setting::Type::Bool && golf["percentages"].on);
    CHECK(golf.count("Unknown") == 0 && golf.count("L") == 0 && game.config.empty());
    CHECK(game.packageConfig["mariogolf64"]["auto_swing"].on);
    CHECK(game.modules == p.modules && game.assets == p.assets && game.packages == p.packages);
    // and it runs
    game.romName = "MARIOGOLF64";
    game.romMd5 = MG_MD5;
    game.seed = 1;
    startGameWith(game);
    CHECK(Running());
    CHECK(messagesWith("E:").empty());
    CHECK(hookOn(M64HOOK_EXECUTE, MG_US.lieText));
    CHECK(hookOn(M64HOOK_EXECUTE, MG_US.impact));
    if (g_Failures)
        printMessages();
    Stop();
    p.manifests[0].manifest = "return 5";
    CHECK(!GameOfPackage(p, {}, game, error) && contains(error, "not a table"));

    section("settings: what they can be, and each player's own");
    Manifest m;
    error.clear();
    CHECK(ReadManifest(R"(
return {
  api = 1,
  name = "S", games = {{name = "G"}},
  features = {{id = "F", on = true, settings = {{id = "n", type = "number", integer = true, min = 0, max = 10, default = 5}}}},
  settings = {
    {type = "group", name = "In a group", settings = {{id = "x", type = "number", min = -1, max = 1, default = 0.5}}},
    {id = "c", type = "choice", options = {"a", "b"}},
    {id = "cs", type = "choices", options = {"p", "q", "r"}, default = {"q"}},
    {id = "url", type = "text", host = false, default = "mine"},
    {id = "own", type = "toggle", host = false},
  },
})", m, error));
    CHECK_EQ(error, std::string());
    std::map<std::string, SettingInfo> infos = SettingsOf(m);
    CHECK_EQ(infos.size(), 7u);
    CHECK(infos["F"].type == "toggle" && infos["F"].value.on && infos["F"].host);
    CHECK(infos.count("x") && !infos["url"].host);
    auto numberOf = [](Setting::Type type, double v) {
        Setting s;
        s.type = type;
        s.number = v;
        return s;
    };
    CHECK_EQ(CheckedSetting(infos["n"], numberOf(Setting::Type::Integer, 12)).number, 10.0);
    CHECK_EQ(CheckedSetting(infos["n"], numberOf(Setting::Type::Integer, -3)).number, 0.0);
    CHECK_EQ(CheckedSetting(infos["n"], numberOf(Setting::Type::Integer, 3.6)).number, 4.0);
    CHECK_EQ(CheckedSetting(infos["n"], numberOf(Setting::Type::Number, 3)).number, 5.0); // (another type: the default)
    CHECK_EQ(CheckedSetting(infos["x"], numberOf(Setting::Type::Number, std::nan(""))).number, 0.5);
    CHECK_EQ(CheckedSetting(infos["x"], numberOf(Setting::Type::Number, -0.25)).number, -0.25);
    Setting choice;
    choice.type = Setting::Type::Text;
    choice.text = "z";
    CHECK_EQ(CheckedSetting(infos["c"], choice).text, std::string("a"));
    choice.text = "b";
    CHECK_EQ(CheckedSetting(infos["c"], choice).text, std::string("b"));
    Setting choices;
    choices.type = Setting::Type::List;
    choices.list = {"r", "zz", "p", "r"};
    CHECK(CheckedSetting(infos["cs"], choices).list == (std::vector<std::string>{"p", "r"}));
    choice.text = "anything";
    CHECK_EQ(CheckedSetting(infos["url"], choice).text, std::string("anything"));

    // the host's settings, then this computer's own ones (only those)
    Package host;
    host.manifests = {{"s", R"(return {api = 1, name = "S", games = {{name = "G"}}, features = {{id = "F", on = true}},
      settings = {{id = "h", type = "toggle"}, {id = "url", type = "text", host = false, default = "default"}}})"}};
    host.modules["s.F"] = "return {}";
    Setting yes;
    yes.on = true;
    host.settings["s/h"] = yes;
    Setting hostsUrl;
    hostsUrl.type = Setting::Type::Text;
    hostsUrl.text = "the host's";
    host.settings["s/url"] = hostsUrl; // (a host never sends it; if one did, the player's own still wins)
    std::map<std::string, Setting> local;
    Setting no;
    local["s/h"] = no; // (not the player's own: the host's stays)
    Setting myUrl = hostsUrl;
    myUrl.text = "mine";
    local["s/url"] = myUrl;
    CHECK(GameOfPackage(host, local, game, error));
    CHECK(game.packageConfig["s"]["h"].on);
    CHECK_EQ(game.packageConfig["s"]["url"].text, std::string("mine"));
    CHECK(GameOfPackage(host, {}, game, error));
    CHECK_EQ(game.packageConfig["s"]["url"].text, std::string("the host's"));

    // options go into one line of mupen64plus.cfg, separated by ;
    CHECK(contains(manifestError("return {api = 1, name = \"x\", games = {{name = \"G\"}}, settings = {{id = \"c\", type = \"choice\", "
                                 "options = {\"a;b\"}}}}"),
                   "has a ;"));
    CHECK(contains(manifestError("return {api = 1, name = \"x\", games = {{name = \"G\"}}, settings = {{id = \"c\", type = \"choices\", "
                                 "options = {\"a\", \"a\"}}}}"),
                   "twice"));
    if (g_Failures)
        printMessages();
}

// --- The Game Mods API, and installing downloaded mods ---

void writeText(const std::filesystem::path& path, const std::string& text)
{
    std::filesystem::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary) << text;
}

void testApi()
{
    section("the Game Mods API: packages that need a newer RMG");
    Package p;
    p.api = GAME_MODS_API;
    p.manifests = {{"s", "return {api = 1, name = 'S', games = {{name = 'G'}}}"}};
    p.modules["S"] = "return {}";
    std::vector<uint8_t> bytes = WritePackage(p);
    Package q;
    std::string error;
    CHECK(ReadPackage(bytes.data(), bytes.size(), q, error) && q.api == GAME_MODS_API);
    // a later API: refused, saying so (whatever follows it, which this RMG might not read)
    p.api = GAME_MODS_API + 1;
    bytes = WritePackage(p);
    CHECK(!ReadPackage(bytes.data(), bytes.size(), q, error));
    CHECK(contains(error, "newer RMG") && q.api == GAME_MODS_API + 1);
    bytes.resize(1 + std::strlen("RMG Game Mods package 3") + 4); // (the magic, after its length, and the API)
    CHECK(!ReadPackage(bytes.data(), bytes.size(), q, error) && contains(error, "newer RMG"));
}

void testUpdates()
{
    section("downloaded mods: versions and installing");
    CHECK_EQ(ReleaseNumber("r142"), 142LL);
    CHECK_EQ(ReleaseNumber("r1"), 1LL);
    CHECK_EQ(ReleaseNumber("3d7aab85"), -1LL);
    CHECK_EQ(ReleaseNumber("r"), -1LL);
    CHECK_EQ(ReleaseNumber("r12x"), -1LL);
    CHECK_EQ(ReleaseNumber(""), -1LL);
    CHECK(CompareRmgRelease("r11", "r11") == RmgReleaseStatus::Current);
    CHECK(CompareRmgRelease("r11", "r9") == RmgReleaseStatus::Current);
    CHECK(CompareRmgRelease("r9", "r11") == RmgReleaseStatus::UpdateAvailable);
    CHECK(CompareRmgRelease("dev", "r11") == RmgReleaseStatus::UpdateAvailable);
    CHECK(CompareRmgRelease("r11", "") == RmgReleaseStatus::Unknown);
    CHECK(CompareRmgRelease("r11", "r12x") == RmgReleaseStatus::Unknown);
    // a release, as GitHub's API has it (trimmed): its tag and its zip's URL
    const std::string latest = R"({
  "url": "https://api.github.com/repos/CoderTimZ/N64-Game-Mods/releases/1",
  "tag_name": "r142",
  "name": "r142 Â· 2026-12-07 Â· 3d7aab85",
  "author": {"login": "github-actions[bot]"},
  "assets": [
    {"name": "mods.json", "browser_download_url": "https://github.com/CoderTimZ/N64-Game-Mods/releases/download/r142/mods.json"},
    {"name": "N64-Game-Mods.zip", "size": 123,
     "browser_download_url": "https://github.com/CoderTimZ/N64-Game-Mods/releases/download/r142/N64-Game-Mods.zip"}
  ],
  "body": ""
})";
    std::string tag, url;
    CHECK(ReadRelease(latest, "N64-Game-Mods.zip", tag, url));
    CHECK_EQ(tag, std::string("r142"));
    CHECK_EQ(url, std::string("https://github.com/CoderTimZ/N64-Game-Mods/releases/download/r142/N64-Game-Mods.zip"));
    CHECK(!ReadRelease(latest, "N64-Game-Mods.7z", tag, url));
    CHECK(!ReadRelease(latest, "Game-Mods.zip", tag, url)); // (the whole name)
    CHECK(!ReadRelease("{\"message\": \"Not Found\"}", "N64-Game-Mods.zip", tag, url));

    std::filesystem::path root = std::filesystem::temp_directory_path() / "rmg-game-mods-tests";
    std::filesystem::remove_all(root);
    std::filesystem::path target = root / "N64GameMods";
    auto release = [&](const std::string& name, const std::string& json, bool lib = true) {
        std::filesystem::path folder = root / name;
        writeText(folder / "game" / "manifest.lua", "return {api = 1, name = 'game'}");
        if (!json.empty())
            writeText(folder / "mods.json", json);
        if (lib)
            writeText(folder / "lib" / "json.lua", "return {}");
        return folder;
    };
    ModsInfo info;
    std::string error;
    // the first install: no folder before it
    CHECK(InstallMods(release("a", R"({"version": "r5", "commit": "abc", "api": 1})"), target, info, error));
    CHECK_EQ(error, std::string());
    CHECK(info.version == "r5" && info.commit == "abc" && info.api == 1);
    CHECK(ReadModsInfo(target, info, error) && info.version == "r5");
    CHECK(!std::filesystem::exists(root / "a"));
    // a newer one replaces it whole (the old one's files are gone)
    writeText(target / "stale.lua", "");
    CHECK(InstallMods(release("b", "{\n  \"version\": \"r7\",\n  \"commit\": \"def\",\n  \"api\": 1\n}\n"), target, info,
                      error));
    CHECK(ReadModsInfo(target, info, error) && info.version == "r7" && info.commit == "def");
    CHECK(!std::filesystem::exists(target / "stale.lua") && !std::filesystem::exists(root / "N64GameMods.old"));
    // one that needs a newer RMG, or isn't a release: not installed, and the installed one stays
    std::string later = "{\"version\": \"r9\", \"commit\": \"x\", \"api\": " + std::to_string(GAME_MODS_API + 1) + "}";
    CHECK(!InstallMods(release("c", later), target, info, error));
    CHECK(contains(error, "newer RMG") && contains(error, "update RMG"));
    CHECK(!InstallMods(release("d", ""), target, info, error) && contains(error, "mods.json"));
    CHECK(!InstallMods(release("e", R"({"version": "3d7aab85", "commit": "x", "api": 1})"), target, info, error));
    CHECK(!InstallMods(release("f", R"({"version": "r9", "commit": "x", "api": 1})", false), target, info, error));
    CHECK(contains(error, "lib"));
    CHECK(ReadModsInfo(target, info, error) && info.version == "r7");
    for (const char* name : {"c", "d", "e", "f"})
        CHECK(!std::filesystem::exists(root / name));
    // an install stopped between its renames: the old one is put back
    std::filesystem::rename(target, root / "N64GameMods.old");
    RecoverMods(target);
    CHECK(ReadModsInfo(target, info, error) && info.version == "r7");
    CHECK(!ReadModsInfo(root / "none", info, error));
    // a development build (the mods' tools\sync-gamemods.ps1's): it reads, but isn't a release
    writeText(target / "mods.json", R"({"version": "dev", "commit": "abc", "api": 2})");
    CHECK(ReadModsInfo(target, info, error) && info.version == "dev" && info.api == 2);
    CHECK(ReleaseNumber(info.version) < 0);
    std::filesystem::remove_all(root);
}

int main()
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    testSerializer();
    testSandbox();
    testFreeze();
    testRandom();
    testMath();
    testHostHooks();
    testHostFloatingPoint();
    testHostRollback();
    testHostSameEverywhere();
    testHostGameCalls();
    testHostWaits();
    testHostMore();
    testHostServer();
    testSaved();
    testImages();
    testHash();
    testFeatureOff();
    testLocale();
    testTestMode();
    testHostRules();
    testMarioGolf();
    testManifest();
    testManifestServer();
    testManifestSections();
    testManifestPercent();
    testAssets();
    testStateMerge();
    testPackage();
    testSeveralPackages();
    testLibrary();
    testApi();
    testUpdates();
    Stop();
    std::printf("%d checks, %d failed", g_Checks, g_Failures);
    if (g_Skipped)
        std::printf(", %d skipped (no GAME_MODS_REPO)", g_Skipped);
    std::printf("\n");
    return g_Failures;
}

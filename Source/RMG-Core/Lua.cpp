/*
 * Rosalie's Mupen GUI - https://github.com/Rosalie241/RMG
 *  Copyright (C) 2020-2026 Rosalie Wanders <rosalie@mailbox.org>
 *
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License version 3.
 *  You should have received a copy of the GNU General Public License
 *  along with this program. If not, see <https://www.gnu.org/licenses/>.
 */

// RMG's host for Lua scripts written for BizHawk: the part of BizHawk's Lua API
// that N64 scripts use, Archipelago's connector scripts in particular
// (connector_bizhawk_generic.lua and connector_oot.lua run unchanged).
//
// A script's main chunk runs as a coroutine. Like BizHawk's N64 core,
// emu.frameadvance() waits for the next vertical interrupt, independent of
// graphics tasks. The emulation thread calls frame-end handlers, resumes the
// waiting coroutines, then calls frame-start handlers before the next VI
// interval. This works with the dynamic recompiler too. A
// write to RDRAM also invalidates the recompiled code it covers (the core's
// ExecutionInvalidateCode), in case it changed code.
//
// Paused ticks service script controls and emu.yield(), never frame waiters.
//
// Memory domains: "RDRAM" (mainmemory), "ROM" (the cartridge, as a .z64 file has
// it), cartridge "SRAM" and "System Bus". Their bytes are in the N64's (big-endian) order, as in
// BizHawk; the core keeps them as 32-bit words in host order, hence the address ^ 3.

#define CORE_INTERNAL
#include "Lua.hpp"
#include "ScriptLocale.hpp"
#include "LuaSocket.hpp"
#include "MemoryHooks.hpp"
#include "SpeedFactor.hpp"
#include "RomSettings.hpp"
#include "Emulation.hpp"
#include "RomHeader.hpp"
#include "Callback.hpp"
#include "Library.hpp"
#include "Video.hpp"

#include "m64p/Api.hpp"
#include "m64p/api/m64p_debugger.h"

#include "lua.h"
#include "lualib.h"
#include "lauxlib.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <tuple>

//
// Local Defines
//

#define L_EVENTS_KEY       "RMG.events"
#define L_PAUSED_INTERVAL  std::chrono::milliseconds(16)

// what client.getversion() says: a BizHawk version the scripts know (Archipelago's
// common.lua warns above 2.9, connector_bizhawk_generic.lua needs 2.7 or later)
#define L_BIZHAWK_VERSION  "2.9.1"

//
// Local Structures
//

enum class l_Domain
{
    RDRAM,
    ROM,
    SRAM,
    SystemBus,
};

struct l_Script
{
    int Id = 0;
    std::filesystem::path Path;

    // set from any thread (l_Mutex)
    bool Enabled          = false;
    bool RestartRequested = false;
    bool Removed          = false;
    CoreLuaScriptState State = CoreLuaScriptState::Stopped;

    // the emulation thread's
    lua_State* L          = nullptr;
    lua_State* Thread     = nullptr; // the main chunk's coroutine
    bool BodyDone         = false;
    bool WaitingForFrame  = false;
    bool UsesMouse        = false;
    bool RanThisGame      = false;
    l_Domain Domain       = l_Domain::RDRAM; // memory.usememorydomain
    int NextEventId       = 1;
    bool WarnedHooks      = false;
    std::vector<CoreLuaDrawing> Drawings;
    std::vector<CoreLuaDrawing> Displayed;

    // the log leaves out a line repeated right after itself, and counts it
    std::string LastLogLine;
    int LogRepeats        = 0;
};

//
// Local Variables
//

static std::mutex l_Mutex;
static std::vector<std::shared_ptr<l_Script>> l_Scripts;
static int  l_NextScriptId = 1;
static bool l_InGame       = false; // scripts run in this game (l_Mutex)
static CoreLuaGraphics l_Graphics;
static CoreLuaMouse l_Mouse, l_Press;
static bool l_UsesMouse = false;

static std::function<void(int, std::string)>                     l_OutputCallback;
static std::function<void(int, CoreLuaScriptState, std::string)> l_StateCallback;
static std::function<void(std::string)>                          l_MessageCallback;

// the emulation thread's
static CoreLuaMouse l_FrameMouse;
static ptr_DebugMemGetPointer      l_DebugMemGetPointer      = nullptr;
static ptr_DebugMemGetSize         l_DebugMemGetSize         = nullptr;
static ptr_ExecutionInvalidateCode l_ExecutionInvalidateCode = nullptr;
static uint8_t*     l_Rdram     = nullptr;
static uint32_t     l_RdramSize = 0;
static uint8_t*     l_Rom       = nullptr;
static uint32_t     l_RomSize   = 0;
static uint8_t*     l_Sram      = nullptr;
static uint32_t     l_SramSize  = 0;
static unsigned int l_Frame     = 0;
static bool l_ResumeBeforeFrame = false;
static std::string  l_RomHash;
static std::string  l_RomName;
static bool         l_RomIsPal  = false;
static bool         l_RomInDatabase = false;
static std::chrono::steady_clock::time_point l_LastPausedTick;

static ptr_DebugGetCPUDataPtr      l_DebugGetCPUDataPtr      = nullptr;
static ptr_DebugSetPC              l_DebugSetPC              = nullptr;
static ptr_DebugMemoryStateSize    l_DebugMemoryStateSize    = nullptr;
static ptr_DebugMemoryStateRequest l_DebugMemoryStateRequest = nullptr;

// joypad: what each port read last, and joypad.set's buttons for the coming frame
static uint32_t l_Joypad[4]         = {0};
static uint32_t l_JoypadSetMask[4]  = {0};
static uint32_t l_JoypadSetValue[4] = {0};

// emu.islagged/lagcount: a frame is lagged when the game didn't read the controllers
static bool        l_PolledThisFrame = false;
static bool        l_IsLagged        = false;
static lua_Integer l_LagCount        = 0;

// client.get_approx_framerate
static std::deque<std::chrono::steady_clock::time_point> l_FrameTimes;

// event.onloadstate/onsavestate: set when the core says a savestate was loaded or saved
static std::atomic<bool> l_StateLoadedPending{false};
static std::atomic<bool> l_StateSavedPending{false};

// memorysavestate: the states by id, and removed ones the core may still be writing
// (a request happens right after the frame callback; they're let go at the next frame)
static std::map<std::string, std::vector<unsigned char>> l_MemoryStates;
static std::vector<std::vector<unsigned char>> l_RemovedMemoryStates;
static int l_NextMemoryState = 1;

// event.onmemoryexecute/onmemoryread/onmemorywrite: the core calls hook_* for the
// words that have one (DebugSetMemoryHook), and these say whose function runs
struct l_Hook
{
    l_Script* Script = nullptr;
    int Kind         = 0;  // m64p_execution_hook: 0 execute, 1 read, 2 write
    uint32_t Address = 0;  // in RDRAM (the physical address)
    std::string Id;
    int FunctionRef  = LUA_NOREF;
};
static std::vector<l_Hook> l_Hooks;

//
// Local Functions
//

static l_Script* get_script(lua_State* L)
{
    return *static_cast<l_Script**>(lua_getextraspace(L));
}

static std::string script_name(const l_Script* script)
{
    return script->Path.filename().string();
}

static void report_state(l_Script* script, CoreLuaScriptState state, std::string message = "")
{
    std::function<void(int, CoreLuaScriptState, std::string)> callback;
    {
        std::lock_guard<std::mutex> lock(l_Mutex);
        script->State = state;
        callback = l_StateCallback;
    }
    if (callback)
    {
        callback(script->Id, state, message);
    }
}

static void log_line(l_Script* script, const std::string& text)
{
    std::string context = "[LUA]   ";
    if (text == script->LastLogLine)
    {
        script->LogRepeats++;
        return;
    }
    if (script->LogRepeats > 0)
    {
        std::string repeated = script_name(script) + ": (the line before was repeated " + std::to_string(script->LogRepeats) + " more times)";
        CoreDebugCallback(const_cast<char*>(context.c_str()), static_cast<int>(CoreDebugMessageType::Info), repeated.c_str());
    }
    script->LastLogLine = text;
    script->LogRepeats  = 0;

    std::string message = script_name(script) + ": " + text;
    CoreDebugCallback(const_cast<char*>(context.c_str()), static_cast<int>(CoreDebugMessageType::Info), message.c_str());
}

static void output(l_Script* script, const std::string& text)
{
    std::function<void(int, std::string)> callback;
    {
        std::lock_guard<std::mutex> lock(l_Mutex);
        callback = l_OutputCallback;
    }
    if (callback)
    {
        callback(script->Id, text);
    }
    log_line(script, text);
}

// the arguments as print shows them, between separator
static std::string join_arguments(lua_State* L, const char* separator)
{
    std::string text;
    int count = lua_gettop(L);
    for (int i = 1; i <= count; i++)
    {
        size_t length = 0;
        const char* string = luaL_tolstring(L, i, &length);
        if (i > 1)
        {
            text += separator;
        }
        text.append(string, length);
        lua_pop(L, 1);
    }
    return text;
}

static void refresh_memory(void)
{
    l_Rdram     = l_DebugMemGetPointer ? static_cast<uint8_t*>(l_DebugMemGetPointer(M64P_DBG_PTR_RDRAM)) : nullptr;
    l_RdramSize = (l_Rdram != nullptr && l_DebugMemGetSize) ? l_DebugMemGetSize(M64P_DBG_PTR_RDRAM) : 0;
    l_Rom       = l_DebugMemGetPointer ? static_cast<uint8_t*>(l_DebugMemGetPointer(M64P_DBG_PTR_CART_ROM)) : nullptr;
    l_RomSize   = (l_Rom != nullptr && l_DebugMemGetSize) ? l_DebugMemGetSize(M64P_DBG_PTR_CART_ROM) : 0;

    // The same word-swapped buffer the cartridge uses for DMA. The core
    // opens it before the first frame and owns it until emulation ends.
    if (l_Sram == nullptr)
    {
        m64p_save_memory saves{};
        if (m64p::Core.DoCommand(M64CMD_SAVE_MEMORY, M64SAVE_GET, &saves) == M64ERR_SUCCESS)
        {
            l_Sram = saves.data[M64SAVE_SRAM];
            l_SramSize = saves.size[M64SAVE_SRAM];
        }
    }
}

//
// Memory
//

static const char* domain_name(l_Domain domain)
{
    switch (domain)
    {
    default:
    case l_Domain::RDRAM:
        return "RDRAM";
    case l_Domain::ROM:
        return "ROM";
    case l_Domain::SRAM:
        return "SRAM";
    case l_Domain::SystemBus:
        return "System Bus";
    }
}

static lua_Integer domain_size(l_Domain domain)
{
    switch (domain)
    {
    default:
    case l_Domain::RDRAM:
        return l_RdramSize;
    case l_Domain::ROM:
        return l_RomSize;
    case l_Domain::SRAM:
        return l_SramSize;
    case l_Domain::SystemBus:
        return INT64_C(0x100000000);
    }
}

static bool parse_domain(const std::string& name, l_Domain& domain)
{
    if (name == "RDRAM")
    {
        domain = l_Domain::RDRAM;
    }
    else if (name == "ROM")
    {
        domain = l_Domain::ROM;
    }
    else if (name == "SRAM")
    {
        domain = l_Domain::SRAM;
    }
    else if (name == "System Bus")
    {
        domain = l_Domain::SystemBus;
    }
    else
    {
        return false;
    }
    return true;
}

// a memory function's domain: mainmemory's is RDRAM (upvalue 1 is true), memory's
// is its argument at index, or the one memory.usememorydomain chose
static l_Domain get_domain(lua_State* L, int index)
{
    if (lua_toboolean(L, lua_upvalueindex(1)) || lua_isnoneornil(L, index))
    {
        return lua_toboolean(L, lua_upvalueindex(1)) ? l_Domain::RDRAM : get_script(L)->Domain;
    }

    l_Domain domain;
    if (!parse_domain(luaL_checkstring(L, index), domain))
    {
        luaL_error(L, "unknown memory domain \"%s\" (RMG has RDRAM, ROM, SRAM and System Bus)", lua_tostring(L, index));
    }
    return domain;
}

// where a byte is in the core's memory, nullptr when it's outside the domain
static uint8_t* byte_pointer(l_Domain domain, lua_Integer address)
{
    if (address < 0)
    {
        return nullptr;
    }

    if (domain == l_Domain::SystemBus)
    {
        uint64_t virtualAddress = static_cast<uint64_t>(address);
        if (virtualAddress > UINT64_C(0xffffffff))
        {
            return nullptr;
        }
        // KSEG0 and KSEG1 to physical addresses
        uint32_t physical = static_cast<uint32_t>(virtualAddress);
        if ((physical & 0xc0000000) == 0x80000000)
        {
            physical &= 0x1fffffff;
        }
        if (physical < l_RdramSize)
        {
            domain  = l_Domain::RDRAM;
            address = physical;
        }
        else if (physical >= 0x10000000 && physical - 0x10000000 < l_RomSize)
        {
            domain  = l_Domain::ROM;
            address = physical - 0x10000000;
        }
        else
        {
            return nullptr;
        }
    }

    uint8_t* base = domain == l_Domain::RDRAM ? l_Rdram : domain == l_Domain::SRAM ? l_Sram : l_Rom;
    if (base == nullptr || address >= domain_size(domain))
    {
        return nullptr;
    }
    return base + (static_cast<uint32_t>(address) ^ 3);
}

static uint8_t read_byte(l_Domain domain, lua_Integer address)
{
    uint8_t* pointer = byte_pointer(domain, address);
    return pointer != nullptr ? *pointer : 0;
}

static void write_byte(l_Domain domain, lua_Integer address, uint8_t value)
{
    uint8_t* pointer = byte_pointer(domain, address);
    if (pointer != nullptr)
    {
        *pointer = value;
    }
}

// after a write: the recompiled code for RDRAM it covered is stale if it changed code
static void wrote_memory(l_Domain domain, lua_Integer address, lua_Integer length)
{
    if (l_ExecutionInvalidateCode == nullptr || length <= 0 || address < 0)
    {
        return;
    }

    if (domain == l_Domain::SystemBus)
    {
        uint32_t physical = static_cast<uint32_t>(address);
        if ((physical & 0xc0000000) == 0x80000000)
        {
            physical &= 0x1fffffff;
        }
        if (physical >= l_RdramSize)
        {
            return;
        }
        address = physical;
    }
    else if (domain != l_Domain::RDRAM || address >= l_RdramSize)
    {
        return;
    }

    lua_Integer end = std::min<lua_Integer>(address + length, l_RdramSize);
    l_ExecutionInvalidateCode(0x80000000 | static_cast<uint32_t>(address), static_cast<uint32_t>(end - address));
}

static lua_Integer check_integer(lua_State* L, int index)
{
    int isInteger = 0;
    lua_Integer value = lua_tointegerx(L, index, &isInteger);
    if (isInteger)
    {
        return value;
    }
    return static_cast<lua_Integer>(std::floor(luaL_checknumber(L, index)));
}

// read_[su]{8,16,24,32}[_le|_be]: upvalues 2-4 are the size, signed and big-endian
static int memory_read(lua_State* L)
{
    int  size        = static_cast<int>(lua_tointeger(L, lua_upvalueindex(2)));
    bool isSigned    = lua_tointeger(L, lua_upvalueindex(3)) != 0;
    bool isBigEndian = lua_tointeger(L, lua_upvalueindex(4)) != 0;
    lua_Integer address = check_integer(L, 1);
    l_Domain domain  = get_domain(L, 2);

    uint64_t value = 0;
    for (int i = 0; i < size; i++)
    {
        uint64_t byte = read_byte(domain, address + i);
        value |= isBigEndian ? (byte << (8 * (size - 1 - i))) : (byte << (8 * i));
    }

    lua_Integer result = static_cast<lua_Integer>(value);
    if (isSigned && (value & (UINT64_C(1) << (8 * size - 1))))
    {
        result -= static_cast<lua_Integer>(UINT64_C(1) << (8 * size));
    }
    lua_pushinteger(L, result);
    return 1;
}

static int memory_write(lua_State* L)
{
    int  size        = static_cast<int>(lua_tointeger(L, lua_upvalueindex(2)));
    bool isBigEndian = lua_tointeger(L, lua_upvalueindex(4)) != 0;
    lua_Integer address = check_integer(L, 1);
    uint64_t value   = static_cast<uint64_t>(check_integer(L, 2));
    l_Domain domain  = get_domain(L, 3);

    for (int i = 0; i < size; i++)
    {
        int shift = isBigEndian ? (8 * (size - 1 - i)) : (8 * i);
        write_byte(domain, address + i, static_cast<uint8_t>(value >> shift));
    }
    wrote_memory(domain, address, size);
    return 0;
}

// readfloat(address, bigendian [, domain])
static int memory_readfloat(lua_State* L)
{
    lua_Integer address = check_integer(L, 1);
    bool isBigEndian    = lua_toboolean(L, 2);
    l_Domain domain     = get_domain(L, 3);

    uint32_t value = 0;
    for (int i = 0; i < 4; i++)
    {
        uint32_t byte = read_byte(domain, address + i);
        value |= isBigEndian ? (byte << (8 * (3 - i))) : (byte << (8 * i));
    }
    float result;
    std::memcpy(&result, &value, sizeof(result));
    lua_pushnumber(L, result);
    return 1;
}

// writefloat(address, value, bigendian [, domain])
static int memory_writefloat(lua_State* L)
{
    lua_Integer address = check_integer(L, 1);
    float number        = static_cast<float>(luaL_checknumber(L, 2));
    bool isBigEndian    = lua_toboolean(L, 3);
    l_Domain domain     = get_domain(L, 4);

    uint32_t value;
    std::memcpy(&value, &number, sizeof(value));
    for (int i = 0; i < 4; i++)
    {
        int shift = isBigEndian ? (8 * (3 - i)) : (8 * i);
        write_byte(domain, address + i, static_cast<uint8_t>(value >> shift));
    }
    wrote_memory(domain, address, 4);
    return 0;
}

// read_bytes_as_array (1-based), read_bytes_as_dict (by address) and readbyterange
// (0-based, as BizHawk has it): upvalue 2 is the first key, -1 for the addresses
static int memory_read_bytes(lua_State* L)
{
    lua_Integer firstKey = lua_tointeger(L, lua_upvalueindex(2));
    lua_Integer address  = check_integer(L, 1);
    lua_Integer length   = check_integer(L, 2);
    l_Domain domain      = get_domain(L, 3);

    length = std::clamp<lua_Integer>(length, 0, INT64_C(0x10000000));
    lua_createtable(L, static_cast<int>(std::min<lua_Integer>(length, INT32_MAX)), 0);
    for (lua_Integer i = 0; i < length; i++)
    {
        lua_pushinteger(L, read_byte(domain, address + i));
        lua_rawseti(L, -2, (firstKey < 0) ? (address + i) : (firstKey + i));
    }
    return 1;
}

// write_bytes_as_array(address, bytes [, domain])
static int memory_write_bytes_as_array(lua_State* L)
{
    lua_Integer address = check_integer(L, 1);
    luaL_checktype(L, 2, LUA_TTABLE);
    l_Domain domain     = get_domain(L, 3);

    lua_Integer length = static_cast<lua_Integer>(lua_rawlen(L, 2));
    for (lua_Integer i = 1; i <= length; i++)
    {
        lua_rawgeti(L, 2, i);
        write_byte(domain, address + i - 1, static_cast<uint8_t>(lua_tointeger(L, -1)));
        lua_pop(L, 1);
    }
    wrote_memory(domain, address, length);
    return 0;
}

// write_bytes_as_dict and writebyterange({address = value, ...} [, domain])
static int memory_write_bytes_as_dict(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TTABLE);
    l_Domain domain = get_domain(L, 2);

    lua_pushnil(L);
    while (lua_next(L, 1) != 0)
    {
        lua_Integer address = lua_tointeger(L, -2);
        write_byte(domain, address, static_cast<uint8_t>(lua_tointeger(L, -1)));
        wrote_memory(domain, address, 1);
        lua_pop(L, 1);
    }
    return 0;
}

static int memory_usememorydomain(lua_State* L)
{
    l_Domain domain;
    bool ok = parse_domain(luaL_checkstring(L, 1), domain);
    if (ok)
    {
        get_script(L)->Domain = domain;
    }
    lua_pushboolean(L, ok);
    return 1;
}

static int memory_getcurrentmemorydomain(lua_State* L)
{
    lua_pushstring(L, lua_toboolean(L, lua_upvalueindex(1)) ? "RDRAM" : domain_name(get_script(L)->Domain));
    return 1;
}

static int memory_getcurrentmemorydomainsize(lua_State* L)
{
    lua_pushinteger(L, domain_size(lua_toboolean(L, lua_upvalueindex(1)) ? l_Domain::RDRAM : get_script(L)->Domain));
    return 1;
}

static int memory_getmemorydomainsize(lua_State* L)
{
    l_Domain domain = get_script(L)->Domain;
    if (!lua_isnoneornil(L, 1) && !parse_domain(luaL_checkstring(L, 1), domain))
    {
        lua_pushinteger(L, 0);
        return 1;
    }
    lua_pushinteger(L, domain_size(domain));
    return 1;
}

static int memory_getmemorydomainlist(lua_State* L)
{
    lua_createtable(L, 4, 0);
    lua_pushstring(L, "RDRAM");
    lua_rawseti(L, -2, 1);
    lua_pushstring(L, "ROM");
    lua_rawseti(L, -2, 2);
    lua_pushstring(L, "System Bus");
    lua_rawseti(L, -2, 3);
    lua_pushstring(L, "SRAM");
    lua_rawseti(L, -2, 4);
    return 1;
}

// SHA-256, for hash_region
static std::string sha256_hex(const std::vector<uint8_t>& data)
{
    static const uint32_t k[64] =
    {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
        0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
        0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
        0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
        0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
        0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
        0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
        0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
    };
    uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    auto rotr = [](uint32_t x, int n) { return (x >> n) | (x << (32 - n)); };

    std::vector<uint8_t> message = data;
    uint64_t bits = static_cast<uint64_t>(data.size()) * 8;
    message.push_back(0x80);
    while (message.size() % 64 != 56)
    {
        message.push_back(0);
    }
    for (int i = 7; i >= 0; i--)
    {
        message.push_back(static_cast<uint8_t>(bits >> (8 * i)));
    }

    for (size_t chunk = 0; chunk < message.size(); chunk += 64)
    {
        uint32_t w[64];
        for (int i = 0; i < 16; i++)
        {
            w[i] = (uint32_t(message[chunk + 4 * i]) << 24) | (uint32_t(message[chunk + 4 * i + 1]) << 16) |
                   (uint32_t(message[chunk + 4 * i + 2]) << 8) | uint32_t(message[chunk + 4 * i + 3]);
        }
        for (int i = 16; i < 64; i++)
        {
            uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
        for (int i = 0; i < 64; i++)
        {
            uint32_t s1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
            uint32_t ch = (e & f) ^ (~e & g);
            uint32_t t1 = hh + s1 + ch + k[i] + w[i];
            uint32_t s0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
            uint32_t mj = (a & b) ^ (a & c) ^ (b & c);
            uint32_t t2 = s0 + mj;
            hh = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    }

    char hex[65];
    for (int i = 0; i < 8; i++)
    {
        std::snprintf(hex + 8 * i, 9, "%08X", h[i]);
    }
    return std::string(hex, 64);
}

// hash_region(address, count [, domain]): the bytes' SHA-256, in uppercase hex (as BizHawk has it)
static int memory_hash_region(lua_State* L)
{
    lua_Integer address = check_integer(L, 1);
    lua_Integer count   = std::clamp<lua_Integer>(check_integer(L, 2), 0, INT64_C(0x10000000));
    l_Domain domain     = get_domain(L, 3);

    std::vector<uint8_t> data(static_cast<size_t>(count));
    for (lua_Integer i = 0; i < count; i++)
    {
        data[static_cast<size_t>(i)] = read_byte(domain, address + i);
    }
    lua_pushstring(L, sha256_hex(data).c_str());
    return 1;
}

// the memory (main false) or mainmemory (main true) table
static void push_memory_library(lua_State* L, bool main)
{
    struct Access
    {
        const char* Name;
        int Size;
        bool Signed;
        bool BigEndian;
    };
    static const Access accesses[] =
    {
        {"s8", 1, true, false}, {"u8", 1, false, false},
        {"s16_le", 2, true, false}, {"u16_le", 2, false, false}, {"s16_be", 2, true, true}, {"u16_be", 2, false, true},
        {"s24_le", 3, true, false}, {"u24_le", 3, false, false}, {"s24_be", 3, true, true}, {"u24_be", 3, false, true},
        {"s32_le", 4, true, false}, {"u32_le", 4, false, false}, {"s32_be", 4, true, true}, {"u32_be", 4, false, true},
    };

    lua_newtable(L);

    auto set_function = [&](const char* name, lua_CFunction function, std::initializer_list<lua_Integer> values = {})
    {
        lua_pushboolean(L, main);
        for (lua_Integer value : values)
        {
            lua_pushinteger(L, value);
        }
        lua_pushcclosure(L, function, 1 + static_cast<int>(values.size()));
        lua_setfield(L, -2, name);
    };

    for (const Access& access : accesses)
    {
        std::string name = access.Name;
        set_function(("read_" + name).c_str(), memory_read, {access.Size, access.Signed, access.BigEndian});
        set_function(("write_" + name).c_str(), memory_write, {access.Size, access.Signed, access.BigEndian});
    }
    set_function("readbyte", memory_read, {1, 0, 0});
    set_function("writebyte", memory_write, {1, 0, 0});
    set_function("readfloat", memory_readfloat);
    set_function("writefloat", memory_writefloat);
    set_function("read_bytes_as_array", memory_read_bytes, {1});
    set_function("readbyterange", memory_read_bytes, {0});
    set_function("write_bytes_as_array", memory_write_bytes_as_array);
    set_function("writebyterange", memory_write_bytes_as_dict);
    set_function("hash_region", memory_hash_region);
    set_function("getcurrentmemorydomainsize", memory_getcurrentmemorydomainsize);

    if (main)
    {
        set_function("getname", memory_getcurrentmemorydomain);
    }
    else
    {
        set_function("usememorydomain", memory_usememorydomain);
        set_function("getcurrentmemorydomain", memory_getcurrentmemorydomain);
        set_function("getmemorydomainsize", memory_getmemorydomainsize);
        set_function("getmemorydomainlist", memory_getmemorydomainlist);
    }
}

//
// emu, client, gameinfo, gui, console and print
//

static int emu_frameadvance(lua_State* L)
{
    if (!lua_isyieldable(L))
    {
        return luaL_error(L, "emu.frameadvance() can only be called from the script's main chunk, not from an event function");
    }
    get_script(L)->WaitingForFrame = true;
    return lua_yield(L, 0);
}

static int emu_yield(lua_State* L)
{
    if (!lua_isyieldable(L))
    {
        return luaL_error(L, "emu.yield() cannot be called from an event function");
    }
    l_ResumeBeforeFrame = true;
    return lua_yield(L, 0);
}

static int emu_framecount(lua_State* L)
{
    lua_pushinteger(L, l_Frame);
    return 1;
}

static int push_string_upvalue(lua_State* L)
{
    lua_pushvalue(L, lua_upvalueindex(1));
    return 1;
}

static int push_nothing(lua_State* L)
{
    return 0;
}

static int emu_getdisplaytype(lua_State* L)
{
    lua_pushstring(L, l_RomIsPal ? "PAL" : "NTSC");
    return 1;
}

static int emu_islagged(lua_State* L)
{
    lua_pushboolean(L, l_IsLagged);
    return 1;
}

static int emu_lagcount(lua_State* L)
{
    lua_pushinteger(L, l_LagCount);
    return 1;
}

// the registers as BizHawk names them on the N64: a GPR's 64 bits by its ABI name
// (or r0..r31), and its halves as <name>_lo and <name>_hi; pc, hi and lo likewise
static const char* l_GprNames[32] =
{
    "zero", "at", "v0", "v1", "a0", "a1", "a2", "a3",
    "t0", "t1", "t2", "t3", "t4", "t5", "t6", "t7",
    "s0", "s1", "s2", "s3", "s4", "s5", "s6", "s7",
    "t8", "t9", "k0", "k1", "gp", "sp", "s8", "ra",
};

// where a register is: 64-bit (*register64) or the PC (*pc); half is 0 for all of
// it, 1 for the low 32 bits, 2 for the high ones; false when there's no such register
static bool find_register(std::string name, int64_t*& register64, uint32_t*& pc, int& half)
{
    register64 = nullptr;
    pc   = nullptr;
    half = 0;
    std::transform(name.begin(), name.end(), name.begin(), ::tolower);

    if (name.size() > 3 && name.ends_with("_lo"))
    {
        half = 1;
        name.resize(name.size() - 3);
    }
    else if (name.size() > 3 && name.ends_with("_hi"))
    {
        half = 2;
        name.resize(name.size() - 3);
    }

    if (l_DebugGetCPUDataPtr == nullptr)
    {
        return false;
    }

    if (name == "pc")
    {
        pc = static_cast<uint32_t*>(l_DebugGetCPUDataPtr(M64P_CPU_PC));
        return pc != nullptr && half == 0;
    }
    if (name == "hi" || name == "lo")
    {
        register64 = static_cast<int64_t*>(l_DebugGetCPUDataPtr(name == "hi" ? M64P_CPU_REG_HI : M64P_CPU_REG_LO));
        return register64 != nullptr;
    }

    int index = -1;
    if (name == "fp")
    {
        index = 30;
    }
    for (int i = 0; i < 32 && index == -1; i++)
    {
        if (name == l_GprNames[i] || name == "r" + std::to_string(i))
        {
            index = i;
        }
    }
    if (index == -1)
    {
        return false;
    }

    int64_t* registers = static_cast<int64_t*>(l_DebugGetCPUDataPtr(M64P_CPU_REG_REG));
    if (registers == nullptr)
    {
        return false;
    }
    register64 = &registers[index];
    return true;
}

static lua_Integer register_value(int64_t* register64, uint32_t* pc, int half)
{
    if (pc != nullptr)
    {
        return *pc;
    }
    uint64_t value = static_cast<uint64_t>(*register64);
    if (half == 1)
    {
        return static_cast<lua_Integer>(value & 0xffffffff);
    }
    if (half == 2)
    {
        return static_cast<lua_Integer>(value >> 32);
    }
    return static_cast<lua_Integer>(value);
}

static int emu_getregister(lua_State* L)
{
    int64_t* register64;
    uint32_t* pc;
    int half;
    const char* name = luaL_checkstring(L, 1);
    if (!find_register(name, register64, pc, half))
    {
        return luaL_error(L, "emu.getregister: there's no register \"%s\"", name);
    }
    lua_pushinteger(L, register_value(register64, pc, half));
    return 1;
}

static int emu_getregisters(lua_State* L)
{
    lua_newtable(L);
    std::vector<std::string> names = {"pc", "hi", "lo", "hi_lo", "hi_hi", "lo_lo", "lo_hi"};
    for (const char* gpr : l_GprNames)
    {
        names.push_back(gpr);
        names.push_back(std::string(gpr) + "_lo");
        names.push_back(std::string(gpr) + "_hi");
    }
    for (const std::string& name : names)
    {
        int64_t* register64;
        uint32_t* pc;
        int half;
        if (find_register(name, register64, pc, half))
        {
            lua_pushinteger(L, register_value(register64, pc, half));
            lua_setfield(L, -2, name.c_str());
        }
    }
    return 1;
}

static int emu_setregister(lua_State* L)
{
    int64_t* register64;
    uint32_t* pc;
    int half;
    const char* name  = luaL_checkstring(L, 1);
    lua_Integer value = check_integer(L, 2);
    if (!find_register(name, register64, pc, half))
    {
        return luaL_error(L, "emu.setregister: there's no register \"%s\"", name);
    }

    if (pc != nullptr)
    {
        // the core moves the code on there (DebugSetPC)
        if (l_DebugSetPC != nullptr)
        {
            l_DebugSetPC(static_cast<uint32_t>(value));
        }
        return 0;
    }
    if (register64 == static_cast<int64_t*>(l_DebugGetCPUDataPtr(M64P_CPU_REG_REG)))
    {
        return 0; // r0 stays 0
    }

    uint64_t current = static_cast<uint64_t>(*register64);
    uint64_t updated = static_cast<uint64_t>(value);
    if (half == 1)
    {
        updated = (current & UINT64_C(0xffffffff00000000)) | (updated & 0xffffffff);
    }
    else if (half == 2)
    {
        updated = (current & 0xffffffff) | (updated << 32);
    }
    *register64 = static_cast<int64_t>(updated);
    return 0;
}

static int client_pause(lua_State* L)
{
    if (!CoreIsEmulationPaused())
    {
        CorePauseEmulation();
    }
    return 0;
}

static int client_unpause(lua_State* L)
{
    if (CoreIsEmulationPaused())
    {
        CoreResumeEmulation();
    }
    return 0;
}

static int client_togglepause(lua_State* L)
{
    return CoreIsEmulationPaused() ? client_unpause(L) : client_pause(L);
}

static int client_ispaused(lua_State* L)
{
    lua_pushboolean(L, CoreIsEmulationPaused());
    return 1;
}

// speedmode(percent): RMG's speed factor
static int client_speedmode(lua_State* L)
{
    CoreSetSpeedFactor(static_cast<int>(std::clamp<lua_Integer>(check_integer(L, 1), 1, 1000)));
    return 0;
}

// get_approx_framerate(): the frames per second over about the last second
static int client_get_approx_framerate(lua_State* L)
{
    double rate = 0;
    if (l_FrameTimes.size() >= 2)
    {
        double seconds = std::chrono::duration<double>(l_FrameTimes.back() - l_FrameTimes.front()).count();
        if (seconds > 0)
        {
            rate = static_cast<double>(l_FrameTimes.size() - 1) / seconds;
        }
    }
    lua_pushinteger(L, static_cast<lua_Integer>(std::lround(rate)));
    return 1;
}

// saveram(): the core writes a game's save to its file whenever the game changes
// it, so there's nothing left to flush
static int client_saveram(lua_State* L)
{
    return 0;
}

// screenwidth/screenheight (upvalue 1: 0 width, 1 height): RMG's video output
static int client_screensize(lua_State* L)
{
    int width = 0, height = 0;
    CoreGetVideoSize(width, height);
    lua_pushinteger(L, lua_tointeger(L, lua_upvalueindex(1)) == 0 ? width : height);
    return 1;
}

// bufferwidth/bufferheight (upvalue 1: 0 width, 1 height): the picture the game
// makes, from its VI registers (320 x 240 when they say nothing yet)
static int client_buffersize(lua_State* L)
{
    lua_Integer width = 320, height = 240;
    uint32_t* vi = l_DebugMemGetPointer ? static_cast<uint32_t*>(l_DebugMemGetPointer(M64P_DBG_PTR_VI_REG)) : nullptr;
    if (vi != nullptr)
    {
        // VI_H_START (9), VI_V_START (10), VI_X_SCALE (12), VI_Y_SCALE (13)
        uint32_t hStart = (vi[9] >> 16) & 0x3ff, hEnd = vi[9] & 0x3ff;
        uint32_t vStart = (vi[10] >> 16) & 0x3ff, vEnd = vi[10] & 0x3ff;
        uint32_t xScale = vi[12] & 0xfff, yScale = vi[13] & 0xfff;
        lua_Integer w = (static_cast<lua_Integer>(hEnd) - hStart) * xScale / 1024;
        lua_Integer h = (static_cast<lua_Integer>(vEnd) - vStart) / 2 * yScale / 1024;
        if (w > 0 && h > 0)
        {
            width  = w;
            height = h;
        }
    }
    lua_pushinteger(L, lua_tointeger(L, lua_upvalueindex(1)) == 0 ? width : height);
    return 1;
}

static int gameinfo_getromhash(lua_State* L)
{
    lua_pushstring(L, l_RomHash.c_str());
    return 1;
}

static int gameinfo_getromname(lua_State* L)
{
    lua_pushstring(L, l_RomName.c_str());
    return 1;
}

static int gameinfo_indatabase(lua_State* L)
{
    lua_pushboolean(L, l_RomInDatabase);
    return 1;
}

// shows a message with RMG's OSD message, as RMG's own messages are
static void show_message(const std::string& message)
{
    std::function<void(std::string)> callback;
    {
        std::lock_guard<std::mutex> lock(l_Mutex);
        callback = l_MessageCallback;
    }
    if (callback)
    {
        callback(message);
    }
}

// gui.addmessage(message)
static int gui_addmessage(lua_State* L)
{
    size_t length = 0;
    const char* message = luaL_tolstring(L, 1, &length);
    show_message(std::string(message, length));
    return 0;
}

// gui.text / pixelText(x, y, message, ...): only the message, as an OSD message
static int gui_text(lua_State* L)
{
    size_t length = 0;
    const char* message = luaL_tolstring(L, 3, &length);
    show_message(std::string(message, length));
    return 0;
}

static std::string gui_color(lua_State* L, int index, const char* fallback)
{
    if (lua_isnumber(L, index))
    {
        char color[10];
        std::snprintf(color, sizeof(color), "#%08x", static_cast<unsigned>(check_integer(L, index)));
        return color;
    }
    const char* name = lua_tostring(L, index);
    return name ? name : fallback;
}

// gui.drawText(x, y, message [, foreground, background, size])
static int gui_draw_text(lua_State* L)
{
    CoreLuaDrawing draw;
    draw.X = check_integer(L, 1);
    draw.Y = check_integer(L, 2);
    draw.FontSize = lua_isnumber(L, 6) ? std::clamp<lua_Integer>(check_integer(L, 6), 1, 480) : 12;
    draw.Foreground = gui_color(L, 4, "white");
    draw.Background = gui_color(L, 5, "transparent");
    draw.Text = luaL_tolstring(L, 3, nullptr);
    get_script(L)->Drawings.push_back(std::move(draw));
    return 0;
}

static int gui_draw_rectangle(lua_State* L)
{
    CoreLuaDrawing draw;
    draw.X = check_integer(L, 1);
    draw.Y = check_integer(L, 2);
    draw.Width = check_integer(L, 3);
    draw.Height = check_integer(L, 4);
    draw.Foreground = gui_color(L, 5, "white");
    draw.Background = gui_color(L, 6, "transparent");
    get_script(L)->Drawings.push_back(std::move(draw));
    return 0;
}

static int gui_clear_graphics(lua_State* L)
{
    get_script(L)->Drawings.clear();
    return 0;
}

static int input_getmouse(lua_State* L)
{
    get_script(L)->UsesMouse = true;
    lua_createtable(L, 0, 5);
    lua_pushinteger(L, l_FrameMouse.X);
    lua_setfield(L, -2, "X");
    lua_pushinteger(L, l_FrameMouse.Y);
    lua_setfield(L, -2, "Y");
    lua_pushboolean(L, l_FrameMouse.Left);
    lua_setfield(L, -2, "Left");
    lua_pushboolean(L, l_FrameMouse.Right);
    lua_setfield(L, -2, "Right");
    lua_pushboolean(L, l_FrameMouse.Middle);
    lua_setfield(L, -2, "Middle");
    return 1;
}

// Other drawing functions do nothing.
static int gui_index(lua_State* L)
{
    lua_pushcfunction(L, push_nothing);
    return 1;
}

static int lua_print(lua_State* L)
{
    output(get_script(L), join_arguments(L, "\t"));
    return 0;
}

static int console_log(lua_State* L)
{
    output(get_script(L), join_arguments(L, " "));
    return 0;
}

// console.clear(): the frontend clears its output (see CoreLuaSetCallbacks)
static int console_clear(lua_State* L)
{
    std::function<void(int, std::string)> callback;
    {
        std::lock_guard<std::mutex> lock(l_Mutex);
        callback = l_OutputCallback;
    }
    if (callback)
    {
        callback(get_script(L)->Id, "\f");
    }
    return 0;
}

static int os_exit(lua_State* L)
{
    return luaL_error(L, "os.exit() isn't available in RMG's Lua scripts");
}

//
// joypad (an N64 controller's buttons by BizHawk's names, ports 1-4)
//

struct l_Button
{
    const char* Name;
    uint32_t Bit;
};

static const l_Button l_Buttons[] =
{
    {"DPad R", 0x0001}, {"DPad L", 0x0002}, {"DPad D", 0x0004}, {"DPad U", 0x0008},
    {"Start", 0x0010}, {"Z", 0x0020}, {"B", 0x0040}, {"A", 0x0080},
    {"C Right", 0x0100}, {"C Left", 0x0200}, {"C Down", 0x0400}, {"C Up", 0x0800},
    {"R", 0x1000}, {"L", 0x2000},
};

static void push_buttons(lua_State* L, int port, const std::string& prefix)
{
    uint32_t value = l_Joypad[port];
    for (const l_Button& button : l_Buttons)
    {
        lua_pushboolean(L, (value & button.Bit) != 0);
        lua_setfield(L, -2, (prefix + button.Name).c_str());
    }
    lua_pushinteger(L, static_cast<int8_t>(value >> 16));
    lua_setfield(L, -2, (prefix + "X Axis").c_str());
    lua_pushinteger(L, static_cast<int8_t>(value >> 24));
    lua_setfield(L, -2, (prefix + "Y Axis").c_str());
}

// joypad.get([port]): the buttons the game read last ("P1 A" ... without a port)
static int joypad_get(lua_State* L)
{
    if (lua_isnoneornil(L, 1))
    {
        lua_newtable(L);
        for (int port = 0; port < 4; port++)
        {
            push_buttons(L, port, "P" + std::to_string(port + 1) + " ");
        }
        return 1;
    }

    lua_Integer port = check_integer(L, 1);
    if (port < 1 || port > 4)
    {
        return luaL_error(L, "joypad.get: the port is 1 to 4");
    }
    lua_newtable(L);
    push_buttons(L, static_cast<int>(port - 1), "");
    return 1;
}

// sets a button (or an axis) for the coming frame
static bool set_button(int port, const std::string& name, lua_State* L, int valueIndex)
{
    for (const l_Button& button : l_Buttons)
    {
        if (name == button.Name)
        {
            l_JoypadSetMask[port] |= button.Bit;
            if (lua_toboolean(L, valueIndex))
            {
                l_JoypadSetValue[port] |= button.Bit;
            }
            else
            {
                l_JoypadSetValue[port] &= ~button.Bit;
            }
            return true;
        }
    }
    if (name == "X Axis" || name == "Y Axis")
    {
        int shift = name == "X Axis" ? 16 : 24;
        uint32_t axis = static_cast<uint8_t>(std::clamp<lua_Integer>(lua_tointeger(L, valueIndex), -128, 127));
        l_JoypadSetMask[port]  |= UINT32_C(0xff) << shift;
        l_JoypadSetValue[port]  = (l_JoypadSetValue[port] & ~(UINT32_C(0xff) << shift)) | (axis << shift);
        return true;
    }
    return false;
}

// joypad.set(buttons [, port]): presses (true) or releases (false) the buttons, and
// sets the axes, for the coming frame ("P1 A" ... without a port)
static int joypad_set(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TTABLE);
    lua_Integer port = lua_isnoneornil(L, 2) ? 0 : check_integer(L, 2);
    if (port < 0 || port > 4)
    {
        return luaL_error(L, "joypad.set: the port is 1 to 4");
    }

    lua_pushnil(L);
    while (lua_next(L, 1) != 0)
    {
        if (lua_type(L, -2) == LUA_TSTRING)
        {
            std::string name = lua_tostring(L, -2);
            int target = static_cast<int>(port) - 1;
            if (port == 0 && name.size() > 3 && name[0] == 'P' && name[1] >= '1' && name[1] <= '4' && name[2] == ' ')
            {
                target = name[1] - '1';
                name   = name.substr(3);
            }
            if (target >= 0)
            {
                set_button(target, name, L, -1);
            }
        }
        lua_pop(L, 1);
    }
    return 0;
}

//
// savestate and memorysavestate
//

// savestate.save(path) / load(path): an m64p savestate file, made or loaded where
// the core makes savestates (right after this frame's scripts)
static int savestate_save(lua_State* L)
{
    std::string path = luaL_checkstring(L, 1);
    m64p::Core.DoCommand(M64CMD_STATE_SAVE, 1, const_cast<char*>(path.c_str()));
    return 0;
}

static int savestate_load(lua_State* L)
{
    std::string path = luaL_checkstring(L, 1);
    lua_pushboolean(L, m64p::Core.DoCommand(M64CMD_STATE_LOAD, 0, const_cast<char*>(path.c_str())) == M64ERR_SUCCESS);
    return 1;
}

// savestate.saveslot(slot) / loadslot(slot): RMG's slots 0-9 (this selects the slot)
static int savestate_slot(lua_State* L)
{
    bool load = lua_toboolean(L, lua_upvalueindex(1));
    lua_Integer slot = check_integer(L, 1);
    if (slot < 0 || slot > 9)
    {
        return luaL_error(L, "savestate: the slot is 0 to 9");
    }
    m64p::Core.DoCommand(M64CMD_STATE_SET_SLOT, static_cast<int>(slot), nullptr);
    m64p_error ret = m64p::Core.DoCommand(load ? M64CMD_STATE_LOAD : M64CMD_STATE_SAVE, load ? 0 : 1, nullptr);
    if (load)
    {
        lua_pushboolean(L, ret == M64ERR_SUCCESS);
        return 1;
    }
    return 0;
}

// memorysavestate.savecorestate(): a state in memory (taken right after this
// frame's scripts), by the id this returns
static int memorysavestate_savecorestate(lua_State* L)
{
    if (l_DebugMemoryStateSize == nullptr || l_DebugMemoryStateRequest == nullptr)
    {
        return luaL_error(L, "memorysavestate isn't available with this core");
    }
    unsigned int size = l_DebugMemoryStateSize();
    if (size == 0)
    {
        return luaL_error(L, "memorysavestate.savecorestate: no game runs");
    }

    std::string id = "rmg-state-" + std::to_string(l_NextMemoryState++);
    std::vector<unsigned char>& state = l_MemoryStates[id];
    state.resize(size);
    l_DebugMemoryStateRequest(0, state.data());
    lua_pushstring(L, id.c_str());
    return 1;
}

// memorysavestate.loadcorestate(id): loaded right after this frame's scripts
static int memorysavestate_loadcorestate(lua_State* L)
{
    std::string id = luaL_checkstring(L, 1);
    auto state = l_MemoryStates.find(id);
    if (state == l_MemoryStates.end())
    {
        return luaL_error(L, "memorysavestate.loadcorestate: there's no state \"%s\"", id.c_str());
    }
    l_DebugMemoryStateRequest(1, state->second.data());
    return 0;
}

static int memorysavestate_removestate(lua_State* L)
{
    auto state = l_MemoryStates.find(luaL_checkstring(L, 1));
    if (state != l_MemoryStates.end())
    {
        l_RemovedMemoryStates.push_back(std::move(state->second));
        l_MemoryStates.erase(state);
    }
    return 0;
}

static int memorysavestate_clearstatesregistry(lua_State* L)
{
    for (auto& state : l_MemoryStates)
    {
        l_RemovedMemoryStates.push_back(std::move(state.second));
    }
    l_MemoryStates.clear();
    return 0;
}

//
// bit (BizHawk's, on 32-bit unsigned values)
//

static uint32_t check_uint32(lua_State* L, int index)
{
    return static_cast<uint32_t>(check_integer(L, index));
}

static int bit_band(lua_State* L)  { lua_pushinteger(L, check_uint32(L, 1) & check_uint32(L, 2)); return 1; }
static int bit_bor(lua_State* L)   { lua_pushinteger(L, check_uint32(L, 1) | check_uint32(L, 2)); return 1; }
static int bit_bxor(lua_State* L)  { lua_pushinteger(L, check_uint32(L, 1) ^ check_uint32(L, 2)); return 1; }
static int bit_bnot(lua_State* L)  { lua_pushinteger(L, static_cast<uint32_t>(~check_uint32(L, 1))); return 1; }
static int bit_lshift(lua_State* L)
{
    lua_Integer amount = check_integer(L, 2);
    lua_pushinteger(L, (amount < 0 || amount > 31) ? 0 : static_cast<uint32_t>(check_uint32(L, 1) << amount));
    return 1;
}
static int bit_rshift(lua_State* L)
{
    lua_Integer amount = check_integer(L, 2);
    lua_pushinteger(L, (amount < 0 || amount > 31) ? 0 : (check_uint32(L, 1) >> amount));
    return 1;
}
static int bit_arshift(lua_State* L)
{
    lua_Integer amount = std::clamp<lua_Integer>(check_integer(L, 2), 0, 31);
    lua_pushinteger(L, static_cast<int32_t>(check_uint32(L, 1)) >> amount);
    return 1;
}
static int bit_rol(lua_State* L)
{
    uint32_t value = check_uint32(L, 1);
    int amount = static_cast<int>(check_integer(L, 2) & 31);
    lua_pushinteger(L, amount == 0 ? value : static_cast<uint32_t>((value << amount) | (value >> (32 - amount))));
    return 1;
}
static int bit_ror(lua_State* L)
{
    uint32_t value = check_uint32(L, 1);
    int amount = static_cast<int>(check_integer(L, 2) & 31);
    lua_pushinteger(L, amount == 0 ? value : static_cast<uint32_t>((value >> amount) | (value << (32 - amount))));
    return 1;
}
static int bit_check(lua_State* L)
{
    lua_Integer amount = check_integer(L, 2);
    lua_pushboolean(L, amount >= 0 && amount < 64 && ((static_cast<uint64_t>(check_integer(L, 1)) >> amount) & 1));
    return 1;
}
static int bit_set(lua_State* L)
{
    lua_Integer amount = check_integer(L, 2);
    lua_pushinteger(L, (amount < 0 || amount > 31) ? check_uint32(L, 1) : (check_uint32(L, 1) | (UINT32_C(1) << amount)));
    return 1;
}
static int bit_clear(lua_State* L)
{
    lua_Integer amount = check_integer(L, 2);
    lua_pushinteger(L, (amount < 0 || amount > 63) ? check_integer(L, 1) :
                       static_cast<lua_Integer>(static_cast<uint64_t>(check_integer(L, 1)) & ~(UINT64_C(1) << amount)));
    return 1;
}
static int bit_byteswap_16(lua_State* L)
{
    uint32_t value = check_uint32(L, 1) & 0xffff;
    lua_pushinteger(L, ((value & 0xff) << 8) | (value >> 8));
    return 1;
}
static int bit_byteswap_32(lua_State* L)
{
    uint32_t value = check_uint32(L, 1);
    lua_pushinteger(L, ((value & 0xff) << 24) | ((value & 0xff00) << 8) | ((value >> 8) & 0xff00) | (value >> 24));
    return 1;
}
static int bit_byteswap_64(lua_State* L)
{
    uint64_t value  = static_cast<uint64_t>(check_integer(L, 1));
    uint64_t result = 0;
    for (int i = 0; i < 8; i++)
    {
        result = (result << 8) | ((value >> (8 * i)) & 0xff);
    }
    lua_pushinteger(L, static_cast<lua_Integer>(result));
    return 1;
}

//
// event
//

// pushes the list of a kind of event's functions ({id =, name =, fn =} tables)
static void push_events(lua_State* L, const char* kind)
{
    lua_getfield(L, LUA_REGISTRYINDEX, L_EVENTS_KEY);
    if (lua_getfield(L, -1, kind) != LUA_TTABLE)
    {
        lua_pop(L, 1);
        lua_newtable(L);
        lua_pushvalue(L, -1);
        lua_setfield(L, -3, kind);
    }
    lua_remove(L, -2);
}

// how many functions run every frame
static int frame_event_count(lua_State* L)
{
    int count = 0;
    for (const char* kind : {"framestart", "frameend"})
    {
        push_events(L, kind);
        count += static_cast<int>(lua_rawlen(L, -1));
        lua_pop(L, 1);
    }
    return count;
}

// a memory hook's address in RDRAM (the physical address): a System Bus address
// (KSEG0, KSEG1 or physical), or an offset in the RDRAM domain
static bool hook_address(lua_Integer address, l_Domain domain, uint32_t& physical)
{
    if (address < 0 || address > INT64_C(0xffffffff))
    {
        return false;
    }
    physical = static_cast<uint32_t>(address);
    if (domain != l_Domain::RDRAM && domain != l_Domain::SystemBus)
    {
        return false;
    }
    if (domain == l_Domain::SystemBus && (physical & 0xc0000000) == 0x80000000)
    {
        physical &= 0x1fffffff;
    }
    return physical < std::max<uint32_t>(l_RdramSize, 0x400000);
}

static void add_hook(l_Script* script, int kind, uint32_t physical, const std::string& id, int functionRef)
{
    l_Hooks.push_back({script, kind, physical, id, functionRef});
    CoreSetMemoryHook(CoreMemoryHookOwner::Lua, 0x80000000 | physical, kind, true);
}

// removes a script's hooks, the one with the id or (id nullptr) all of them
static void remove_hooks(l_Script* script, const std::string* id)
{
    std::vector<l_Hook> removed;
    std::erase_if(l_Hooks, [&](const l_Hook& hook)
    {
        bool match = hook.Script == script && (id == nullptr || hook.Id == *id);
        if (match)
        {
            removed.push_back(hook);
        }
        return match;
    });

    for (const l_Hook& hook : removed)
    {
        if (id != nullptr && script->L != nullptr)
        {
            luaL_unref(script->L, LUA_REGISTRYINDEX, hook.FunctionRef);
        }
        // the core's bit is a word's (modulo 8 MB): off once no other hook of the kind is in it
        bool shared = std::any_of(l_Hooks.begin(), l_Hooks.end(), [&](const l_Hook& other)
        {
            return other.Kind == hook.Kind && ((other.Address >> 2) & 0x1fffff) == ((hook.Address >> 2) & 0x1fffff);
        });
        if (!shared)
        {
            CoreSetMemoryHook(CoreMemoryHookOwner::Lua, 0x80000000 | hook.Address, hook.Kind, false);
        }
    }
}

// event.on<kind>(function [, name]), or for the memory hooks (upvalue 3 is the
// core's kind of hook) event.onmemory<kind>(function, address [, name [, domain]]),
// where the address is the System Bus's (0x80000000 and up) unless the domain says
// RDRAM: the kind is upvalue 1; returns the function's id
static int event_register(lua_State* L)
{
    l_Script* script = get_script(L);
    const char* kind = lua_tostring(L, lua_upvalueindex(1));
    bool memoryHook  = lua_toboolean(L, lua_upvalueindex(2));
    luaL_checktype(L, 1, LUA_TFUNCTION);

    uint32_t physical = 0;
    if (memoryHook)
    {
        if (lua_isnoneornil(L, 2))
        {
            return luaL_error(L, "event.on%s: RMG needs the address to hook", kind);
        }
        l_Domain domain = l_Domain::SystemBus;
        if (lua_type(L, 4) == LUA_TSTRING && !parse_domain(lua_tostring(L, 4), domain))
        {
            return luaL_error(L, "event.on%s: unknown memory domain \"%s\"", kind, lua_tostring(L, 4));
        }
        if (!hook_address(check_integer(L, 2), domain, physical))
        {
            return luaL_error(L, "event.on%s: RMG hooks only RDRAM addresses", kind);
        }
    }

    std::string id = "rmg-" + std::to_string(script->NextEventId++);

    push_events(L, kind);
    lua_createtable(L, 0, 4);
    lua_pushvalue(L, 1);
    lua_setfield(L, -2, "fn");
    lua_pushstring(L, id.c_str());
    lua_setfield(L, -2, "id");
    // the name is the third argument of the memory hooks, the second of the others
    int nameIndex = memoryHook ? 3 : 2;
    if (lua_type(L, nameIndex) == LUA_TSTRING)
    {
        lua_pushvalue(L, nameIndex);
        lua_setfield(L, -2, "name");
    }
    if (memoryHook)
    {
        lua_pushboolean(L, 1);
        lua_setfield(L, -2, "hook");
    }
    lua_rawseti(L, -2, static_cast<lua_Integer>(lua_rawlen(L, -2)) + 1);
    lua_pop(L, 1);

    if (memoryHook)
    {
        lua_pushvalue(L, 1);
        int functionRef = luaL_ref(L, LUA_REGISTRYINDEX);
        add_hook(script, static_cast<int>(lua_tointeger(L, lua_upvalueindex(3))), physical, id, functionRef);
    }

    lua_pushstring(L, id.c_str());
    return 1;
}

// event.unregisterbyid(id) / unregisterbyname(name): the field is upvalue 1
static int event_unregister(lua_State* L)
{
    l_Script* script  = get_script(L);
    const char* field = lua_tostring(L, lua_upvalueindex(1));
    const char* value = luaL_checkstring(L, 1);
    bool removed = false;
    std::vector<std::string> removedHooks;

    lua_getfield(L, LUA_REGISTRYINDEX, L_EVENTS_KEY);
    lua_pushnil(L);
    while (lua_next(L, -2) != 0)
    {
        // the kind's list is at -1
        lua_Integer length = static_cast<lua_Integer>(lua_rawlen(L, -1));
        for (lua_Integer i = length; i >= 1; i--)
        {
            lua_rawgeti(L, -1, i);
            lua_getfield(L, -1, field);
            bool match = lua_type(L, -1) == LUA_TSTRING && std::strcmp(lua_tostring(L, -1), value) == 0;
            lua_pop(L, 1);
            // (the entry is at -1)
            bool hook = lua_getfield(L, -1, "hook") != LUA_TNIL;
            lua_pop(L, 1);
            if (match && hook)
            {
                lua_getfield(L, -1, "id");
                removedHooks.push_back(lua_tostring(L, -1));
                lua_pop(L, 1);
            }
            lua_pop(L, 1);
            if (match)
            {
                // table.remove(list, i)
                for (lua_Integer j = i; j < length; j++)
                {
                    lua_rawgeti(L, -1, j + 1);
                    lua_rawseti(L, -2, j);
                }
                lua_pushnil(L);
                lua_rawseti(L, -2, length);
                length--;
                removed = true;
            }
        }
        lua_pop(L, 1);
    }
    lua_pop(L, 1);

    for (const std::string& id : removedHooks)
    {
        remove_hooks(script, &id);
    }

    lua_pushboolean(L, removed);
    return 1;
}

//
// Running scripts
//

static int message_handler(lua_State* L)
{
    const char* message = lua_tostring(L, 1);
    if (message == nullptr)
    {
        message = luaL_tolstring(L, 1, nullptr);
    }
    luaL_traceback(L, L, message, 1);
    return 1;
}

// require() finds modules next to the script (Archipelago's json.lua, base64.lua, ...);
// this reads them with the path as the OS has it, so non-ASCII folders work
static int script_searcher(lua_State* L)
{
    std::string name = luaL_checkstring(L, 1);
    std::replace(name.begin(), name.end(), '.', '/');

    const char* directory = lua_tostring(L, lua_upvalueindex(1));
    std::filesystem::path base = std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(directory)));
    std::filesystem::path candidates[] =
    {
        base / std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>((name + ".lua").c_str()))),
        base / std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(name.c_str()))) / "init.lua",
    };

    for (const std::filesystem::path& candidate : candidates)
    {
        std::ifstream file(candidate, std::ios::binary);
        if (!file.is_open())
        {
            continue;
        }

        std::stringstream contents;
        contents << file.rdbuf();
        std::string data = contents.str();
        std::u8string u8path = candidate.u8string();
        std::string path(u8path.begin(), u8path.end());
        std::string chunkName = "@" + candidate.filename().string();

        if (luaL_loadbuffer(L, data.data(), data.size(), chunkName.c_str()) != LUA_OK)
        {
            return luaL_error(L, "error loading module '%s' from file '%s':\n\t%s", lua_tostring(L, 1), path.c_str(), lua_tostring(L, -1));
        }
        lua_pushstring(L, path.c_str());
        return 2;
    }

    lua_pushfstring(L, "no file '%s.lua' next to the script", name.c_str());
    return 1;
}

// the part of the API written in Lua: client.getconfig, bizstring, and the errors
// for what RMG doesn't have (a function a library lacks raises an error naming it
// when it's called; the libraries RMG leaves out are there for that too)
static const char* l_Prelude = R"lua(
-- client.getconfig().PreferredCores is a .NET dictionary in BizHawk, which
-- connector_bizhawk_generic.lua goes through with Keys:GetEnumerator()
local function dictionary(t)
    local keys = {}
    for k in pairs(t) do keys[#keys + 1] = k end
    local Keys = {}
    function Keys:GetEnumerator()
        local i = 0
        local enumerator = {}
        function enumerator:MoveNext()
            i = i + 1
            self.Current = keys[i]
            return keys[i] ~= nil
        end
        return enumerator
    end
    return setmetatable(t, {__index = {Keys = Keys}})
end
function client.getconfig()
    return {PreferredCores = dictionary({N64 = "Mupen64Plus"})}
end

-- bizstring, BizHawk's string helpers (positions are 0-based, as in .NET)
local function plain_find(s, pattern, from)
    return string.find(s, pattern, from, true)
end
bizstring = {}
function bizstring.hex(n) return string.format("%X", math.tointeger(n) or 0) end
function bizstring.octal(n) return string.format("%o", math.tointeger(n) or 0) end
function bizstring.binary(n)
    n = math.tointeger(n) or 0
    if n == 0 then return "0" end
    local digits = {}
    while n ~= 0 do
        digits[#digits + 1] = tostring(n & 1)
        n = n >> 1
    end
    return string.reverse(table.concat(digits))
end
function bizstring.trim(s) return (string.gsub(tostring(s), "^%s*(.-)%s*$", "%1")) end
function bizstring.toupper(s) return string.upper(s) end
function bizstring.tolower(s) return string.lower(s) end
function bizstring.contains(s, part) return plain_find(s, part, 1) ~= nil end
function bizstring.startswith(s, part) return string.sub(s, 1, #part) == part end
function bizstring.endswith(s, part) return part == "" or string.sub(s, -#part) == part end
function bizstring.substring(s, position, length)
    return string.sub(s, position + 1, length and (position + length) or #s)
end
function bizstring.remove(s, position, count)
    return string.sub(s, 1, position) .. (count and string.sub(s, position + count + 1) or "")
end
function bizstring.replace(s, old, new)
    if old == "" then return s end
    local result, from = {}, 1
    while true do
        local first, last = plain_find(s, old, from)
        if first == nil then break end
        result[#result + 1] = string.sub(s, from, first - 1) .. new
        from = last + 1
    end
    result[#result + 1] = string.sub(s, from)
    return table.concat(result)
end
function bizstring.pad_start(s, width, padding)
    padding = (padding and padding ~= "") and string.sub(padding, 1, 1) or " "
    return string.rep(padding, width - #s) .. s
end
function bizstring.pad_end(s, width, padding)
    padding = (padding and padding ~= "") and string.sub(padding, 1, 1) or " "
    return s .. string.rep(padding, width - #s)
end
function bizstring.split(s, separator)
    local parts, from = {}, 1
    separator = (separator and separator ~= "") and separator or " "
    while true do
        local first, last = plain_find(s, separator, from)
        if first == nil then break end
        parts[#parts + 1] = string.sub(s, from, first - 1)
        from = last + 1
    end
    parts[#parts + 1] = string.sub(s, from)
    return parts
end

-- a function a library doesn't have raises an error naming it when it's called
local function missing(name, library)
    return setmetatable(library or {}, {__index = function(_, key)
        return function()
            error(name .. "." .. tostring(key) .. " isn't available in RMG's Lua scripts", 2)
        end
    end})
end
for _, name in ipairs({"memory", "mainmemory", "bit", "bizstring", "emu", "event", "gameinfo", "client",
                       "console", "joypad", "savestate", "memorysavestate", "forms", "input"}) do
    _G[name] = missing(name, _G[name])
end
for _, name in ipairs({"tastudio", "movie", "SQL", "comm", "userdata",
                       "nes", "snes", "genesis", "gb", "gba", "nds", "sms", "pce"}) do
    _G[name] = missing(name)
end
)lua";

static void open_api(lua_State* L, l_Script* script)
{
    luaL_openlibs(L);

    // print and os.exit
    lua_pushcfunction(L, lua_print);
    lua_setglobal(L, "print");
    lua_getglobal(L, "os");
    lua_pushcfunction(L, os_exit);
    lua_setfield(L, -2, "exit");
    lua_pop(L, 1);

    // memory and mainmemory
    push_memory_library(L, false);
    lua_setglobal(L, "memory");
    push_memory_library(L, true);
    lua_setglobal(L, "mainmemory");

    // emu
    static const luaL_Reg emuFunctions[] =
    {
        {"frameadvance", emu_frameadvance}, {"yield", emu_yield}, {"framecount", emu_framecount},
        {"lagcount", emu_lagcount}, {"islagged", emu_islagged}, {"getdisplaytype", emu_getdisplaytype},
        {"getregister", emu_getregister}, {"getregisters", emu_getregisters}, {"setregister", emu_setregister},
        {nullptr, nullptr}
    };
    luaL_newlib(L, emuFunctions);
    lua_pushstring(L, "N64");
    lua_pushcclosure(L, push_string_upvalue, 1);
    lua_setfield(L, -2, "getsystemid");
    lua_setglobal(L, "emu");

    // client (getconfig is in the prelude)
    static const luaL_Reg clientFunctions[] =
    {
        {"pause", client_pause}, {"unpause", client_unpause}, {"togglepause", client_togglepause},
        {"ispaused", client_ispaused}, {"speedmode", client_speedmode},
        {"get_approx_framerate", client_get_approx_framerate}, {"saveram", client_saveram},
        {nullptr, nullptr}
    };
    luaL_newlib(L, clientFunctions);
    lua_pushstring(L, L_BIZHAWK_VERSION);
    lua_pushcclosure(L, push_string_upvalue, 1);
    lua_setfield(L, -2, "getversion");
    for (int i = 0; i < 2; i++)
    {
        lua_pushinteger(L, i);
        lua_pushcclosure(L, client_screensize, 1);
        lua_setfield(L, -2, i == 0 ? "screenwidth" : "screenheight");
        lua_pushinteger(L, i);
        lua_pushcclosure(L, client_buffersize, 1);
        lua_setfield(L, -2, i == 0 ? "bufferwidth" : "bufferheight");
    }
    lua_setglobal(L, "client");

    // gameinfo
    static const luaL_Reg gameinfoFunctions[] =
    {
        {"getromname", gameinfo_getromname}, {"getromhash", gameinfo_getromhash}, {"indatabase", gameinfo_indatabase},
        {nullptr, nullptr}
    };
    luaL_newlib(L, gameinfoFunctions);
    lua_setglobal(L, "gameinfo");

    lua_newtable(L);
    lua_pushcfunction(L, input_getmouse);
    lua_setfield(L, -2, "getmouse");
    lua_setglobal(L, "input");

    // Scripts can unconditionally clean up on exit. RMG has no forms to destroy.
    lua_newtable(L);
    lua_pushcfunction(L, push_nothing);
    lua_setfield(L, -2, "destroyall");
    lua_setglobal(L, "forms");

    static const luaL_Reg guiFunctions[] =
    {
        {"addmessage", gui_addmessage}, {"text", gui_text}, {"pixelText", gui_text},
        {"drawText", gui_draw_text}, {"drawRectangle", gui_draw_rectangle}, {"clearGraphics", gui_clear_graphics},
        {nullptr, nullptr}
    };
    luaL_newlib(L, guiFunctions);
    lua_newtable(L);
    lua_pushcfunction(L, gui_index);
    lua_setfield(L, -2, "__index");
    lua_setmetatable(L, -2);
    lua_setglobal(L, "gui");

    // console
    static const luaL_Reg consoleFunctions[] =
    {
        {"log", console_log}, {"write", console_log}, {"writeline", console_log}, {"clear", console_clear},
        {nullptr, nullptr}
    };
    luaL_newlib(L, consoleFunctions);
    lua_setglobal(L, "console");

    // joypad
    static const luaL_Reg joypadFunctions[] =
    {
        {"get", joypad_get}, {"set", joypad_set},
        {nullptr, nullptr}
    };
    luaL_newlib(L, joypadFunctions);
    lua_setglobal(L, "joypad");

    // savestate
    lua_newtable(L);
    lua_pushcfunction(L, savestate_save);
    lua_setfield(L, -2, "save");
    lua_pushcfunction(L, savestate_load);
    lua_setfield(L, -2, "load");
    lua_pushboolean(L, 0);
    lua_pushcclosure(L, savestate_slot, 1);
    lua_setfield(L, -2, "saveslot");
    lua_pushboolean(L, 1);
    lua_pushcclosure(L, savestate_slot, 1);
    lua_setfield(L, -2, "loadslot");
    lua_setglobal(L, "savestate");

    // memorysavestate
    static const luaL_Reg memorysavestateFunctions[] =
    {
        {"savecorestate", memorysavestate_savecorestate}, {"loadcorestate", memorysavestate_loadcorestate},
        {"removestate", memorysavestate_removestate}, {"clearstatesregistry", memorysavestate_clearstatesregistry},
        {nullptr, nullptr}
    };
    luaL_newlib(L, memorysavestateFunctions);
    lua_setglobal(L, "memorysavestate");

    // bit
    static const luaL_Reg bitFunctions[] =
    {
        {"band", bit_band}, {"bor", bit_bor}, {"bxor", bit_bxor}, {"bnot", bit_bnot},
        {"lshift", bit_lshift}, {"rshift", bit_rshift}, {"arshift", bit_arshift},
        {"rol", bit_rol}, {"ror", bit_ror}, {"check", bit_check}, {"set", bit_set}, {"clear", bit_clear},
        {"byteswap_16", bit_byteswap_16}, {"byteswap_32", bit_byteswap_32}, {"byteswap_64", bit_byteswap_64},
        {nullptr, nullptr}
    };
    luaL_newlib(L, bitFunctions);
    lua_setglobal(L, "bit");

    // event
    lua_newtable(L);
    lua_setfield(L, LUA_REGISTRYINDEX, L_EVENTS_KEY);
    lua_newtable(L);
    struct EventKind
    {
        const char* Function;
        const char* Kind;
        int Hook; // the core's kind of memory hook, -1 for the others
    };
    static const EventKind events[] =
    {
        {"onframeend", "frameend", -1},
        {"onframestart", "framestart", -1},
        {"onexit", "exit", -1},
        {"onloadstate", "loadstate", -1},
        {"onsavestate", "savestate", -1},
        {"oninputpoll", "inputpoll", -1},
        {"onmemoryexecute", "memoryexecute", 0},
        {"onmemoryread", "memoryread", 1},
        {"onmemorywrite", "memorywrite", 2},
    };
    for (const EventKind& event : events)
    {
        lua_pushstring(L, event.Kind);
        lua_pushboolean(L, event.Hook >= 0);
        lua_pushinteger(L, event.Hook);
        lua_pushcclosure(L, event_register, 3);
        lua_setfield(L, -2, event.Function);
    }
    lua_pushstring(L, "id");
    lua_pushcclosure(L, event_unregister, 1);
    lua_setfield(L, -2, "unregisterbyid");
    lua_pushstring(L, "name");
    lua_pushcclosure(L, event_unregister, 1);
    lua_setfield(L, -2, "unregisterbyname");
    lua_setglobal(L, "event");

    // require: RMG's socket module, and modules next to the script
    lua_getglobal(L, "package");
    lua_getfield(L, -1, "preload");
    lua_pushcfunction(L, CoreLuaOpenSocket);
    lua_setfield(L, -2, "socket");
    lua_pop(L, 1);

    std::u8string directory = script->Path.parent_path().u8string();
    std::string directoryString(directory.begin(), directory.end());

    lua_getfield(L, -1, "path");
    std::string path = directoryString + "/?.lua;" + directoryString + "/?/init.lua;" + lua_tostring(L, -1);
    lua_pop(L, 1);
    lua_pushstring(L, path.c_str());
    lua_setfield(L, -2, "path");

    // package.searchers: preload, then ours, then Lua's
    lua_getfield(L, -1, "searchers");
    for (lua_Integer i = static_cast<lua_Integer>(lua_rawlen(L, -1)); i >= 2; i--)
    {
        lua_rawgeti(L, -1, i);
        lua_rawseti(L, -2, i + 1);
    }
    lua_pushstring(L, directoryString.c_str());
    lua_pushcclosure(L, script_searcher, 1);
    lua_rawseti(L, -2, 2);
    lua_pop(L, 2);

    // what's simpler in Lua
    if (luaL_loadbuffer(L, l_Prelude, std::strlen(l_Prelude), "=RMG") != LUA_OK)
    {
        lua_error(L);
    }
    lua_call(L, 0, 0);
}

// calls a kind of event's functions; false (with the error) when one failed
static bool call_events(l_Script* script, const char* kind, std::string& error)
{
    GameMods::ScriptLocale locale; // (numbers as text the same everywhere: "1.5", not "1,5")
    lua_State* L = script->L;

    // a copy of the list, as a function may register or unregister others
    push_events(L, kind);
    lua_Integer length = static_cast<lua_Integer>(lua_rawlen(L, -1));
    if (length == 0)
    {
        lua_pop(L, 1);
        return true;
    }
    lua_createtable(L, static_cast<int>(length), 0);
    for (lua_Integer i = 1; i <= length; i++)
    {
        lua_rawgeti(L, -2, i);
        lua_getfield(L, -1, "fn");
        lua_rawseti(L, -3, i);
        lua_pop(L, 1);
    }
    lua_remove(L, -2);

    for (lua_Integer i = 1; i <= length; i++)
    {
        lua_pushcfunction(L, message_handler);
        lua_rawgeti(L, -2, i);
        if (lua_pcall(L, 0, 0, -2) != LUA_OK)
        {
            error = lua_tostring(L, -1) != nullptr ? lua_tostring(L, -1) : "unknown error";
            lua_pop(L, 3);
            return false;
        }
        lua_pop(L, 1);
    }
    lua_pop(L, 1);
    return true;
}

static void stop_script(l_Script* script)
{
    if (script->L == nullptr)
    {
        return;
    }

    std::string error;
    if (!call_events(script, "exit", error))
    {
        output(script, error);
    }

    remove_hooks(script, nullptr);
    script->Drawings.clear();
    script->Displayed.clear();
    script->UsesMouse = false;
    lua_close(script->L);
    script->L      = nullptr;
    script->Thread = nullptr;
}

static void fail_script(l_Script* script, const std::string& error)
{
    output(script, error);
    stop_script(script);
    report_state(script, CoreLuaScriptState::Error, error);
}

static void start_script(l_Script* script)
{
    GameMods::ScriptLocale locale;
    script->RanThisGame = true;
    script->BodyDone    = false;
    script->WaitingForFrame = false;
    script->Domain      = l_Domain::RDRAM;
    script->NextEventId = 1;
    script->WarnedHooks = false;

    std::ifstream file(script->Path, std::ios::binary);
    if (!file.is_open())
    {
        output(script, "can't open " + script->Path.string());
        report_state(script, CoreLuaScriptState::Error, "can't open the file");
        return;
    }
    std::stringstream contents;
    contents << file.rdbuf();
    std::string data = contents.str();

    lua_State* L = luaL_newstate();
    if (L == nullptr)
    {
        report_state(script, CoreLuaScriptState::Error, "out of memory");
        return;
    }
    *static_cast<l_Script**>(lua_getextraspace(L)) = script;
    script->L = L;

    // the API's setup errors (out of memory) end up here
    lua_pushcfunction(L, [](lua_State* L) -> int
    {
        open_api(L, get_script(L));
        return 0;
    });
    if (lua_pcall(L, 0, 0, 0) != LUA_OK)
    {
        fail_script(script, lua_tostring(L, -1) != nullptr ? lua_tostring(L, -1) : "can't set up Lua");
        return;
    }

    std::string chunkName = "@" + script->Path.filename().string();
    if (luaL_loadbuffer(L, data.data(), data.size(), chunkName.c_str()) != LUA_OK)
    {
        fail_script(script, lua_tostring(L, -1));
        return;
    }

    // the main chunk's coroutine, kept in the registry
    script->Thread = lua_newthread(L);
    lua_pushvalue(L, -1);
    luaL_ref(L, LUA_REGISTRYINDEX);
    lua_pop(L, 1);
    lua_xmove(L, script->Thread, 1);

    report_state(script, CoreLuaScriptState::Running);
}

static void run_script(l_Script* script)
{
    GameMods::ScriptLocale locale;
    std::string error;

    if (script->BodyDone)
    {
        return;
    }

    script->WaitingForFrame = false;
    int results = 0;
    int ret = lua_resume(script->Thread, script->L, 0, &results);
    if (ret == LUA_YIELD)
    {
        lua_pop(script->Thread, results);
        return;
    }

    if (ret != LUA_OK)
    {
        const char* message = lua_tostring(script->Thread, -1);
        luaL_traceback(script->L, script->Thread, message != nullptr ? message : "unknown error", 0);
        error = lua_tostring(script->L, -1);
        lua_pop(script->L, 1);
        fail_script(script, error);
        return;
    }

    // the main chunk ended: the script goes on while it has functions for every frame
    script->BodyDone = true;
    lua_settop(script->Thread, 0);
    if (frame_event_count(script->L) == 0)
    {
        stop_script(script);
        output(script, "(the script finished)");
        report_state(script, CoreLuaScriptState::Stopped);
    }
}

static std::vector<std::shared_ptr<l_Script>> running_scripts(void)
{
    std::vector<std::shared_ptr<l_Script>> scripts;
    std::lock_guard<std::mutex> lock(l_Mutex);
    for (const std::shared_ptr<l_Script>& script : l_Scripts)
    {
        if (script->L != nullptr)
        {
            scripts.push_back(script);
        }
    }
    return scripts;
}

// calls a kind of event's functions in every running script
static void call_all_events(const char* kind)
{
    for (const std::shared_ptr<l_Script>& script : running_scripts())
    {
        std::string error;
        if (script->L != nullptr && !call_events(script.get(), kind, error))
        {
            fail_script(script.get(), error);
        }
    }
}

// the core's memory hooks (DebugSetMemoryHooks): the functions of the hooks on the
// bytes the access covers (an execute hook: the instruction's address) run with the
// address, the value (0 for execute) and flags (0), as BizHawk calls them
static void call_hooks(int kind, uint32_t address, uint32_t size, uint64_t value)
{
    GameMods::ScriptLocale locale;
    uint32_t physical;
    if ((address & 0xc0000000) == 0x80000000)
    {
        physical = address & 0x1fffffff;
    }
    else if (address < 0x00800000)
    {
        physical = address;
    }
    else
    {
        return;
    }

    std::vector<l_Hook> hooks;
    for (const l_Hook& hook : l_Hooks)
    {
        if (hook.Kind == kind && hook.Address >= physical && hook.Address < physical + std::max<uint32_t>(size, 1))
        {
            hooks.push_back(hook);
        }
    }

    std::vector<std::pair<l_Script*, std::string>> failed;
    for (const l_Hook& hook : hooks)
    {
        lua_State* L = hook.Script->L;
        if (L == nullptr || std::any_of(failed.begin(), failed.end(), [&](const auto& f) { return f.first == hook.Script; }))
        {
            continue;
        }

        lua_pushcfunction(L, message_handler);
        lua_rawgeti(L, LUA_REGISTRYINDEX, hook.FunctionRef);
        lua_pushinteger(L, address);
        lua_pushinteger(L, static_cast<lua_Integer>(value));
        lua_pushinteger(L, 0);
        if (lua_pcall(L, 3, 0, -5) != LUA_OK)
        {
            failed.push_back({hook.Script, lua_tostring(L, -1) != nullptr ? lua_tostring(L, -1) : "unknown error"});
            lua_pop(L, 1);
        }
        lua_pop(L, 1);
    }

    for (const auto& [script, error] : failed)
    {
        fail_script(script, error);
    }
}

static void hook_execute(uint32_t pc)
{
    call_hooks(0, pc, 1, 0);
}

static void hook_read(uint32_t pc, uint32_t address, uint32_t size, uint64_t* value)
{
    call_hooks(1, address, size, *value);
}

static void hook_write(uint32_t pc, uint32_t address, uint32_t size, uint64_t* value)
{
    call_hooks(2, address, size, *value);
}

// the core's input callback (M64CMD_SET_INPUT_CALLBACK): joypad.set's buttons for
// this frame, what joypad.get returns, and event.oninputpoll once the game polled
static void input_callback(int port, unsigned int* buttons)
{
    if (port < 0)
    {
        l_PolledThisFrame = true;
        call_all_events("inputpoll");
        return;
    }
    if (port > 3 || buttons == nullptr)
    {
        return;
    }

    *buttons = (*buttons & ~l_JoypadSetMask[port]) | (l_JoypadSetValue[port] & l_JoypadSetMask[port]);
    l_Joypad[port] = *buttons;
}

// Close the completed VI before frame-end handlers set input for the next one.
static void finish_frame(void)
{
    // a frame without a controller read is lagged
    l_IsLagged = !l_PolledThisFrame;
    if (l_IsLagged)
    {
        l_LagCount++;
    }
    l_PolledThisFrame = false;

    // joypad.set lasts a frame
    std::fill(std::begin(l_JoypadSetMask), std::end(l_JoypadSetMask), 0);
    std::fill(std::begin(l_JoypadSetValue), std::end(l_JoypadSetValue), 0);

    auto now = std::chrono::steady_clock::now();
    l_FrameTimes.push_back(now);
    while (l_FrameTimes.size() > 2 && now - l_FrameTimes.front() > std::chrono::seconds(1))
    {
        l_FrameTimes.pop_front();
    }

    // the core has made or loaded the states removed since the last frame
    l_RemovedMemoryStates.clear();
}

static bool operator==(const CoreLuaDrawing& a, const CoreLuaDrawing& b)
{
    return std::tie(a.X, a.Y, a.Width, a.Height, a.FontSize, a.Text, a.Foreground, a.Background) ==
           std::tie(b.X, b.Y, b.Width, b.Height, b.FontSize, b.Text, b.Foreground, b.Background);
}

static void tick(bool frameEnded)
{
    l_ResumeBeforeFrame = false;
    std::vector<std::shared_ptr<l_Script>> scripts;
    {
        std::lock_guard<std::mutex> lock(l_Mutex);
        scripts = l_Scripts;
        l_FrameMouse = l_Press.Left || l_Press.Right || l_Press.Middle ? l_Press : l_Mouse;
        if (frameEnded)
            l_Press = {};
    }

    refresh_memory();
    if (l_Rdram == nullptr)
    {
        return;
    }

    if (frameEnded)
    {
        finish_frame();
    }

    // a savestate was loaded or saved since the last tick
    if (l_StateLoadedPending.exchange(false))
    {
        call_all_events("loadstate");
    }
    if (l_StateSavedPending.exchange(false))
    {
        call_all_events("savestate");
    }

    for (const std::shared_ptr<l_Script>& script : scripts)
    {
        bool enabled, restart, removed;
        {
            std::lock_guard<std::mutex> lock(l_Mutex);
            enabled  = script->Enabled;
            restart  = script->RestartRequested;
            removed  = script->Removed;
            script->RestartRequested = false;
        }

        if (removed)
        {
            stop_script(script.get());
            continue;
        }

        if (script->L != nullptr && (restart || !enabled))
        {
            stop_script(script.get());
            if (!enabled)
            {
                report_state(script.get(), CoreLuaScriptState::Stopped);
            }
        }

        if (enabled && script->L == nullptr && (restart || !script->RanThisGame))
        {
            start_script(script.get());
        }

        if (frameEnded)
        {
            script->UsesMouse = false;
        }
    }

    if (frameEnded)
    {
        call_all_events("frameend");
    }

    bool usesMouse = false;
    std::vector<CoreLuaDrawing> drawings;
    for (const auto& script : scripts)
    {
        if (script->L == nullptr)
            continue;
        if (frameEnded || (!script->WaitingForFrame && !script->BodyDone))
        {
            run_script(script.get());
            script->Displayed.swap(script->Drawings);
            script->Drawings.clear();
        }
        usesMouse |= script->UsesMouse;
        drawings.insert(drawings.end(), script->Displayed.begin(), script->Displayed.end());
    }

    std::lock_guard<std::mutex> lock(l_Mutex);
    l_UsesMouse = usesMouse;
    // Keep the rendered texture reusable when a script redraws the same prompt.
    if (drawings.empty())
    {
        l_Graphics.reset();
    }
    else if (!l_Graphics || *l_Graphics != drawings)
    {
        l_Graphics = std::make_shared<const std::vector<CoreLuaDrawing>>(std::move(drawings));
    }
    std::erase_if(l_Scripts, [](const auto& script) { return script->Removed && !script->L; });
}

static void vi_callback(unsigned int frame, int starting)
{
    l_Frame = frame;
    if (!starting)
    {
        tick(true);
        return;
    }
    if (frame == 0)
    {
        // Run the initial chunk before the first input poll. There is no
        // compiled code to invalidate until the CPU starts.
        auto invalidate = l_ExecutionInvalidateCode;
        l_ExecutionInvalidateCode = nullptr;
        tick(false);
        l_ExecutionInvalidateCode = invalidate;
    }
    else if (l_ResumeBeforeFrame)
    {
        // BizHawk also resumes emu.yield() before starting emulation.
        // A frameadvance waiter must not run twice at this boundary.
        tick(false);
    }
    call_all_events("framestart");
}

// Keep scripts usable with older core libraries that only signal graphics tasks.
static void legacy_frame_callback(unsigned int frame)
{
    vi_callback(frame + 1, 0);
    vi_callback(frame + 1, 1);
}

static void paused_callback(unsigned int)
{
    auto now = std::chrono::steady_clock::now();
    if (now - l_LastPausedTick < L_PAUSED_INTERVAL)
    {
        return;
    }
    l_LastPausedTick = now;

    tick(false);
}

static std::shared_ptr<l_Script> find_script(int id)
{
    for (const std::shared_ptr<l_Script>& script : l_Scripts)
    {
        if (script->Id == id && !script->Removed)
        {
            return script;
        }
    }
    return nullptr;
}

//
// Internal Functions
//

void CoreLuaGameStarting(bool netplay)
{
    CoreRomSettings settings;
    CoreRomHeader header;

    l_RomHash  = CoreGetCurrentRomSettings(settings) ? settings.MD5 : "";
    l_RomName  = settings.GoodName;
    // (the core names a ROM its database doesn't have "<header name> (unknown rom)")
    l_RomInDatabase = !l_RomName.empty() && l_RomName.find("(unknown rom)") == std::string::npos;
    l_RomIsPal = CoreGetCurrentRomHeader(header) && header.SystemType == CoreSystemType::PAL;
    std::transform(l_RomHash.begin(), l_RomHash.end(), l_RomHash.begin(), ::toupper);

    std::vector<std::shared_ptr<l_Script>> waiting;
    {
        std::lock_guard<std::mutex> lock(l_Mutex);
        l_InGame = !netplay;
        for (const std::shared_ptr<l_Script>& script : l_Scripts)
        {
            script->RanThisGame = false;
            if (script->Enabled)
            {
                waiting.push_back(script);
            }
        }
    }

    if (netplay)
    {
        // the scripts wait for a game that isn't a netplay game (the state
        // callback's message says why, for the frontend to show)
        for (const std::shared_ptr<l_Script>& script : waiting)
        {
            report_state(script.get(), CoreLuaScriptState::Waiting, "netplay");
        }
        return;
    }

    m64p_dynlib_handle handle  = m64p::Core.GetHandle();
    l_DebugMemGetPointer       = reinterpret_cast<ptr_DebugMemGetPointer>(CoreGetLibrarySymbol(handle, "DebugMemGetPointer"));
    l_DebugMemGetSize          = reinterpret_cast<ptr_DebugMemGetSize>(CoreGetLibrarySymbol(handle, "DebugMemGetSize"));
    l_ExecutionInvalidateCode  = reinterpret_cast<ptr_ExecutionInvalidateCode>(CoreGetLibrarySymbol(handle, "ExecutionInvalidateCode"));
    l_DebugGetCPUDataPtr       = reinterpret_cast<ptr_DebugGetCPUDataPtr>(CoreGetLibrarySymbol(handle, "DebugGetCPUDataPtr"));
    l_DebugSetPC               = reinterpret_cast<ptr_DebugSetPC>(CoreGetLibrarySymbol(handle, "DebugSetPC"));
    l_DebugMemoryStateSize     = reinterpret_cast<ptr_DebugMemoryStateSize>(CoreGetLibrarySymbol(handle, "DebugMemoryStateSize"));
    l_DebugMemoryStateRequest  = reinterpret_cast<ptr_DebugMemoryStateRequest>(CoreGetLibrarySymbol(handle, "DebugMemoryStateRequest"));
    l_LastPausedTick           = std::chrono::steady_clock::now();

    std::fill(std::begin(l_Joypad), std::end(l_Joypad), 0);
    std::fill(std::begin(l_JoypadSetMask), std::end(l_JoypadSetMask), 0);
    l_PolledThisFrame = false;
    l_IsLagged        = false;
    l_LagCount        = 0;
    l_FrameTimes.clear();
    l_StateLoadedPending = false;
    l_StateSavedPending  = false;

    static const m64p_memory_hooks hooks = {hook_execute, nullptr, hook_read, hook_write};
    CoreSetMemoryHookFunctions(CoreMemoryHookOwner::Lua, &hooks);

    if (m64p::Core.DoCommand(M64CMD_SET_VI_CALLBACK, 0, reinterpret_cast<void*>(vi_callback)) != M64ERR_SUCCESS)
    {
        CoreAddCallbackMessage(CoreDebugMessageType::Warning, "Update the Mupen64Plus core for VI-based Lua timing.");
        m64p::Core.DoCommand(M64CMD_SET_FRAME_CALLBACK, 0, reinterpret_cast<void*>(legacy_frame_callback));
    }
    m64p::Core.DoCommand(M64CMD_SET_PAUSED_CALLBACK, 0, reinterpret_cast<void*>(paused_callback));
    m64p::Core.DoCommand(M64CMD_SET_INPUT_CALLBACK, 0, reinterpret_cast<void*>(input_callback));
}

void CoreLuaStateEvent(bool loaded)
{
    if (loaded)
    {
        l_StateLoadedPending = true;
    }
    else
    {
        l_StateSavedPending = true;
    }
}

void CoreLuaGameEnded(void)
{
    // The core has already closed the save files before exit handlers run.
    l_Sram = nullptr;
    l_SramSize = 0;
    if (m64p::Core.DoCommand(M64CMD_SET_VI_CALLBACK, 0, nullptr) != M64ERR_SUCCESS)
        m64p::Core.DoCommand(M64CMD_SET_FRAME_CALLBACK, 0, nullptr);
    m64p::Core.DoCommand(M64CMD_SET_PAUSED_CALLBACK, 0, nullptr);
    m64p::Core.DoCommand(M64CMD_SET_INPUT_CALLBACK, 0, nullptr);
    CoreSetMemoryHookFunctions(CoreMemoryHookOwner::Lua, nullptr);
    if (l_DebugMemoryStateRequest != nullptr)
    {
        l_DebugMemoryStateRequest(0, nullptr);
    }

    std::vector<std::shared_ptr<l_Script>> scripts;
    {
        std::lock_guard<std::mutex> lock(l_Mutex);
        scripts = l_Scripts;
    }

    for (const std::shared_ptr<l_Script>& script : scripts)
    {
        bool running = script->L != nullptr;
        stop_script(script.get());

        bool enabled;
        CoreLuaScriptState state;
        {
            std::lock_guard<std::mutex> lock(l_Mutex);
            enabled = script->Enabled && !script->Removed;
            state   = script->State;
        }
        // a script that's on waits for the next game (one that failed shows its error until then)
        if (enabled && (running || state == CoreLuaScriptState::Running))
        {
            report_state(script.get(), CoreLuaScriptState::Waiting);
        }
    }

    l_Hooks.clear();
    l_MemoryStates.clear();
    l_RemovedMemoryStates.clear();

    std::lock_guard<std::mutex> lock(l_Mutex);
    l_InGame = false;
    l_Graphics.reset();
    l_UsesMouse = false;
    l_Mouse = l_Press = {};
    l_Rdram  = nullptr;
    l_Rom    = nullptr;
    std::erase_if(l_Scripts, [](const std::shared_ptr<l_Script>& script) { return script->Removed; });
}

//
// Exported Functions
//

CORE_EXPORT CoreLuaGraphics CoreLuaGetGraphics(void)
{
    std::lock_guard lock(l_Mutex);
    return l_Graphics;
}

CORE_EXPORT void CoreLuaSetMouse(CoreLuaMouse mouse)
{
    std::lock_guard lock(l_Mutex);
    // Preserve even a press and release between two emulated frames.
    if ((mouse.Left && !l_Mouse.Left) || (mouse.Right && !l_Mouse.Right) || (mouse.Middle && !l_Mouse.Middle))
    {
        l_Press = mouse;
    }
    l_Mouse = mouse;
}

CORE_EXPORT bool CoreLuaUsesMouse(void)
{
    std::lock_guard lock(l_Mutex);
    return l_UsesMouse;
}

CORE_EXPORT void CoreLuaSetCallbacks(std::function<void(int, std::string)> outputCallback,
                                     std::function<void(int, CoreLuaScriptState, std::string)> stateCallback,
                                     std::function<void(std::string)> messageCallback)
{
    std::lock_guard<std::mutex> lock(l_Mutex);
    l_OutputCallback  = outputCallback;
    l_StateCallback   = stateCallback;
    l_MessageCallback = messageCallback;
}

CORE_EXPORT int CoreLuaAddScript(std::filesystem::path path, bool start)
{
    std::shared_ptr<l_Script> script = std::make_shared<l_Script>();
    {
        std::lock_guard<std::mutex> lock(l_Mutex);
        script->Id      = l_NextScriptId++;
        script->Path    = path;
        script->Enabled = start;
        script->State   = start ? CoreLuaScriptState::Waiting : CoreLuaScriptState::Stopped;
        l_Scripts.push_back(script);
    }
    report_state(script.get(), script->State);
    return script->Id;
}

CORE_EXPORT void CoreLuaRemoveScript(int id)
{
    std::lock_guard<std::mutex> lock(l_Mutex);
    std::shared_ptr<l_Script> script = find_script(id);
    if (script == nullptr)
    {
        return;
    }
    script->Removed = true;
    script->Enabled = false;
    // in a game, the emulation thread stops it and lets it go
    if (!l_InGame)
    {
        std::erase_if(l_Scripts, [](const std::shared_ptr<l_Script>& script) { return script->Removed; });
    }
}

CORE_EXPORT void CoreLuaStartScript(int id)
{
    std::shared_ptr<l_Script> script;
    bool inGame;
    {
        std::lock_guard<std::mutex> lock(l_Mutex);
        script = find_script(id);
        if (script == nullptr)
        {
            return;
        }
        script->Enabled          = true;
        script->RestartRequested = true;
        inGame = l_InGame;
    }
    if (!inGame)
    {
        report_state(script.get(), CoreLuaScriptState::Waiting);
    }
}

CORE_EXPORT void CoreLuaStopScript(int id)
{
    std::shared_ptr<l_Script> script;
    bool reportNow;
    {
        std::lock_guard<std::mutex> lock(l_Mutex);
        script = find_script(id);
        if (script == nullptr)
        {
            return;
        }
        script->Enabled          = false;
        script->RestartRequested = false;
        // a running script is stopped (and reported) by the emulation thread
        reportNow = !l_InGame || script->State != CoreLuaScriptState::Running;
    }
    if (reportNow)
    {
        report_state(script.get(), CoreLuaScriptState::Stopped);
    }
}

CORE_EXPORT std::vector<CoreLuaScriptInfo> CoreLuaGetScripts(void)
{
    std::vector<CoreLuaScriptInfo> scripts;
    std::lock_guard<std::mutex> lock(l_Mutex);
    for (const std::shared_ptr<l_Script>& script : l_Scripts)
    {
        if (!script->Removed)
        {
            scripts.push_back({script->Id, script->Path, script->State});
        }
    }
    return scripts;
}

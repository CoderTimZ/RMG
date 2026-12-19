/*
 * RMG-GameMods - the Game Mods' runtime, which runs a game's mods as sandboxed Lua scripts
 *
 * A game's mods are Lua modules: shared ones (like a package's init.lua, the game's addresses and data, which
 * require("<the package's folder>") loads), and one for each feature,
 * which the player turns on or off (a package's manifest.lua lists them and their settings, see RMG-Core's
 * GameMods.hpp). RMG-Core hands them over when the game starts (in netplay, the host's, so everyone
 * runs the host's mods). The scripts can only change the game: they
 * run in a Lua state of their own with no files, network, clock or debug library, a memory limit and an instruction
 * limit (Sandbox.hpp).
 *
 * Several packages can run for a game (Game). A package's modules are "<its folder>.<file>" (its init.lua is
 * "<its folder>"), and require(name) and state_of(name) find a module from the code that calls (the file it's in): its
 * own package's <name>.lua, else the module of that full name (see resolveModule): another package's are
 * "<folder>.<file>", or "<folder>" for its init.lua. config is the settings of the package of the code that reads it,
 * and only those; config_of(package) is another package's.
 *
 * Every netplay machine has to run them identically, rollback has to bring them back exactly as they were, and a
 * save state has to hold them, so everything that changes while the game runs is data the host can write as bytes
 * (Serializer.hpp):
 *
 * - The scripts keep what they change in `state`, a table only the host holds: state.<module> for each module. A
 *   module declares its part at its top, local S = state{field = default, ...}, and reads and writes it through S
 *   (a table whose metatable points at the module's part of `state`, again each time `state` is replaced: loading a
 *   save state, a rollback). state_of(module) is another module's S (nil if it isn't loaded or declares none).
 *   Loading a save state brings back all of it: what came from elsewhere since (a server's, say) a module puts back
 *   itself, if it needs to, in on_state_loaded. Everything else is read-only once the game starts (Sandbox::Freeze).
 * - Hooks are data: a module's function by name (the module's and the function's) and plain arguments. There are no
 *   coroutines or closures to save: what waits for the game for frames is a hook (on_exec_once, on_frame) or a game
 *   call's handler (start_call), which runs when the game gets there.
 * - Short waits: an exec hook (or a game call's handler) can wait for the game partway through, for a game function
 *   that returns at once (call_game). It runs on a coroutine, which no save state or rollback snapshot can hold:
 *   while one waits, the core puts them off (StateReady), so a wait longer than a frame is a script error (reported,
 *   and the wait dropped). Loading a state drops every wait.
 * - The host's own data: the frame, the game's random seed and each module's random stream, and the hooks and game
 *   calls set up while the game runs (the "dynamic" ones).
 *
 * The scripts start in three steps. Each feature that's on is loaded (require: a module's file runs once, and
 * returns its table M). Then each module's M.setup() runs, in the order they loaded (but a feature's that's off,
 * which loads if another module, like a test's, requires it): the hooks it sets up are
 * "static": they're part of the scripts rather than of their state, so they're never saved, and a save state made
 * before a feature was on still runs it. Then everything but `state` is frozen, and the game runs: hooks set up from
 * now on are dynamic, and saved with the state.
 *
 * Handlers: handler(...) for exec hooks, with their arguments; memory hooks get the value first, handler(value, ...),
 * and return what the game gets instead (or nil), and emu.pc() is the instruction that reads or writes; a game call's
 * handler gets its result, handler(result, ...). on_exec and on_exec_done hooks (and what goes on after a game call)
 * can call the game and move it on elsewhere (emu.jump). A module can also have M.on_state_loaded(restored), after a
 * save state is loaded (restored: whether it had the module's state).
 *
 * Large data derived from the game's files (decoded or resized images, say) doesn't belong in `state`, which every
 * rollback snapshot copies: the scripts keep it in the cache (cache.get, cache.set), which is never saved or rolled
 * back, and lasts until the game ends. Only what the game's files and the package's assets make, the same on every
 * machine whenever it's made, goes there: the scripts must run the same whether it's there yet or not.
 *
 * A server: a package can talk to a server (its manifest's server names the setting with its address, see
 * Manifest.hpp). The scripts send it text with server.send(text), and get what it sends with on_message handlers. During
 * netplay only one machine talks to it (the speaker, the host in RMG's netplay): what it sends reaches every machine's
 * scripts at the same frame (NetplayMessage), and only the speaker's server.send sends, once the frame is final.
 * A package can also have named servers (its manifest's servers), each its own connection, and the same in netplay:
 * server.send(text, name) sends to one, and on_server_message(name, handler) gets what it sends.
 */
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
#include <xmmintrin.h>
#define GAME_MODS_MXCSR 1
#else
#include <cfenv>
#endif

#include "m64p_types.h"

#include "lauxlib.h"
#include "lua.h"
#include "lualib.h"

#include "Image.hpp"
#include "ScriptLocale.hpp"
#include "Random.hpp"
#include "Runtime.hpp"
#include "Sandbox.hpp"
#include "Serializer.hpp"

extern const char* GameModsLibrary; // (Library.cpp)

namespace
{
// --- The emulator ---

GameMods::Emulator l_Emulator{};

void (*l_SetHook)(uint32_t, int, int) = nullptr;
uint32_t (*l_Pc)() = nullptr;
void (*l_Jump)(uint32_t) = nullptr;
int64_t* l_Gpr = nullptr;
uint8_t* l_Fpr = nullptr;
uint8_t* l_Rdram = nullptr;
uint32_t l_RdramSize = 0;

std::string l_RomName, l_RomMd5;

// --- The scripts ---

lua_State* L = nullptr; // (while a coroutine runs, it: the API's functions work on the stack of the one that runs)
GameMods::Game l_Game; // The game's mods: this machine's, or the host's

enum class Phase
{
    Off,       // No scripts (or they stopped)
    Loading,   // The modules load (require)
    SettingUp, // Their setup() runs: hooks are static
    Running,   // The game runs: everything but `state` is frozen, and hooks are dynamic
};
Phase l_Phase = Phase::Off;

// The Lua state's registry keeps these (by these refs)
int R_STATE = LUA_NOREF;   // `state`
int R_SAVED = LUA_NOREF;   // Module name -> its S (state{...})
int R_HOST = LUA_NOREF;    // The host's dynamic data (see newHostData)
int R_STATIC = LUA_NOREF;  // The static hooks: exec, done, read, write (address -> list), frame, input (lists)
int R_MODULES = LUA_NOREF; // Module name -> its table
int R_ORDER = LUA_NOREF;   // The modules' names, in the order they loaded
int R_NAMES = LUA_NOREF;   // A module's function -> {m = module, h = name}
int R_OWN = LUA_NOREF;     // A package's folder -> its settings (config, config_of); "" -> config for code of no package

// The host's data that isn't in Lua (saved with it)
uint64_t l_Frame = 0;
uint64_t l_Seed = 0;
std::map<std::string, Random::Xoshiro256pp> l_Streams; // Each module's random numbers

// What runs now (not saved: none of it outlasts a call from the emulator)
std::string l_Module;          // The module whose handler (or setup) runs: its random stream
uint32_t l_Executing = 0;      // The address whose Execute hooks run, or 0
bool l_InExecHooks = false;    // on_exec, on_exec_once or on_exec_done hooks run (or what goes on after a game call)
bool l_InMemoryHook = false;   // A read or write hook runs, for the instruction at l_AccessPc
uint32_t l_AccessPc = 0;
lua_Integer l_CallThisRun = 0; // The game call this run of the hooks started (see start_call), or 0
int64_t l_StaticIds = 0;
std::set<std::string> l_Loading; // The modules require() runs now

// Test mode (Game::test): what the tests have, none of which is saved (a save state doesn't have it, and loading one
// leaves it as it is)
int R_TEST = LUA_NOREF;        // The tests' hooks (closures): exec, done, read, write: address -> list of {id, m, f[, t]}
int R_TEST_VARS = LUA_NOREF;   // test.vars()
lua_State* l_Driver = nullptr; // The coroutine the tests run on (rmg.test's run), or none
int l_DriverRef = LUA_NOREF;
uint64_t l_TestFrame = 0;      // The frames since the game started (the scripts' frame changes as states load)
uint64_t l_DriverWakes = 0;    // The frame the tests go on in
lua_Integer l_TestIds = 0;
bool l_TestHolding[4] = {};
uint32_t l_TestInput[4] = {};
uint64_t l_InputPolls[4] = {};
uint64_t l_StateLoads = 0;

// The coroutines exec hooks and game call handlers run on (see "Short waits"): one that's done goes back to the pool
struct Thread
{
    int ref = LUA_NOREF; // (in the registry)
    lua_State* co = nullptr;
    std::string module, where, name; // the handler's module, what it is, and its name (for errors)
    uint64_t since = 0;              // the frame it started waiting in
    std::string what;                // what it waits for
};
std::vector<int> l_ThreadPool;

// A single static hook with no arguments is common in inner loops. Keep its
// function rooted in the registry and its names ready for profiling and errors.
struct StaticHook
{
    int function;
    bool done;
    std::string module, name;
};
std::unordered_map<uint32_t, StaticHook> l_StaticHooks;
std::map<lua_Integer, Thread> l_Waiting;              // The coroutines that wait, by their wait's number
lua_Integer l_WaitSeq = 0; // (the last wait's number: from 1 again when none waits, so the same on every machine,
                           // also one that ran the frame again after a rollback: the calls' data has them)
Thread* l_Coroutine = nullptr;                       // The coroutine that runs now, or none
lua_Integer l_Yielding = 0;                          // (the wait the running coroutine starts)
void dropWaits(const std::function<bool(const Thread&)>& which);

// The instruction limit of one call from the emulator: a script that runs longer is stopped (the same on every
// machine, since it counts instructions)
constexpr int STEP = 1000;
constexpr uint64_t MAX_STEPS = 20000; // x STEP instructions
uint64_t l_Steps = 0;

// The memory limit
constexpr size_t MEMORY_LIMIT = 256u << 20;
size_t l_Memory = 0;

// The core's hooks: how many of the scripts' hooks are on each word, by kind (M64HOOK_*)
std::unordered_map<uint32_t, int> l_HookCounts[3];
std::unordered_set<uint32_t> l_CoreHooks[3];

// --- Messages and netplay ---

bool l_Netplay = false;
bool l_Speaker = false; // Whether this machine talks to the server for everyone (NETPLAY_FRAME_SPEAKER)
uint32_t l_NetFrame = 0, l_NetFinal = 0;

// A message for the log (or a save state the scripts save, or a message they send the server), which during netplay
// waits until its frame is final (a frame run again after a rollback would log it again): see afterFinal() in the D
// plugins' plugin.d
struct Effect
{
    uint32_t frame;
    uint64_t sequence;
    int level;
    std::string text;
    int slot = -1;     // (a save state to save in this slot, instead of a message)
    int screenshotWidth = -1; // (with send: a screenshot with the text, this wide (0: as drawn), not a message)
    std::string server;       // (with send: the named server's name, or empty for the game's server)
    bool send = false; // (text is for the server)
};
std::deque<Effect> l_Effects;
uint64_t l_EffectsPlanned = 0;
uint32_t l_EffectsDoneBefore = 0;
std::unordered_set<std::string> l_ErrorsShown; // (a hook that fails every frame is reported once)

// Rollback's snapshots (the host keeps them itself: they're as big as the scripts' state, which changes)
struct Snapshot
{
    std::vector<uint8_t> data;
    uint64_t effectsPlanned;
};
std::map<uint32_t, Snapshot> l_Snapshots;
std::vector<std::vector<uint8_t>> l_SpareBuffers;
std::vector<uint8_t> l_SaveBuffer; // (StateSave's)
// The state just hashed at VI end can also be the next rollback
// snapshot. Every entry into Lua invalidates it, even within a VI.
std::vector<uint8_t> l_HashedState;
bool l_SaveVanilla = false;        // (test mode: the next save state has no scripts' state, see test.save_state)
std::vector<std::string> l_TestErrors; // (test mode: the scripts' errors since test.errors() last took them)

void output(int level, const std::string& text)
{
    // (test mode: every error is one the tests see, and the tests' log has it)
    if (l_Game.test && level == M64MSG_ERROR)
    {
        l_TestErrors.push_back(text);
        if (l_Emulator.test.log != nullptr)
            l_Emulator.test.log(("ERROR " + text).c_str());
    }
    if (level == M64MSG_ERROR && !l_ErrorsShown.insert(text).second)
        return;
    if (l_Emulator.message != nullptr)
        l_Emulator.message(level, text.c_str());
    else
        std::fprintf(level <= M64MSG_WARNING ? stderr : stdout, "%s\n", text.c_str());
}

void message(int level, const std::string& text)
{
    if (!l_Netplay)
        return output(level, text);
    if (l_NetFrame < l_EffectsDoneBefore)
        return;
    l_Effects.push_back({l_NetFrame, ++l_EffectsPlanned, level, text});
}

// A save state in a slot, as the player's key saves one: in netplay, only the host's (guests save none), once the frame
// is final
void saveState(int slot)
{
    if (l_Emulator.saveState == nullptr || !l_Game.host)
        return;
    if (!l_Netplay)
        return l_Emulator.saveState(slot);
    if (l_NetFrame < l_EffectsDoneBefore)
        return;
    l_Effects.push_back({l_NetFrame, ++l_EffectsPlanned, 0, std::string(), slot});
}

// Whether the game has the server (a named server's name, or empty for the game's server) and its address is set
bool serverOn(const std::string& server)
{
    if (server.empty())
        return !l_Game.server.empty();
    auto named = l_Game.servers.find(server);
    return named != l_Game.servers.end() && !named->second.empty();
}

// A message for a server (a named server's name, or empty for the game's), if the game has it: during netplay only the
// speaker sends, once the frame is final
struct TestSent
{
    std::string server;
    std::string text;
};
std::vector<TestSent> l_TestSent; // (test mode: what the scripts sent, for test.sent())
void sendToServer(std::string text, std::string server)
{
    if (l_Game.test)
        return l_TestSent.push_back({std::move(server), std::move(text)});
    if (!serverOn(server) || l_Emulator.serverSend == nullptr)
        return;
    if (!l_Netplay)
        return l_Emulator.serverSend(server, text.data(), static_cast<uint32_t>(text.size()));
    if (!l_Speaker || l_NetFrame < l_EffectsDoneBefore)
        return;
    Effect e{l_NetFrame, ++l_EffectsPlanned, 0, std::move(text)};
    e.send = true;
    e.server = std::move(server);
    l_Effects.push_back(std::move(e));
}

// A screenshot for the server, with the text: as sendToServer, but what's sent is the next frame drawn (during
// netplay, the next one drawn once the frame it was asked in is final, so a few frames later)
struct TestScreenshot
{
    std::string server;
    std::string text;
    int width;
};
std::vector<TestScreenshot> l_TestScreenshotsSent; // (test mode: for test.sent_screenshots())
void sendScreenshotToServer(std::string text, int width, std::string server)
{
    if (l_Game.test)
        return l_TestScreenshotsSent.push_back({std::move(server), std::move(text), width});
    if (!serverOn(server) || l_Emulator.serverScreenshot == nullptr)
        return;
    if (!l_Netplay)
        return l_Emulator.serverScreenshot(server, text.data(), static_cast<uint32_t>(text.size()), width);
    if (!l_Speaker || l_NetFrame < l_EffectsDoneBefore)
        return;
    Effect e{l_NetFrame, ++l_EffectsPlanned, 0, std::move(text)};
    e.send = true;
    e.screenshotWidth = width;
    e.server = std::move(server);
    l_Effects.push_back(std::move(e));
}

void runFinalEffects()
{
    l_EffectsDoneBefore = std::max(l_EffectsDoneBefore, std::min(l_NetFinal, l_NetFrame));
    while (!l_Effects.empty() && l_Effects.front().frame < l_NetFinal)
    {
        Effect e = std::move(l_Effects.front());
        l_Effects.pop_front();
        if (e.send && e.screenshotWidth >= 0)
        {
            if (l_Speaker && l_Emulator.serverScreenshot != nullptr)
                l_Emulator.serverScreenshot(e.server, e.text.data(), static_cast<uint32_t>(e.text.size()),
                                            e.screenshotWidth);
        }
        else if (e.send)
        {
            if (l_Speaker && l_Emulator.serverSend != nullptr)
                l_Emulator.serverSend(e.server, e.text.data(), static_cast<uint32_t>(e.text.size()));
        }
        else if (e.slot < 0)
            output(e.level, e.text);
        else if (l_Emulator.saveState != nullptr)
            l_Emulator.saveState(e.slot);
    }
}

// Sets a flag for as long as this lives
struct Raise
{
    bool& flag;
    bool previous;
    explicit Raise(bool& f) : flag(f), previous(f) { flag = true; }
    ~Raise() { flag = previous; }
};

std::string format(const char* fmt, ...)
{
    char buffer[1024];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(buffer, sizeof(buffer), fmt, args);
    va_end(args);
    return buffer;
}

bool running()
{
    return L != nullptr && l_Phase == Phase::Running;
}

// The module whose function runs, for as long as this lives (also when a Lua error unwinds it: Lua is built as C++)
struct ModuleScope
{
    std::string previous;
    explicit ModuleScope(const std::string& module) : previous(l_Module) { l_Module = module; }
    ~ModuleScope() { l_Module = previous; }
};

// --- Calls into the scripts ---

void countHook(lua_State* T, lua_Debug*)
{
    if (++l_Steps > MAX_STEPS)
    {
        Sandbox::LimitReached = true;
        luaL_error(T, "the script ran too long (more than %d instructions at once): it's stopped", (int)(MAX_STEPS * STEP));
    }
}

void* allocate(void*, void* ptr, size_t osize, size_t nsize)
{
    size_t old = ptr != nullptr ? osize : 0;
    if (nsize == 0)
    {
        std::free(ptr);
        l_Memory -= old;
        return nullptr;
    }
    if (nsize > old && l_Memory - old + nsize > MEMORY_LIMIT)
        return nullptr; // (Lua collects garbage and tries again, then raises a memory error)
    void* p = std::realloc(ptr, nsize);
    if (p != nullptr)
        l_Memory = l_Memory - old + nsize;
    return p;
}

int panic(lua_State* T)
{
    const char* text = lua_tostring(T, -1);
    throw std::runtime_error(text != nullptr ? text : "Lua panic");
}

int traceback(lua_State* T)
{
    const char* text = lua_tostring(T, 1);
    luaL_traceback(T, T, text != nullptr ? text : "(an error that isn't a string)", 1);
    return 1;
}

// Every call from the emulator into the scripts starts with this: the instruction count starts again, and the
// floating-point environment is the default one (round to nearest, no flushing denormals) while the scripts run. The
// core sets the host's rounding mode from the game's (FCR31), which would change the scripts' math.
struct Entry
{
    GameMods::ScriptLocale locale; // (numbers as text the same on every machine)
    int top;
#ifdef GAME_MODS_MXCSR
    unsigned int csr;
#else
    std::fenv_t env;
#endif
    Entry()
    {
        l_HashedState.clear();
        top = lua_gettop(L);
        l_Steps = 0;
        Sandbox::LimitReached = false;
#ifdef GAME_MODS_MXCSR
        csr = _mm_getcsr();
        _mm_setcsr(0x1F80);
#else
        std::feholdexcept(&env);
        std::fesetenv(FE_DFL_ENV);
#endif
    }
    ~Entry()
    {
        if (L != nullptr)
            lua_settop(L, top);
#ifdef GAME_MODS_MXCSR
        _mm_setcsr(csr);
#else
        std::fesetenv(&env);
#endif
    }
};

void stopScripts(const std::string& why)
{
    message(M64MSG_ERROR, "Game Mods: " + why + ": the scripts are stopped");
    // (test mode: the tests' driver stopped with them, so the runner has to go on without it)
    if (l_Game.test && l_Emulator.test.log != nullptr)
        l_Emulator.test.log(("SCRIPTS STOPPED " + why).c_str());
    l_Phase = Phase::Off;
    for (int kind = 0; kind < 3; ++kind)
    {
        for (uint32_t word : l_CoreHooks[kind])
            if (l_SetHook != nullptr)
                l_SetHook(0x80000000u | (word << 2), kind, 0);
        l_CoreHooks[kind].clear();
        l_HookCounts[kind].clear();
    }
}

void pushRef(int ref)
{
    lua_rawgeti(L, LUA_REGISTRYINDEX, ref);
}

// Pushes t[key] (raw), a table, making it if there's none
void pushSubtable(int t, const char* key)
{
    t = lua_absindex(L, t);
    if (lua_getfield(L, t, key) == LUA_TTABLE)
        return;
    lua_pop(L, 1);
    lua_newtable(L);
    lua_pushvalue(L, -1);
    lua_setfield(L, t, key);
}

void pushSubtable(int t, lua_Integer key)
{
    t = lua_absindex(L, t);
    if (lua_rawgeti(L, t, key) == LUA_TTABLE)
        return;
    lua_pop(L, 1);
    lua_newtable(L);
    lua_pushvalue(L, -1);
    lua_rawseti(L, t, key);
}

lua_Integer intField(int t, const char* key)
{
    lua_getfield(L, t, key);
    lua_Integer v = lua_tointeger(L, -1);
    lua_pop(L, 1);
    return v;
}

std::string stringField(int t, const char* key)
{
    lua_getfield(L, t, key);
    size_t length = 0;
    const char* s = lua_tolstring(L, -1, &length);
    std::string v = s != nullptr ? std::string(s, length) : std::string();
    lua_pop(L, 1);
    return v;
}

// --- The profile (test mode, Game::profileFrames): the time each handler takes ---

struct ProfileEntry
{
    uint64_t calls = 0;
    double seconds = 0;
};
std::map<std::string, ProfileEntry> l_Profile;
double l_ProfileStart = 0;

double profileClock()
{
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

void addProfile(const std::string& name, double started)
{
    ProfileEntry& e = l_Profile[name];
    e.calls++;
    e.seconds += profileClock() - started;
}

// The handlers that took the most time since the last report, and how much of the real time the scripts took
void reportProfile()
{
    double now = profileClock(), total = 0;
    std::vector<std::pair<std::string, ProfileEntry>> list(l_Profile.begin(), l_Profile.end());
    for (const auto& e : list)
        if (e.first[0] != '(') // (a memory access's hooks: their handlers are counted on their own)
            total += e.second.seconds;
    std::sort(list.begin(), list.end(), [](const auto& a, const auto& b) { return a.second.seconds > b.second.seconds; });
    std::string text = format("Game Mods profile at frame %llu: the handlers took %.1f ms of %.1f ms (%.0f%%):",
                              static_cast<unsigned long long>(l_Frame), total * 1000, (now - l_ProfileStart) * 1000,
                              now > l_ProfileStart ? 100 * total / (now - l_ProfileStart) : 0.0);
    for (size_t i = 0; i < list.size() && i < 10; ++i)
        text += format(" %s %llu calls %.1f ms;", list[i].first.c_str(), static_cast<unsigned long long>(list[i].second.calls),
                       list[i].second.seconds * 1000);
    output(M64MSG_INFO, text);
    l_Profile.clear();
    l_ProfileStart = now;
}

// Pushes a module's function (an entry's handler: {m = module, h = name}), or returns false
bool pushHandler(int entry)
{
    entry = lua_absindex(L, entry);
    if (lua_getfield(L, entry, "f") == LUA_TFUNCTION) // test closure or resolved static handler
        return true;
    lua_pop(L, 1);
    pushRef(R_MODULES);
    lua_getfield(L, entry, "m");
    if (lua_rawget(L, -2) != LUA_TTABLE)
    {
        lua_pop(L, 2);
        return false;
    }
    lua_getfield(L, entry, "h");
    if (lua_type(L, -1) != LUA_TSTRING || lua_gettable(L, -2) != LUA_TFUNCTION)
    {
        lua_pop(L, 3);
        return false;
    }
    lua_replace(L, -3);
    lua_pop(L, 1);
    return true;
}

std::string handlerName(int entry)
{
    entry = lua_absindex(L, entry);
    bool named = lua_getfield(L, entry, "h") == LUA_TSTRING;
    lua_pop(L, 1);
    if (!named)
        return "a test hook of " + stringField(entry, "m");
    return stringField(entry, "m") + "." + stringField(entry, "h");
}

// Calls an entry's handler: handler(<the nprefix values on top of the stack>, <the entry's arguments>), which
// replace those values with nresults results. If it fails (reported), it pushes nothing and returns false.
bool callEntry(int entry, int nprefix, int nresults, const char* where)
{
    entry = lua_absindex(L, entry);
    int base = lua_gettop(L) - nprefix;
    lua_pushcfunction(L, traceback);
    int handler = lua_gettop(L);
    if (!pushHandler(entry))
    {
        message(M64MSG_ERROR, format("Game Mods: %s: %s isn't a function of a loaded module", where, handlerName(entry).c_str()));
        lua_settop(L, base);
        return false;
    }
    for (int i = 1; i <= nprefix; ++i)
        lua_pushvalue(L, base + i);
    int nargs = 0;
    if (lua_getfield(L, entry, "a") == LUA_TTABLE)
    {
        int args = lua_gettop(L);
        lua_getfield(L, args, "n");
        nargs = static_cast<int>(lua_tointeger(L, -1));
        lua_pop(L, 1);
        if (!lua_checkstack(L, nargs + 4))
            nargs = 0;
        for (int i = 1; i <= nargs; ++i)
            lua_geti(L, args, i);
        lua_remove(L, args);
    }
    else
    {
        lua_pop(L, 1);
    }
    int status;
    double started = l_Game.profileFrames != 0 ? profileClock() : 0;
    {
        ModuleScope scope(stringField(entry, "m"));
        status = lua_pcall(L, nprefix + nargs, nresults, handler);
    }
    if (l_Game.profileFrames != 0)
        addProfile(handlerName(entry), started);
    if (status != LUA_OK)
    {
        const char* text = lua_tostring(L, -1);
        message(M64MSG_ERROR, format("Game Mods: %s %s: %s", where, handlerName(entry).c_str(),
                                     text != nullptr ? text : "(an error that isn't a string)"));
        lua_settop(L, base);
        return false;
    }
    lua_rotate(L, base + 1, nresults);
    lua_settop(L, base + nresults);
    return true;
}

// Calls the function under the nextra values on top of the stack (popping them) in the module's context, protected;
// false if it failed (reported)
bool callModuleFunction(const std::string& module, const char* what, int nextra = 0)
{
    // stack: function, extra args
    int fn = lua_gettop(L) - nextra;
    lua_pushcfunction(L, traceback);
    lua_insert(L, fn);
    int status;
    {
        ModuleScope scope(module);
        status = lua_pcall(L, nextra, 0, fn);
    }
    if (status != LUA_OK)
    {
        const char* text = lua_tostring(L, -1);
        message(M64MSG_ERROR, format("Game Mods: %s.%s: %s", module.c_str(), what,
                                     text != nullptr ? text : "(an error that isn't a string)"));
        lua_pop(L, 1);
    }
    lua_remove(L, fn);
    return status == LUA_OK;
}

// --- The core's hooks ---

uint32_t hookWord(uint32_t addr)
{
    return (addr >> 2) & 0x1FFFFF;
}

void setCoreHook(int kind, uint32_t word, bool on)
{
    if (on)
        l_CoreHooks[kind].insert(word);
    else
        l_CoreHooks[kind].erase(word);
    if (l_SetHook != nullptr)
        l_SetHook(0x80000000u | (word << 2), kind, on ? 1 : 0);
}

void hookAdded(int kind, uint32_t addr)
{
    if (l_HookCounts[kind][hookWord(addr)]++ == 0)
        setCoreHook(kind, hookWord(addr), true);
}

void hookRemoved(int kind, uint32_t addr)
{
    auto count = l_HookCounts[kind].find(hookWord(addr));
    if (count == l_HookCounts[kind].end())
        return;
    if (--count->second == 0)
    {
        l_HookCounts[kind].erase(count);
        setCoreHook(kind, hookWord(addr), false);
    }
}

// The kinds of hook in the host's tables, and the core's kind for each
struct HookTable
{
    const char* name;
    int kind;
};
const HookTable HOOK_TABLES[] = {
    {"exec", M64HOOK_EXECUTE}, {"done", M64HOOK_EXECUTE}, {"once", M64HOOK_EXECUTE},
    {"read", M64HOOK_READ},    {"write", M64HOOK_WRITE},
};

// Counts the hooks in a table of address -> list
void countHooks(int t, const char* name, int kind)
{
    if (lua_getfield(L, t, name) != LUA_TTABLE)
    {
        lua_pop(L, 1);
        return;
    }
    lua_pushnil(L);
    while (lua_next(L, -2) != 0)
    {
        uint32_t word = hookWord(static_cast<uint32_t>(lua_tointeger(L, -2)));
        int n = static_cast<int>(lua_rawlen(L, -1));
        if (n > 0)
            l_HookCounts[kind][word] += n;
        lua_pop(L, 1);
    }
    lua_pop(L, 1);
}

// The core's hooks as the hooks are now (after the dynamic ones were replaced)
void recountHooks()
{
    for (auto& counts : l_HookCounts)
        counts.clear();
    pushRef(R_STATIC);
    int t = lua_gettop(L);
    for (const HookTable& h : HOOK_TABLES)
        countHooks(t, h.name, h.kind);
    lua_pop(L, 1);
    pushRef(R_HOST);
    t = lua_gettop(L);
    for (const HookTable& h : HOOK_TABLES)
        countHooks(t, h.name, h.kind);
    if (lua_getfield(L, t, "calls") == LUA_TTABLE)
    {
        lua_Integer n = static_cast<lua_Integer>(lua_rawlen(L, -1));
        for (lua_Integer i = 1; i <= n; ++i)
        {
            lua_rawgeti(L, -1, i);
            l_HookCounts[M64HOOK_EXECUTE][hookWord(static_cast<uint32_t>(intField(lua_gettop(L), "at")))]++;
            lua_pop(L, 1);
        }
    }
    lua_pop(L, 2);
    if (R_TEST != LUA_NOREF)
    {
        pushRef(R_TEST);
        t = lua_gettop(L);
        for (const HookTable& h : HOOK_TABLES)
            countHooks(t, h.name, h.kind);
        lua_pop(L, 1);
    }

    for (int kind = 0; kind < 3; ++kind)
    {
        std::vector<uint32_t> off, on;
        for (uint32_t word : l_CoreHooks[kind])
            if (!l_HookCounts[kind].count(word))
                off.push_back(word);
        for (auto& [word, count] : l_HookCounts[kind])
            if (!l_CoreHooks[kind].count(word))
                on.push_back(word);
        for (uint32_t word : off)
            setCoreHook(kind, word, false);
        for (uint32_t word : on)
            setCoreHook(kind, word, true);
    }
}

// The host's dynamic data, as a new game has it
void newHostData()
{
    lua_newtable(L);
    lua_pushinteger(L, 1);
    lua_setfield(L, -2, "next"); // The next hook's id
    // exec, done, once, read, write: address -> list of {id, m, h, a[, t]}, made as needed; calls: the game calls in
    // progress (see call_game)
    lua_rawseti(L, LUA_REGISTRYINDEX, R_HOST);
}

// --- The modules' state (state{...}) ---

std::map<std::string, std::vector<uint8_t>> l_SavedDefaults; // Module -> its state{...} defaults, as bytes

int savedNotYet(lua_State* T)
{
    return luaL_error(T, "a module's state can't be used while the modules load (use it in setup and handlers)");
}

int savedLength(lua_State* T)
{
    if (!Sandbox::PushFrozenContents(T, 1))
        return savedNotYet(T);
    lua_pushinteger(T, static_cast<lua_Integer>(lua_rawlen(T, -1)));
    return 1;
}

// Points each module's S at its part of `state` (once it's made, and each time it's replaced): its metatable's
// __index and __newindex are that part (so S.x reads and writes it with no call to the host), and __frozen too (so
// pairs, empty and # go through it)
void bindSaved()
{
    pushRef(R_STATE);
    int from = lua_gettop(L);
    pushRef(R_SAVED);
    int tables = lua_gettop(L);
    lua_pushnil(L);
    while (lua_next(L, tables) != 0)
    {
        lua_getmetatable(L, -1);
        int mt = lua_gettop(L);
        if (lua_istable(L, from))
        {
            lua_pushvalue(L, mt - 2);
            lua_rawget(L, from);
        }
        else
        {
            lua_pushnil(L);
        }
        if (lua_istable(L, -1))
        {
            for (const char* field : {"__index", "__newindex", "__frozen"})
            {
                lua_pushvalue(L, -1);
                lua_setfield(L, mt, field);
            }
        }
        else
        {
            lua_pushcfunction(L, savedNotYet);
            lua_setfield(L, mt, "__index");
            lua_pushcfunction(L, savedNotYet);
            lua_setfield(L, mt, "__newindex");
            lua_pushnil(L);
            lua_setfield(L, mt, "__frozen");
        }
        lua_settop(L, mt - 2);
    }
    lua_settop(L, from - 1);
}

// state{field = default, ...}: the module's state, declared at its top: its S, whose fields start as the defaults
// (plain data: copied). It's saved with save states and rollback snapshots, and the same on every netplay machine.
int api_state(lua_State* T)
{
    luaL_checktype(T, 1, LUA_TTABLE);
    if (l_Phase != Phase::Loading || l_Module.empty())
        return luaL_error(T, "state{...}: a module declares its state at its top, as it loads");
    if (l_SavedDefaults.count(l_Module))
        return luaL_error(T, "state{...}: module %s declared its state already", l_Module.c_str());
    std::vector<uint8_t> bytes;
    std::string error;
    std::string name = "state{...} of " + l_Module;
    if (!Serializer::Write(T, 1, bytes, error, name.c_str()))
        return luaL_error(T, "%s", error.c_str());
    l_SavedDefaults[l_Module] = std::move(bytes);
    lua_newtable(T);
    lua_createtable(T, 0, 5);
    lua_pushcfunction(T, savedNotYet);
    lua_setfield(T, -2, "__index");
    lua_pushcfunction(T, savedNotYet);
    lua_setfield(T, -2, "__newindex");
    lua_pushcfunction(T, savedLength);
    lua_setfield(T, -2, "__len");
    lua_pushliteral(T, "state"); // (locked: the scripts can't change it, and Freeze leaves it as it is)
    lua_setfield(T, -2, "__metatable");
    lua_setmetatable(T, -2);
    lua_rawgeti(T, LUA_REGISTRYINDEX, R_SAVED);
    lua_pushvalue(T, -2);
    lua_setfield(T, -2, l_Module.c_str());
    lua_pop(T, 1);
    return 1;
}

// The module whose Lua function calls the host (past C functions such as pcall: its chunk is "@<module>.lua"), or empty
std::string callingModule(lua_State* T)
{
    std::string module;
    lua_Debug ar;
    for (int level = 1; module.empty() && lua_getstack(T, level, &ar); ++level)
    {
        if (!lua_getinfo(T, "S", &ar) || ar.source == nullptr || ar.source[0] != '@')
            continue;
        module = ar.source + 1;
        if (module.size() > 4 && module.compare(module.size() - 4, 4, ".lua") == 0)
            module.resize(module.size() - 4);
    }
    return module;
}

// The package (its folder) of the code that calls the host: the package of the file the calling function is in (so a
// package's function finds its own package's modules and settings also when another package's handler calls it), else
// (the standard library's code, or none) the package of the module whose handler (or setup, or file) runs; empty if none
std::string callingPackage(lua_State* T)
{
    auto package = l_Game.packages.find(callingModule(T));
    if (package == l_Game.packages.end())
        package = l_Game.packages.find(l_Module);
    return package != l_Game.packages.end() ? package->second : std::string();
}

// A module's full name, as require, state_of and call find it from the code that calls (callingPackage): "<its
// package>.<name>" if its package has one, else the name itself (another package's main module, a full name such as
// "mp_lib.mp_extra_spaces", or the standard library's "rmg.<name>")
std::string resolveModule(lua_State* T, const std::string& name)
{
    const std::string package = callingPackage(T);
    if (!package.empty() && l_Game.modules.count(package + "." + name))
        return package + "." + name;
    return name;
}

// state_of(module): another module's S (nil if that module isn't loaded or declares none), the module found as
// require finds it
int api_state_of(lua_State* T)
{
    const std::string name = resolveModule(T, luaL_checkstring(T, 1));
    lua_rawgeti(T, LUA_REGISTRYINDEX, R_SAVED);
    lua_getfield(T, -1, name.c_str());
    return 1;
}

// config_of(package): a package's own settings, by its folder's name (nil if no package of that name runs)
int api_config_of(lua_State* T)
{
    const char* package = luaL_checkstring(T, 1);
    if (package[0] == '\0')
    {
        lua_pushnil(T);
        return 1;
    }
    lua_rawgeti(T, LUA_REGISTRYINDEX, R_OWN);
    lua_getfield(T, -1, package);
    return 1;
}

// config: what config is to the code that reads it (its package's settings, see callingPackage and Game::config)
void pushConfigView(lua_State* T)
{
    lua_rawgeti(T, LUA_REGISTRYINDEX, R_OWN);
    if (lua_getfield(T, -1, callingPackage(T).c_str()) == LUA_TNIL)
    {
        lua_pop(T, 1);
        lua_getfield(T, -1, "");
    }
    lua_remove(T, -2);
}
int config_index(lua_State* T)
{
    pushConfigView(T);
    lua_pushvalue(T, 2);
    lua_gettable(T, -2);
    return 1;
}
int config_newindex(lua_State* T)
{
    return luaL_error(T, "config is read-only (the settings are the player's)");
}
int config_contents(lua_State* T)
{
    pushConfigView(T);
    if (Sandbox::PushFrozenContents(T, -1))
        lua_remove(T, -2);
    return 1;
}

// --- Saving the scripts' state ---

constexpr uint32_t STATE_VERSION = 1;
Serializer::Cache l_HostCache, l_StateCache;

// The host's data and `state`, as bytes
bool writeState(std::vector<uint8_t>& out, std::string& error)
{
    out.clear();
    out.insert(out.end(), {'R', 'L', 'U', 'A'});
    Serializer::PutU32(out, STATE_VERSION);
    Serializer::PutU64(out, l_Frame);
    Serializer::PutU64(out, l_Seed);
    Serializer::PutLength(out, l_Streams.size());
    for (auto& [name, stream] : l_Streams)
    {
        Serializer::PutBytes(out, name);
        for (uint64_t s : stream.s)
            Serializer::PutU64(out, s);
    }
    int top = lua_gettop(L);
    pushRef(R_HOST);
    bool ok = l_HostCache.Append(L, out, error, "the host's data");
    lua_settop(L, top);
    if (!ok)
        return false;
    pushRef(R_STATE);
    ok = l_StateCache.Append(L, out, error, "state");
    lua_settop(L, top);
    return ok;
}

// Puts the host's data and `state` back from writeState's bytes (nothing changes if they aren't any)
bool readState(const uint8_t* data, size_t size, std::string& error)
{
    Serializer::Reader r(data, size);
    uint32_t version = 0;
    uint64_t frame = 0, seed = 0, count = 0;
    if (size < 4 || std::memcmp(data, "RLUA", 4) != 0)
    {
        error = "it isn't the scripts' state";
        return false;
    }
    r.at += 4;
    if (!r.U32(version) || version != STATE_VERSION)
    {
        error = format("it's from another version of the Game Mods (%u, this one reads %u)", version, STATE_VERSION);
        return false;
    }
    std::map<std::string, Random::Xoshiro256pp> streams;
    if (!r.U64(frame) || !r.U64(seed) || !r.Length(count))
    {
        error = "it ends too soon";
        return false;
    }
    for (uint64_t i = 0; i < count; ++i)
    {
        std::string name;
        Random::Xoshiro256pp stream;
        if (!r.Bytes(name) || !r.U64(stream.s[0]) || !r.U64(stream.s[1]) || !r.U64(stream.s[2]) || !r.U64(stream.s[3]))
        {
            error = "it ends too soon";
            return false;
        }
        streams[name] = stream;
    }
    int top = lua_gettop(L);
    if (!r.Value(L, error) || !lua_istable(L, -1) || !r.Value(L, error) || !lua_istable(L, -1) || !r.Done())
    {
        if (error.empty())
            error = "it isn't the scripts' state";
        lua_settop(L, top);
        return false;
    }
    lua_rawseti(L, LUA_REGISTRYINDEX, R_STATE);
    lua_rawseti(L, LUA_REGISTRYINDEX, R_HOST);
    bindSaved();
    l_Frame = frame;
    l_Seed = seed;
    l_Streams = std::move(streams);
    // (none waited when it was saved: what waits now is from another time)
    dropWaits([](const Thread&) { return true; });
    recountHooks();
    return true;
}

uint64_t hashBytes(const std::vector<uint8_t>& bytes)
{
    uint64_t h = 0xCBF29CE484222325ull;
    for (uint8_t b : bytes)
        h = (h ^ b) * 0x100000001B3ull;
    return h;
}

// --- The host API ---

uint32_t checkAddress(lua_State* T, int index)
{
    int isInteger = 0;
    lua_Integer a = lua_tointegerx(T, index, &isInteger);
    if (!isInteger)
        luaL_argerror(T, index, "an address (an integer)");
    return static_cast<uint32_t>(a);
}

// Where an N64 address is in RDRAM (which the core keeps as 32-bit words in the host's byte order)
uint32_t ramOffset(lua_State* T, uint32_t addr, uint32_t size)
{
    if ((addr & 0xC0000000u) != 0x80000000u || (addr & (size - 1)) != 0 || (addr & 0x1FFFFFFFu) + size > l_RdramSize)
        luaL_error(T, "%s", format("0x%08X isn't a %d-byte address in RDRAM", addr, (int)size).c_str());
    return addr & 0x1FFFFFFFu;
}

uint8_t& ram8(uint32_t o) { return l_Rdram[o ^ 3]; }
uint16_t& ram16(uint32_t o) { return *reinterpret_cast<uint16_t*>(l_Rdram + (o ^ 2)); }
uint32_t& ram32(uint32_t o) { return *reinterpret_cast<uint32_t*>(l_Rdram + o); }

// A number as an integer: a float is cut towards zero (as the D plugins' casts did)
lua_Integer toWord(lua_State* T, int index)
{
    int isInteger = 0;
    lua_Integer v = lua_tointegerx(T, index, &isInteger);
    if (isInteger)
        return v;
    if (lua_type(T, index) == LUA_TNUMBER)
    {
        double d = lua_tonumber(T, index);
        if (!std::isfinite(d) || d >= 9223372036854775808.0 || d < -9223372036854775808.0)
            return luaL_argerror(T, index, "a number that fits in an integer");
        return static_cast<lua_Integer>(std::trunc(d));
    }
    return luaL_argerror(T, index, "a number");
}

float bitsToFloat(uint32_t bits) { float f; std::memcpy(&f, &bits, 4); return f; }
uint32_t floatToBits(float f) { uint32_t bits; std::memcpy(&bits, &f, 4); return bits; }

int mem_u8(lua_State* T) { lua_pushinteger(T, ram8(ramOffset(T, checkAddress(T, 1), 1))); return 1; }
int mem_s8(lua_State* T) { lua_pushinteger(T, static_cast<int8_t>(ram8(ramOffset(T, checkAddress(T, 1), 1)))); return 1; }
int mem_u16(lua_State* T) { lua_pushinteger(T, ram16(ramOffset(T, checkAddress(T, 1), 2))); return 1; }
int mem_s16(lua_State* T) { lua_pushinteger(T, static_cast<int16_t>(ram16(ramOffset(T, checkAddress(T, 1), 2)))); return 1; }
int mem_u32(lua_State* T) { lua_pushinteger(T, ram32(ramOffset(T, checkAddress(T, 1), 4))); return 1; }
int mem_s32(lua_State* T) { lua_pushinteger(T, static_cast<int32_t>(ram32(ramOffset(T, checkAddress(T, 1), 4)))); return 1; }
int mem_f32(lua_State* T) { lua_pushnumber(T, bitsToFloat(ram32(ramOffset(T, checkAddress(T, 1), 4)))); return 1; }
int mem_set_u8(lua_State* T) { ram8(ramOffset(T, checkAddress(T, 1), 1)) = static_cast<uint8_t>(toWord(T, 2)); return 0; }
int mem_set_u16(lua_State* T) { ram16(ramOffset(T, checkAddress(T, 1), 2)) = static_cast<uint16_t>(toWord(T, 2)); return 0; }
int mem_set_u32(lua_State* T) { ram32(ramOffset(T, checkAddress(T, 1), 4)) = static_cast<uint32_t>(toWord(T, 2)); return 0; }
int mem_set_f32(lua_State* T) { ram32(ramOffset(T, checkAddress(T, 1), 4)) = floatToBits(static_cast<float>(luaL_checknumber(T, 2))); return 0; }
int mem_f32_bits(lua_State* T) { lua_pushinteger(T, floatToBits(static_cast<float>(luaL_checknumber(T, 1)))); return 1; }
int mem_bits_f32(lua_State* T) { lua_pushnumber(T, bitsToFloat(static_cast<uint32_t>(toWord(T, 1)))); return 1; }

// mem.string(addr[, max]): the text up to its NUL (at most max bytes, 1024 by default)
int mem_string(lua_State* T)
{
    uint32_t addr = checkAddress(T, 1);
    lua_Integer max = luaL_optinteger(T, 2, 1024);
    std::string text;
    for (lua_Integer i = 0; i < max; ++i)
    {
        uint8_t c = ram8(ramOffset(T, addr + static_cast<uint32_t>(i), 1));
        if (c == 0)
            break;
        text += static_cast<char>(c);
    }
    lua_pushlstring(T, text.data(), text.size());
    return 1;
}

// mem.set_string(addr, text): the text and a NUL
int mem_set_string(lua_State* T)
{
    uint32_t addr = checkAddress(T, 1);
    size_t length = 0;
    const char* text = luaL_checklstring(T, 2, &length);
    ramOffset(T, addr, 1);
    ramOffset(T, addr + static_cast<uint32_t>(length), 1);
    for (size_t i = 0; i <= length; ++i)
        ram8((addr + static_cast<uint32_t>(i)) & 0x1FFFFFFFu) = i < length ? static_cast<uint8_t>(text[i]) : 0;
    return 0;
}

// mem.valid(addr[, size]): whether addr is an address of size bytes (1 by default: 1, 2 or 4) in RDRAM (a pointer
// the game left there may not be)
int mem_valid(lua_State* T)
{
    int isInteger = 0;
    lua_Integer a = lua_tointegerx(T, 1, &isInteger);
    lua_Integer size = luaL_optinteger(T, 2, 1);
    luaL_argcheck(T, size == 1 || size == 2 || size == 4, 2, "1, 2 or 4");
    const uint32_t addr = static_cast<uint32_t>(a);
    lua_pushboolean(T, isInteger && a >= 0 && a <= 0xFFFFFFFF && (addr & 0xC0000000u) == 0x80000000u &&
                           (addr & static_cast<uint32_t>(size - 1)) == 0 &&
                           (addr & 0x1FFFFFFFu) + static_cast<uint32_t>(size) <= l_RdramSize);
    return 1;
}

// mem.bytes(addr, n): n bytes of RDRAM, as a string (zeros and all)
int mem_bytes(lua_State* T)
{
    uint32_t addr = checkAddress(T, 1);
    lua_Integer n = luaL_checkinteger(T, 2);
    luaL_argcheck(T, n >= 0 && n <= static_cast<lua_Integer>(l_RdramSize), 2, "a length in RDRAM");
    if (n == 0)
    {
        lua_pushliteral(T, "");
        return 1;
    }
    ramOffset(T, addr, 1);
    ramOffset(T, addr + static_cast<uint32_t>(n - 1), 1);
    luaL_Buffer b;
    char* out = luaL_buffinitsize(T, &b, static_cast<size_t>(n));
    for (lua_Integer i = 0; i < n; ++i)
        out[i] = static_cast<char>(ram8((addr + static_cast<uint32_t>(i)) & 0x1FFFFFFFu));
    luaL_pushresultsize(&b, static_cast<size_t>(n));
    return 1;
}

// mem.word_check({{address, expected}, ...}) compiles a read-only predicate.
// Validate the offsets once, but read the actual instructions on every call:
// overlays can replace them between two hits of the same hook.
struct WordCheck
{
    uint32_t offset, expected;
};

int checkWords(lua_State* T)
{
    const auto* words = static_cast<const WordCheck*>(lua_touserdata(T, lua_upvalueindex(1)));
    size_t n = lua_rawlen(T, lua_upvalueindex(1)) / sizeof(WordCheck);
    for (size_t i = 0; i < n; ++i)
    {
        if (ram32(words[i].offset) != words[i].expected)
        {
            lua_pushboolean(T, false);
            return 1;
        }
    }
    lua_pushboolean(T, true);
    return 1;
}

int mem_word_check(lua_State* T)
{
    luaL_checktype(T, 1, LUA_TTABLE);
    lua_Integer n = luaL_len(T, 1);
    luaL_argcheck(T, n >= 0 && n <= 4096, 1, "up to 4096 address/word pairs");
    auto* words = static_cast<WordCheck*>(lua_newuserdatauv(T, n * sizeof(WordCheck), 0));
    for (lua_Integer i = 0; i < n; ++i)
    {
        lua_geti(T, 1, i + 1);
        luaL_checktype(T, -1, LUA_TTABLE);
        lua_geti(T, -1, 1);
        lua_geti(T, -2, 2);
        words[i].offset = ramOffset(T, checkAddress(T, -2), 4);
        words[i].expected = static_cast<uint32_t>(luaL_checkinteger(T, -1));
        lua_pop(T, 3);
    }
    lua_pushcclosure(T, checkWords, 1);
    return 1;
}

// mem.reader({{address, length}, ...}) returns a function which samples
// the same disjoint RDRAM fields in a single call, in the supplied order.
struct ByteRange
{
    uint32_t offset, length;
};

int sampleRanges(lua_State* T)
{
    const auto* ranges = static_cast<const ByteRange*>(lua_touserdata(T, lua_upvalueindex(1)));
    size_t n = lua_rawlen(T, lua_upvalueindex(1)) / sizeof(ByteRange);
    size_t size = static_cast<size_t>(lua_tointeger(T, lua_upvalueindex(2)));
    luaL_Buffer b;
    char* out = luaL_buffinitsize(T, &b, size);
    for (size_t i = 0; i < n; ++i)
        for (uint32_t j = 0; j < ranges[i].length; ++j)
            *out++ = static_cast<char>(ram8(ranges[i].offset + j));
    luaL_pushresultsize(&b, size);
    return 1;
}

int mem_reader(lua_State* T)
{
    luaL_checktype(T, 1, LUA_TTABLE);
    lua_Integer n = luaL_len(T, 1);
    luaL_argcheck(T, n >= 0 && n <= 4096, 1, "up to 4096 address/length pairs");
    auto* ranges = static_cast<ByteRange*>(lua_newuserdatauv(T, n * sizeof(ByteRange), 0));
    uint32_t size = 0;
    for (lua_Integer i = 0; i < n; ++i)
    {
        lua_geti(T, 1, i + 1);
        luaL_checktype(T, -1, LUA_TTABLE);
        lua_geti(T, -1, 1);
        lua_geti(T, -2, 2);
        uint32_t offset = ramOffset(T, checkAddress(T, -2), 1);
        lua_Integer len = luaL_checkinteger(T, -1);
        luaL_argcheck(T, len >= 0 && len <= l_RdramSize - std::max(offset, size), 1, "a length in RDRAM");
        ranges[i] = {offset, static_cast<uint32_t>(len)};
        size += ranges[i].length;
        lua_pop(T, 3);
    }
    lua_pushinteger(T, size);
    lua_pushcclosure(T, sampleRanges, 2);
    return 1;
}

// mem.column(addr, count, stride): one byte from each record, in order.
int mem_column(lua_State* T)
{
    uint32_t addr = checkAddress(T, 1);
    lua_Integer count = luaL_checkinteger(T, 2);
    lua_Integer stride = luaL_checkinteger(T, 3);
    luaL_argcheck(T, count >= 0 && count <= l_RdramSize, 2, "a byte count in RDRAM");
    luaL_argcheck(T, stride > 0 && stride <= l_RdramSize, 3, "a positive stride in RDRAM");
    if (!count)
    {
        lua_pushliteral(T, "");
        return 1;
    }
    uint32_t offset = ramOffset(T, addr, 1);
    luaL_argcheck(T, count - 1 <= (l_RdramSize - offset - 1) / stride, 2, "column extends past RDRAM");
    luaL_Buffer b;
    char* out = luaL_buffinitsize(T, &b, count);
    for (lua_Integer i = 0; i < count; ++i)
    {
        out[i] = static_cast<char>(ram8(offset));
        offset += static_cast<uint32_t>(stride);
    }
    luaL_pushresultsize(&b, count);
    return 1;
}

// mem.hex(addr, count): for sending blocks of N64 memory as text.
int mem_hex(lua_State* T)
{
    uint32_t offset = ramOffset(T, checkAddress(T, 1), 1);
    lua_Integer n = luaL_checkinteger(T, 2);
    luaL_argcheck(T, n >= 0 && n <= l_RdramSize - offset, 2, "a length in RDRAM");
    static constexpr char digits[] = "0123456789ABCDEF";
    luaL_Buffer b;
    char* out = luaL_buffinitsize(T, &b, n * 2);
    for (lua_Integer i = 0; i < n; ++i)
    {
        uint8_t v = ram8(offset++);
        out[2 * i] = digits[v >> 4];
        out[2 * i + 1] = digits[v & 15];
    }
    luaL_pushresultsize(&b, n * 2);
    return 1;
}

// mem.invalidate_code(addr, size): after the scripts wrote over the game's code some other way than set_code (as
// write_bytes), so the emulator runs the new code
int mem_invalidate_code(lua_State* T)
{
    uint32_t addr = checkAddress(T, 1);
    lua_Integer size = luaL_checkinteger(T, 2);
    luaL_argcheck(T, size > 0 && size <= static_cast<lua_Integer>(l_RdramSize), 2, "a size in RDRAM");
    ramOffset(T, addr, 1);
    ramOffset(T, addr + static_cast<uint32_t>(size - 1), 1);
    if (l_Emulator.invalidateCode != nullptr)
        l_Emulator.invalidateCode(addr, static_cast<uint32_t>(size));
    return 0;
}

// mem.write_bytes(addr, bytes): copies the bytes (a string, like an asset's) into RDRAM
int mem_write_bytes(lua_State* T)
{
    uint32_t addr = checkAddress(T, 1);
    size_t length = 0;
    const char* bytes = luaL_checklstring(T, 2, &length);
    if (length == 0)
        return 0;
    ramOffset(T, addr, 1);
    ramOffset(T, addr + static_cast<uint32_t>(length - 1), 1);
    for (size_t i = 0; i < length; ++i)
        ram8((addr + static_cast<uint32_t>(i)) & 0x1FFFFFFFu) = static_cast<uint8_t>(bytes[i]);
    return 0;
}

// asset(name): a file of the package's assets folder, as bytes. The name is the file's path in the assets folder of
// the package of the module that calls (so a package that requires another one can't take its assets by mistake), or
// "<package>/<path>" for another package's.
int api_asset(lua_State* T)
{
    const char* name = luaL_checkstring(T, 1);
    const std::string module = callingModule(T);
    auto package = l_Game.packages.find(module);
    auto asset = l_Game.assets.end();
    if (package != l_Game.packages.end())
        asset = l_Game.assets.find(package->second + "/" + name);
    if (asset == l_Game.assets.end())
        asset = l_Game.assets.find(name);
    if (asset == l_Game.assets.end())
        return luaL_error(T, "%s has no asset %s", package != l_Game.packages.end() ? package->second.c_str() : "the package", name);
    lua_pushlstring(T, asset->second.data(), asset->second.size());
    return 1;
}

// mem.find(word, ...): the addresses (KSEG0) where RDRAM has these words in a row
int mem_find(lua_State* T)
{
    int n = lua_gettop(T);
    std::vector<uint32_t> words;
    for (int i = 1; i <= n; ++i)
        words.push_back(static_cast<uint32_t>(toWord(T, i)));
    lua_newtable(T);
    if (words.empty())
        return 1;
    const uint32_t* ram = reinterpret_cast<const uint32_t*>(l_Rdram);
    uint32_t count = l_RdramSize / 4;
    lua_Integer found = 0;
    for (uint32_t i = 0; i + words.size() <= count; ++i)
    {
        if (ram[i] != words[0] || !std::equal(words.begin() + 1, words.end(), ram + i + 1))
            continue;
        lua_pushinteger(T, 0x80000000u + i * 4);
        lua_rawseti(T, -2, ++found);
    }
    return 1;
}

// mem.set_code(addr, instruction): changes code (the recompiler and the cached interpreter are told)
int mem_set_code(lua_State* T)
{
    uint32_t addr = checkAddress(T, 1);
    uint32_t& word = ram32(ramOffset(T, addr, 4));
    uint32_t instruction = static_cast<uint32_t>(toWord(T, 2));
    if (word != instruction)
    {
        word = instruction;
        if (l_Emulator.invalidateCode != nullptr)
            l_Emulator.invalidateCode(addr, 4);
    }
    return 0;
}

const char* const REGISTERS[32] = {"r0", "at", "v0", "v1", "a0", "a1", "a2", "a3", "t0", "t1", "t2",
                                   "t3", "t4", "t5", "t6", "t7", "s0", "s1", "s2", "s3", "s4", "s5",
                                   "s6", "s7", "t8", "t9", "k0", "k1", "gp", "sp", "fp", "ra"};

int registerIndex(lua_State* T, int index, bool fpr)
{
    if (lua_type(T, index) == LUA_TNUMBER)
    {
        int isInteger = 0;
        lua_Integer i = lua_tointegerx(T, index, &isInteger);
        if (isInteger && i >= 0 && i < 32)
            return static_cast<int>(i);
    }
    else if (lua_type(T, index) == LUA_TSTRING)
    {
        // The two accessors share a private name-to-index table. Lua
        // interns these short keys, including the ones in gpr.s0 etc.
        lua_pushvalue(T, index);
        lua_rawget(T, lua_upvalueindex(1));
        int i = static_cast<int>(lua_tointeger(T, -1));
        bool found = lua_isinteger(T, -1);
        lua_pop(T, 1);
        if (found)
            return i;

        // Keep accepting alternate spellings such as f01.
        const char* name = lua_tostring(T, index);
        if (fpr && name[0] == 'f')
        {
            char* end = nullptr;
            long i = std::strtol(name + 1, &end, 10);
            if (end != name + 1 && *end == 0 && i >= 0 && i < 32)
                return static_cast<int>(i);
        }
    }
    lua_pushvalue(T, index);
    return luaL_error(T, "no register %s", luaL_tolstring(T, -1, nullptr));
}

// gpr.a0: the register's low 32 bits; gpr.a0 = x sets it sign-extended, as the CPU's 32-bit instructions leave it
int gpr_index(lua_State* T) { lua_pushinteger(T, static_cast<uint32_t>(l_Gpr[registerIndex(T, 2, false)])); return 1; }
int gpr_newindex(lua_State* T)
{
    int i = registerIndex(T, 2, false);
    if (i != 0)
        l_Gpr[i] = static_cast<int32_t>(static_cast<uint32_t>(toWord(T, 3)));
    return 0;
}
// fpr.f12: the register's float (its low 32 bits)
int fpr_index(lua_State* T)
{
    uint32_t bits;
    std::memcpy(&bits, l_Fpr + 8 * registerIndex(T, 2, true), 4);
    lua_pushnumber(T, bitsToFloat(bits));
    return 1;
}
int fpr_newindex(lua_State* T)
{
    uint32_t bits = floatToBits(static_cast<float>(luaL_checknumber(T, 3)));
    std::memcpy(l_Fpr + 8 * registerIndex(T, 2, true), &bits, 4);
    return 0;
}

// emu.pc(): the instruction that runs (in a read or write hook: the one that reads or writes)
int emu_pc(lua_State* T)
{
    lua_pushinteger(T, l_InMemoryHook ? l_AccessPc : l_Pc != nullptr ? l_Pc() : 0);
    return 1;
}

// emu.jump(addr): the game goes on at addr (instead of the instruction it's at), from on_exec and on_exec_done hooks
// and what goes on after a game call
int emu_jump(lua_State* T)
{
    uint32_t addr = checkAddress(T, 1);
    if (l_Phase != Phase::Running || !l_InExecHooks)
        return luaL_error(T, "emu.jump is for on_exec hooks (on_exec_done ones too, and the handlers of game calls) "
                             "once the game runs");
    if (l_Jump != nullptr)
        l_Jump(addr);
    return 0;
}

// emu.save_state(slot): saves a save state in the slot (0..9), which becomes the selected one, as the player's key
// would. It's outside the game: in netplay only the host saves one, once the frame is final (not again when rollback
// runs the frame again).
int emu_save_state(lua_State* T)
{
    lua_Integer slot = luaL_checkinteger(T, 1);
    luaL_argcheck(T, slot >= 0 && slot <= 9, 1, "a slot 0..9");
    if (l_Phase != Phase::Running)
        return luaL_error(T, "emu.save_state is for once the game runs");
    saveState(static_cast<int>(slot));
    return 0;
}
int emu_frame(lua_State* T) { lua_pushinteger(T, static_cast<lua_Integer>(l_Frame)); return 1; }

// --- Images (see Image.hpp) ---

int checkSide(lua_State* T, int arg)
{
    lua_Integer v = luaL_checkinteger(T, arg);
    luaL_argcheck(T, v >= 1 && v <= 8192, arg, "1 to 8192 pixels");
    return static_cast<int>(v);
}

// A list of whole numbers (at most 8192)
std::vector<int> intList(lua_State* T, int arg)
{
    luaL_checktype(T, arg, LUA_TTABLE);
    lua_Integer n = static_cast<lua_Integer>(lua_rawlen(T, arg));
    luaL_argcheck(T, n <= 8192, arg, "at most 8192 of them");
    std::vector<int> list(static_cast<size_t>(n));
    for (lua_Integer i = 1; i <= n; ++i)
    {
        lua_rawgeti(T, arg, i);
        int isInteger = 0;
        lua_Integer v = lua_tointegerx(T, -1, &isInteger);
        lua_pop(T, 1);
        luaL_argcheck(T, isInteger && v >= INT32_MIN && v <= INT32_MAX, arg, "whole numbers");
        list[static_cast<size_t>(i - 1)] = static_cast<int>(v);
    }
    return list;
}

// image.shrink(pixels, w, h, new_w, new_h[, format]): the image (bytes, w x h, format "rgba5551" by default or
// "rgba8888") made smaller: each new pixel is the average of the area it covers, alpha too (Image::Shrink)
int image_shrink(lua_State* T)
{
    size_t size = 0;
    const char* pixels = luaL_checklstring(T, 1, &size);
    int w = checkSide(T, 2), h = checkSide(T, 3), newW = checkSide(T, 4), newH = checkSide(T, 5);
    std::string format = luaL_optstring(T, 6, "rgba5551"), result, error;
    if (!GameMods::Image::Shrink(reinterpret_cast<const uint8_t*>(pixels), size, w, h, newW, newH, format, result, error))
        return luaL_error(T, "image.shrink: %s", error.c_str());
    lua_pushlstring(T, result.data(), result.size());
    return 1;
}

// image.remap(pixels, bits, w, h, columns[, rows]): the pixels (bytes, w x h, of 4, 8, 16 or 32 bits each)
// rearranged: new pixel (x, y) is pixel (columns[x + 1], rows[y + 1]) of the image (0-based; rows: all of them by
// default). It crops, tiles, mirrors, stretches or zooms (nearest neighbor), whatever the lists say.
int image_remap(lua_State* T)
{
    size_t size = 0;
    const char* pixels = luaL_checklstring(T, 1, &size);
    lua_Integer bits = luaL_checkinteger(T, 2);
    int w = checkSide(T, 3), h = checkSide(T, 4);
    std::vector<int> columns = intList(T, 5), rows;
    if (lua_isnoneornil(T, 6))
    {
        rows.resize(static_cast<size_t>(h));
        for (int y = 0; y < h; ++y)
            rows[static_cast<size_t>(y)] = y;
    }
    else
    {
        rows = intList(T, 6);
    }
    std::string result, error;
    if (!GameMods::Image::Remap(reinterpret_cast<const uint8_t*>(pixels), size, static_cast<int>(bits), w, h, columns,
                                rows, result, error))
        return luaL_error(T, "image.remap: %s", error.c_str());
    lua_pushlstring(T, result.data(), result.size());
    return 1;
}

// --- Hashes ---

// hash.crc32(bytes[, crc]): the CRC-32 (zlib's) of the bytes (a string); with crc, of the bytes that made crc and then
// these (zlib's crc32(crc, ...))
int hash_crc32(lua_State* T)
{
    static uint32_t table[256];
    if (table[1] == 0)
    {
        for (uint32_t i = 0; i < 256; ++i)
        {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k)
                c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            table[i] = c;
        }
    }
    size_t size = 0;
    const uint8_t* bytes = reinterpret_cast<const uint8_t*>(luaL_checklstring(T, 1, &size));
    lua_Integer start = luaL_optinteger(T, 2, 0);
    luaL_argcheck(T, start >= 0 && start <= 0xFFFFFFFF, 2, "a CRC-32");
    uint32_t c = ~static_cast<uint32_t>(start);
    for (size_t i = 0; i < size; ++i)
        c = table[(c ^ bytes[i]) & 0xFF] ^ (c >> 8);
    lua_pushinteger(T, static_cast<lua_Integer>(~c));
    return 1;
}

// --- The cache (see the top) ---

std::map<std::string, std::string> l_Cache;
size_t l_CacheBytes = 0;
constexpr size_t CACHE_LIMIT = 128u << 20;

// cache.get(key): what cache.set(key, value) put there (a string), or nil
int cache_get(lua_State* T)
{
    auto found = l_Cache.find(luaL_checkstring(T, 1));
    if (found == l_Cache.end())
        return 0;
    lua_pushlstring(T, found->second.data(), found->second.size());
    return 1;
}

// cache.set(key, value): keeps the value (a string) until the game ends (nil: forgets it). Up to 128 MB in all.
int cache_set(lua_State* T)
{
    std::string key = luaL_checkstring(T, 1);
    size_t size = 0;
    const char* value = lua_isnil(T, 2) ? nullptr : luaL_checklstring(T, 2, &size);
    auto found = l_Cache.find(key);
    size_t old = found != l_Cache.end() ? key.size() + found->second.size() : 0;
    if (value != nullptr && l_CacheBytes - old + key.size() + size > CACHE_LIMIT)
        return luaL_error(T, "cache.set: the cache would hold more than 128 MB");
    l_CacheBytes -= old;
    if (value == nullptr)
    {
        if (found != l_Cache.end())
            l_Cache.erase(found);
        return 0;
    }
    l_Cache[key].assign(value, size);
    l_CacheBytes += key.size() + size;
    return 0;
}

// server.send(text): sends the game's server a message (text, as JSON or whatever it takes), if the package has a server
// and its address is set. It's outside the game: in netplay only the speaker sends it, once the frame is final (not
// again when rollback runs the frame again); the others' calls do nothing. While its connection is down (it hasn't
// opened yet, or the server went away), messages wait, and go in order once it's back: a server can restart while the
// game plays and lose nothing (RMG keeps up to 64 MB of them). A server that needs the scripts' state still sends them
// something when they connect (the bingo site sends its cards). (Test mode: test.sent() has them.)
// server.send(text, name): to the named server instead (a name of the manifests' servers), with its own connection;
// as with the game's server, nothing is sent while its feature is off or its address is empty.
//
// The server's name at index (nil: the game's server; else a named server's, which a manifest has to have)
std::string serverArg(lua_State* T, int index)
{
    if (lua_isnoneornil(T, index))
        return {};
    std::string name = luaL_checkstring(T, index);
    if (l_Game.servers.find(name) == l_Game.servers.end())
        luaL_argerror(T, index, ("no manifest has a server named " + name + " (its servers)").c_str());
    return name;
}

int server_send(lua_State* T)
{
    size_t size = 0;
    const char* text = luaL_checklstring(T, 1, &size);
    std::string server = serverArg(T, 2);
    if (l_Phase == Phase::Loading)
        return luaL_error(T, "server.send is for setup and once the game runs");
    sendToServer(std::string(text, size), std::move(server));
    return 0;
}

// server.send_screenshot(text, width): sends the game's server the next frame drawn, as one text message, the JSON
// {"screenshot": text, "width": w, "height": h, "png": "<the frame as a PNG, in base64>"}. The frame is as the video
// plugin draws it (at its resolution, without the on-screen messages), made width pixels wide if width is given (the
// height to match); text is the scripts' (to say what it's of). It's sent as server.send sends: only with a server
// and a connection, in netplay only by the speaker, once the frame it's asked in is final (so the frame sent is a few
// frames later); it gives the scripts nothing back, so they stay the same on every machine. Several asked in one
// frame all get the same frame. (Test mode: test.sent_screenshots() has them, without frames.)
// server.send_screenshot(text, width, name): to the named server instead (width nil: as drawn), as server.send's name.
int server_send_screenshot(lua_State* T)
{
    size_t size = 0;
    const char* text = luaL_checklstring(T, 1, &size);
    lua_Integer width = luaL_optinteger(T, 2, 0);
    if (width < 0 || width > 8192)
        return luaL_argerror(T, 2, "a width from 1 to 8192 (or none)");
    std::string server = serverArg(T, 3);
    if (l_Phase == Phase::Loading)
        return luaL_error(T, "server.send_screenshot is for setup and once the game runs");
    sendScreenshotToServer(std::string(text, size), static_cast<int>(width), std::move(server));
    return 0;
}

// --- Hooks ---

// The value types of memory hooks
enum ValueType { V_U8, V_S8, V_U16, V_S16, V_U32, V_S32, V_F32, V_TYPES };
const char* const VALUE_TYPES[V_TYPES] = {"u8", "s8", "u16", "s16", "u32", "s32", "f32"};
const int VALUE_SIZES[V_TYPES] = {1, 1, 2, 2, 4, 4, 4};

int valueType(const std::string& name)
{
    for (int i = 0; i < V_TYPES; ++i)
        if (name == VALUE_TYPES[i])
            return i;
    return -1;
}

void pushValue(int type, uint64_t raw)
{
    switch (type)
    {
    case V_S8: lua_pushinteger(L, static_cast<int8_t>(raw)); break;
    case V_S16: lua_pushinteger(L, static_cast<int16_t>(raw)); break;
    case V_S32: lua_pushinteger(L, static_cast<int32_t>(raw)); break;
    case V_F32: lua_pushnumber(L, bitsToFloat(static_cast<uint32_t>(raw))); break;
    default: lua_pushinteger(L, static_cast<lua_Integer>(raw)); break;
    }
}

// What a memory hook's handler returned (at index) as the raw value, or false (with why) if it isn't a number
bool toRaw(int index, int type, uint64_t& raw, std::string& error)
{
    if (lua_type(L, index) != LUA_TNUMBER)
    {
        error = std::string("it returned a ") + luaL_typename(L, index) + " for a " + VALUE_TYPES[type];
        return false;
    }
    if (type == V_F32)
    {
        raw = floatToBits(static_cast<float>(lua_tonumber(L, index)));
        return true;
    }
    int isInteger = 0;
    lua_Integer v = lua_tointegerx(L, index, &isInteger);
    if (!isInteger)
    {
        double d = lua_tonumber(L, index);
        if (!std::isfinite(d) || d >= 9223372036854775808.0 || d < -9223372036854775808.0)
        {
            error = "it returned a number that isn't a " + std::string(VALUE_TYPES[type]);
            return false;
        }
        v = static_cast<lua_Integer>(std::trunc(d));
    }
    uint64_t mask = VALUE_SIZES[type] == 1 ? 0xFF : VALUE_SIZES[type] == 2 ? 0xFFFF : 0xFFFFFFFFu;
    raw = static_cast<uint64_t>(v) & mask;
    return true;
}

// The names of the modules' functions (handlers are kept by them)
void rebuildNames()
{
    lua_newtable(L);
    int names = lua_gettop(L);
    pushRef(R_ORDER);
    int order = lua_gettop(L);
    pushRef(R_MODULES);
    int modules = lua_gettop(L);
    lua_Integer n = static_cast<lua_Integer>(lua_rawlen(L, order));
    for (lua_Integer i = 1; i <= n; ++i)
    {
        lua_rawgeti(L, order, i);
        lua_pushvalue(L, -1);
        lua_rawget(L, modules);
        int module = lua_gettop(L);
        if (lua_istable(L, module))
        {
            if (!Sandbox::PushFrozenContents(L, module))
                lua_pushvalue(L, module);
            int contents = lua_gettop(L);
            lua_pushnil(L);
            while (lua_next(L, contents) != 0)
            {
                if (lua_type(L, -2) == LUA_TSTRING && lua_type(L, -1) == LUA_TFUNCTION)
                {
                    lua_pushvalue(L, -1);
                    if (lua_rawget(L, names) == LUA_TNIL) // (the first module to have it)
                    {
                        lua_pop(L, 1);
                        lua_pushvalue(L, -1);
                        lua_createtable(L, 0, 2);
                        lua_pushvalue(L, module - 1);
                        lua_setfield(L, -2, "m");
                        lua_pushvalue(L, -4);
                        lua_setfield(L, -2, "h");
                        lua_rawset(L, names);
                    }
                    else
                    {
                        lua_pop(L, 1);
                    }
                }
                lua_pop(L, 1);
            }
            lua_pop(L, 1);
        }
        lua_pop(L, 2);
    }
    lua_pop(L, 2);
    lua_rawseti(L, LUA_REGISTRYINDEX, R_NAMES);
}

// Pushes a new entry for the handler at fnIndex: {m = its module, h = its name, a = {n = count, the arguments from
// argsFrom to the top, copied}}
void pushEntry(lua_State* T, int fnIndex, int argsFrom)
{
    fnIndex = lua_absindex(T, fnIndex);
    luaL_checktype(T, fnIndex, LUA_TFUNCTION);
    int top = lua_gettop(T);
    pushRef(R_NAMES);
    lua_pushvalue(T, fnIndex);
    if (lua_rawget(T, -2) != LUA_TTABLE && l_Phase != Phase::Running)
    {
        lua_pop(T, 2);
        rebuildNames();
        pushRef(R_NAMES);
        lua_pushvalue(T, fnIndex);
        lua_rawget(T, -2);
    }
    if (!lua_istable(T, -1))
        luaL_error(T, "a handler has to be a function of a module's table (M.name = function(...) ... end), "
                      "which the host keeps by its name");
    int name = lua_gettop(T);

    lua_createtable(T, 0, 4);
    int entry = lua_gettop(T);
    lua_getfield(T, name, "m");
    lua_setfield(T, entry, "m");
    lua_getfield(T, name, "h");
    lua_setfield(T, entry, "h");

    // the arguments, copied (so they're plain data, and nothing else has them)
    int nargs = std::max(0, top - argsFrom + 1);
    lua_createtable(T, nargs, 1);
    for (int i = 0; i < nargs; ++i)
    {
        lua_pushvalue(T, argsFrom + i);
        lua_rawseti(T, -2, i + 1);
    }
    lua_pushinteger(T, nargs);
    lua_setfield(T, -2, "n");
    std::vector<uint8_t> bytes;
    std::string error;
    if (!Serializer::Write(T, -1, bytes, error, "the handler's arguments") ||
        Serializer::Read(T, bytes.data(), bytes.size(), error) == 0)
        luaL_error(T, "%s", error.c_str());
    lua_setfield(T, entry, "a");
    lua_pop(T, 1);
    lua_replace(T, name - 1);
    lua_settop(T, name - 1);
}

lua_Integer newId(bool isStatic)
{
    if (isStatic)
        return --l_StaticIds;
    pushRef(R_HOST);
    lua_Integer id = intField(-1, "next");
    lua_pushinteger(L, id + 1);
    lua_setfield(L, -2, "next");
    lua_pop(L, 1);
    return id;
}

// Adds the entry on top of the stack (popped) to table[name][addr]
void addEntry(int ref, const char* name, uint32_t addr)
{
    pushRef(ref);
    pushSubtable(-1, name);
    pushSubtable(-1, static_cast<lua_Integer>(addr));
    lua_pushvalue(L, -4);
    lua_rawseti(L, -2, static_cast<lua_Integer>(lua_rawlen(L, -2)) + 1);
    lua_pop(L, 4);
}

void checkSetUp(lua_State* T, const char* what)
{
    if (l_Phase == Phase::Loading)
        luaL_error(T, "%s: hooks are set up in M.setup(), once every module is loaded", what);
    if (l_Phase == Phase::Off)
        luaL_error(T, "%s: the scripts are stopped", what);
}

// on_exec(addr, handler, ...): handler(...) before the game runs the instruction at addr (on_exec_done: after it
// ran). Static in setup, dynamic once the game runs. Returns the hook's id (for remove_hook).
int addExecHook(lua_State* T, const char* name, const char* what)
{
    checkSetUp(T, what);
    uint32_t addr = checkAddress(T, 1);
    bool isStatic = l_Phase == Phase::SettingUp && std::strcmp(name, "once") != 0;
    pushEntry(T, 2, 3);
    lua_Integer id = newId(isStatic);
    lua_pushinteger(T, id);
    lua_setfield(T, -2, "id");
    addEntry(isStatic ? R_STATIC : R_HOST, name, addr);
    hookAdded(M64HOOK_EXECUTE, addr);
    lua_pushinteger(T, id);
    return 1;
}
int api_on_exec(lua_State* T) { return addExecHook(T, "exec", "on_exec"); }
int api_on_exec_done(lua_State* T) { return addExecHook(T, "done", "on_exec_done"); }
// on_exec_once(addr, handler, ...): the next time the game gets there only (always dynamic)
int api_on_exec_once(lua_State* T) { return addExecHook(T, "once", "on_exec_once"); }

// on_read(addr, type, handler, ...): handler(value, ...) when the game loads the type from addr ("u8", "s8",
// "u16", "s16", "u32", "s32" or "f32": the value as that type); what it returns (if not nil) is what the game gets.
// on_write: the same for stores (what it returns is stored). (The library's on_read and on_write take a view's field
// too.)
int memoryHook(lua_State* T, const char* name, int kind)
{
    checkSetUp(T, name);
    uint32_t addr = checkAddress(T, 1);
    int type = valueType(luaL_checkstring(T, 2));
    if (type < 0)
        luaL_argerror(T, 2, "u8, s8, u16, s16, u32, s32 or f32");
    if ((addr & (VALUE_SIZES[type] - 1)) != 0)
        luaL_argerror(T, 1, "an address aligned to the type's size");
    bool isStatic = l_Phase == Phase::SettingUp;
    pushEntry(T, 3, 4);
    lua_Integer id = newId(isStatic);
    lua_pushinteger(T, id);
    lua_setfield(T, -2, "id");
    lua_pushinteger(T, type);
    lua_setfield(T, -2, "t");
    addEntry(isStatic ? R_STATIC : R_HOST, kind == M64HOOK_READ ? "read" : "write", addr);
    hookAdded(kind, addr);
    lua_pushinteger(T, id);
    return 1;
}
int api_on_read(lua_State* T) { return memoryHook(T, "on_read", M64HOOK_READ); }
int api_on_write(lua_State* T) { return memoryHook(T, "on_write", M64HOOK_WRITE); }

// remove_hook(id): removes a dynamic hook (true if it was there)
// Takes the hook with this id out of the tables of hooks at ref (R_HOST or R_TEST); false if it isn't there
bool removeEntry(int ref, lua_Integer id)
{
    int top = lua_gettop(L);
    pushRef(ref);
    int host = lua_gettop(L);
    for (const HookTable& h : HOOK_TABLES)
    {
        if (lua_getfield(L, host, h.name) != LUA_TTABLE)
        {
            lua_pop(L, 1);
            continue;
        }
        int table = lua_gettop(L);
        lua_pushnil(L);
        while (lua_next(L, table) != 0)
        {
            int list = lua_gettop(L);
            lua_Integer n = static_cast<lua_Integer>(lua_rawlen(L, list));
            for (lua_Integer i = 1; i <= n; ++i)
            {
                lua_rawgeti(L, list, i);
                bool found = intField(-1, "id") == id;
                lua_pop(L, 1);
                if (!found)
                    continue;
                uint32_t addr = static_cast<uint32_t>(lua_tointeger(L, list - 1));
                for (lua_Integer j = i; j < n; ++j)
                {
                    lua_rawgeti(L, list, j + 1);
                    lua_rawseti(L, list, j);
                }
                lua_pushnil(L);
                lua_rawseti(L, list, n);
                if (n == 1)
                {
                    lua_pushvalue(L, list - 1);
                    lua_pushnil(L);
                    lua_rawset(L, table);
                }
                hookRemoved(h.kind, addr);
                lua_settop(L, top);
                return true;
            }
            lua_pop(L, 1);
        }
        lua_pop(L, 1);
    }
    lua_settop(L, top);
    return false;
}

int api_remove_hook(lua_State* T)
{
    lua_Integer id = luaL_checkinteger(T, 1);
    if (id < 0)
        luaL_argerror(T, 1, "a hook set up at the start (in setup) stays");
    lua_pushboolean(T, removeEntry(R_HOST, id));
    return 1;
}

int onList(lua_State* T, const char* name)
{
    if (l_Phase != Phase::SettingUp)
        luaL_error(T, "on_%s is for M.setup()", name);
    pushEntry(T, 1, 2);
    pushRef(R_STATIC);
    pushSubtable(-1, name);
    lua_pushvalue(T, -3);
    lua_rawseti(T, -2, static_cast<lua_Integer>(lua_rawlen(T, -2)) + 1);
    lua_pop(T, 3);
    return 0;
}
// on_frame(handler, ...): handler(...) at the end of each frame (VI). Setup only.
int api_on_frame(lua_State* T) { return onList(T, "frame"); }
// on_input(handler, ...): handler(port, buttons, ...) for each controller's input: what it returns (if not
// nil) is the game's input. Setup only.
int api_on_input(lua_State* T) { return onList(T, "input"); }
// on_message(handler, ...): handler(text, ...) for each message from the game's server (at the end of a frame,
// the same one on every netplay machine, see "A server"). Setup only.
int api_on_message(lua_State* T) { return onList(T, "message"); }
// on_server_message(name, handler, ...): handler(text, ...) for each message from the named server (a name of the
// manifests' servers), as on_message for the game's server. Setup only.
int api_on_server_message(lua_State* T)
{
    if (l_Phase != Phase::SettingUp)
        luaL_error(T, "on_server_message is for M.setup()");
    std::string name = serverArg(T, 1);
    if (name.empty())
        luaL_argerror(T, 1, "a named server's name (on_message is the game's server's)");
    pushEntry(T, 2, 3);
    pushRef(R_STATIC);
    pushSubtable(-1, "servermessage");
    pushSubtable(-1, name.c_str());
    lua_pushvalue(T, -4);
    lua_rawseti(T, -2, static_cast<lua_Integer>(lua_rawlen(T, -2)) + 1);
    lua_pop(T, 4);
    return 0;
}

// call(module, name, ...): a module's function by name: module.name(...), and its results (the module found as
// require finds it)
// (after the function call() calls, also when it waited for the game on the way: its results)
int api_call_done(lua_State* T, int, lua_KContext fn)
{
    l_Module = lua_tostring(T, static_cast<int>(fn) - 1);
    return lua_gettop(T) - static_cast<int>(fn) + 1;
}

int api_call(lua_State* T)
{
    int nargs = lua_gettop(T) - 2;
    const std::string resolved = resolveModule(T, luaL_checkstring(T, 1));
    const char* module = resolved.c_str();
    luaL_checkstring(T, 2);
    pushRef(R_MODULES);
    if (lua_getfield(T, -1, module) != LUA_TTABLE)
        return luaL_error(T, "no module %s is loaded", module);
    lua_pushvalue(T, 2);
    if (lua_gettable(T, -2) != LUA_TFUNCTION)
        return luaL_error(T, "module %s has no function %s", module, lua_tostring(T, 2));
    lua_pushstring(T, l_Module.c_str()); // (the module that calls, under the function)
    lua_insert(T, -2);
    int fn = lua_gettop(T);
    for (int i = 0; i < nargs; ++i)
        lua_pushvalue(T, 3 + i);
    ModuleScope scope(module);
    lua_callk(T, nargs, LUA_MULTRET, fn, api_call_done);
    return api_call_done(T, LUA_OK, fn);
}

// --- Game calls ---
//
// start_call(function, {arguments}, handler, ...): the game calls one of its functions, from an exec hook: its first 4
// arguments go in a0..a3, the others on the stack, after the 16 bytes the function may keep a0..a3 in (as the game's
// own calls pass them). The game runs it, and when it returns to where the hook was (with the stack pointer and the
// registers a function keeps as they were), the registers are put back as they were before the call and
// handler(result, ...) runs (result: v0's low 32 bits). The call is data in the host's dynamic data (calls), so
// rollback and save states made while the game runs it have it. One call at a time from a run of the hooks: a call
// while another from the same run hasn't returned goes after it (queued). If the call started in the exec hooks of
// the address it returns to, they don't run again there (the game was there already).

// The registers, as bytes
std::string registerBytes(const void* registers)
{
    return std::string(static_cast<const char*>(registers), 32 * 8);
}

// Starts the call {fn, args, then} at index
void startCall(int item)
{
    item = lua_absindex(L, item);
    uint32_t fn = static_cast<uint32_t>(intField(item, "fn"));
    std::vector<uint32_t> args;
    if (lua_getfield(L, item, "args") == LUA_TTABLE)
    {
        lua_Integer n = static_cast<lua_Integer>(lua_rawlen(L, -1));
        for (lua_Integer i = 1; i <= n; ++i)
        {
            lua_rawgeti(L, -1, i);
            args.push_back(static_cast<uint32_t>(lua_tointeger(L, -1)));
            lua_pop(L, 1);
        }
    }
    lua_pop(L, 1);

    std::string gpr = registerBytes(l_Gpr), fpr = registerBytes(l_Fpr);
    uint32_t at = l_Pc != nullptr ? l_Pc() : 0;
    if (args.size() > 4)
        l_Gpr[29] = static_cast<int32_t>(static_cast<uint32_t>(l_Gpr[29]) - ((16 + 4 * (args.size() - 4) + 7) & ~7u));
    l_Gpr[31] = static_cast<int32_t>(at);
    for (size_t i = 0; i < args.size(); ++i)
    {
        if (i < 4)
            l_Gpr[4 + i] = static_cast<int32_t>(args[i]);
        else
            ram32((static_cast<uint32_t>(l_Gpr[29]) + 16 + 4 * static_cast<uint32_t>(i - 4)) & 0x1FFFFFFFu) = args[i];
    }

    lua_Integer id = newId(false);
    lua_createtable(L, 0, 9);
    lua_pushinteger(L, id);
    lua_setfield(L, -2, "id");
    lua_pushinteger(L, at);
    lua_setfield(L, -2, "at");
    lua_pushinteger(L, l_Gpr[29]);
    lua_setfield(L, -2, "sp");
    lua_pushlstring(L, gpr.data(), gpr.size());
    lua_setfield(L, -2, "gpr");
    lua_pushlstring(L, fpr.data(), fpr.size());
    lua_setfield(L, -2, "fpr");
    lua_pushinteger(L, fn);
    lua_setfield(L, -2, "fn");
    lua_pushboolean(L, at == l_Executing);
    lua_setfield(L, -2, "revisit");
    lua_getfield(L, item, "then");
    lua_setfield(L, -2, "then");
    lua_getfield(L, item, "co");
    lua_setfield(L, -2, "co");
    lua_newtable(L);
    lua_setfield(L, -2, "queued");
    pushRef(R_HOST);
    pushSubtable(-1, "calls");
    lua_pushvalue(L, -3);
    lua_rawseti(L, -2, static_cast<lua_Integer>(lua_rawlen(L, -2)) + 1);
    lua_pop(L, 3);
    hookAdded(M64HOOK_EXECUTE, at);
    l_CallThisRun = id;
    if (l_Jump != nullptr)
        l_Jump(fn);
}

// Pushes the call in progress with this id
bool pushCall(lua_Integer id)
{
    pushRef(R_HOST);
    if (lua_getfield(L, -1, "calls") == LUA_TTABLE)
    {
        lua_Integer n = static_cast<lua_Integer>(lua_rawlen(L, -1));
        for (lua_Integer i = 1; i <= n; ++i)
        {
            lua_rawgeti(L, -1, i);
            if (intField(-1, "id") == id)
            {
                lua_replace(L, -3);
                lua_pop(L, 1);
                return true;
            }
            lua_pop(L, 1);
        }
    }
    lua_pop(L, 2);
    return false;
}

// Appends the items of the list at index, from `from` on, to the queue of the call this run started
void queueBehindCall(int list, lua_Integer from)
{
    list = lua_absindex(L, list);
    if (!pushCall(l_CallThisRun))
        return;
    pushSubtable(-1, "queued");
    lua_Integer n = static_cast<lua_Integer>(lua_rawlen(L, list));
    for (lua_Integer i = from; i <= n; ++i)
    {
        lua_rawgeti(L, list, i);
        lua_rawseti(L, -2, static_cast<lua_Integer>(lua_rawlen(L, -2)) + 1);
    }
    lua_pop(L, 2);
}

int api_start_call(lua_State* T)
{
    if (l_Phase != Phase::Running || !l_InExecHooks)
        return luaL_error(T, "start_call is for on_exec hooks (on_exec_done ones too, and the handlers of game "
                             "calls) once the game runs");
    uint32_t fn = checkAddress(T, 1);
    if (!lua_isnoneornil(T, 2))
        luaL_checktype(T, 2, LUA_TTABLE);
    if (!lua_isnoneornil(T, 3))
        pushEntry(T, 3, 4); // (the handler, with the arguments after it)
    else
        lua_pushnil(T);
    int then = lua_gettop(T);

    lua_createtable(T, 0, 3);
    int item = lua_gettop(T);
    lua_pushinteger(T, fn);
    lua_setfield(T, item, "fn");
    lua_createtable(T, 8, 0);
    if (!lua_isnoneornil(T, 2))
    {
        lua_Integer n = luaL_len(T, 2);
        if (n > 8)
            return luaL_argerror(T, 2, "at most 8 arguments");
        for (lua_Integer i = 1; i <= n; ++i)
        {
            lua_geti(T, 2, i);
            lua_pushinteger(T, static_cast<uint32_t>(toWord(T, -1)));
            lua_rawseti(T, -3, i);
            lua_pop(T, 1);
        }
    }
    lua_setfield(T, item, "args");
    lua_pushvalue(T, then);
    lua_setfield(T, item, "then");

    if (l_CallThisRun != 0)
    {
        // after the call this run started (and what's queued behind it)
        if (pushCall(l_CallThisRun))
        {
            pushSubtable(-1, "queued");
            lua_pushvalue(T, item);
            lua_rawseti(T, -2, static_cast<lua_Integer>(lua_rawlen(T, -2)) + 1);
        }
        return 0;
    }
    startCall(item);
    return 0;
}

// The calls that returned here (see call_game): taken out, with the registers put back. Pushes a list of what goes on
// now ({then, result} for each call, then what was queued behind it), and tells whether one started in this address's
// exec hooks.
void returnFromCalls(uint32_t pc, bool& revisit)
{
    static const int KEPT[] = {16, 17, 18, 19, 20, 21, 22, 23, 28, 30};
    lua_newtable(L);
    int resumes = lua_gettop(L);
    pushRef(R_HOST);
    if (lua_getfield(L, -1, "calls") != LUA_TTABLE)
    {
        lua_pop(L, 2);
        return;
    }
    int calls = lua_gettop(L);
    lua_Integer n = static_cast<lua_Integer>(lua_rawlen(L, calls));
    for (lua_Integer i = n; i >= 1; --i)
    {
        lua_rawgeti(L, calls, i);
        int call = lua_gettop(L);
        size_t gprSize = 0, fprSize = 0;
        lua_getfield(L, call, "gpr");
        const char* gpr = lua_tolstring(L, -1, &gprSize);
        lua_getfield(L, call, "fpr");
        const char* fpr = lua_tolstring(L, -1, &fprSize);
        bool returned = static_cast<uint32_t>(intField(call, "at")) == pc && intField(call, "sp") == l_Gpr[29] &&
                        gprSize == 256 && fprSize == 256;
        for (int r : KEPT)
        {
            int64_t saved;
            if (!returned)
                break;
            std::memcpy(&saved, gpr + 8 * r, 8);
            returned = saved == l_Gpr[r];
        }
        if (!returned)
        {
            lua_settop(L, call - 1);
            continue;
        }
        uint32_t result = static_cast<uint32_t>(l_Gpr[2]);
        std::memcpy(l_Gpr, gpr, 256);
        std::memcpy(l_Fpr, fpr, 256);
        lua_getfield(L, call, "revisit");
        revisit = revisit || lua_toboolean(L, -1);
        lua_pop(L, 3);
        for (lua_Integer j = i; j < n; ++j)
        {
            lua_rawgeti(L, calls, j + 1);
            lua_rawseti(L, calls, j);
        }
        lua_pushnil(L);
        lua_rawseti(L, calls, n);
        --n;
        hookRemoved(M64HOOK_EXECUTE, pc);

        // this call's then, and its queue, go before what came from the calls after it
        lua_newtable(L);
        int list = lua_gettop(L);
        lua_createtable(L, 0, 3);
        lua_getfield(L, call, "then");
        lua_setfield(L, -2, "then");
        lua_getfield(L, call, "co");
        lua_setfield(L, -2, "co");
        lua_pushinteger(L, result);
        lua_setfield(L, -2, "result");
        lua_rawseti(L, list, 1);
        if (lua_getfield(L, call, "queued") == LUA_TTABLE)
        {
            lua_Integer q = static_cast<lua_Integer>(lua_rawlen(L, -1));
            for (lua_Integer j = 1; j <= q; ++j)
            {
                lua_rawgeti(L, -1, j);
                lua_rawseti(L, list, static_cast<lua_Integer>(lua_rawlen(L, list)) + 1);
            }
        }
        lua_pop(L, 1);
        lua_Integer r = static_cast<lua_Integer>(lua_rawlen(L, resumes));
        for (lua_Integer j = 1; j <= r; ++j)
        {
            lua_rawgeti(L, resumes, j);
            lua_rawseti(L, list, static_cast<lua_Integer>(lua_rawlen(L, list)) + 1);
        }
        lua_replace(L, resumes);
        lua_settop(L, call - 1);
    }
    lua_pop(L, 2);
}

// --- Short waits: coroutines ---

// Runs a coroutine, or goes on with it: nargs values on its stack (and the function under them, the first time). It
// ends (back to the pool), waits (see waitFor), or fails (reported, and closed).
void runThread(Thread& t, int nargs, const StaticHook* hook = nullptr)
{
    Thread* previous = l_Coroutine;
    lua_Integer previousYield = l_Yielding;
    l_Coroutine = &t;
    l_Yielding = 0;
    int nresults = 0, status;
    lua_State* main = L;
    {
        ModuleScope scope(hook ? hook->module : t.module);
        L = t.co;
        double started = l_Game.profileFrames != 0 ? profileClock() : 0;
        status = lua_resume(t.co, main, nargs, &nresults);
        if (l_Game.profileFrames != 0)
            addProfile(hook ? hook->name : t.name, started);
        L = main;
    }
    lua_Integer wait = l_Yielding;
    l_Coroutine = previous;
    l_Yielding = previousYield;
    if (status == LUA_OK)
    {
        lua_settop(t.co, 0);
        l_ThreadPool.push_back(t.ref);
        if (l_Waiting.empty())
            l_WaitSeq = 0;
        return;
    }
    if (hook)
    {
        t.name = hook->name;
        t.where = hook->done ? "on_exec_done hook" : "exec hook";
    }
    if (status == LUA_YIELD && wait != 0)
    {
        lua_settop(t.co, 0);
        l_Waiting[wait] = std::move(t);
        return;
    }
    if (status == LUA_YIELD)
    {
        lua_pushliteral(t.co, "it waited for something that isn't call_game");
    }
    // A traceback itself allocates on the main state. At the memory
    // limit that could panic and stop every other handler as well.
    if (status == LUA_ERRMEM)
        message(M64MSG_ERROR, format("Game Mods: %s %s: out of memory", t.where.c_str(), t.name.c_str()));
    else
    {
        const char* text = lua_tostring(t.co, -1);
        luaL_traceback(L, t.co, text != nullptr ? text : "(an error that isn't a string)", 0);
        message(M64MSG_ERROR, format("Game Mods: %s %s: %s", t.where.c_str(), t.name.c_str(), lua_tostring(L, -1)));
        lua_pop(L, 1);
    }
    lua_closethread(t.co, L);
    luaL_unref(L, LUA_REGISTRYINDEX, t.ref);
    if (status == LUA_ERRMEM)
        lua_gc(L, LUA_GCCOLLECT);
    if (l_Waiting.empty())
        l_WaitSeq = 0;
}

void acquireThread(Thread& t)
{
    if (!l_ThreadPool.empty())
    {
        t.ref = l_ThreadPool.back();
        l_ThreadPool.pop_back();
        lua_rawgeti(L, LUA_REGISTRYINDEX, t.ref);
        t.co = lua_tothread(L, -1);
        lua_pop(L, 1);
    }
    else
    {
        t.co = lua_newthread(L);
        t.ref = luaL_ref(L, LUA_REGISTRYINDEX);
    }
}

// Like callEntry (no results), on a coroutine, so the handler can wait for the game (call_game)
bool callWaiting(int entry, int nprefix, const char* where)
{
    entry = lua_absindex(L, entry);
    int base = lua_gettop(L) - nprefix;
    if (!pushHandler(entry))
    {
        message(M64MSG_ERROR, format("Game Mods: %s: %s isn't a function of a loaded module", where, handlerName(entry).c_str()));
        lua_settop(L, base);
        return false;
    }
    for (int i = 1; i <= nprefix; ++i)
        lua_pushvalue(L, base + i);
    int nargs = 0;
    if (lua_getfield(L, entry, "a") == LUA_TTABLE)
    {
        int args = lua_gettop(L);
        lua_getfield(L, args, "n");
        nargs = static_cast<int>(lua_tointeger(L, -1));
        lua_pop(L, 1);
        if (!lua_checkstack(L, nargs + 4))
            nargs = 0;
        for (int i = 1; i <= nargs; ++i)
            lua_geti(L, args, i);
        lua_remove(L, args);
    }
    else
    {
        lua_pop(L, 1);
    }

    Thread t;
    acquireThread(t);
    t.module = stringField(entry, "m");
    t.where = where;
    t.name = handlerName(entry);
    int n = 1 + nprefix + nargs;
    if (!lua_checkstack(t.co, n))
    {
        lua_settop(L, base);
        l_ThreadPool.push_back(t.ref);
        return false;
    }
    lua_xmove(L, t.co, n);
    lua_settop(L, base);
    runThread(t, n - 1);
    return true;
}

// Goes on with a coroutine that waited (with the nvalues values on top of the stack); nothing if the wait was dropped
void resumeWait(lua_Integer id, int nvalues)
{
    auto it = l_Waiting.find(id);
    if (it == l_Waiting.end())
    {
        lua_pop(L, nvalues);
        return;
    }
    Thread t = it->second;
    l_Waiting.erase(it);
    lua_xmove(L, t.co, nvalues);
    runThread(t, nvalues);
}

// The running coroutine waits (what: for the error if it waits too long); returns its wait's number
lua_Integer startWait(lua_State* T, const char* api, const std::string& what)
{
    if (l_Phase != Phase::Running || l_Coroutine == nullptr || T != l_Coroutine->co || !lua_isyieldable(T))
        luaL_error(T, "%s waits for the game: it's for on_exec hooks and the handlers of game calls (frames need "
                      "start_call or a hook)", api);
    l_Coroutine->since = l_Frame;
    l_Coroutine->what = what;
    l_Coroutine->module = l_Module; // (the one that goes on: call() may have gone into another)
    l_Yielding = ++l_WaitSeq;
    return l_Yielding;
}

// call_game(function, {arguments}): the game calls one of its functions (as start_call does), and the hook waits for
// it: it returns the function's result (v0's low 32 bits). For a function that returns at once; one that waits for
// the game (for frames, input) needs start_call, as a save state can't be made while a hook waits.
int api_call_game(lua_State* T)
{
    if (!lua_isnoneornil(T, 3))
        return luaL_error(T, "call_game(function, {arguments}) waits for the function and returns its result; "
                             "start_call(function, {arguments}, handler, ...) calls a handler when it returns");
    if (l_Phase != Phase::Running || !l_InExecHooks)
        return luaL_error(T, "call_game is for on_exec hooks (on_exec_done ones too, and the handlers of game "
                             "calls) once the game runs");
    uint32_t fn = checkAddress(T, 1);
    if (!lua_isnoneornil(T, 2))
        luaL_checktype(T, 2, LUA_TTABLE);
    lua_Integer id = startWait(T, "call_game", format("the game function %08X", fn));

    lua_createtable(T, 0, 3);
    int item = lua_gettop(T);
    lua_pushinteger(T, fn);
    lua_setfield(T, item, "fn");
    lua_createtable(T, 8, 0);
    if (!lua_isnoneornil(T, 2))
    {
        lua_Integer n = luaL_len(T, 2);
        if (n > 8)
        {
            l_Yielding = 0;
            return luaL_argerror(T, 2, "at most 8 arguments");
        }
        for (lua_Integer i = 1; i <= n; ++i)
        {
            lua_geti(T, 2, i);
            lua_pushinteger(T, static_cast<uint32_t>(toWord(T, -1)));
            lua_rawseti(T, -3, i);
            lua_pop(T, 1);
        }
    }
    lua_setfield(T, item, "args");
    lua_pushinteger(T, id);
    lua_setfield(T, item, "co");

    // (the item goes into the host's data, which is L's: moved over)
    lua_xmove(T, L, 1);
    item = lua_gettop(L);
    if (l_CallThisRun != 0)
    {
        // after the call this run started (and what's queued behind it)
        if (pushCall(l_CallThisRun))
        {
            pushSubtable(-1, "queued");
            lua_pushvalue(L, item);
            lua_rawseti(L, -2, static_cast<lua_Integer>(lua_rawlen(L, -2)) + 1);
        }
    }
    else
    {
        startCall(item);
    }
    lua_settop(L, item - 1);
    return lua_yield(T, 0);
}

// Drops every wait (a state was loaded, or a wait lasted too long: what it waits for won't come in time): their
// coroutines are closed, and the calls they wait for go on without them
void dropWaits(const std::function<bool(const Thread&)>& which)
{
    std::set<lua_Integer> dropped;
    for (auto it = l_Waiting.begin(); it != l_Waiting.end();)
    {
        if (!which(it->second))
        {
            ++it;
            continue;
        }
        dropped.insert(it->first);
        lua_closethread(it->second.co, L);
        luaL_unref(L, LUA_REGISTRYINDEX, it->second.ref);
        it = l_Waiting.erase(it);
    }
    if (l_Waiting.empty())
        l_WaitSeq = 0;
    if (dropped.empty())
        return;
    // (the calls' data says nothing of them anymore: it's the same on every machine, whatever waited)
    pushRef(R_HOST);
    if (lua_getfield(L, -1, "calls") == LUA_TTABLE)
    {
        lua_Integer n = static_cast<lua_Integer>(lua_rawlen(L, -1));
        for (lua_Integer i = 1; i <= n; ++i)
        {
            lua_rawgeti(L, -1, i);
            if (dropped.count(intField(-1, "co")))
            {
                lua_pushnil(L);
                lua_setfield(L, -2, "co");
            }
            if (lua_getfield(L, -1, "queued") == LUA_TTABLE)
            {
                lua_Integer q = static_cast<lua_Integer>(lua_rawlen(L, -1));
                for (lua_Integer j = q; j >= 1; --j)
                {
                    lua_rawgeti(L, -1, j);
                    bool gone = dropped.count(intField(-1, "co")) != 0;
                    lua_pop(L, 1);
                    if (!gone)
                        continue;
                    for (lua_Integer k = j; k < q; ++k)
                    {
                        lua_rawgeti(L, -1, k + 1);
                        lua_rawseti(L, -2, k);
                    }
                    lua_pushnil(L);
                    lua_rawseti(L, -2, q);
                    --q;
                }
            }
            lua_pop(L, 2);
        }
    }
    lua_pop(L, 2);
}

// Goes on with what waited for calls that returned (the list at index), until one starts a call again: the rest go
// after that one
void resume(int list)
{
    list = lua_absindex(L, list);
    lua_Integer n = static_cast<lua_Integer>(lua_rawlen(L, list));
    if (l_CallThisRun != 0)
        return queueBehindCall(list, 1);
    for (lua_Integer i = 1; i <= n; ++i)
    {
        lua_rawgeti(L, list, i);
        int item = lua_gettop(L);
        if (lua_getfield(L, item, "fn") != LUA_TNIL)
        {
            lua_pop(L, 1);
            startCall(item);
        }
        else
        {
            lua_pop(L, 1);
            lua_Integer co = intField(item, "co");
            if (co != 0)
            {
                lua_pushinteger(L, intField(item, "result"));
                resumeWait(co, 1);
            }
            else if (lua_getfield(L, item, "then") == LUA_TTABLE)
            {
                lua_pushinteger(L, intField(item, "result"));
                callWaiting(item + 1, 1, "game call handler");
            }
        }
        lua_settop(L, item - 1);
        if (l_CallThisRun != 0)
            return queueBehindCall(list, i + 1);
    }
}

// --- Test mode (Game::test): what the tests use (rmg.test has how) ---

// test.wait([n]): the tests go on n frames (1 by default) from now
int test_wait(lua_State* T)
{
    lua_Integer n = luaL_optinteger(T, 1, 1);
    luaL_argcheck(T, n >= 1, 1, "at least 1 frame");
    if (T != l_Driver || !lua_isyieldable(T))
        return luaL_error(T, "test.wait is for the tests (rmg.test's run), not hooks");
    l_DriverWakes = l_TestFrame + static_cast<uint64_t>(n);
    return lua_yield(T, 0);
}

// test.frame(): the frames since the game started (which loading a state doesn't change)
int test_frame(lua_State* T)
{
    lua_pushinteger(T, static_cast<lua_Integer>(l_TestFrame));
    return 1;
}

// test.state(): `state` as it is now (a state that loads replaces it)
int test_state(lua_State* T)
{
    (void)T;
    pushRef(R_STATE);
    return 1;
}

// test.vars(): a table for what the tests keep (it's never frozen or saved)
int test_vars(lua_State* T)
{
    (void)T;
    pushRef(R_TEST_VARS);
    return 1;
}

// test.on_exec(addr, fn) and test.on_exec_done(addr, fn): fn() before (after) the game runs the instruction at
// addr, which can call the game (as exec hooks); test.on_read(addr, type, fn) and test.on_write(addr, type, fn):
// fn(value), which returns what the game gets (or nil), as on_read's handlers. They're closures: never saved,
// and they stay when a state loads. Each returns its hook's id (for test.remove).
int addTestHook(lua_State* T, const char* name, int kind, bool typed)
{
    uint32_t addr = checkAddress(T, 1);
    int type = -1, fn = 2;
    if (typed)
    {
        type = valueType(luaL_checkstring(T, 2));
        if (type < 0)
            luaL_argerror(T, 2, "u8, s8, u16, s16, u32, s32 or f32");
        if ((addr & (VALUE_SIZES[type] - 1)) != 0)
            luaL_argerror(T, 1, "an address aligned to the type's size");
        fn = 3;
    }
    luaL_checktype(T, fn, LUA_TFUNCTION);
    lua_createtable(T, 0, 4);
    lua_pushinteger(T, ++l_TestIds);
    lua_setfield(T, -2, "id");
    lua_pushstring(T, l_Module.c_str());
    lua_setfield(T, -2, "m");
    lua_pushvalue(T, fn);
    lua_setfield(T, -2, "f");
    if (typed)
    {
        lua_pushinteger(T, type);
        lua_setfield(T, -2, "t");
    }
    addEntry(R_TEST, name, addr);
    hookAdded(kind, addr);
    lua_pushinteger(T, l_TestIds);
    return 1;
}
int test_on_exec(lua_State* T) { return addTestHook(T, "exec", M64HOOK_EXECUTE, false); }
int test_on_exec_done(lua_State* T) { return addTestHook(T, "done", M64HOOK_EXECUTE, false); }
int test_on_read(lua_State* T) { return addTestHook(T, "read", M64HOOK_READ, true); }
int test_on_write(lua_State* T) { return addTestHook(T, "write", M64HOOK_WRITE, true); }

// test.remove(id): takes a test hook out (false if there's none with the id)
int test_remove(lua_State* T)
{
    lua_pushboolean(T, removeEntry(R_TEST, luaL_checkinteger(T, 1)));
    return 1;
}

// test.clear(): takes every test hook out
int test_clear(lua_State* T)
{
    (void)T;
    pushRef(R_TEST);
    int tests = lua_gettop(L);
    for (const HookTable& h : HOOK_TABLES)
    {
        if (lua_getfield(L, tests, h.name) == LUA_TTABLE)
        {
            lua_pushnil(L);
            while (lua_next(L, -2) != 0)
            {
                uint32_t addr = static_cast<uint32_t>(lua_tointeger(L, -2));
                for (lua_Integer i = static_cast<lua_Integer>(lua_rawlen(L, -1)); i > 0; --i)
                    hookRemoved(h.kind, addr);
                lua_pop(L, 1);
            }
        }
        lua_pop(L, 1);
        lua_pushnil(L);
        lua_setfield(L, tests, h.name);
    }
    lua_pop(L, 1);
    return 0;
}

int checkPort(lua_State* T, int index)
{
    lua_Integer port = luaL_checkinteger(T, index);
    luaL_argcheck(T, port >= 0 && port <= 3, index, "a port 0..3");
    return static_cast<int>(port);
}

// test.input(port, buttons): the controller's input from now on (the whole BUTTONS word: buttons in the low 16 bits,
// the stick's X in the third byte and Y in the fourth), before the scripts' on_input; test.input(port, nil): let go
// (nothing pressed: test mode never reads the real controllers, so a test plays the same whatever is pressed on them,
// or typed into a test window that has the focus)
int test_input(lua_State* T)
{
    int port = checkPort(T, 1);
    l_TestHolding[port] = !lua_isnoneornil(T, 2);
    l_TestInput[port] = l_TestHolding[port] ? static_cast<uint32_t>(toWord(T, 2)) : 0;
    return 0;
}

// test.polls(port): how many times the game read the controller
int test_polls(lua_State* T)
{
    lua_pushinteger(T, static_cast<lua_Integer>(l_InputPolls[checkPort(T, 1)]));
    return 1;
}

// test.load_state(path), test.save_state(path): a save state file (relative to RMG's folder), loaded or saved once the
// frame ends; false if the emulator refused
int test_load_state(lua_State* T)
{
    const char* path = luaL_checkstring(T, 1);
    lua_pushboolean(T, l_Emulator.test.loadState != nullptr && l_Emulator.test.loadState(path));
    return 1;
}
// test.save_state(path, true): a "vanilla" one, without the scripts' state (loading it, the scripts start over)
int test_save_state(lua_State* T)
{
    const char* path = luaL_checkstring(T, 1);
    bool vanilla = lua_toboolean(T, 2) != 0;
    bool ok = l_Emulator.test.saveState != nullptr && l_Emulator.test.saveState(path);
    if (ok && vanilla)
        l_SaveVanilla = true;
    lua_pushboolean(T, ok);
    return 1;
}

// test.exists(path): whether a file exists (relative to RMG's folder)
int test_exists(lua_State* T)
{
    const char* path = luaL_checkstring(T, 1);
    lua_pushboolean(T, l_Emulator.test.exists != nullptr && l_Emulator.test.exists(path));
    return 1;
}

// test.restart(names, config): the scripts start over once the frame ends (a new Lua state, from the package's files
// read again), to run these tests with these settings ("id=value;...", over the defaults with every feature off)
int test_restart(lua_State* T)
{
    const char* names = luaL_checkstring(T, 1);
    const char* config = luaL_optstring(T, 2, "");
    if (l_Emulator.test.restart == nullptr)
        return luaL_error(T, "test.restart: this RMG can't");
    l_Emulator.test.restart(names, config);
    return 0;
}

// test.reset(): a hard reset of the game (it boots again; the scripts go on)
int test_reset(lua_State* T)
{
    (void)T;
    if (l_Emulator.test.reset != nullptr)
        l_Emulator.test.reset();
    return 0;
}

// test.errors(): the scripts' errors since the last call (a list of their messages)
int test_errors(lua_State* T)
{
    lua_createtable(T, static_cast<int>(l_TestErrors.size()), 0);
    for (size_t i = 0; i < l_TestErrors.size(); ++i)
    {
        lua_pushlstring(T, l_TestErrors[i].data(), l_TestErrors[i].size());
        lua_rawseti(T, -2, static_cast<lua_Integer>(i + 1));
    }
    l_TestErrors.clear();
    return 1;
}

// test.loads(): how many save states have loaded (to wait for one)
int test_loads(lua_State* T)
{
    lua_pushinteger(T, static_cast<lua_Integer>(l_StateLoads));
    return 1;
}

// test.screenshot(): a screenshot of the next frame; test.newest_screenshot(): the newest screenshot's file, or nil
int test_screenshot(lua_State* T)
{
    (void)T;
    if (l_Emulator.test.screenshot != nullptr)
        l_Emulator.test.screenshot();
    return 0;
}
int test_newest_screenshot(lua_State* T)
{
    std::string path = l_Emulator.test.newestScreenshot != nullptr ? l_Emulator.test.newestScreenshot() : std::string();
    if (path.empty())
        lua_pushnil(T);
    else
        lua_pushlstring(T, path.data(), path.size());
    return 1;
}

// test.speed_limiter(on), test.stop(): the emulator's speed limiter; stops the emulator
int test_speed_limiter(lua_State* T)
{
    if (l_Emulator.test.speedLimiter != nullptr)
        l_Emulator.test.speedLimiter(lua_toboolean(T, 1) != 0);
    return 0;
}
int test_stop(lua_State* T)
{
    (void)T;
    if (l_Emulator.test.stop != nullptr)
        l_Emulator.test.stop();
    return 0;
}

// test.log(text): a line for the tests' log file (and the emulator's log)
int test_log(lua_State* T)
{
    const char* text = luaL_checkstring(T, 1);
    if (l_Emulator.test.log != nullptr)
        l_Emulator.test.log(text);
    output(M64MSG_INFO, text);
    return 0;
}

// test.clock(): seconds of real time (for frame rates)
int test_clock(lua_State* T)
{
    auto now = std::chrono::steady_clock::now().time_since_epoch();
    lua_pushnumber(T, std::chrono::duration<double>(now).count());
    return 1;
}

// test.message(text, name): a message as if from the game's server (or the named server), for the scripts' on_message
// (or on_server_message) handlers at the start of the next frame; test.sent(name): the messages the scripts sent the
// game's server (or the named server: server.send) since the last call, in a list
std::vector<TestSent> l_TestMessages;
int test_message(lua_State* T)
{
    size_t size = 0;
    const char* text = luaL_checklstring(T, 1, &size);
    std::string server = serverArg(T, 2);
    l_TestMessages.push_back({std::move(server), std::string(text, size)});
    return 0;
}

int test_sent(lua_State* T)
{
    std::string server = serverArg(T, 1);
    lua_newtable(T);
    lua_Integer n = 0;
    std::vector<TestSent> others;
    for (TestSent& sent : l_TestSent)
    {
        if (sent.server != server)
        {
            others.push_back(std::move(sent));
            continue;
        }
        lua_pushlstring(T, sent.text.data(), sent.text.size());
        lua_rawseti(T, -2, ++n);
    }
    l_TestSent.swap(others);
    return 1;
}

// test.sent_screenshots(): the screenshots the scripts sent the servers (server.send_screenshot) since the last call,
// in a list of {text = ..., width = ..., server = <the named server's name, or nil>} (test mode sends no frame: only
// what was asked)
int test_sent_screenshots(lua_State* T)
{
    lua_createtable(T, static_cast<int>(l_TestScreenshotsSent.size()), 0);
    for (size_t i = 0; i < l_TestScreenshotsSent.size(); ++i)
    {
        lua_createtable(T, 0, 3);
        lua_pushlstring(T, l_TestScreenshotsSent[i].text.data(), l_TestScreenshotsSent[i].text.size());
        lua_setfield(T, -2, "text");
        if (!l_TestScreenshotsSent[i].server.empty())
        {
            lua_pushstring(T, l_TestScreenshotsSent[i].server.c_str());
            lua_setfield(T, -2, "server");
        }
        lua_pushinteger(T, l_TestScreenshotsSent[i].width);
        lua_setfield(T, -2, "width");
        lua_rawseti(T, -2, static_cast<lua_Integer>(i + 1));
    }
    l_TestScreenshotsSent.clear();
    return 1;
}

// test.seed(module, n): the module's random numbers start over from the seed n (the module found as require finds it)
int test_seed(lua_State* T)
{
    const std::string module = resolveModule(T, luaL_checkstring(T, 1));
    l_Streams[module] = Random::Stream(static_cast<uint64_t>(luaL_checkinteger(T, 2)), module);
    return 0;
}

// Goes on with the tests (test mode), once the frame they wait for comes; their errors end them
void runDriver()
{
    if (l_Driver == nullptr || l_TestFrame < l_DriverWakes || l_Phase != Phase::Running)
        return;
    lua_State* main = L;
    int nresults = 0, status;
    {
        ModuleScope scope("rmg.test");
        L = l_Driver;
        status = lua_resume(l_Driver, main, 0, &nresults);
        L = main;
    }
    if (status == LUA_YIELD)
    {
        lua_settop(l_Driver, 0);
        return;
    }
    if (status != LUA_OK)
    {
        const char* text = lua_tostring(l_Driver, -1);
        luaL_traceback(L, l_Driver, text != nullptr ? text : "(an error that isn't a string)", 0);
        std::string line = std::string("the tests stopped: ") + lua_tostring(L, -1);
        lua_pop(L, 1);
        output(M64MSG_ERROR, "Game Mods: " + line);
        // (the runner waits on the driver: it learns the run is over, and RMG waits for the next tests)
        if (l_Emulator.test.log != nullptr)
            l_Emulator.test.log(("ABORT " + line).c_str());
    }
    luaL_unref(L, LUA_REGISTRYINDEX, l_DriverRef);
    l_DriverRef = LUA_NOREF;
    l_Driver = nullptr;
    if (status != LUA_OK && l_Emulator.test.stop != nullptr)
        l_Emulator.test.stop();
}

// --- Random numbers: each module's own stream (Random.hpp) ---

Random::Xoshiro256pp& stream(lua_State* T)
{
    if (l_Module.empty())
        luaL_error(T, "random numbers are for the modules' functions");
    auto found = l_Streams.find(l_Module);
    if (found == l_Streams.end())
        found = l_Streams.emplace(l_Module, Random::Stream(l_Seed, l_Module)).first;
    return found->second;
}

// random.int(n): 1..n; random.int(lo, hi): lo..hi (each equally likely)
int random_int(lua_State* T)
{
    lua_Integer lo = 1, hi;
    if (lua_isnoneornil(T, 2))
    {
        hi = luaL_checkinteger(T, 1);
    }
    else
    {
        lo = luaL_checkinteger(T, 1);
        hi = luaL_checkinteger(T, 2);
    }
    if (hi < lo)
        luaL_argerror(T, lua_isnoneornil(T, 2) ? 1 : 2, "an empty range");
    lua_pushinteger(T, stream(T).Range(lo, hi));
    return 1;
}
// random.float(): [0, 1)
int random_float(lua_State* T) { lua_pushnumber(T, stream(T).Float()); return 1; }
// random.normal([mean, sd]): normally distributed
int random_normal(lua_State* T)
{
    double mean = luaL_optnumber(T, 1, 0), sd = luaL_optnumber(T, 2, 1);
    lua_pushnumber(T, mean + sd * stream(T).Normal());
    return 1;
}
// random.shuffle(t): puts the sequence t[1..#t] in a random order (in place), and returns it
int random_shuffle(lua_State* T)
{
    luaL_checktype(T, 1, LUA_TTABLE);
    lua_Integer n = luaL_len(T, 1);
    Random::Xoshiro256pp& r = stream(T);
    for (lua_Integer i = n; i > 1; --i)
    {
        lua_Integer j = 1 + static_cast<lua_Integer>(r.Below(static_cast<uint64_t>(i)));
        lua_geti(T, 1, i);
        lua_geti(T, 1, j);
        lua_seti(T, 1, i);
        lua_seti(T, 1, j);
    }
    lua_settop(T, 1);
    return 1;
}

// --- Messages ---

std::string joinArgs(lua_State* T)
{
    std::string text;
    int n = lua_gettop(T);
    lua_getglobal(T, "tostring"); // (the sandbox's: no addresses)
    for (int i = 1; i <= n; ++i)
    {
        lua_pushvalue(T, -1);
        lua_pushvalue(T, i);
        lua_call(T, 1, 1);
        size_t length = 0;
        const char* s = lua_tolstring(T, -1, &length);
        if (i > 1)
            text += ' ';
        if (s != nullptr)
            text.append(s, length);
        lua_pop(T, 1);
    }
    lua_pop(T, 1);
    return text;
}

int log_at(lua_State* T, int level)
{
    std::string who = l_Module.empty() ? "" : l_Module + ": ";
    message(level, "Game Mods: " + who + joinArgs(T));
    return 0;
}
int api_print(lua_State* T) { return log_at(T, M64MSG_INFO); }
// Use the normal effects queue so rolled-back notifications are never displayed.
int log_osd(lua_State* T)
{
    message(M64MSG_STATUS, joinArgs(T).substr(0, 512));
    return 0;
}
int log_warn(lua_State* T) { return log_at(T, M64MSG_WARNING); }
int log_error(lua_State* T) { return log_at(T, M64MSG_ERROR); }

// --- Modules ---

// require(name): one of the game's modules (name.lua; found from the module that runs, see resolveModule), run once
// (with its full name as its argument): its table
int api_require(lua_State* T)
{
    const char* given = luaL_checkstring(T, 1);
    for (const char* c = given; *c; ++c)
        if (!std::isalnum(static_cast<unsigned char>(*c)) && *c != '_' && *c != '.')
            luaL_argerror(T, 1, "a module's name (letters, digits, _ and .)");
    const std::string resolved = resolveModule(T, given);
    const char* name = resolved.c_str();
    pushRef(R_MODULES);
    if (lua_getfield(T, -1, name) != LUA_TNIL)
        return 1;
    lua_pop(T, 1);
    if (l_Phase != Phase::Loading)
        luaL_error(T, "require(\"%s\"): modules load before the game starts (at the top of a module)", name);
    auto file = l_Game.modules.find(name);
    if (file == l_Game.modules.end())
        return luaL_error(T, "the game has no module %s", name);
    if (!l_Loading.insert(name).second)
        return luaL_error(T, "module %s requires itself (through the modules it requires)", name);
    struct Loaded
    {
        std::string name;
        ~Loaded() { l_Loading.erase(name); }
    } loaded{name};
    std::string chunk = "@" + file->first + ".lua";
    if (luaL_loadbufferx(T, file->second.data(), file->second.size(), chunk.c_str(), "t") != LUA_OK)
        return lua_error(T);
    lua_pushstring(T, name);
    {
        ModuleScope scope(name);
        lua_call(T, 1, 1);
    }
    if (lua_isnil(T, -1))
    {
        lua_pop(T, 1);
        lua_newtable(T);
    }
    if (!lua_istable(T, -1))
        return luaL_error(T, "module %s returned a %s, not its table", name, luaL_typename(T, -1));
    lua_pushvalue(T, -1);
    lua_setfield(T, -3, name);
    pushRef(R_ORDER);
    lua_pushstring(T, name);
    lua_rawseti(T, -2, static_cast<lua_Integer>(lua_rawlen(T, -2)) + 1);
    lua_pop(T, 1);
    return 1;
}

void setFunctions(const char* global, const luaL_Reg* functions)
{
    if (global == nullptr)
    {
        lua_pushglobaltable(L);
        luaL_setfuncs(L, functions, 0);
        lua_pop(L, 1);
        return;
    }
    lua_newtable(L);
    luaL_setfuncs(L, functions, 0);
    lua_setglobal(L, global);
}

// A copy of a module's state{...} defaults, or an empty table, pushed
void pushDefaults(const std::map<std::string, std::vector<uint8_t>>& all, const char* kind, const std::string& module)
{
    auto defaults = all.find(module);
    if (defaults == all.end())
    {
        lua_newtable(L);
        return;
    }
    Serializer::Reader r(defaults->second.data(), defaults->second.size());
    std::string error;
    int top = lua_gettop(L);
    if (!r.Value(L, error) || !lua_istable(L, -1))
    {
        message(M64MSG_ERROR, format("Game Mods: the %s{...} of %s: %s", kind, module.c_str(), error.c_str()));
        lua_settop(L, top);
        lua_newtable(L);
    }
}

void pushNewState(const std::string& module)
{
    pushDefaults(l_SavedDefaults, "state", module);
}

std::vector<std::string> moduleOrder()
{
    std::vector<std::string> names;
    pushRef(R_ORDER);
    lua_Integer n = static_cast<lua_Integer>(lua_rawlen(L, -1));
    for (lua_Integer i = 1; i <= n; ++i)
    {
        lua_rawgeti(L, -1, i);
        names.push_back(lua_tostring(L, -1));
        lua_pop(L, 1);
    }
    lua_pop(L, 1);
    return names;
}

// Pushes a module's function (or nil)
void pushModuleFunction(const std::string& module, const char* name)
{
    pushRef(R_MODULES);
    lua_getfield(L, -1, module.c_str());
    lua_remove(L, -2);
    if (!lua_istable(L, -1))
        return;
    lua_getfield(L, -1, name);
    lua_remove(L, -2);
    if (!lua_isfunction(L, -1))
    {
        lua_pop(L, 1);
        lua_pushnil(L);
    }
}

// The host library's getmetatable: the metatable itself, even a locked one (Lua's gives its __metatable field)
int rawGetMetatable(lua_State* T)
{
    if (!lua_getmetatable(T, 1))
        lua_pushnil(T);
    return 1;
}

// Resolve only after setup and freezing. A second handler at the same
// word (including an alias, a return from call_game or a test hook) needs
// the full dispatch path until it goes away.
void indexStaticHooks()
{
    pushRef(R_STATIC);
    // These lists never change after setup. As with the test handlers,
    // store the resolved closure in the private entry for pushHandler.
    for (const char* phase : {"frame", "input"})
    {
        if (lua_getfield(L, -1, phase) == LUA_TTABLE)
        {
            lua_Integer n = static_cast<lua_Integer>(lua_rawlen(L, -1));
            for (lua_Integer i = 1; i <= n; ++i)
            {
                lua_rawgeti(L, -1, i);
                if (pushHandler(-1))
                    lua_setfield(L, -2, "f");
                lua_pop(L, 1);
            }
        }
        lua_pop(L, 1);
    }
    for (const char* phase : {"exec", "done"})
    {
        if (lua_getfield(L, -1, phase) == LUA_TTABLE)
        {
            lua_pushnil(L);
            while (lua_next(L, -2))
            {
                uint32_t pc = static_cast<uint32_t>(lua_tointeger(L, -2));
                if (lua_rawlen(L, -1) == 1)
                {
                    lua_rawgeti(L, -1, 1);
                    int entry = lua_gettop(L);
                    lua_getfield(L, entry, "a");
                    if (intField(-1, "n") == 0 && pushHandler(entry))
                    {
                        int fn = luaL_ref(L, LUA_REGISTRYINDEX);
                        l_StaticHooks.emplace(pc, StaticHook{fn, phase[0] == 'd', stringField(entry, "m"), handlerName(entry)});
                    }
                    lua_pop(L, 2);
                }
                lua_pop(L, 1);
            }
        }
        lua_pop(L, 1);
    }
    lua_pop(L, 1);
}

bool runStaticHook(uint32_t pc, bool done)
{
    auto found = l_StaticHooks.find(pc);
    if (found == l_StaticHooks.end())
        return false;
    auto count = l_HookCounts[M64HOOK_EXECUTE].find(hookWord(pc));
    if (count == l_HookCounts[M64HOOK_EXECUTE].end() || count->second != 1)
        return false;
    const StaticHook& hook = found->second;
    if (hook.done == done)
    {
        Entry entry;
        Raise inHooks(l_InExecHooks);
        l_CallThisRun = 0;
        l_Executing = done ? 0 : pc;
        Thread t;
        acquireThread(t);
        lua_rawgeti(t.co, LUA_REGISTRYINDEX, hook.function);
        runThread(t, 0, &hook);
        l_Executing = 0;
    }
    return true;
}

// Makes the Lua state, with the host API and the game's scripts (false if there are none, or they failed)
bool startScripts()
{
    l_Memory = 0;
    L = lua_newstate(allocate, nullptr);
    if (L == nullptr)
        return false;
    lua_atpanic(L, panic);
    Entry entry;
    lua_sethook(L, countHook, LUA_MASKCOUNT, STEP);

    for (int* ref : {&R_STATE, &R_SAVED, &R_HOST, &R_STATIC, &R_MODULES, &R_ORDER, &R_NAMES, &R_OWN})
    {
        lua_newtable(L);
        *ref = luaL_ref(L, LUA_REGISTRYINDEX);
    }
    R_TEST = R_TEST_VARS = l_DriverRef = LUA_NOREF;
    l_Driver = nullptr;
    l_TestFrame = l_DriverWakes = l_StateLoads = 0;
    l_TestIds = 0;
    l_TestMessages.clear();
    l_TestSent.clear();
    l_TestScreenshotsSent.clear();
    for (int port = 0; port < 4; ++port)
    {
        l_TestHolding[port] = false;
        l_InputPolls[port] = 0;
    }
    if (l_Game.test)
    {
        lua_newtable(L);
        R_TEST = luaL_ref(L, LUA_REGISTRYINDEX);
        lua_newtable(L);
        R_TEST_VARS = luaL_ref(L, LUA_REGISTRYINDEX);
    }
    newHostData();
    l_Frame = 0;
    l_Profile.clear();
    l_ProfileStart = profileClock();
    l_Streams.clear();
    l_SavedDefaults.clear();
    l_StaticIds = 0;
    l_Module.clear();
    l_Executing = 0;
    l_CallThisRun = 0;

    Sandbox::OpenLibraries(L);
    static const luaL_Reg globals[] = {
        {"print", api_print}, {"require", api_require}, {"call", api_call},
        {"on_exec", api_on_exec}, {"on_exec_done", api_on_exec_done}, {"on_exec_once", api_on_exec_once},
        {"on_read", api_on_read}, {"on_write", api_on_write}, {"on_frame", api_on_frame}, {"on_input", api_on_input},
        {"on_message", api_on_message}, {"on_server_message", api_on_server_message},
        {"remove_hook", api_remove_hook},
        {"call_game", api_call_game}, {"start_call", api_start_call},
        {"asset", api_asset}, {"state", api_state}, {"state_of", api_state_of}, {"config_of", api_config_of},
        {nullptr, nullptr}};
    setFunctions(nullptr, globals);
    static const luaL_Reg memFunctions[] = {
        {"u8", mem_u8}, {"s8", mem_s8}, {"u16", mem_u16}, {"s16", mem_s16}, {"u32", mem_u32}, {"s32", mem_s32},
        {"f32", mem_f32}, {"set_u8", mem_set_u8}, {"set_u16", mem_set_u16}, {"set_u32", mem_set_u32},
        {"set_f32", mem_set_f32}, {"string", mem_string}, {"set_string", mem_set_string}, {"find", mem_find},
        {"set_code", mem_set_code}, {"f32_bits", mem_f32_bits}, {"bits_f32", mem_bits_f32},
        {"write_bytes", mem_write_bytes}, {"bytes", mem_bytes}, {"invalidate_code", mem_invalidate_code},
        {"reader", mem_reader}, {"word_check", mem_word_check}, {"column", mem_column}, {"hex", mem_hex},
        {"valid", mem_valid}, {nullptr, nullptr}};
    setFunctions("mem", memFunctions);
    static const luaL_Reg randomFunctions[] = {
        {"int", random_int}, {"float", random_float}, {"normal", random_normal}, {"shuffle", random_shuffle},
        {nullptr, nullptr}};
    setFunctions("random", randomFunctions);
    static const luaL_Reg logFunctions[] = {
        {"info", api_print}, {"osd", log_osd}, {"warn", log_warn}, {"error", log_error}, {nullptr, nullptr}};
    setFunctions("log", logFunctions);
    static const luaL_Reg emuFunctions[] = {{"pc", emu_pc}, {"frame", emu_frame}, {"jump", emu_jump},
                                            {"save_state", emu_save_state}, {nullptr, nullptr}};
    setFunctions("emu", emuFunctions);
    static const luaL_Reg serverFunctions[] = {{"send", server_send}, {"send_screenshot", server_send_screenshot},
                                               {nullptr, nullptr}};
    setFunctions("server", serverFunctions);
    static const luaL_Reg imageFunctions[] = {{"shrink", image_shrink}, {"remap", image_remap}, {nullptr, nullptr}};
    setFunctions("image", imageFunctions);
    static const luaL_Reg cacheFunctions[] = {{"get", cache_get}, {"set", cache_set}, {nullptr, nullptr}};
    setFunctions("cache", cacheFunctions);
    static const luaL_Reg hashFunctions[] = {{"crc32", hash_crc32}, {nullptr, nullptr}};
    setFunctions("hash", hashFunctions);
    if (l_Game.test)
    {
        static const luaL_Reg testFunctions[] = {
            {"wait", test_wait}, {"frame", test_frame}, {"state", test_state}, {"vars", test_vars},
            {"on_exec", test_on_exec}, {"on_exec_done", test_on_exec_done}, {"on_read", test_on_read},
            {"on_write", test_on_write}, {"remove", test_remove}, {"clear", test_clear}, {"input", test_input},
            {"polls", test_polls}, {"load_state", test_load_state}, {"save_state", test_save_state},
            {"loads", test_loads}, {"screenshot", test_screenshot}, {"newest_screenshot", test_newest_screenshot},
            {"speed_limiter", test_speed_limiter}, {"stop", test_stop}, {"log", test_log}, {"clock", test_clock},
            {"seed", test_seed}, {"message", test_message}, {"sent", test_sent},
            {"sent_screenshots", test_sent_screenshots}, {"exists", test_exists},
            {"restart", test_restart}, {"reset", test_reset}, {"errors", test_errors}, {nullptr, nullptr}};
        setFunctions("test", testFunctions);
        lua_getglobal(L, "test");
        lua_pushstring(L, l_Game.testNames.c_str());
        lua_setfield(L, -2, "names");
        lua_pushstring(L, l_Game.testConfig.c_str());
        lua_setfield(L, -2, "config");
        lua_pushstring(L, l_Game.testArg.c_str());
        lua_setfield(L, -2, "arg");
        lua_createtable(L, static_cast<int>(l_Game.testModules.size()), 0);
        for (size_t i = 0; i < l_Game.testModules.size(); ++i)
        {
            lua_pushstring(L, l_Game.testModules[i].c_str());
            lua_rawseti(L, -2, static_cast<lua_Integer>(i + 1));
        }
        lua_setfield(L, -2, "modules");
        lua_pop(L, 1);
    }

    lua_newtable(L);
    lua_pushstring(L, l_RomName.c_str());
    lua_setfield(L, -2, "name");
    lua_pushstring(L, l_RomMd5.c_str());
    lua_setfield(L, -2, "md5");
    lua_setglobal(L, "rom");

    // gpr and fpr: host objects (locked metatables)
    for (const char* name : {"gpr", "fpr"})
    {
        bool fpr = name[0] == 'f';
        lua_newtable(L);
        lua_createtable(L, 0, 3);
        lua_createtable(L, 0, 32);
        for (int i = 0; i < 32; ++i)
        {
            lua_pushinteger(L, i);
            lua_setfield(L, -2, fpr ? format("f%d", i).c_str() : REGISTERS[i]);
        }
        lua_pushvalue(L, -1);
        lua_pushcclosure(L, fpr ? fpr_index : gpr_index, 1);
        lua_setfield(L, -3, "__index");
        lua_pushcclosure(L, fpr ? fpr_newindex : gpr_newindex, 1);
        lua_setfield(L, -2, "__newindex");
        lua_pushstring(L, "registers");
        lua_setfield(L, -2, "__metatable");
        lua_setmetatable(L, -2);
        lua_setglobal(L, name);
    }

    // the settings' values: each package's own (config_of), and what config is to each package's modules (its own over
    // the others', see Game::config); config itself reads the one of the code that runs
    auto pushSettings = [](const std::map<std::string, GameMods::Setting>& settings) {
        lua_newtable(L);
        for (auto& [name, setting] : settings)
        {
            switch (setting.type)
            {
            case GameMods::Setting::Type::Bool:
                lua_pushboolean(L, setting.on);
                break;
            case GameMods::Setting::Type::Integer:
                lua_pushinteger(L, static_cast<lua_Integer>(setting.number));
                break;
            case GameMods::Setting::Type::Number:
                lua_pushnumber(L, setting.number);
                break;
            case GameMods::Setting::Type::Text:
                lua_pushlstring(L, setting.text.data(), setting.text.size());
                break;
            case GameMods::Setting::Type::List:
                lua_createtable(L, static_cast<int>(setting.list.size()), 0);
                for (size_t i = 0; i < setting.list.size(); ++i)
                {
                    lua_pushlstring(L, setting.list[i].data(), setting.list[i].size());
                    lua_rawseti(L, -2, static_cast<lua_Integer>(i + 1));
                }
                break;
            }
            lua_setfield(L, -2, name.c_str());
        }
    };
    pushRef(R_OWN);
    pushSettings(l_Game.config);
    lua_setfield(L, -2, "");
    for (const auto& [package, own] : l_Game.packageConfig)
    {
        pushSettings(own);
        lua_setfield(L, -2, package.c_str());
    }
    lua_pop(L, 1);
    lua_newtable(L);
    lua_createtable(L, 0, 4);
    lua_pushcfunction(L, config_index);
    lua_setfield(L, -2, "__index");
    lua_pushcfunction(L, config_newindex);
    lua_setfield(L, -2, "__newindex");
    lua_pushcfunction(L, config_contents);
    lua_setfield(L, -2, "__frozen");
    lua_pushstring(L, "config");
    lua_setfield(L, -2, "__metatable");
    lua_setmetatable(L, -2);
    lua_setglobal(L, "config");

    // the helper library (struct layouts and so on), in Lua, with Lua's own getmetatable and setmetatable
    if (luaL_loadbufferx(L, GameModsLibrary, std::strlen(GameModsLibrary), "=library", "t") != LUA_OK)
    {
        message(M64MSG_ERROR, std::string("Game Mods: the host library: ") + lua_tostring(L, -1));
        return false;
    }
    lua_pushcfunction(L, traceback);
    lua_insert(L, -2);
    lua_pushcfunction(L, rawGetMetatable);
    lua_getglobal(L, "setmetatable");
    lua_getupvalue(L, -1, 1); // (the sandbox's setmetatable wraps Lua's)
    lua_remove(L, -2);
    if (lua_pcall(L, 2, 0, -4) != LUA_OK)
    {
        message(M64MSG_ERROR, std::string("Game Mods: the host library: ") + lua_tostring(L, -1));
        return false;
    }
    lua_settop(L, entry.top);

    // load: each feature that's on
    l_Phase = Phase::Loading;
    int features = 0;
    for (const std::string& name : l_Game.features)
    {
        if (!l_Game.modules.count(name))
        {
            message(M64MSG_ERROR, format("Game Mods: the feature %s has no module %s", name.c_str(), name.c_str()));
            continue;
        }
        lua_pushcfunction(L, traceback);
        lua_pushcfunction(L, api_require);
        lua_pushstring(L, name.c_str());
        if (lua_pcall(L, 1, 0, -3) != LUA_OK)
            message(M64MSG_ERROR, format("Game Mods: %s: %s", name.c_str(), lua_tostring(L, -1)));
        else
            ++features;
        lua_settop(L, entry.top);
    }
    rebuildNames();
    std::vector<std::string> modules = moduleOrder();

    // the modules' state
    pushRef(R_STATE);
    for (const std::string& module : modules)
    {
        pushNewState(module);
        lua_setfield(L, -2, module.c_str());
    }
    lua_pop(L, 1);
    bindSaved();

    // set up
    l_Phase = Phase::SettingUp;
    for (const std::string& module : modules)
    {
        if (l_Game.featuresOff.count(module))
            continue;
        pushModuleFunction(module, "setup");
        if (lua_isnil(L, -1))
        {
            lua_pop(L, 1);
            continue;
        }
        callModuleFunction(module, "setup");
        lua_settop(L, entry.top);
    }
    rebuildNames();

    // freeze everything but state: the modules, the globals, and the static hooks' arguments
    lua_newtable(L);
    int roots = lua_gettop(L);
    pushRef(R_MODULES);
    lua_pushnil(L);
    while (lua_next(L, -2) != 0)
    {
        lua_pushvalue(L, -2);
        lua_insert(L, -2);
        lua_rawset(L, roots);
    }
    lua_pop(L, 1);
    // (and the settings, which config and config_of reach: a host object and a function, which Freeze doesn't go into)
    for (auto [ref, what] : {std::pair<int, const char*>{R_OWN, "config"}})
    {
        pushRef(ref);
        lua_pushnil(L);
        while (lua_next(L, -2) != 0)
        {
            lua_pushfstring(L, "%s(%s)", what, lua_tostring(L, -2));
            lua_insert(L, -2);
            lua_rawset(L, roots);
        }
        lua_pop(L, 1);
    }
    pushRef(R_STATIC);
    int statics = lua_gettop(L);
    lua_newtable(L);
    int args = lua_gettop(L);
    lua_pushnil(L);
    while (lua_next(L, statics) != 0)
    {
        // exec, done, read, write: address -> list; servermessage: name -> list; frame, input, message: list
        bool byAddress = lua_type(L, -2) == LUA_TSTRING && std::strcmp(lua_tostring(L, -2), "frame") != 0 &&
                         std::strcmp(lua_tostring(L, -2), "input") != 0 &&
                         std::strcmp(lua_tostring(L, -2), "message") != 0;
        auto addArgs = [&](int list) {
            lua_Integer n = static_cast<lua_Integer>(lua_rawlen(L, list));
            for (lua_Integer i = 1; i <= n; ++i)
            {
                lua_rawgeti(L, list, i);
                lua_getfield(L, -1, "a");
                lua_rawseti(L, args, static_cast<lua_Integer>(lua_rawlen(L, args)) + 1);
                lua_pop(L, 1);
            }
        };
        if (byAddress)
        {
            lua_pushnil(L);
            while (lua_next(L, -2) != 0)
            {
                addArgs(lua_gettop(L));
                lua_pop(L, 1);
            }
        }
        else
        {
            addArgs(lua_gettop(L));
        }
        lua_pop(L, 1);
    }
    lua_setfield(L, roots, "the arguments of hooks set up in setup");
    lua_pop(L, 1);
    pushRef(R_STATE);
    std::string error;
    if (!Sandbox::Freeze(L, -1, roots, error))
    {
        message(M64MSG_ERROR, "Game Mods: " + error + ": the scripts can't run");
        l_Phase = Phase::Off;
        return false;
    }
    lua_settop(L, entry.top);

    indexStaticHooks();
    l_Phase = Phase::Running;
    message(M64MSG_INFO, format("Game Mods: %s: %d features on; the Lua state uses %zu KB", l_RomName.c_str(), features,
                                l_Memory / 1024));

    // test mode: the tests run on a coroutine of their own (rmg.test's run, which the test modules require)
    if (l_Game.test)
    {
        pushRef(R_MODULES);
        if (lua_getfield(L, -1, "rmg.test") == LUA_TTABLE && lua_getfield(L, -1, "run") == LUA_TFUNCTION)
        {
            l_Driver = lua_newthread(L);
            l_DriverRef = luaL_ref(L, LUA_REGISTRYINDEX);
            lua_xmove(L, l_Driver, 1);
        }
        else
        {
            message(M64MSG_ERROR, "Game Mods: test mode, but no test module requires rmg.test");
        }
        lua_settop(L, entry.top);
    }
    return true;
}

void closeScripts()
{
    if (L != nullptr)
        lua_close(L);
    L = nullptr;
    l_Cache.clear();
    l_CacheBytes = 0;
    l_Phase = Phase::Off;
    l_Driver = nullptr;
    R_TEST = R_TEST_VARS = l_DriverRef = LUA_NOREF;
    l_Streams.clear();
    for (auto& counts : l_HookCounts)
        counts.clear();
    l_HostCache = {};
    l_StateCache = {};
    l_StaticHooks.clear();
    l_ThreadPool.clear();
    l_Waiting.clear();
    l_Coroutine = nullptr;
    l_WaitSeq = 0;
}

// --- Running the hooks ---

// Runs the handlers of a list (a copy of it: the ones added meanwhile wait for the next time); wait: on coroutines,
// so they can wait for the game (exec hooks)
void runList(int list, const char* where, bool wait = false)
{
    list = lua_absindex(L, list);
    lua_Integer n = static_cast<lua_Integer>(lua_rawlen(L, list));
    if (n == 0)
        return;
    // Frame handlers are fixed at setup. A single dynamic handler is
    // pinned on the stack before it can change its own registration.
    int copy = list;
    if (wait && n > 1)
    {
        lua_createtable(L, static_cast<int>(n), 0);
        copy = lua_gettop(L);
        for (lua_Integer i = 1; i <= n; ++i)
        {
            lua_rawgeti(L, list, i);
            lua_rawseti(L, copy, i);
        }
    }
    for (lua_Integer i = 1; i <= n && l_Phase == Phase::Running; ++i)
    {
        lua_rawgeti(L, copy, i);
        if (wait)
            callWaiting(-1, 0, where);
        else
            callEntry(-1, 0, 0, where);
        lua_pop(L, 1);
    }
    if (copy != list)
        lua_pop(L, 1);
}

// Runs the static and then the dynamic handlers in table[name][key]
void runHooks(const char* name, lua_Integer key, const char* where, bool wait = false)
{
    int top = lua_gettop(L);
    for (int ref : {R_STATIC, R_HOST, R_TEST})
    {
        if (ref == LUA_NOREF)
            continue;
        pushRef(ref);
        if (lua_getfield(L, -1, name) == LUA_TTABLE && lua_rawgeti(L, -1, key) == LUA_TTABLE)
            runList(-1, where, wait);
        lua_settop(L, top);
    }
}

// The memory hooks at an address of the access's size: each gets the value, and can change it (pc: the instruction
// that reads or writes, for emu.pc())
void runMemoryHooks(const char* name, int size, uint64_t* value, uint32_t addr, uint32_t pc)
{
    if (!running())
        return;
    double started = l_Game.profileFrames != 0 ? profileClock() : 0;
    struct Profiled
    {
        double started;
        const char* name;
        uint32_t addr;
        ~Profiled()
        {
            if (l_Game.profileFrames != 0)
                addProfile(format("(%s hooks at %08X)", name, addr), started);
        }
    } profiled{started, name, addr};
    try
    {
        Entry entry;
        Raise inHook(l_InMemoryHook);
        l_AccessPc = pc;
        l_CallThisRun = 0;
        for (int ref : {R_STATIC, R_HOST, R_TEST})
        {
            if (ref == LUA_NOREF)
                continue;
            lua_settop(L, entry.top);
            pushRef(ref);
            if (lua_getfield(L, -1, name) != LUA_TTABLE || lua_rawgeti(L, -1, addr) != LUA_TTABLE)
                continue;
            int list = lua_gettop(L);
            lua_Integer n = static_cast<lua_Integer>(lua_rawlen(L, list));
            int copy = list;
            if (n > 1 && ref != R_STATIC)
            {
                lua_createtable(L, static_cast<int>(n), 0);
                copy = lua_gettop(L);
                for (lua_Integer i = 1; i <= n; ++i)
                {
                    lua_rawgeti(L, list, i);
                    lua_rawseti(L, copy, i);
                }
            }
            for (lua_Integer i = 1; i <= n && l_Phase == Phase::Running; ++i)
            {
                lua_rawgeti(L, copy, i);
                int hook = lua_gettop(L);
                int type = static_cast<int>(intField(hook, "t"));
                if (type < 0 || type >= V_TYPES || VALUE_SIZES[type] != size)
                {
                    lua_pop(L, 1);
                    continue;
                }
                pushValue(type, *value);
                if (callEntry(hook, 1, 1, std::strcmp(name, "read") == 0 ? "read hook" : "write hook"))
                {
                    if (!lua_isnil(L, -1))
                    {
                        uint64_t raw;
                        std::string error;
                        if (toRaw(-1, type, raw, error))
                            *value = raw;
                        else
                            message(M64MSG_ERROR, format("Game Mods: %s hook %s: %s", name, handlerName(hook).c_str(),
                                                         error.c_str()));
                    }
                    lua_pop(L, 1);
                }
                lua_pop(L, 1);
            }
        }
    }
    catch (const std::exception& e)
    {
        stopScripts(e.what());
    }
}

// Puts a saved state (at index saved) into a module's new one (at index fresh, from its state{...}), so a save state
// made with an earlier version of the scripts carries on (as the D plugins' state.d did): each saved field the new
// state has with the same type (a table: merged the same way, a list: the saved one), and each saved field it doesn't
// have (a field that starts as nil isn't in the new state). A field whose type changed keeps the new state's value.
void mergeState(int fresh, int saved)
{
    lua_pushnil(L);
    while (lua_next(L, saved) != 0)
    {
        int value = lua_gettop(L);
        lua_pushvalue(L, value - 1);
        int type = lua_rawget(L, fresh);
        if (type == LUA_TNIL || (type == LUA_TTABLE && lua_type(L, value) == LUA_TTABLE && lua_rawlen(L, -1) > 0))
        {
            lua_pushvalue(L, value - 1);
            lua_pushvalue(L, value);
            lua_rawset(L, fresh);
        }
        else if (type == LUA_TTABLE && lua_type(L, value) == LUA_TTABLE)
        {
            mergeState(lua_gettop(L), value);
        }
        else if (type == lua_type(L, value))
        {
            lua_pushvalue(L, value - 1);
            lua_pushvalue(L, value);
            lua_rawset(L, fresh);
        }
        lua_settop(L, value - 1);
    }
}

// After a save state was loaded: hooks whose handler is gone are dropped, each module's state is put into a new one
// (mergeState: the save can be from an earlier version of the scripts), the state of modules these scripts don't have
// is dropped, and each module's on_state_loaded(restored) runs
void stateLoaded(bool hadData)
{
    std::vector<std::string> modules = moduleOrder();
    if (!hadData)
    {
        newHostData();
        lua_newtable(L);
        lua_rawseti(L, LUA_REGISTRYINDEX, R_STATE);
        l_Streams.clear();
    }
    else
    {
        // hooks whose handlers aren't in these scripts
        pushRef(R_HOST);
        int host = lua_gettop(L);
        auto keep = [&](int entry) {
            if (!pushHandler(entry))
            {
                message(M64MSG_WARNING, "Game Mods: the save state has a hook for " + handlerName(entry) +
                                            ", which these scripts don't have: it's dropped");
                return false;
            }
            lua_pop(L, 1);
            return true;
        };
        auto filter = [&](int list) {
            lua_Integer n = static_cast<lua_Integer>(lua_rawlen(L, list)), kept = 0;
            for (lua_Integer i = 1; i <= n; ++i)
            {
                lua_rawgeti(L, list, i);
                if (keep(lua_gettop(L)))
                    lua_rawseti(L, list, ++kept);
                else
                    lua_pop(L, 1);
            }
            for (lua_Integer i = kept + 1; i <= n; ++i)
            {
                lua_pushnil(L);
                lua_rawseti(L, list, i);
            }
        };
        for (const HookTable& h : HOOK_TABLES)
        {
            if (lua_getfield(L, host, h.name) == LUA_TTABLE)
            {
                int table = lua_gettop(L);
                std::vector<lua_Integer> empty;
                lua_pushnil(L);
                while (lua_next(L, table) != 0)
                {
                    filter(lua_gettop(L));
                    if (lua_rawlen(L, -1) == 0)
                        empty.push_back(lua_tointeger(L, -2));
                    lua_pop(L, 1);
                }
                for (lua_Integer addr : empty)
                {
                    lua_pushnil(L);
                    lua_rawseti(L, table, addr);
                }
            }
            lua_pop(L, 1);
        }
        if (lua_getfield(L, host, "calls") == LUA_TTABLE)
        {
            // (a call whose handler is gone still returns: the registers are put back)
            auto dropThen = [&](int item) {
                if (lua_getfield(L, item, "then") == LUA_TTABLE && !keep(lua_gettop(L)))
                {
                    lua_pushnil(L);
                    lua_setfield(L, item, "then");
                }
                lua_pop(L, 1);
            };
            lua_Integer n = static_cast<lua_Integer>(lua_rawlen(L, -1));
            for (lua_Integer i = 1; i <= n; ++i)
            {
                lua_rawgeti(L, -1, i);
                int call = lua_gettop(L);
                dropThen(call);
                if (lua_getfield(L, call, "queued") == LUA_TTABLE)
                {
                    lua_Integer q = static_cast<lua_Integer>(lua_rawlen(L, -1));
                    for (lua_Integer j = 1; j <= q; ++j)
                    {
                        lua_rawgeti(L, -1, j);
                        dropThen(lua_gettop(L));
                        lua_pop(L, 1);
                    }
                }
                lua_settop(L, call - 1);
            }
        }
        lua_pop(L, 2);
    }
    recountHooks();

    std::vector<bool> restored;
    pushRef(R_STATE);
    int saved = lua_gettop(L);
    lua_newtable(L);
    int state = lua_gettop(L);
    for (const std::string& module : modules)
    {
        pushNewState(module);
        bool has = lua_getfield(L, saved, module.c_str()) != LUA_TNIL;
        if (has && lua_istable(L, -1) && lua_istable(L, -2))
            mergeState(lua_gettop(L) - 1, lua_gettop(L));
        else if (has)
            lua_copy(L, -1, -2); // (not tables: the saved value)
        lua_pop(L, 1);
        restored.push_back(has);
        lua_setfield(L, state, module.c_str());
    }
    lua_pushvalue(L, state);
    lua_rawseti(L, LUA_REGISTRYINDEX, R_STATE);
    lua_settop(L, saved - 1);
    bindSaved();
    for (size_t i = 0; i < modules.size() && l_Phase == Phase::Running; ++i)
    {
        pushModuleFunction(modules[i], "on_state_loaded");
        if (lua_isnil(L, -1))
        {
            lua_pop(L, 1);
            continue;
        }
        lua_pushboolean(L, restored[i]);
        callModuleFunction(modules[i], "on_state_loaded", 1);
    }
}

} // namespace

// --- The runtime's functions (Runtime.hpp) ---

namespace GameMods
{
void Start(const Emulator& emulator, const Game& game)
{
    Stop();
    l_Emulator = emulator;
    l_SetHook = emulator.setHook;
    l_Pc = emulator.pc;
    l_Jump = emulator.jump;
    l_Gpr = emulator.gpr;
    l_Fpr = emulator.fpr;
    l_Rdram = emulator.rdram;
    l_RdramSize = emulator.rdramSize;
    for (auto& hooks : l_CoreHooks)
        hooks.clear(); // (the core turned its hooks off)

    l_RomName = game.romName;
    l_RomMd5 = game.romMd5;
    l_Game = game;
    l_Seed = game.seed;
    l_Netplay = game.netplay;
    // (during netplay, NetplayFrame says whether this machine is the speaker, from the first frame on: what the scripts
    // send in setup isn't sent, as nothing is connected yet)
    l_Speaker = false;
    l_NetFrame = l_NetFinal = l_EffectsDoneBefore = 0;
    if (l_Game.features.empty())
        return;
    try
    {
        if (!startScripts())
            l_Phase = Phase::Off;
    }
    catch (const std::exception& e)
    {
        message(M64MSG_ERROR, std::string("Game Mods: ") + e.what());
        l_Phase = Phase::Off;
    }
}

void Stop(void)
{
    l_NetFinal = UINT32_MAX;
    l_NetFrame = UINT32_MAX;
    // (the messages that were waiting are logged, but no save state is saved and nothing is sent to the server as
    // the game stops)
    l_Effects.erase(std::remove_if(l_Effects.begin(), l_Effects.end(),
                                   [](const Effect& e) { return e.slot >= 0 || e.send; }),
                    l_Effects.end());
    runFinalEffects();
    l_Effects.clear();
    l_Snapshots.clear();
    l_SpareBuffers.clear();
    l_SaveBuffer.clear();
    l_HashedState = {};
    l_Netplay = false;
    l_ErrorsShown.clear();
    l_SaveVanilla = false;
    l_TestErrors.clear();
    closeScripts();
}

void Restart(const Game& game)
{
    // (the core keeps its hooks while the game runs: they're taken out here, as Start expects none)
    for (int kind = 0; kind < 3; ++kind)
    {
        for (uint32_t word : l_CoreHooks[kind])
            if (l_SetHook != nullptr)
                l_SetHook(0x80000000u | (word << 2), kind, 0);
        l_CoreHooks[kind].clear();
        l_HookCounts[kind].clear();
    }
    Emulator emulator = l_Emulator;
    Start(emulator, game);
}

bool Running(void)
{
    return running();
}

void Input(int port, unsigned int* buttons)
{
    if (!running() || port < 0 || port > 3)
        return;
    if (l_Game.test)
    {
        ++l_InputPolls[port];
        *buttons = l_TestHolding[port] ? l_TestInput[port] : 0;
    }
    try
    {
        Entry entry;
        l_CallThisRun = 0;
        pushRef(R_STATIC);
        if (lua_getfield(L, -1, "input") != LUA_TTABLE)
            return;
        int list = lua_gettop(L);
        lua_Integer n = static_cast<lua_Integer>(lua_rawlen(L, list));
        for (lua_Integer i = 1; i <= n && l_Phase == Phase::Running; ++i)
        {
            lua_rawgeti(L, list, i);
            int hook = lua_gettop(L);
            lua_pushinteger(L, port);
            lua_pushinteger(L, *buttons);
            if (callEntry(hook, 2, 1, "on_input"))
            {
                if (!lua_isnil(L, -1))
                {
                    uint64_t raw;
                    std::string error;
                    if (toRaw(-1, V_U32, raw, error))
                        *buttons = static_cast<uint32_t>(raw);
                    else
                        message(M64MSG_ERROR, "Game Mods: on_input " + handlerName(hook) + ": " + error);
                }
                lua_pop(L, 1);
            }
            lua_pop(L, 1);
        }
    }
    catch (const std::exception& e)
    {
        stopScripts(e.what());
    }
}

// Hands a message from a server (a named server's name, or empty for the game's) to its handlers: on_message's, or
// on_server_message's for that name
static void deliverMessage(const std::string& server, const char* text, size_t size)
{
    message(M64MSG_INFO, format("Game Mods: the %s%sserver's message at frame %llu: %.*s%s", server.c_str(),
                                server.empty() ? "" : " ",
                                static_cast<unsigned long long>(l_Netplay ? l_NetFrame : l_Frame),
                                static_cast<int>(std::min<size_t>(size, 60)), text, size > 60 ? "..." : ""));
    pushRef(R_STATIC);
    bool found = server.empty() ? lua_getfield(L, -1, "message") == LUA_TTABLE
                                : lua_getfield(L, -1, "servermessage") == LUA_TTABLE &&
                                      lua_getfield(L, -1, server.c_str()) == LUA_TTABLE;
    if (found)
    {
        int list = lua_gettop(L);
        lua_Integer n = static_cast<lua_Integer>(lua_rawlen(L, list));
        for (lua_Integer i = 1; i <= n && l_Phase == Phase::Running; ++i)
        {
            lua_rawgeti(L, list, i);
            int hook = lua_gettop(L);
            lua_pushlstring(L, text, size);
            callEntry(hook, 1, 0, server.empty() ? "on_message" : "on_server_message");
            lua_settop(L, hook - 1);
        }
    }
    lua_pop(L, server.empty() ? 2 : 3);
}

std::string NetplayServerMessage(const std::string& server, const std::string& text)
{
    return server.empty() ? text : '\xFF' + server + '\n' + text;
}

void ServerMessage(const void* data, uint32_t size)
{
    ServerMessage(std::string(), data, size);
}

void ServerMessage(const std::string& server, const void* data, uint32_t size)
{
    if (!running() || (data == nullptr && size > 0))
        return;
    try
    {
        Entry entry;
        l_CallThisRun = 0;
        deliverMessage(server, static_cast<const char*>(data), size);
        std::string error;
        if (l_Phase == Phase::Running && !Sandbox::CheckFrozen(L, error))
            stopScripts(error);
    }
    catch (const std::exception& e)
    {
        stopScripts(e.what());
    }
}

// The frame's end (the core's frame callback, at the VI): its on_frame functions see the frame that just ran, and the
// count moves on to the next one, as the core counts. So a hook or an input read during a frame's code, and a server
// message delivered at its end, see that frame's number, the same as the on_frame at its end
void Frame(void)
{
    if (!running())
        return;
    try
    {
        Entry entry;
        l_CallThisRun = 0;
        l_TestFrame++;
        if (l_Game.profileFrames != 0 && l_TestFrame % l_Game.profileFrames == 0)
            reportProfile();

        // (test mode: the messages the tests send as if from the servers)
        std::vector<TestSent> messages;
        messages.swap(l_TestMessages);
        for (const TestSent& m : messages)
            if (l_Phase == Phase::Running)
                deliverMessage(m.server, m.text.data(), m.text.size());
        lua_settop(L, entry.top);

        // a hook that has waited for more than a frame keeps save states off: an error (it needs start_call or a
        // hook of its own), and its wait is dropped
        dropWaits([](const Thread& t) {
            // This is still the frame that just ran. Allow a return during the next frame, up to its end.
            if (t.since == l_Frame)
                return false;
            message(M64MSG_ERROR, format("Game Mods: %s %s waited for %s for more than a frame, which keeps save "
                                         "states off: it's stopped (a wait for frames needs start_call or a hook)",
                                         t.where.c_str(), t.name.c_str(), t.what.c_str()));
            return true;
        });

        pushRef(R_STATIC);
        if (lua_getfield(L, -1, "frame") == LUA_TTABLE)
            runList(-1, "on_frame");
        lua_settop(L, entry.top);
        runDriver();
        lua_settop(L, entry.top);

        std::string error;
        if (l_Phase == Phase::Running && !Sandbox::CheckFrozen(L, error))
            stopScripts(error);
    }
    catch (const std::exception& e)
    {
        stopScripts(e.what());
    }
    l_Frame++;
}

void Execute(uint32_t pc)
{
    if (!running())
        return;
    try
    {
        if (runStaticHook(pc, false))
            return;
        Entry entry;
        Raise inHooks(l_InExecHooks);
        l_CallThisRun = 0;
        l_Executing = pc;
        // this address's one-time hooks are taken first (ones added meanwhile are for the next time)
        pushRef(R_HOST);
        int host = lua_gettop(L);
        int once = 0;
        if (lua_getfield(L, host, "once") == LUA_TTABLE && lua_rawgeti(L, -1, pc) == LUA_TTABLE)
        {
            once = lua_gettop(L);
            lua_pushnil(L);
            lua_rawseti(L, once - 1, pc);
            lua_Integer n = static_cast<lua_Integer>(lua_rawlen(L, once));
            for (lua_Integer i = 0; i < n; ++i)
                hookRemoved(M64HOOK_EXECUTE, pc);
        }

        // calls that return here: the game goes on as it was. If a call started in this address's hooks, they ran
        // then (the game was here already). What waits for the calls goes on last, as the game would after the call.
        bool revisit = false;
        returnFromCalls(pc, revisit);
        int resumes = lua_gettop(L);
        if (!revisit)
            runHooks("exec", pc, "exec hook", true);
        if (once != 0)
            runList(once, "on_exec_once hook", true);
        if (l_Phase == Phase::Running)
            resume(resumes);
        l_Executing = 0;
    }
    catch (const std::exception& e)
    {
        l_Executing = 0;
        stopScripts(e.what());
    }
}

void ExecuteDone(uint32_t pc)
{
    if (!running())
        return;
    try
    {
        if (runStaticHook(pc, true))
            return;
        // (a game call from here returns to the instruction after this one: the game's at it already, so its exec
        // hooks run then)
        Entry entry;
        Raise inHooks(l_InExecHooks);
        l_CallThisRun = 0;
        runHooks("done", pc, "on_exec_done hook", true);
    }
    catch (const std::exception& e)
    {
        stopScripts(e.what());
    }
}

void Read(uint32_t pc, uint32_t addr, uint32_t size, uint64_t* value)
{
    runMemoryHooks("read", size, value, addr, pc);
}

void Write(uint32_t pc, uint32_t addr, uint32_t size, uint64_t* value)
{
    runMemoryHooks("write", size, value, addr, pc);
}

// A save state (or a rollback snapshot) can be made when no hook waits on a coroutine (see "Short waits"): everything
// else the scripts wait for is data
bool StateReady(void)
{
    return l_Phase != Phase::Running || l_Waiting.empty(); // (stopped scripts don't go on with theirs)
}

// The scripts' state, for the save state's section (none: size 0)
void StateSave(const void** data, uint32_t* size)
{
    *data = nullptr;
    *size = 0;
    if (l_SaveVanilla)
    {
        l_SaveVanilla = false;
        return;
    }
    if (!running())
        return;
    try
    {
        Entry entry;
        std::string error;
        if (!Sandbox::CheckFrozen(L, error))
        {
            stopScripts(error);
            return;
        }
        if (!writeState(l_SaveBuffer, error))
        {
            message(M64MSG_ERROR, "Game Mods: the save state can't have the scripts' state: " + error);
            return;
        }
    }
    catch (const std::exception& e)
    {
        stopScripts(e.what());
        return;
    }
    *data = l_SaveBuffer.data();
    *size = static_cast<uint32_t>(l_SaveBuffer.size());
}

void StateLoad(const void* data, uint32_t size)
{
    if (!running())
        return;
    ++l_StateLoads;
    try
    {
        Entry entry;
        std::string error;
        bool hadData = false;
        if (data != nullptr && size > 0)
        {
            hadData = readState(static_cast<const uint8_t*>(data), size, error);
            if (!hadData)
                message(M64MSG_WARNING, "Game Mods: the save state's scripts' state can't be loaded (" + error +
                                            "): the scripts start over from there");
        }
        else
        {
            message(M64MSG_INFO, "Game Mods: the save state has no scripts' state: the scripts start over from there");
        }
        stateLoaded(hadData);
    }
    catch (const std::exception& e)
    {
        stopScripts(e.what());
    }
}

void Reset(bool hard)
{
    message(M64MSG_INFO, hard ? "Game Mods: hard reset" : "Game Mods: soft reset");
}

// --- Netplay ---

void NetplayFrame(uint32_t frame, uint32_t finalFrames, int flags)
{
    l_NetFrame = frame;
    l_NetFinal = finalFrames;
    l_Speaker = (flags & NETPLAY_FRAME_SPEAKER) != 0;
    runFinalEffects();
}

void NetplayMessage(const void* data, uint32_t size)
{
    // (a named server's: see NetplayServerMessage)
    const char* text = static_cast<const char*>(data);
    if (text != nullptr && size > 0 && static_cast<unsigned char>(text[0]) == 0xFF)
    {
        const char* end = static_cast<const char*>(std::memchr(text + 1, '\n', size - 1));
        if (end == nullptr)
            return;
        const uint32_t used = static_cast<uint32_t>(end + 1 - text);
        return ServerMessage(std::string(text + 1, end), end + 1, size - used);
    }
    ServerMessage(data, size);
}

// (Rollback's snapshots are kept here: they're as big as the scripts' state, which changes)
void NetplaySaveState(uint32_t frame)
{
    if (!running())
        return;
    try
    {
        Snapshot& s = l_Snapshots[frame];
        if (s.data.capacity() == 0 && !l_SpareBuffers.empty())
        {
            s.data = std::move(l_SpareBuffers.back());
            l_SpareBuffers.pop_back();
        }
        if (!l_HashedState.empty())
            s.data.swap(l_HashedState);
        else
        {
            Entry entry;
            std::string error;
            if (!writeState(s.data, error))
            {
                l_Snapshots.erase(frame);
                stopScripts("rollback can't save the scripts' state: " + error);
                return;
            }
        }
        l_HashedState.clear();
        s.effectsPlanned = l_EffectsPlanned;
    }
    catch (const std::exception& e)
    {
        stopScripts(e.what());
    }
}

void NetplayLoadState(uint32_t frame)
{
    if (!running())
        return;
    try
    {
        Entry entry;
        auto s = l_Snapshots.find(frame);
        std::string error;
        if (s == l_Snapshots.end() || !readState(s->second.data.data(), s->second.data.size(), error))
        {
            stopScripts(format("netplay: no state of the scripts for frame %u %s", frame, error.c_str()));
            return;
        }
        // what was planned after the save is forgotten: the frames run again plan it again
        uint64_t planned = s->second.effectsPlanned;
        l_Effects.erase(std::remove_if(l_Effects.begin(), l_Effects.end(),
                                       [planned](const Effect& e) { return e.sequence > planned; }),
                        l_Effects.end());
        l_NetFrame = frame;
    }
    catch (const std::exception& e)
    {
        stopScripts(e.what());
    }
}

void NetplayDropState(uint32_t frame)
{
    auto s = l_Snapshots.find(frame);
    if (s == l_Snapshots.end())
        return;
    l_SpareBuffers.push_back(std::move(s->second.data));
    l_Snapshots.erase(s);
}

// For the rollback self-test: a hash of the scripts' whole state (a frame run again must leave it exactly as its first
// run did)
uint64_t NetplayStateHash(void)
{
    if (!running())
        return 0;
    try
    {
        Entry entry;
        std::string error;
        if (!writeState(l_HashedState, error))
        {
            l_HashedState.clear();
            return 0;
        }
        return hashBytes(l_HashedState);
    }
    catch (const std::exception& e)
    {
        stopScripts(e.what());
        return 0;
    }
}
} // namespace GameMods

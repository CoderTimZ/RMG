/*
 * RMG-GameMods - the Game Mods' runtime: it runs a game's mods, sandboxed Lua scripts that change the game, the same
 * way on every netplay machine (Runtime.cpp has how).
 *
 * RMG-Core starts the mods when a game starts, with what they use of the emulator (the core's debugger API), and calls
 * the rest from the core's callbacks for the frontend's game mods and its memory hooks (m64p_mod_callbacks and
 * m64p_memory_hooks in m64p_types.h). Everything here runs on the emulation thread.
 */
#ifndef RMG_GAMEMODS_RUNTIME_HPP
#define RMG_GAMEMODS_RUNTIME_HPP

#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace GameMods
{
// What the tests use of the emulator (in test mode only, see Game::test)
struct TestHost
{
    bool (*loadState)(const char* path);   // Loads a save state file (once the frame ends)
    bool (*saveState)(const char* path);   // Saves one, in mupen64plus's format (once the frame ends)
    void (*screenshot)(void);              // Takes a screenshot of the next frame
    std::string (*newestScreenshot)(void); // The newest screenshot's file ("" if none)
    void (*speedLimiter)(bool on);
    void (*stop)(void);                    // Stops the emulator (or, serving, waits for the next tests)
    void (*log)(const char* line);         // A line for the tests' log file
    bool (*exists)(const char* path);      // Whether a file exists (relative to RMG's folder)
    // Starts the scripts over once the frame ends (a new Lua state, the package read again), with these tests and
    // settings (as N64TEST and N64TEST_CONFIG have them)
    void (*restart)(const char* names, const char* config);
    void (*reset)(void);                   // A hard reset of the game
};

// What the mods use of the emulator
struct Emulator
{
    void (*setHook)(uint32_t addr, int kind, int on); // A hook (kind: M64HOOK_*) on the word at addr, or none
    uint32_t (*pc)(void);                              // The address of the instruction that runs
    void (*jump)(uint32_t addr);                       // Moves the game's code on to addr (from a hook)
    void (*invalidateCode)(uint32_t addr, uint32_t size); // After the mods changed the game's code
    int64_t* gpr;                                      // The 32 general-purpose registers
    uint8_t* fpr;                                      // The 32 floating-point registers (8 bytes each)
    uint8_t* rdram;
    uint32_t rdramSize;
    void (*message)(int level, const char* text);      // For the log (level: M64MSG_*)
    void (*saveState)(int slot);                       // Saves a save state in the slot (0..9), which it selects
    // Sends a message to one of the game's servers: server is a named server's name (Game::servers), or empty for
    // Game::server
    void (*serverSend)(const std::string& server, const char* text, uint32_t size);
    // Sends one of the game's servers the next frame drawn, as a PNG with the text, made maxWidth pixels wide (0: as
    // drawn)
    void (*serverScreenshot)(const std::string& server, const char* text, uint32_t size, int maxWidth);
    TestHost test;                                     // (test mode only)
};

// A setting's value, as the scripts get it in config.<name>
struct Setting
{
    enum class Type
    {
        Bool,
        Integer,
        Number,
        Text,
        List, // (several choices: texts)
    } type = Type::Bool;
    bool on = false;
    double number = 0;
    std::string text;
    std::vector<std::string> list;
};

// A game's mods
struct Game
{
    std::string package; // The packages' names (their manifests'), for the log
    std::string romName; // The ROM header's name
    std::string romMd5;  // The ROM's MD5, in hex
    // The Lua modules, by name: each package's (its init.lua named after its folder, the others "<folder>.<file>"),
    // and the standard library's ("rmg.<name>"). require(name) in a module looks for "<its package>.<name>", else the
    // module named name.
    std::map<std::string, std::string> modules;
    // The assets of the packages ("<package>/<file name>" -> bytes, the package by its folder's name), and the package
    // each module is from (module -> package's folder; not the standard library's), for asset(name), require and config
    std::map<std::string, std::string> assets;
    std::map<std::string, std::string> packages;
    std::vector<std::string> features;         // The modules of the features that are on, in run order
    std::set<std::string> featuresOff;         // The features that are off: if a module requires one, its module
                                               // loads, but its setup doesn't run
    // config.<name>: each setting's value, and each feature's (on or off). Code of a package sees its package's own
    // (packageConfig[folder]), which config_of(folder) is too; code of no package (a game without packages) sees
    // config.
    std::map<std::string, Setting> config;
    std::map<std::string, std::map<std::string, Setting>> packageConfig;
    uint64_t seed = 0;                         // The game's random seed (the host's, in netplay)
    bool netplay = false;                      // Whether it's a new netplay game
    bool host = true;                          // Whether this machine is the netplay host (or plays alone)
    // The address of the server the scripts talk to (the setting the manifest's server names; empty: none). RMG-Core
    // connects to it (during netplay, only the speaker does) and hands what it sends to ServerMessage.
    std::string server;
    // The named servers (the manifests' servers): each one's address by its name (empty: the scripts can name it,
    // but it isn't on), each its own connection, as server's
    std::map<std::string, std::string> servers;

    // Test mode (RMG started with N64TEST set, never in netplay): the package's tests run, from the modules of its
    // tests folder (the last features), with the `test` functions (see rmg.test, in the standard library)
    bool test = false;
    std::vector<std::string> testModules;
    std::string testNames; // The tests to run, by name, separated by commas (all if empty)
    std::string testArg;   // An argument for the tests
    std::string testConfig; // The settings the tests run with, over the defaults with every feature off
                            // ("id=value;id=value", as N64TEST_CONFIG)
    uint32_t profileFrames = 0; // Every this many frames, the time the scripts' handlers took, in the log (0: never)
};

// The game starts (before its first instruction): the mods load and set up their hooks
void Start(const Emulator& emulator, const Game& game);
// The game ended
void Stop(void);
// (test mode) The mods start over while the game runs: their hooks are taken out of the core, and they start again
void Restart(const Game& game);

// Whether the mods run (they didn't stop with an error, and a game has some)
bool Running(void);

// The core's callbacks (see m64p_mod_callbacks and m64p_memory_hooks)
void Frame(void);
void Input(int port, unsigned int* buttons);
void Execute(uint32_t pc);
void ExecuteDone(uint32_t pc);
void Read(uint32_t pc, uint32_t addr, uint32_t size, uint64_t* value);
void Write(uint32_t pc, uint32_t addr, uint32_t size, uint64_t* value);
bool StateReady(void);
void StateSave(const void** data, uint32_t* size);
void StateLoad(const void* data, uint32_t size);
void Reset(bool hard);
void NetplayFrame(uint32_t frame, uint32_t finalFrames, int flags);
void NetplayMessage(const void* data, uint32_t size);
// A message from the game's server (outside netplay, at the end of a frame; during netplay, the speaker passes them on
// to everyone, and they come with NetplayMessage): server is a named server's name, or empty for Game::server
void ServerMessage(const void* data, uint32_t size);
void ServerMessage(const std::string& server, const void* data, uint32_t size);
// A server's message as the speaker passes it on in netplay (NetplayMessage takes it apart): the unnamed server's as
// it is, a named server's after 0xFF (which UTF-8 text never has), its name and a newline
std::string NetplayServerMessage(const std::string& server, const std::string& text);
void NetplaySaveState(uint32_t frame);
void NetplayLoadState(uint32_t frame);
void NetplayDropState(uint32_t frame);
uint64_t NetplayStateHash(void);
} // namespace GameMods

#endif

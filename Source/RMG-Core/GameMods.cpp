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
#include "GameMods.hpp"
#include "MemoryHooks.hpp"
#include "Directories.hpp"
#include "RomSettings.hpp"
#include "RomHeader.hpp"
#include "Callback.hpp"
#include "Library.hpp"
#include "Settings.hpp"
#include "SaveState.hpp"

#include "m64p/Api.hpp"
#include "m64p/api/m64p_debugger.h"

#include "Archive.hpp"
#include "Error.hpp"

#include "Manifest.hpp"
#include "Runtime.hpp"
#include "Updates.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <deque>
#include <locale>
#include <mutex>
#include <random>
#include <sstream>

//
// Local Variables
//

static GameMods::Game l_Game;
static bool l_Registered = false;
// the next netplay game's: the host's package (empty: none) and seed
static std::vector<uint8_t> l_NetplayPackage;
static uint64_t l_NetplaySeed = 0;
static bool l_NetplayHost     = false;

static ptr_DebugGetCPUDataPtr      l_DebugGetCPUDataPtr      = nullptr;
static ptr_DebugMemGetPointer      l_DebugMemGetPointer      = nullptr;
static ptr_DebugMemGetSize         l_DebugMemGetSize         = nullptr;
static ptr_DebugSetPC              l_DebugSetPC              = nullptr;
static ptr_ExecutionInvalidateCode l_ExecutionInvalidateCode = nullptr;
static ptr_ExecutionNetplaySendMessage l_ExecutionNetplaySendMessage = nullptr;

// the game's server (see CoreGameModsServer): whether this machine talks to it now, what it sent since the last
// frame, and its connection's generation (what an old connection sends is dropped)
static CoreGameModsServer      l_Server;
static std::mutex              l_ServerMutex;
static std::deque<std::string> l_ServerInbox;
static int                     l_ServerGeneration = 0;
static bool                    l_ServerConnected  = false;
static bool                    l_ServerFailReported = false;
static bool                    l_ServerWanted     = false;
static bool                    l_ModsStarted      = false;
static bool                    l_Speaker          = false;

//
// Local Functions
//

static std::string to_string(const std::filesystem::path& path)
{
    std::u8string u8 = path.u8string();
    return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
}

static std::string read_file(const std::filesystem::path& path)
{
    std::ifstream in(path, std::ios::binary);
    std::ostringstream text;
    text << in.rdbuf();
    return text.str();
}

static void log_message(CoreDebugMessageType type, const std::string& text)
{
    CoreAddCallbackMessage(type, "Game Mods: " + text);
}

struct l_Package
{
    std::filesystem::path Folder;
    GameMods::Manifest Manifest;
};

// the Game Mods folders, in priority order: the user's (their own mods, or a clone of the mods' repository), the
// downloaded mods (see CoreGetDownloadedGameModsDirectory), then the install's (once each if two are the same, as the
// user's and the install's are in a portable RMG)
static std::vector<std::filesystem::path> game_mods_folders(void)
{
    std::vector<std::filesystem::path> folders;
    for (const std::filesystem::path& folder : {CoreGetUserDataDirectory() / "GameMods", CoreGetDownloadedGameModsDirectory(),
                                                CoreGetSharedDataDirectory() / "GameMods"})
    {
        std::error_code error;
        if (std::none_of(folders.begin(), folders.end(), [&](const std::filesystem::path& f) {
                return f == folder || std::filesystem::equivalent(f, folder, error);
            }))
        {
            folders.push_back(folder);
        }
    }
    return folders;
}

// the packages in the Game Mods folders (each folder with a manifest.lua): the user's first, each folder's by folder
// name; one in the user's folder hides one of the same folder or manifest name in RMG's
static std::vector<l_Package> find_packages(void)
{
    std::vector<l_Package> packages;
    for (const std::filesystem::path& folder : game_mods_folders())
    {
        std::vector<l_Package> found;
        std::error_code error;
        for (const auto& entry : std::filesystem::directory_iterator(folder, error))
        {
            std::filesystem::path manifest = entry.path() / "manifest.lua";
            if (!entry.is_directory() || !std::filesystem::is_regular_file(manifest))
            {
                continue;
            }
            l_Package package;
            package.Folder = entry.path();
            std::string why;
            if (!GameMods::ReadManifest(read_file(manifest), package.Manifest, why))
            {
                log_message(CoreDebugMessageType::Error, to_string(manifest) + ": " + why);
                continue;
            }
            bool hidden = std::any_of(packages.begin(), packages.end(), [&](const l_Package& p) {
                return p.Folder.filename() == package.Folder.filename() || p.Manifest.name == package.Manifest.name;
            });
            if (!hidden)
            {
                found.push_back(package);
            }
        }
        std::sort(found.begin(), found.end(), [](const l_Package& a, const l_Package& b) { return a.Folder < b.Folder; });
        packages.insert(packages.end(), found.begin(), found.end());
    }
    return packages;
}

// adds a folder's Lua modules (name.lua), as prefix + name; a package's (main: true) init.lua is its main module,
// named after the folder, as Lua's require does it (require "mariogolf64" is mariogolf64/init.lua), and its
// modules are noted as the package's (for asset())
static bool add_modules(const std::filesystem::path& folder, const std::string& prefix, GameMods::Package& game,
                        bool main = false)
{
    std::error_code error;
    for (const auto& entry : std::filesystem::directory_iterator(folder, error))
    {
        if (!entry.is_regular_file() || entry.path().extension() != ".lua" || entry.path().filename() == "manifest.lua")
        {
            continue;
        }
        std::string name = prefix + to_string(entry.path().stem());
        if (main && entry.path().filename() == "init.lua")
        {
            name = prefix + to_string(folder.filename());
            if (name.empty() || !std::all_of(name.begin(), name.end(), [](unsigned char c) { return std::isalnum(c) || c == '_'; }))
            {
                log_message(CoreDebugMessageType::Error, "the package folder " + to_string(folder.filename()) +
                            " has an init.lua, which is required by the folder's name: it can only have letters, digits and _");
                return false;
            }
        }
        if (!game.modules.emplace(name, read_file(entry.path())).second)
        {
            log_message(CoreDebugMessageType::Error, "two packages have a module " + name);
            return false;
        }
        if (main)
        {
            game.packages[name] = to_string(folder.filename());
        }
    }
    return true;
}

// adds a package's assets (its assets folder's files, as "<the package's folder name>/<their path in it>"), up to
// l_AssetsLimit bytes for all the packages' (total)
static constexpr uintmax_t l_AssetsLimit = 64u << 20;
static bool add_assets(const std::filesystem::path& folder, GameMods::Package& game, uintmax_t& total)
{
    const std::string package = to_string(folder.filename());
    std::error_code error;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(folder / "assets", error))
    {
        if (!entry.is_regular_file())
        {
            continue;
        }
        total += entry.file_size();
        if (total > l_AssetsLimit)
        {
            log_message(CoreDebugMessageType::Error, "the packages' assets are over 64 MB");
            return false;
        }
        std::u8string path = entry.path().lexically_relative(folder / "assets").generic_u8string();
        std::string name(reinterpret_cast<const char*>(path.data()), path.size());
        game.assets[package + "/" + name] = read_file(entry.path());
    }
    return true;
}

// the game's package from the Game Mods folders, with the packages it requires and the standard library; false if
// the game has none, or it can't be read or needs a newer RMG (found says whether it has one; newer, if not null, says
// it needs a newer RMG)
static bool load_package(const CoreRomHeader& header, const CoreRomSettings& settings, GameMods::Package& game,
                         bool& found, GameMods::Manifest* manifest = nullptr, std::filesystem::path* folder = nullptr,
                         std::string* newer = nullptr)
{
    found = false;
    // (the header's name without the spaces after it)
    const std::string name = header.Name.substr(0, header.Name.find_last_not_of(' ') + 1);
    char crc[32];
    std::snprintf(crc, sizeof(crc), "%08X-%08X", header.CRC1, header.CRC2);
    std::vector<l_Package> packages = find_packages();
    const l_Package* package = nullptr;
    for (const l_Package& p : packages)
    {
        if (!GameMods::ManifestMatches(p.Manifest, settings.MD5, crc, name))
        {
            continue;
        }
        if (package != nullptr)
        {
            log_message(CoreDebugMessageType::Warning, "the game has several packages: " + package->Manifest.name +
                        " runs, " + p.Manifest.name + " doesn't");
            continue;
        }
        package = &p;
    }
    if (package == nullptr)
    {
        return false;
    }
    found = true;

    std::vector<const l_Package*> order = {package};
    for (size_t i = 0; i < order.size(); ++i)
    {
        for (const std::string& name : order[i]->Manifest.required)
        {
            auto required = std::find_if(packages.begin(), packages.end(), [&](const l_Package& p) { return p.Manifest.name == name; });
            if (required == packages.end())
            {
                log_message(CoreDebugMessageType::Error, package->Manifest.name + " requires the package " + name +
                            ", which isn't in the Game Mods folder");
                return false;
            }
            if (std::find(order.begin(), order.end(), &*required) == order.end())
            {
                order.push_back(&*required);
            }
        }
    }
    // (the API the package needs: its packages' highest)
    game.api = 0;
    for (const l_Package* p : order)
    {
        game.api = std::max(game.api, p->Manifest.api);
    }
    if (game.api > GameMods::GAME_MODS_API)
    {
        std::string why = package->Manifest.name + " needs a newer RMG (Game Mods API " + std::to_string(game.api) +
                          "; this RMG has " + std::to_string(GameMods::GAME_MODS_API) + ")";
        log_message(CoreDebugMessageType::Warning, why + ": it's off");
        if (manifest != nullptr)
        {
            *manifest = package->Manifest;
        }
        if (newer != nullptr)
        {
            *newer = why;
        }
        return false;
    }
    uintmax_t assets = 0;
    for (const l_Package* p : order)
    {
        if (!add_modules(p->Folder, "", game, true) || !add_assets(p->Folder, game, assets))
        {
            return false;
        }
    }
    // the standard library: the one next to the game's package, else the first Game Mods folder's that has one
    std::vector<std::filesystem::path> libraries = {package->Folder.parent_path() / "lib"};
    for (const std::filesystem::path& f : game_mods_folders())
    {
        libraries.push_back(f / "lib");
    }
    auto library = std::find_if(libraries.begin(), libraries.end(), [](const std::filesystem::path& l) {
        std::error_code error;
        return std::filesystem::is_directory(l, error);
    });
    if (library == libraries.end())
    {
        log_message(CoreDebugMessageType::Error, "no Game Mods folder has the standard library (lib)");
        return false;
    }
    if (!add_modules(*library, "rmg.", game))
    {
        return false;
    }
    game.manifest = read_file(package->Folder / "manifest.lua");
    if (manifest != nullptr)
    {
        *manifest = package->Manifest;
    }
    if (folder != nullptr)
    {
        *folder = package->Folder;
    }
    log_message(CoreDebugMessageType::Info, package->Manifest.name + " (" + to_string(package->Folder) + ")");
    return true;
}

// a package's settings in mupen64plus.cfg: a section of its own
static std::string settings_section(const GameMods::Manifest& manifest)
{
    return "Game Mods - " + manifest.name;
}

// the package's settings as this computer has them (the manifest's defaults where it has none), or only the host's
// (those everyone gets in netplay: the features' switches and the settings with host = true)
static std::map<std::string, GameMods::Setting> read_settings(const GameMods::Manifest& manifest, bool hostOnly)
{
    const std::string section = settings_section(manifest);
    std::map<std::string, GameMods::Setting> values;
    for (const auto& [id, info] : GameMods::SettingsOf(manifest))
    {
        if (hostOnly && !info.host)
        {
            continue;
        }
        GameMods::Setting value = info.value;
        if (CoreSettingsKeyExists(section, id))
        {
            switch (value.type)
            {
            case GameMods::Setting::Type::Bool:
                value.on = CoreSettingsGetBoolValue(section, id, info.value.on);
                break;
            case GameMods::Setting::Type::Integer:
            case GameMods::Setting::Type::Number:
            {
                // (a number as text, so that it keeps every digit, whatever the computer's language)
                std::istringstream text(CoreSettingsGetStringValue(section, id));
                text.imbue(std::locale::classic());
                double number = 0;
                if (text >> number)
                {
                    value.number = number;
                }
                break;
            }
            case GameMods::Setting::Type::Text:
                value.text = CoreSettingsGetStringValue(section, id);
                break;
            case GameMods::Setting::Type::List:
                value.list = CoreSettingsGetStringListValue(section, id);
                break;
            }
        }
        values[id] = GameMods::CheckedSetting(info, value);
    }
    return values;
}

//
// Test mode (RMG started with N64TEST set): the package's tests run (see rmg.test). N64TEST names them (separated by
// commas; all if it's empty), N64TEST_ARG is an argument for them, N64TEST_LOG the log file ("test.log" if not set),
// and N64TEST_CONFIG sets settings over the player's ("id=value;id=value", a list's choices separated by |).
// N64TEST_PROFILE=n logs the time the scripts' handlers took every n frames.
//

static std::ofstream l_TestLog;

static std::string environment(const char* name)
{
    const char* value = std::getenv(name);
    return value != nullptr ? value : "";
}

// the modules of the package's tests folder (by file name), which run after its features
static bool add_test_modules(const std::filesystem::path& folder, GameMods::Package& game, std::vector<std::string>& names)
{
    std::error_code error;
    for (const auto& entry : std::filesystem::directory_iterator(folder / "tests", error))
    {
        if (!entry.is_regular_file() || entry.path().extension() != ".lua")
        {
            continue;
        }
        std::string name = to_string(entry.path().stem());
        if (!game.modules.emplace(name, read_file(entry.path())).second)
        {
            log_message(CoreDebugMessageType::Error, "two packages have a module " + name);
            return false;
        }
        names.push_back(name);
    }
    std::sort(names.begin(), names.end());
    return true;
}

static void apply_test_settings(const GameMods::Manifest& manifest, std::map<std::string, GameMods::Setting>& values)
{
    std::map<std::string, GameMods::SettingInfo> infos = GameMods::SettingsOf(manifest);
    std::stringstream all(environment("N64TEST_CONFIG"));
    std::string item;
    while (std::getline(all, item, ';'))
    {
        size_t equals = item.find('=');
        if (equals == std::string::npos)
        {
            continue;
        }
        std::string id = item.substr(0, equals), text = item.substr(equals + 1);
        auto info = infos.find(id);
        if (info == infos.end())
        {
            log_message(CoreDebugMessageType::Warning, "N64TEST_CONFIG: the package has no setting " + id);
            continue;
        }
        GameMods::Setting value = info->second.value;
        switch (value.type)
        {
        case GameMods::Setting::Type::Bool:
            value.on = text == "true" || text == "1";
            break;
        case GameMods::Setting::Type::Integer:
        case GameMods::Setting::Type::Number:
        {
            std::istringstream number(text);
            number.imbue(std::locale::classic());
            number >> value.number;
            break;
        }
        case GameMods::Setting::Type::Text:
            value.text = text;
            break;
        case GameMods::Setting::Type::List:
        {
            value.list.clear();
            std::stringstream choices(text);
            std::string choice;
            while (std::getline(choices, choice, '|'))
            {
                if (!choice.empty())
                {
                    value.list.push_back(choice);
                }
            }
            break;
        }
        }
        values[id] = GameMods::CheckedSetting(info->second, value);
    }
}

static bool test_load_state(const char* path)
{
    return m64p::Core.DoCommand(M64CMD_STATE_LOAD, 0, const_cast<char*>(path)) == M64ERR_SUCCESS;
}

static bool test_save_state(const char* path)
{
    return m64p::Core.DoCommand(M64CMD_STATE_SAVE, 1, const_cast<char*>(path)) == M64ERR_SUCCESS;
}

static void test_screenshot(void)
{
    m64p::Core.DoCommand(M64CMD_TAKE_NEXT_SCREENSHOT, 0, nullptr);
}

static std::string test_newest_screenshot(void)
{
    std::filesystem::path newest;
    std::filesystem::file_time_type newestTime{};
    std::error_code error;
    for (const auto& entry : std::filesystem::directory_iterator(CoreGetScreenshotDirectory(), error))
    {
        if (entry.path().extension() != ".png")
        {
            continue;
        }
        std::filesystem::file_time_type time = entry.last_write_time(error);
        if (newest.empty() || time > newestTime)
        {
            newest     = entry.path();
            newestTime = time;
        }
    }
    return newest.empty() ? std::string() : to_string(std::filesystem::absolute(newest, error));
}

static void test_speed_limiter(bool on)
{
    int value = on ? 1 : 0;
    m64p::Core.DoCommand(M64CMD_CORE_STATE_SET, M64CORE_SPEED_LIMITER, &value);
}

static void test_stop(void)
{
    m64p::Core.DoCommand(M64CMD_STOP, 0, nullptr);
}

static void test_log(const char* line)
{
    if (l_TestLog.is_open())
    {
        l_TestLog << line << '\n';
        l_TestLog.flush();
    }
}

static uint64_t new_seed(void)
{
    std::random_device device;
    return (static_cast<uint64_t>(device()) << 32) ^ device();
}

static void message(int level, const char* text)
{
    CoreAddCallbackMessage(static_cast<CoreDebugMessageType>(level), text);
}

static void set_hook(uint32_t addr, int kind, int on)
{
    CoreSetMemoryHook(CoreMemoryHookOwner::GameMods, addr, kind, on != 0);
}

static uint32_t pc(void)
{
    return *static_cast<uint32_t*>(l_DebugGetCPUDataPtr(M64P_CPU_PC));
}

static void jump(uint32_t addr)
{
    l_DebugSetPC(addr);
}

static void invalidate_code(uint32_t addr, uint32_t size)
{
    if (l_ExecutionInvalidateCode != nullptr)
    {
        l_ExecutionInvalidateCode(addr, size);
    }
}

// the memory hooks' functions
static void hook_execute(uint32_t pc)
{
    GameMods::Execute(pc);
}

static void hook_execute_done(uint32_t pc)
{
    GameMods::ExecuteDone(pc);
}

static void hook_read(uint32_t pc, uint32_t addr, uint32_t size, uint64_t* value)
{
    GameMods::Read(pc, addr, size, value);
}

static void hook_write(uint32_t pc, uint32_t addr, uint32_t size, uint64_t* value)
{
    GameMods::Write(pc, addr, size, value);
}

// a save state in a slot, which it selects (the core saves it at the end of the frame)
static void save_state(int slot)
{
    CoreSetSaveStateSlot(slot);
    CoreSaveState();
}

// connects to the game's server or disconnects, as needed: while the mods run, when the game has one, outside netplay
// or as the speaker, and not in test mode
static void update_server(void)
{
    const bool want = l_ModsStarted && GameMods::Running() && !l_Game.server.empty() && !l_Game.test &&
                      (!l_Game.netplay || l_Speaker);
    if (want == l_ServerWanted)
    {
        return;
    }
    l_ServerWanted = want;
    int generation;
    {
        std::lock_guard<std::mutex> lock(l_ServerMutex);
        generation         = ++l_ServerGeneration;
        l_ServerConnected  = false;
        l_ServerFailReported = false;
        l_ServerInbox.clear();
    }
    if (want)
    {
        log_message(CoreDebugMessageType::Info, "connecting to " + l_Game.server +
                    (l_Game.netplay ? " (for everyone in the netplay session)" : ""));
        if (l_Server.connect != nullptr)
        {
            l_Server.connect(l_Game.server, generation);
        }
        else
        {
            log_message(CoreDebugMessageType::Warning, "this RMG can't connect to servers");
        }
    }
    else
    {
        if (l_Game.netplay && l_ModsStarted && GameMods::Running())
        {
            log_message(CoreDebugMessageType::Info, "another machine talks to " + l_Game.server + " now");
        }
        if (l_Server.disconnect != nullptr)
        {
            l_Server.disconnect();
        }
    }
}

static void server_send(const char* text, uint32_t size)
{
    if (l_ServerWanted && l_Server.send != nullptr)
    {
        l_Server.send(std::string(text, size));
    }
}

// what the server sent since the last frame: outside netplay the scripts get it now; during netplay the speaker
// passes it on, and every machine's scripts get it at the same frame (NetplayMessage)
static void receive_from_server(void)
{
    std::deque<std::string> messages;
    {
        std::lock_guard<std::mutex> lock(l_ServerMutex);
        messages.swap(l_ServerInbox);
    }
    for (const std::string& text : messages)
    {
        if (!l_Game.netplay)
        {
            GameMods::ServerMessage(text.data(), static_cast<uint32_t>(text.size()));
        }
        else if (l_Speaker && (l_ExecutionNetplaySendMessage == nullptr ||
                               !l_ExecutionNetplaySendMessage(text.data(), static_cast<uint32_t>(text.size()))))
        {
            log_message(CoreDebugMessageType::Warning, "netplay: a message from the server couldn't be passed on to "
                        "the other players (" + std::to_string(text.size()) + " bytes)");
        }
    }
}

// the core's callbacks
static void mods_start(void)
{
    static const m64p_memory_hooks hooks = {hook_execute, hook_execute_done, hook_read, hook_write};
    CoreSetMemoryHookFunctions(CoreMemoryHookOwner::GameMods, &hooks);

    GameMods::Emulator emulator{};
    emulator.setHook        = set_hook;
    emulator.pc             = pc;
    emulator.jump           = jump;
    emulator.invalidateCode = invalidate_code;
    emulator.gpr            = static_cast<int64_t*>(l_DebugGetCPUDataPtr(M64P_CPU_REG_REG));
    emulator.fpr            = static_cast<uint8_t*>(l_DebugGetCPUDataPtr(M64P_CPU_REG_COP1_FGR_64));
    emulator.rdram          = static_cast<uint8_t*>(l_DebugMemGetPointer(M64P_DBG_PTR_RDRAM));
    emulator.rdramSize      = l_DebugMemGetSize(M64P_DBG_PTR_RDRAM);
    emulator.message        = message;
    emulator.saveState      = save_state;
    emulator.serverSend     = server_send;
    if (l_Game.test)
    {
        emulator.test.loadState        = test_load_state;
        emulator.test.saveState        = test_save_state;
        emulator.test.screenshot       = test_screenshot;
        emulator.test.newestScreenshot = test_newest_screenshot;
        emulator.test.speedLimiter     = test_speed_limiter;
        emulator.test.stop             = test_stop;
        emulator.test.log              = test_log;
    }
    GameMods::Start(emulator, l_Game);
    l_ModsStarted = true;
    update_server();
}

static void mods_stop(void)
{
    l_ModsStarted = false;
    update_server();
    GameMods::Stop();
    CoreSetMemoryHookFunctions(CoreMemoryHookOwner::GameMods, nullptr);
}

static void mods_frame(uint32_t)
{
    if (l_ServerWanted)
    {
        receive_from_server();
    }
    GameMods::Frame();
    // (the scripts stopped with an error)
    update_server();
}

static void mods_netplay_frame(uint32_t frame, uint32_t final_frames, int flags)
{
    l_Speaker = (flags & NETPLAY_FRAME_SPEAKER) != 0;
    update_server();
    GameMods::NetplayFrame(frame, final_frames, flags);
}

static void mods_state_save(const void** data, uint32_t* size)
{
    GameMods::StateSave(data, size);
}

static int mods_state_ready(void)
{
    return GameMods::StateReady() ? 1 : 0;
}

static void mods_reset(int hard)
{
    GameMods::Reset(hard != 0);
}

//
// Exported Functions
//

void CoreGameModsGameStarting(bool netplay)
{
    CoreRomHeader header;
    CoreRomSettings settings;
    l_Game = GameMods::Game();
    if (!CoreGetCurrentRomHeader(header) || !CoreGetCurrentRomSettings(settings))
    {
        return;
    }

    // in netplay, everyone runs the host's package (from memory) with the host's settings, whatever their own
    // GameMods folder has, and their own settings where they're each player's own; else this computer's package
    // and settings
    GameMods::Package package;
    GameMods::Manifest manifest;
    std::map<std::string, GameMods::Setting> local;
    std::string error;
    bool found = false;
    std::filesystem::path folder;
    std::vector<std::string> testModules;
    const bool test = !netplay && std::getenv("N64TEST") != nullptr;
    if (netplay)
    {
        if (l_NetplayPackage.empty())
        {
            return;
        }
        if (!GameMods::ReadPackage(l_NetplayPackage.data(), l_NetplayPackage.size(), package, error) ||
            !GameMods::ReadManifest(package.manifest, manifest, error))
        {
            log_message(CoreDebugMessageType::Error, "the host's package: " + error);
            return;
        }
        local = read_settings(manifest, false);
    }
    else if (!load_package(header, settings, package, found, &manifest, &folder))
    {
        return;
    }
    else
    {
        package.settings = read_settings(manifest, false);
        if (test)
        {
            if (!add_test_modules(folder, package, testModules))
            {
                return;
            }
            apply_test_settings(manifest, package.settings);
        }
    }
    if (!GameMods::GameOfPackage(package, local, l_Game, error))
    {
        log_message(CoreDebugMessageType::Error, (netplay ? "the host's manifest: " : "manifest.lua: ") + error);
        l_Game = GameMods::Game();
        return;
    }
    if (netplay)
    {
        log_message(CoreDebugMessageType::Info, "the host's " + l_Game.package);
    }
    if (test)
    {
        l_Game.test        = true;
        l_Game.testModules = testModules;
        l_Game.features.insert(l_Game.features.end(), testModules.begin(), testModules.end());
        l_Game.testNames = environment("N64TEST");
        l_Game.testArg   = environment("N64TEST_ARG");
        l_Game.profileFrames = static_cast<uint32_t>(std::strtoul(environment("N64TEST_PROFILE").c_str(), nullptr, 10));
        std::string log  = environment("N64TEST_LOG");
        l_TestLog.close();
        l_TestLog.open(log.empty() ? "test.log" : log, std::ios::trunc);
        log_message(CoreDebugMessageType::Info, "test mode: " + std::to_string(testModules.size()) + " test modules");
    }
    if (l_Game.features.empty())
    {
        l_Game = GameMods::Game();
        return;
    }
    l_Game.romName = header.Name.substr(0, header.Name.find_last_not_of(' ') + 1);
    l_Game.romMd5  = settings.MD5;
    l_Game.seed    = netplay ? l_NetplaySeed : new_seed();
    l_Game.netplay = netplay;
    l_Game.host    = !netplay || l_NetplayHost;

    m64p_dynlib_handle handle  = m64p::Core.GetHandle();
    l_DebugGetCPUDataPtr       = reinterpret_cast<ptr_DebugGetCPUDataPtr>(CoreGetLibrarySymbol(handle, "DebugGetCPUDataPtr"));
    l_DebugMemGetPointer       = reinterpret_cast<ptr_DebugMemGetPointer>(CoreGetLibrarySymbol(handle, "DebugMemGetPointer"));
    l_DebugMemGetSize          = reinterpret_cast<ptr_DebugMemGetSize>(CoreGetLibrarySymbol(handle, "DebugMemGetSize"));
    l_DebugSetPC               = reinterpret_cast<ptr_DebugSetPC>(CoreGetLibrarySymbol(handle, "DebugSetPC"));
    l_ExecutionInvalidateCode  = reinterpret_cast<ptr_ExecutionInvalidateCode>(CoreGetLibrarySymbol(handle, "ExecutionInvalidateCode"));
    l_ExecutionNetplaySendMessage = reinterpret_cast<ptr_ExecutionNetplaySendMessage>(CoreGetLibrarySymbol(handle, "ExecutionNetplaySendMessage"));
    l_Speaker = false;
    if (l_DebugGetCPUDataPtr == nullptr || l_DebugMemGetPointer == nullptr || l_DebugMemGetSize == nullptr ||
        l_DebugSetPC == nullptr)
    {
        return;
    }

    static const m64p_mod_callbacks callbacks =
    {
        mods_start,
        mods_stop,
        mods_frame,
        GameMods::Input,
        mods_state_save,
        GameMods::StateLoad,
        mods_state_ready,
        mods_reset,
        mods_netplay_frame,
        GameMods::NetplayMessage,
        GameMods::NetplaySaveState,
        GameMods::NetplayLoadState,
        GameMods::NetplayDropState,
        GameMods::NetplayStateHash,
    };
    m64p::Core.DoCommand(M64CMD_SET_MOD_CALLBACKS, 0, const_cast<m64p_mod_callbacks*>(&callbacks));
    l_Registered = true;
}

void CoreGameModsGameEnded(void)
{
    if (l_Registered)
    {
        m64p::Core.DoCommand(M64CMD_SET_MOD_CALLBACKS, 0, nullptr);
        l_Registered = false;
    }
    l_Game = GameMods::Game();
}

CORE_EXPORT bool CoreGetGameModsPackage(const CoreRomHeader& header, const CoreRomSettings& settings,
                                        std::vector<uint8_t>& package)
{
    package.clear();
    GameMods::Package files;
    GameMods::Manifest manifest;
    bool found = false;
    if (!load_package(header, settings, files, found, &manifest))
    {
        return !found;
    }
    // (with the host's settings: the others are each player's own)
    files.settings = read_settings(manifest, true);
    package = GameMods::WritePackage(files);
    return true;
}

CORE_EXPORT bool CoreGetGameModsManifest(const CoreRomHeader& header, const CoreRomSettings& settings,
                                         GameMods::Manifest& manifest, std::string* newer)
{
    // (the package's files are read too, so a package that can't be run isn't shown, unless it only needs a newer RMG)
    GameMods::Package files;
    bool found = false;
    std::string why;
    if (newer != nullptr)
    {
        newer->clear();
    }
    if (load_package(header, settings, files, found, &manifest, nullptr, &why))
    {
        return true;
    }
    if (!why.empty() && newer != nullptr)
    {
        *newer = why;
        return true;
    }
    return false;
}

CORE_EXPORT bool CoreCheckGameModsPackage(const std::vector<uint8_t>& package, std::string& error)
{
    GameMods::Package files;
    return GameMods::ReadPackage(package.data(), package.size(), files, error);
}

CORE_EXPORT std::map<std::string, GameMods::Setting> CoreGetGameModsSettings(const GameMods::Manifest& manifest)
{
    return read_settings(manifest, false);
}

CORE_EXPORT bool CoreSetGameModsSettings(const GameMods::Manifest& manifest,
                                         const std::map<std::string, GameMods::Setting>& values)
{
    const std::string section = settings_section(manifest);
    bool ok = true;
    for (const auto& [id, info] : GameMods::SettingsOf(manifest))
    {
        auto it = values.find(id);
        if (it == values.end())
        {
            continue;
        }
        const GameMods::Setting value = GameMods::CheckedSetting(info, it->second);
        switch (value.type)
        {
        case GameMods::Setting::Type::Bool:
            ok = CoreSettingsSetValue(section, id, value.on) && ok;
            break;
        case GameMods::Setting::Type::Integer:
        case GameMods::Setting::Type::Number:
        {
            std::ostringstream text;
            text.imbue(std::locale::classic());
            text.precision(17);
            text << value.number;
            ok = CoreSettingsSetValue(section, id, text.str()) && ok;
            break;
        }
        case GameMods::Setting::Type::Text:
            ok = CoreSettingsSetValue(section, id, value.text) && ok;
            break;
        case GameMods::Setting::Type::List:
            ok = CoreSettingsSetValue(section, id, value.list) && ok;
            break;
        }
    }
    return CoreSettingsSave() && ok;
}

CORE_EXPORT bool CoreReadGameModsPackage(const std::vector<uint8_t>& package, GameMods::Manifest& manifest,
                                         std::map<std::string, GameMods::Setting>& values)
{
    GameMods::Package files;
    GameMods::Game game;
    std::string error;
    if (!GameMods::ReadPackage(package.data(), package.size(), files, error) ||
        !GameMods::ReadManifest(files.manifest, manifest, error) || !GameMods::GameOfPackage(files, {}, game, error))
    {
        return false;
    }
    values = game.config;
    return true;
}

CORE_EXPORT void CoreSetNetplayGameMods(std::vector<uint8_t> package, uint64_t seed, bool host)
{
    l_NetplayPackage = std::move(package);
    l_NetplaySeed    = seed;
    l_NetplayHost    = host;
}

CORE_EXPORT void CoreSetGameModsServer(const CoreGameModsServer& server)
{
    l_Server = server;
}

CORE_EXPORT void CoreGameModsServerReceived(int generation, const std::string& text)
{
    std::lock_guard<std::mutex> lock(l_ServerMutex);
    if (generation == l_ServerGeneration)
    {
        l_ServerInbox.push_back(text);
    }
}

CORE_EXPORT void CoreGameModsServerStatus(int generation, bool connected, const std::string& why)
{
    bool was;
    {
        std::lock_guard<std::mutex> lock(l_ServerMutex);
        if (generation != l_ServerGeneration)
        {
            return;
        }
        was = l_ServerConnected;
        l_ServerConnected = connected;
        // (a connection that keeps failing is logged once, until it works)
        if (!connected && !was && l_ServerFailReported)
        {
            return;
        }
        l_ServerFailReported = !connected;
    }
    if (connected)
    {
        log_message(CoreDebugMessageType::Info, "connected to the server");
    }
    else
    {
        log_message(CoreDebugMessageType::Warning, std::string(was ? "the connection to the server closed" : "can't connect to the server") +
                    " (" + why + "): trying again every 5 seconds");
    }
}

CORE_EXPORT std::filesystem::path CoreGetDownloadedGameModsDirectory(void)
{
    return CoreGetUserDataDirectory() / "DownloadedGameMods";
}

CORE_EXPORT std::string CoreGetDownloadedGameModsVersion(void)
{
    const std::filesystem::path folder = CoreGetDownloadedGameModsDirectory();
    GameMods::RecoverMods(folder);
    GameMods::ModsInfo info;
    std::string error;
    return GameMods::ReadModsInfo(folder, info, error) ? info.version : std::string();
}

CORE_EXPORT bool CoreHasOwnGameMods(void)
{
    const std::filesystem::path folder = CoreGetUserDataDirectory() / "GameMods";
    std::error_code error;
    if (std::filesystem::equivalent(folder, CoreGetSharedDataDirectory() / "GameMods", error))
    {
        return false;
    }
    for (const auto& entry : std::filesystem::directory_iterator(folder, error))
    {
        if (entry.is_directory(error) && std::filesystem::is_regular_file(entry.path() / "manifest.lua", error))
        {
            return true;
        }
    }
    return false;
}

CORE_EXPORT bool CoreInstallGameModsZip(const std::filesystem::path& zip, std::string& version, std::string& error)
{
    const std::filesystem::path target = CoreGetDownloadedGameModsDirectory();
    std::filesystem::path unpacked = target;
    unpacked += ".new";
    std::error_code e;
    std::filesystem::remove_all(unpacked, e);
    if (!std::filesystem::create_directories(unpacked, e) || !CoreUnzip(zip, unpacked))
    {
        error = "the download can't be unpacked (" + (e ? e.message() : CoreGetError()) + ")";
        std::filesystem::remove_all(unpacked, e);
        return false;
    }
    GameMods::ModsInfo info;
    if (!GameMods::InstallMods(unpacked, target, info, error))
    {
        return false;
    }
    version = info.version;
    log_message(CoreDebugMessageType::Info, "installed the Game Mods " + info.version + " (" + to_string(target) + ")");
    return true;
}

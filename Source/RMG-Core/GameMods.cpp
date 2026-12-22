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
#include <chrono>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <fstream>
#include <deque>
#include <locale>
#include <map>
#include <mutex>
#include <random>
#include <sstream>
#include <string_view>
#include <thread>
#include <vector>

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

// the game's servers (see CoreGameModsServer), each its own connection: the game's server (named "") and its named
// servers. Each one's address, what it sent since the last frame, and its connection's generation (unique across them
// all: it names the connection to the frontend, and what an old connection sends is dropped; 0: not connected)
struct ServerConnection
{
    std::string url;
    int generation = 0;
    bool connected = false;
    bool failReported = false;
    std::deque<std::string> inbox;
};
static CoreGameModsServer                      l_Server;
static std::mutex                              l_ServerMutex; // (the connections' generation, inbox and status)
static std::map<std::string, ServerConnection> l_Servers;
static int                                     l_ServerGeneration = 0;
static bool                                    l_ServerWanted     = false; // (whether this machine talks to them now)
static bool                    l_ModsStarted      = false;
static bool                    l_Speaker          = false;

// the screenshots the scripts asked to send the server (server.send_screenshot), waiting for the next frame drawn:
// each one's text and the width wanted (they all get the same frame)
struct PendingScreenshot
{
    int generation; // (the server's connection)
    std::string text;
    int maxWidth;
};
static std::mutex                     l_ScreenshotMutex;
static std::vector<PendingScreenshot> l_ScreenshotsPending;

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

// the Game Mods folders: N64GameMods (the mods' release, see CoreGetN64GameModsDirectory), then UserGameMods (everyone
// else's packages, see CoreGetUserGameModsDirectory). In test mode, N64TEST_GAME_MODS names the folders instead,
// separated by ; (a clone of the mods' repository, say, and its samples, so the tests run their packages as they are,
// and only those; the first has the standard library)
static std::vector<std::filesystem::path> game_mods_folders(void)
{
    const char* testFolders = std::getenv("N64TEST_GAME_MODS");
    if (std::getenv("N64TEST") != nullptr && testFolders != nullptr && testFolders[0] != '\0')
    {
        std::vector<std::filesystem::path> folders;
        std::stringstream all(testFolders);
        std::string folder;
        while (std::getline(all, folder, ';'))
        {
            if (!folder.empty())
            {
                folders.push_back(std::filesystem::path(reinterpret_cast<const char8_t*>(folder.c_str())));
            }
        }
        return folders;
    }
    return {CoreGetN64GameModsDirectory(), CoreGetUserGameModsDirectory()};
}

// the packages in the Game Mods folders (each folder with a manifest.lua), N64GameMods' first, each folder's by folder
// name. A package's id is its folder's name, so it's unique: a second folder of the same name is skipped, with an error
// (nothing hides or replaces a package)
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
            // (its id names its modules and settings: <id>.<module>, <id>/<setting>)
            const std::string id = to_string(package.Folder.filename());
            if (id.empty() || !std::all_of(id.begin(), id.end(), [](unsigned char c) { return std::isalnum(c) || c == '_'; }))
            {
                log_message(CoreDebugMessageType::Error, to_string(package.Folder) + " is skipped: a package's folder " +
                            "name can only have letters, digits and _");
                continue;
            }
            auto same = std::find_if(packages.begin(), packages.end(), [&](const l_Package& p) {
                return p.Folder.filename() == package.Folder.filename();
            });
            if (same != packages.end())
            {
                log_message(CoreDebugMessageType::Error, to_string(package.Folder) + " is skipped: " +
                            to_string(same->Folder) + " is a package of the same name (rename one of them)");
                continue;
            }
            std::string why;
            if (!GameMods::ReadManifest(read_file(manifest), package.Manifest, why))
            {
                log_message(CoreDebugMessageType::Error, to_string(manifest) + ": " + why);
                continue;
            }
            found.push_back(package);
        }
        std::sort(found.begin(), found.end(), [](const l_Package& a, const l_Package& b) { return a.Folder < b.Folder; });
        packages.insert(packages.end(), found.begin(), found.end());
    }
    return packages;
}

// adds a folder's Lua modules (name.lua): a package's (package: its folder's name) as "<package>.<name>", its init.lua
// named after the package, as Lua's require does it (require "mariogolf64" is mariogolf64/init.lua), and noted as the
// package's (for asset(), require and config); else as prefix + name (the standard library's, "rmg.<name>"). names: the
// modules added, if not null.
static bool add_modules(const std::filesystem::path& folder, const std::string& prefix, GameMods::Package& game,
                        const std::string& package = "", std::vector<std::string>* names = nullptr)
{
    std::error_code error;
    for (const auto& entry : std::filesystem::directory_iterator(folder, error))
    {
        if (!entry.is_regular_file() || entry.path().extension() != ".lua" || entry.path().filename() == "manifest.lua")
        {
            continue;
        }
        const std::string stem = to_string(entry.path().stem());
        std::string name = package.empty() ? prefix + stem : stem == "init" ? package : package + "." + stem;
        if (!game.modules.emplace(name, read_file(entry.path())).second)
        {
            log_message(CoreDebugMessageType::Error, "two packages have a module " + name);
            return false;
        }
        if (!package.empty())
        {
            game.packages[name] = package;
        }
        if (names != nullptr)
        {
            names->push_back(name);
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

// the game's packages from the Game Mods folders: every package whose games match the ROM, with the packages they
// require, and the standard library. They run in this order: a package's requirements before it, the packages that
// don't depend on each other by folder name. A package that can't run (a requirement missing, or it needs a newer RMG)
// is off, with why in the log (and in problems, if not null), and the others run. False if none runs (found says
// whether the game has any). running: the packages that run, in run order, if not null.
static bool load_packages(const CoreRomHeader& header, const CoreRomSettings& settings, GameMods::Package& game,
                          bool& found, std::vector<l_Package>* running = nullptr,
                          std::vector<std::string>* problems = nullptr)
{
    found = false;
    // (the header's name without the spaces after it)
    const std::string name = header.Name.substr(0, header.Name.find_last_not_of(' ') + 1);
    char crc[32];
    std::snprintf(crc, sizeof(crc), "%08X-%08X", header.CRC1, header.CRC2);
    std::vector<l_Package> packages = find_packages();
    std::sort(packages.begin(), packages.end(), [](const l_Package& a, const l_Package& b) {
        return a.Folder.filename() < b.Folder.filename();
    });
    auto byId = [&](const std::string& id) -> const l_Package* {
        auto p = std::find_if(packages.begin(), packages.end(), [&](const l_Package& p) { return to_string(p.Folder.filename()) == id; });
        return p == packages.end() ? nullptr : &*p;
    };

    std::vector<const l_Package*> order;
    for (const l_Package& p : packages)
    {
        if (!GameMods::ManifestMatches(p.Manifest, settings.MD5, crc, name))
        {
            continue;
        }
        found = true;
        // its requirements first (depth first, in its requires' order), then it
        std::vector<const l_Package*> closure;
        std::vector<std::string> visiting;
        std::string why;
        std::function<bool(const l_Package*)> visit = [&](const l_Package* q) {
            const std::string id = to_string(q->Folder.filename());
            if (std::find(closure.begin(), closure.end(), q) != closure.end())
            {
                return true;
            }
            if (std::find(visiting.begin(), visiting.end(), id) != visiting.end())
            {
                why = id + " requires itself (through the packages it requires)";
                return false;
            }
            visiting.push_back(id);
            for (const std::string& r : q->Manifest.required)
            {
                const l_Package* required = byId(r);
                if (required == nullptr)
                {
                    why = id + " requires the package " + r + ", which isn't in the N64GameMods or UserGameMods folder";
                    return false;
                }
                auto needed = q->Manifest.requiredVersion.find(r);
                if (needed != q->Manifest.requiredVersion.end() && required->Manifest.version < needed->second)
                {
                    why = id + " needs version " + std::to_string(needed->second) + " of the package " + r +
                          ", which is version " + std::to_string(required->Manifest.version) + ": update " + r;
                    return false;
                }
                if (!visit(required))
                {
                    return false;
                }
            }
            visiting.pop_back();
            closure.push_back(q);
            return true;
        };
        if (!visit(&p))
        {
            log_message(CoreDebugMessageType::Error, p.Manifest.name + " is off: " + why);
            if (problems != nullptr)
            {
                problems->push_back(p.Manifest.name + " is off: " + why + ".");
            }
            continue;
        }
        // (the API it needs: its packages' highest)
        int api = 0;
        for (const l_Package* q : closure)
        {
            api = std::max(api, q->Manifest.api);
        }
        if (api > GameMods::GAME_MODS_API)
        {
            why = p.Manifest.name + " needs a newer RMG (Game Mods API " + std::to_string(api) + "; this RMG has " +
                  std::to_string(GameMods::GAME_MODS_API) + ")";
            log_message(CoreDebugMessageType::Warning, why + ": it's off");
            if (problems != nullptr)
            {
                problems->push_back(why + ", so it's off. Update RMG to use it.");
            }
            continue;
        }
        for (const l_Package* q : closure)
        {
            if (std::find(order.begin(), order.end(), q) == order.end())
            {
                order.push_back(q);
            }
        }
    }
    if (order.empty())
    {
        return false;
    }

    game.api = 0;
    uintmax_t assets = 0;
    for (const l_Package* p : order)
    {
        const std::string id = to_string(p->Folder.filename());
        game.api = std::max(game.api, p->Manifest.api);
        if (!add_modules(p->Folder, "", game, id) || !add_assets(p->Folder, game, assets))
        {
            return false;
        }
        game.manifests.push_back({id, read_file(p->Folder / "manifest.lua")});
    }
    // the standard library: N64GameMods' lib (it comes with the release)
    const std::filesystem::path library = game_mods_folders().front() / "lib";
    std::error_code error;
    if (!std::filesystem::is_directory(library, error))
    {
        log_message(CoreDebugMessageType::Error, "the N64GameMods folder has no standard library (lib)");
        return false;
    }
    if (!add_modules(library, "rmg.", game))
    {
        return false;
    }
    std::string names;
    for (const l_Package* p : order)
    {
        names += (names.empty() ? "" : ", ") + p->Manifest.name + " (" + to_string(p->Folder) + ")";
        if (running != nullptr)
        {
            running->push_back(*p);
        }
    }
    log_message(CoreDebugMessageType::Info, names);
    return true;
}

// the manifests of packages, merged (see GameMods::MergeManifests)
static GameMods::Manifest merged_manifest(const std::vector<l_Package>& packages)
{
    std::vector<std::pair<std::string, GameMods::Manifest>> manifests;
    for (const l_Package& p : packages)
    {
        manifests.emplace_back(to_string(p.Folder.filename()), p.Manifest);
    }
    return GameMods::MergeManifests(manifests);
}

// a package's settings in mupen64plus.cfg: a section of its own, by its id (its folder's name)
static std::string settings_section(const std::string& package)
{
    return "Game Mods - " + package;
}

// the packages' settings as this computer has them (the manifests' defaults where it has none), by qualified id (a
// merged manifest's), or only the host's (those everyone gets in netplay: the features' switches and the settings with
// host = true)
static std::map<std::string, GameMods::Setting> read_settings(const GameMods::Manifest& manifest, bool hostOnly)
{
    std::map<std::string, GameMods::Setting> values;
    for (const auto& [qualified, info] : GameMods::SettingsOf(manifest))
    {
        if (hostOnly && !info.host)
        {
            continue;
        }
        std::string package, id;
        if (!GameMods::SplitId(qualified, package, id))
        {
            continue;
        }
        std::string section = settings_section(package);
        GameMods::Setting value = info.value;
        if (!CoreSettingsKeyExists(section, id))
        {
            // (one it hasn't saved since sections were named after the package's folder: the one in the section RMG
            // used before, named after the package's name, if it's there; saving the settings moves it)
            auto name = manifest.packageNames.find(package);
            if (name != manifest.packageNames.end() && CoreSettingsKeyExists(settings_section(name->second), id))
            {
                section = settings_section(name->second);
            }
        }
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
        values[qualified] = GameMods::CheckedSetting(info, value);
    }
    return values;
}

//
// Test mode (RMG started with N64TEST set): the package's tests run (see rmg.test). N64TEST names them (separated by
// commas; all if it's empty), N64TEST_ARG is an argument for them, N64TEST_LOG the log file ("test.log" if not set),
// and N64TEST_CONFIG sets settings over the manifest's defaults with every feature off ("id=value;id=value", a list's
// choices separated by |): the player's own settings don't matter. N64TEST_PROFILE=n logs the time the scripts'
// handlers took every n frames. N64TEST_SEED is the scripts' random seed (a fixed one if not set).
//
// The scripts can start over while the game runs (test.restart: a new Lua state, the package's files read again, other
// tests and settings), so one RMG runs tests that need different settings, and picks up edits to the scripts.
//
// N64TEST_HEARTBEAT names a file the emulation thread writes its frame count to, 5 times a second: a runner that
// sees it stop knows the emulator hung. N64TEST_SERVE names a folder: once the tests are done (test.stop), RMG waits
// for more (the game slowed to about 10 frames a second, so a waiting RMG costs little) instead of stopping. A runner writes them in a file "command" there, one
// "key=value" a line (names, config, arg, log: as N64TEST, N64TEST_CONFIG, N64TEST_ARG and N64TEST_LOG), and RMG
// deletes it and starts the scripts over with them. "quit" in it stops RMG; so does waiting N64TEST_SERVE_MINUTES
// (30 by default) for one.
//

static std::ofstream l_TestLog;
static CoreRomHeader l_TestHeader;      // (the game's, for starting the scripts over)
static CoreRomSettings l_TestRomSettings;
static bool l_TestRestart = false;      // test.restart asked for a restart, once the frame ends
static std::string l_TestRestartNames, l_TestRestartConfig, l_TestArg;
static std::filesystem::path l_TestServe, l_TestHeartbeat;
static bool l_TestIdle = false;         // (serving: the tests are done)
static std::chrono::steady_clock::time_point l_TestIdleSince, l_TestBeat;
static uint64_t l_TestFrames = 0;

static std::string environment(const char* name)
{
    const char* value = std::getenv(name);
    return value != nullptr ? value : "";
}

// the modules of the tests folders of the packages that run for the game (not the libraries): a package's as
// "<package>.<file name>", which run after the features
static bool add_test_modules(const std::vector<l_Package>& packages, GameMods::Package& game, std::vector<std::string>& names)
{
    for (const l_Package& p : packages)
    {
        if (p.Manifest.games.empty())
        {
            continue;
        }
        std::vector<std::string> own;
        if (!add_modules(p.Folder / "tests", "", game, to_string(p.Folder.filename()), &own))
        {
            return false;
        }
        std::sort(own.begin(), own.end());
        names.insert(names.end(), own.begin(), own.end());
    }
    return true;
}

// the tests' settings: the manifest's defaults with every feature off, then config's ("id=value;id=value", each id
// "<package>/<id>", or a bare id for that id in every package that has one)
static std::map<std::string, GameMods::Setting> test_settings(const GameMods::Manifest& manifest, const std::string& config)
{
    std::map<std::string, GameMods::SettingInfo> infos = GameMods::SettingsOf(manifest);
    std::map<std::string, GameMods::Setting> values;
    for (const auto& [id, info] : infos)
    {
        values[id] = info.value;
    }
    for (const GameMods::FeatureInfo& f : manifest.features)
    {
        values[f.id].on = false;
    }
    std::set<std::string> specified;
    std::stringstream all(config);
    std::string item;
    while (std::getline(all, item, ';'))
    {
        size_t equals = item.find('=');
        if (equals == std::string::npos)
        {
            continue;
        }
        std::string id = item.substr(0, equals), text = item.substr(equals + 1);
        std::vector<std::string> targets;
        for (const auto& [qualified, info] : infos)
        {
            std::string package, bare;
            if (qualified == id || (GameMods::SplitId(qualified, package, bare) && bare == id))
            {
                targets.push_back(qualified);
            }
        }
        if (targets.empty())
        {
            log_message(CoreDebugMessageType::Warning, "N64TEST_CONFIG: no package has a setting " + id);
            if (l_TestLog.is_open())
            {
                l_TestLog << "ERROR no package has a setting " << id << '\n';
                l_TestLog.flush();
            }
            continue;
        }
        for (const std::string& target : targets)
        {
            const GameMods::SettingInfo& info = infos.at(target);
            GameMods::Setting value = info.value;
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
            values[target] = GameMods::CheckedSetting(info, value);
            specified.insert(target);
        }
    }
    // Tests start with every feature off. Include parents of requested features unless explicitly disabled.
    std::map<std::string, std::string> parents;
    for (const auto& f : manifest.features)
        if (!f.parent.empty())
            parents.emplace(f.id, f.parent);
    for (auto id : specified)
        while (values.at(id).on && parents.count(id))
        {
            id = parents.at(id);
            if (!specified.count(id))
                values.at(id).on = true;
        }
    return values;
}

// Test mode's save memory (the cartridge's EEPROM, SRAM and FlashRAM, and the Controller Paks: see
// M64CMD_SAVE_MEMORY): it starts blank, whatever the save files hold, and each test state has its own, in a file
// next to it (<state>.save), since save states don't hold it. So a test plays the same with any RMG's save files.
static const char TEST_SAVE_MAGIC[8] = {'N', '6', '4', 'S', 'A', 'V', 'E', '1'};

static void test_format_saves(void)
{
    m64p::Core.DoCommand(M64CMD_SAVE_MEMORY, M64SAVE_FORMAT, nullptr);
}

static bool test_write_saves(const std::string& path)
{
    m64p_save_memory memory{};
    if (m64p::Core.DoCommand(M64CMD_SAVE_MEMORY, M64SAVE_GET, &memory) != M64ERR_SUCCESS)
        return false;
    std::ofstream out(std::filesystem::u8path(path), std::ios::binary | std::ios::trunc);
    out.write(TEST_SAVE_MAGIC, sizeof(TEST_SAVE_MAGIC));
    for (int k = 0; k < M64SAVE_COUNT; k++)
    {
        uint32_t size = memory.size[k];
        out.write(reinterpret_cast<const char*>(&size), sizeof(size));
        out.write(reinterpret_cast<const char*>(memory.data[k]), size);
    }
    return static_cast<bool>(out);
}

// (a state without one, or one that doesn't fit this game's save memory: blank)
static void test_read_saves(const std::string& path)
{
    m64p_save_memory memory{};
    if (m64p::Core.DoCommand(M64CMD_SAVE_MEMORY, M64SAVE_GET, &memory) != M64ERR_SUCCESS)
        return;
    std::ifstream in(std::filesystem::u8path(path), std::ios::binary);
    char magic[sizeof(TEST_SAVE_MAGIC)] = {};
    bool ok = in && in.read(magic, sizeof(magic)) && std::equal(magic, magic + sizeof(magic), TEST_SAVE_MAGIC);
    std::vector<std::vector<char>> data(M64SAVE_COUNT);
    for (int k = 0; ok && k < M64SAVE_COUNT; k++)
    {
        uint32_t size = 0;
        ok = in.read(reinterpret_cast<char*>(&size), sizeof(size)) && size == memory.size[k];
        data[k].resize(size);
        ok = ok && in.read(data[k].data(), size);
    }
    if (!ok)
    {
        test_format_saves();
        return;
    }
    for (int k = 0; k < M64SAVE_COUNT; k++)
        std::copy(data[k].begin(), data[k].end(), memory.data[k]);
}

static bool test_load_state(const char* path)
{
    if (m64p::Core.DoCommand(M64CMD_STATE_LOAD, 0, const_cast<char*>(path)) != M64ERR_SUCCESS)
        return false;
    test_read_saves(std::string(path) + ".save");
    return true;
}

static bool test_save_state(const char* path)
{
    if (m64p::Core.DoCommand(M64CMD_STATE_SAVE, 1, const_cast<char*>(path)) != M64ERR_SUCCESS)
        return false;
    return test_write_saves(std::string(path) + ".save");
}

static void test_screenshot(void)
{
    m64p::Core.DoCommand(M64CMD_TAKE_NEXT_SCREENSHOT, 0, nullptr);
}

static std::string test_newest_screenshot(void)
{
    // (by name: RMG numbers them, and a file's time isn't final while it's being written)
    std::filesystem::path newest;
    std::error_code error;
    for (const auto& entry : std::filesystem::directory_iterator(CoreGetScreenshotDirectory(), error))
    {
        if (entry.path().extension() != ".png")
        {
            continue;
        }
        if (newest.empty() || entry.path().filename() > newest.filename())
        {
            newest = entry.path();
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
    if (l_TestServe.empty())
    {
        m64p::Core.DoCommand(M64CMD_STOP, 0, nullptr);
        return;
    }
    // (serving: the game goes on, slowed, while RMG waits for the next tests)
    l_TestIdle      = true;
    l_TestIdleSince = std::chrono::steady_clock::now();
    test_speed_limiter(true);
}

static std::mutex l_TestMutex;
static std::string l_TestName;

CORE_EXPORT std::string CoreGameModsTestName()
{
    std::lock_guard lock(l_TestMutex);
    return l_TestName;
}

static void test_log(const char* line)
{
    // The test runner's START and completion records delimit the test even
    // when a new save state resets the emulated frame counter.
    const std::string_view record(line);
    if (record.starts_with("START ") || record.starts_with("PASS ") ||
        record.starts_with("FAIL ") || record.starts_with("ABORT ") || record == "DONE")
    {
        std::lock_guard lock(l_TestMutex);
        l_TestName = record.starts_with("START ") ? record.substr(6) : std::string_view{};
    }

    if (l_TestLog.is_open())
    {
        l_TestLog << line << '\n';
        l_TestLog.flush();
    }
}

static bool test_exists(const char* path)
{
    std::error_code error;
    return std::filesystem::is_regular_file(std::filesystem::u8path(path), error);
}

static void test_restart(const char* names, const char* config)
{
    l_TestRestart       = true;
    l_TestRestartNames  = names;
    l_TestRestartConfig = config;
}

static void test_reset(void)
{
    // (the save memory starts from nothing too: see mods_reset)
    m64p::Core.DoCommand(M64CMD_RESET, 1, nullptr);
}

static uint64_t new_seed(void)
{
    std::random_device device;
    return (static_cast<uint64_t>(device()) << 32) ^ device();
}

// the scripts' random seed in test mode: N64TEST_SEED, else a fixed one, so the tests' random numbers are the same
// every time
static uint64_t test_seed(void)
{
    std::string text = environment("N64TEST_SEED");
    return text.empty() ? 0x5EED5EED5EED5EEDull : std::strtoull(text.c_str(), nullptr, 0);
}

// the game's mods for tests: the package read from its folder again, with its tests and these settings
static bool make_test_game(const std::string& names, const std::string& config, GameMods::Game& game)
{
    GameMods::Package package;
    std::vector<l_Package> running;
    std::vector<std::string> testModules, warnings;
    std::string error;
    bool found = false;
    game = GameMods::Game();
    if (!load_packages(l_TestHeader, l_TestRomSettings, package, found, &running))
    {
        test_log("ERROR the packages can't be loaded (RMG's log has why)");
        return false;
    }
    if (!add_test_modules(running, package, testModules))
    {
        test_log("ERROR the packages' tests can't be loaded (RMG's log has why)");
        return false;
    }
    package.settings = test_settings(merged_manifest(running), config);
    if (!GameMods::GameOfPackage(package, {}, game, error, &warnings))
    {
        test_log(("ERROR " + error).c_str());
        game = GameMods::Game();
        return false;
    }
    for (const std::string& warning : warnings)
    {
        test_log(("ERROR " + warning).c_str());
    }
    game.test        = true;
    game.testModules = testModules;
    game.features.insert(game.features.end(), testModules.begin(), testModules.end());
    game.testNames     = names;
    game.testArg       = l_TestArg;
    game.testConfig    = config;
    game.profileFrames = static_cast<uint32_t>(std::strtoul(environment("N64TEST_PROFILE").c_str(), nullptr, 10));
    game.romName = l_TestHeader.Name.substr(0, l_TestHeader.Name.find_last_not_of(' ') + 1);
    game.romMd5  = l_TestRomSettings.MD5;
    game.seed    = test_seed();
    game.netplay = false;
    game.host    = true;
    return true;
}

// (test mode, once a frame) the heartbeat, the restarts the scripts asked for, and serving's commands
static void test_frame(void)
{
    ++l_TestFrames;
    const auto now = std::chrono::steady_clock::now();
    if (!l_TestHeartbeat.empty() && now - l_TestBeat >= std::chrono::milliseconds(200))
    {
        l_TestBeat = now;
        std::ofstream beat(l_TestHeartbeat, std::ios::trunc);
        beat << l_TestFrames << (l_TestIdle ? " idle" : " running") << '\n';
    }

    if (l_TestIdle)
    {
        std::error_code error;
        const std::filesystem::path command = l_TestServe / "command";
        if (std::filesystem::is_regular_file(command, error))
        {
            std::ifstream in(command);
            std::string line, names, config, log;
            bool quit = false;
            while (std::getline(in, line))
            {
                if (!line.empty() && line.back() == '\r')
                {
                    line.pop_back();
                }
                size_t equals = line.find('=');
                std::string key = line.substr(0, equals), value = equals == std::string::npos ? "" : line.substr(equals + 1);
                if (key == "names") names = value;
                else if (key == "config") config = value;
                else if (key == "arg") l_TestArg = value;
                else if (key == "log") log = value;
                else if (key == "quit") quit = true;
            }
            in.close();
            std::filesystem::remove(command, error);
            if (quit)
            {
                m64p::Core.DoCommand(M64CMD_STOP, 0, nullptr);
                return;
            }
            if (!log.empty())
            {
                l_TestLog.close();
                l_TestLog.open(std::filesystem::u8path(log), std::ios::trunc);
            }
            l_TestIdle = false;
            test_restart(names.c_str(), config.c_str());
        }
        else
        {
            std::string minutes = environment("N64TEST_SERVE_MINUTES");
            int limit = minutes.empty() ? 30 : std::atoi(minutes.c_str());
            if (now - l_TestIdleSince >= std::chrono::minutes(limit))
            {
                m64p::Core.DoCommand(M64CMD_STOP, 0, nullptr);
            }
            // (waiting: a frame every 100 ms, which still sees a command at once and keeps the heartbeat going)
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            return;
        }
    }

    if (l_TestRestart)
    {
        l_TestRestart = false;
        GameMods::Game game;
        if (make_test_game(l_TestRestartNames, l_TestRestartConfig, game))
        {
            l_Game = game;
            GameMods::Restart(l_Game);
        }
        else
        {
            // (the old scripts stop all the same)
            GameMods::Game none;
            none.test = true;
            GameMods::Restart(none);
        }
        if (!GameMods::Running())
        {
            test_log("ABORT the scripts didn't start (an ERROR line, or RMG's log, has why)");
            test_stop();
        }
    }
    else if (!GameMods::Running())
    {
        // (the scripts stopped with an error: the tests' driver too)
        test_log("ABORT the scripts stopped");
        test_stop();
    }
}

static void message(int level, const char* text)
{
    if (level == static_cast<int>(CoreDebugMessageType::Status))
        CoreDebugCallback(const_cast<char*>("[MOD]   "), level, text);
    else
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

// a server's name for the log
static std::string server_label(const std::string& name)
{
    return name.empty() ? "the server" : "the server " + name;
}

// connects to the game's servers or disconnects, as needed: while the mods run, for each server the game has (with an
// address), outside netplay or as the speaker, and not in test mode
static void update_server(void)
{
    const bool want = l_ModsStarted && GameMods::Running() && !l_Game.test && (!l_Game.netplay || l_Speaker);
    if (want == l_ServerWanted)
    {
        return;
    }
    l_ServerWanted = want;
    if (want)
    {
        std::map<std::string, std::string> urls;
        if (!l_Game.server.empty())
        {
            urls[""] = l_Game.server;
        }
        for (const auto& [name, url] : l_Game.servers)
        {
            if (!url.empty())
            {
                urls[name] = url;
            }
        }
        std::map<std::string, int> generations;
        {
            std::lock_guard<std::mutex> lock(l_ServerMutex);
            l_Servers.clear();
            for (const auto& [name, url] : urls)
            {
                ServerConnection& c = l_Servers[name];
                c.url        = url;
                c.generation = generations[name] = ++l_ServerGeneration;
            }
        }
        for (const auto& [name, url] : urls)
        {
            log_message(CoreDebugMessageType::Info, "connecting to " + url + (name.empty() ? "" : " (" + name + ")") +
                        (l_Game.netplay ? " (for everyone in the netplay session)" : ""));
            if (l_Server.connect != nullptr)
            {
                l_Server.connect(url, generations[name]);
            }
            else
            {
                log_message(CoreDebugMessageType::Warning, "this RMG can't connect to servers");
                break;
            }
        }
    }
    else
    {
        std::vector<std::pair<std::string, int>> closing;
        {
            std::lock_guard<std::mutex> lock(l_ServerMutex);
            for (const auto& [name, c] : l_Servers)
            {
                closing.emplace_back(c.url, c.generation);
            }
            l_Servers.clear();
        }
        for (const auto& [url, generation] : closing)
        {
            if (l_Game.netplay && l_ModsStarted && GameMods::Running())
            {
                log_message(CoreDebugMessageType::Info, "another machine talks to " + url + " now");
            }
            if (l_Server.disconnect != nullptr)
            {
                l_Server.disconnect(generation);
            }
        }
    }
}

// the generation of a server's connection (0: none)
static int server_generation(const std::string& name)
{
    std::lock_guard<std::mutex> lock(l_ServerMutex);
    auto c = l_Servers.find(name);
    return c == l_Servers.end() ? 0 : c->second.generation;
}

static void server_send(const std::string& server, const char* text, uint32_t size)
{
    const int generation = l_ServerWanted ? server_generation(server) : 0;
    if (generation != 0 && l_Server.send != nullptr)
    {
        l_Server.send(generation, std::string(text, size));
    }
}

// the core's M64CMD_CAPTURE_NEXT_SCREEN callback (on the video plugin's render thread): the frame goes to the server
// with each screenshot waiting for it
static void screen_captured(const unsigned char* rgb, int width, int height)
{
    std::vector<PendingScreenshot> pending;
    {
        std::lock_guard<std::mutex> lock(l_ScreenshotMutex);
        pending.swap(l_ScreenshotsPending);
    }
    if (pending.empty() || l_Server.sendScreenshot == nullptr)
    {
        return;
    }
    const std::string pixels(reinterpret_cast<const char*>(rgb), static_cast<size_t>(width) * height * 3);
    for (const PendingScreenshot& p : pending)
    {
        l_Server.sendScreenshot(p.generation, p.text, p.maxWidth, width, height, pixels);
    }
}

static void server_screenshot(const std::string& server, const char* text, uint32_t size, int maxWidth)
{
    const int generation = l_ServerWanted ? server_generation(server) : 0;
    if (generation == 0 || l_Server.sendScreenshot == nullptr)
    {
        return;
    }
    bool first;
    {
        std::lock_guard<std::mutex> lock(l_ScreenshotMutex);
        first = l_ScreenshotsPending.empty();
        l_ScreenshotsPending.push_back({generation, std::string(text, size), maxWidth});
    }
    if (first)
    {
        m64p::Core.DoCommand(M64CMD_CAPTURE_NEXT_SCREEN, 0, reinterpret_cast<void*>(screen_captured));
    }
}

// the screenshots still waiting are dropped (the game stopped, or the scripts did)
static void drop_screenshots(void)
{
    {
        std::lock_guard<std::mutex> lock(l_ScreenshotMutex);
        if (l_ScreenshotsPending.empty())
        {
            return;
        }
        l_ScreenshotsPending.clear();
    }
    m64p::Core.DoCommand(M64CMD_CAPTURE_NEXT_SCREEN, 0, nullptr);
}

// what the server sent since the last frame: outside netplay the scripts get it now; during netplay the speaker
// passes it on, and every machine's scripts get it at the same frame (NetplayMessage)
static void receive_from_server(void)
{
    std::vector<std::pair<std::string, std::deque<std::string>>> received;
    {
        std::lock_guard<std::mutex> lock(l_ServerMutex);
        for (auto& [name, c] : l_Servers)
        {
            if (!c.inbox.empty())
            {
                received.emplace_back(name, std::move(c.inbox));
                c.inbox.clear();
            }
        }
    }
    for (const auto& [name, messages] : received)
    {
        for (const std::string& text : messages)
        {
            if (!l_Game.netplay)
            {
                GameMods::ServerMessage(name, text.data(), static_cast<uint32_t>(text.size()));
                continue;
            }
            const std::string passed = GameMods::NetplayServerMessage(name, text);
            if (l_Speaker && (l_ExecutionNetplaySendMessage == nullptr ||
                              !l_ExecutionNetplaySendMessage(passed.data(), static_cast<uint32_t>(passed.size()))))
            {
                log_message(CoreDebugMessageType::Warning, "netplay: a message from " + server_label(name) +
                            " couldn't be passed on to the other players (" + std::to_string(text.size()) + " bytes)");
            }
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
    emulator.serverScreenshot = server_screenshot;
    if (l_Game.test)
    {
        // (before the game reads its saves: it starts from nothing)
        test_format_saves();
        emulator.test.loadState        = test_load_state;
        emulator.test.saveState        = test_save_state;
        emulator.test.screenshot       = test_screenshot;
        emulator.test.newestScreenshot = test_newest_screenshot;
        emulator.test.speedLimiter     = test_speed_limiter;
        emulator.test.stop             = test_stop;
        emulator.test.log              = test_log;
        emulator.test.exists           = test_exists;
        emulator.test.restart          = test_restart;
        emulator.test.reset            = test_reset;
    }
    GameMods::Start(emulator, l_Game);
    l_ModsStarted = true;
    update_server();
}

static void mods_stop(void)
{
    l_ModsStarted = false;
    drop_screenshots();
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
    if (l_Game.test)
    {
        test_frame();
    }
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
    // (test mode: a hard reset boots from nothing, the save memory too. Blanked here, as the reset happens: the core
    // resets at its next interrupt, and until then the game can still write its saves, as Mario Golf does after a shot)
    if (hard != 0 && l_Game.test)
        test_format_saves();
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

    // in netplay, everyone runs the host's packages (from memory) with the host's settings, whatever their own
    // Game Mods folders have, and their own settings where they're each player's own; else this computer's packages
    // and settings
    GameMods::Package package;
    GameMods::Manifest manifest;
    std::map<std::string, GameMods::Setting> local;
    std::string error;
    bool found = false;
    std::vector<l_Package> running;
    const bool test = !netplay && std::getenv("N64TEST") != nullptr;
    if (test)
    {
        // (test mode: the tests' own settings, and the packages read again whenever the scripts start over)
        l_TestHeader      = header;
        l_TestRomSettings = settings;
        l_TestArg         = environment("N64TEST_ARG");
        l_TestRestart     = false;
        l_TestIdle        = false;
        l_TestFrames      = 0;
        std::string serve = environment("N64TEST_SERVE");
        std::string beat  = environment("N64TEST_HEARTBEAT");
        l_TestServe       = serve.empty() ? std::filesystem::path() : std::filesystem::u8path(serve);
        l_TestHeartbeat   = beat.empty() ? std::filesystem::path() : std::filesystem::u8path(beat);
        std::string log   = environment("N64TEST_LOG");
        l_TestLog.close();
        l_TestLog.open(std::filesystem::u8path(log.empty() ? "test.log" : log), std::ios::trunc);
        if (!make_test_game(environment("N64TEST"), environment("N64TEST_CONFIG"), l_Game))
        {
            l_Game = GameMods::Game();
            return;
        }
        log_message(CoreDebugMessageType::Info, "test mode: " + std::to_string(l_Game.testModules.size()) + " test modules");
    }
    else if (netplay)
    {
        if (l_NetplayPackage.empty())
        {
            return;
        }
        if (!GameMods::ReadPackage(l_NetplayPackage.data(), l_NetplayPackage.size(), package, error) ||
            !GameMods::ManifestOfPackage(package, manifest, error))
        {
            log_message(CoreDebugMessageType::Error, "the host's packages: " + error);
            return;
        }
        local = read_settings(manifest, false);
    }
    else if (!load_packages(header, settings, package, found, &running))
    {
        return;
    }
    else
    {
        manifest = merged_manifest(running);
        package.settings = read_settings(manifest, false);
    }
    if (!test)
    {
        std::vector<std::string> warnings;
        if (!GameMods::GameOfPackage(package, local, l_Game, error, &warnings))
        {
            log_message(CoreDebugMessageType::Error, (netplay ? "the host's packages: " : "") + error);
            l_Game = GameMods::Game();
            return;
        }
        for (const std::string& warning : warnings)
        {
            log_message(CoreDebugMessageType::Error, warning);
        }
        if (netplay)
        {
            log_message(CoreDebugMessageType::Info, "the host's " + l_Game.package);
        }
    }
    if (l_Game.features.empty())
    {
        l_Game = GameMods::Game();
        return;
    }
    if (!test)
    {
        l_Game.romName = header.Name.substr(0, header.Name.find_last_not_of(' ') + 1);
        l_Game.romMd5  = settings.MD5;
        l_Game.seed    = netplay ? l_NetplaySeed : new_seed();
        l_Game.netplay = netplay;
        l_Game.host    = !netplay || l_NetplayHost;
    }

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
    bool found = false;
    std::vector<l_Package> running;
    if (!load_packages(header, settings, files, found, &running))
    {
        return !found;
    }
    // (with the host's settings: the others are each player's own)
    files.settings = read_settings(merged_manifest(running), true);
    package = GameMods::WritePackage(files);
    return true;
}

CORE_EXPORT bool CoreGetGameModsManifest(const CoreRomHeader& header, const CoreRomSettings& settings,
                                         GameMods::Manifest& manifest, std::vector<std::string>* problems)
{
    // (the packages' files are read too, so a package that can't be run isn't shown)
    GameMods::Package files;
    bool found = false;
    std::vector<std::string> why;
    std::vector<l_Package> running;
    if (problems != nullptr)
    {
        problems->clear();
    }
    const bool ok = load_packages(header, settings, files, found, &running, &why);
    if (problems != nullptr)
    {
        *problems = why;
    }
    if (ok)
    {
        manifest = merged_manifest(running);
        return true;
    }
    if (!why.empty() && problems != nullptr)
    {
        // (none runs: the game's packages, as they are, to say why)
        const std::string name = header.Name.substr(0, header.Name.find_last_not_of(' ') + 1);
        char crc[32];
        std::snprintf(crc, sizeof(crc), "%08X-%08X", header.CRC1, header.CRC2);
        std::vector<l_Package> matching;
        for (const l_Package& p : find_packages())
        {
            if (GameMods::ManifestMatches(p.Manifest, settings.MD5, crc, name))
            {
                matching.push_back(p);
            }
        }
        manifest = merged_manifest(matching);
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
    bool ok = true;
    for (const auto& [qualified, info] : GameMods::SettingsOf(manifest))
    {
        auto it = values.find(qualified);
        std::string package, id;
        if (it == values.end() || !GameMods::SplitId(qualified, package, id))
        {
            continue;
        }
        const std::string section = settings_section(package);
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
    std::string error;
    if (!GameMods::ReadPackage(package.data(), package.size(), files, error) ||
        !GameMods::ManifestOfPackage(files, manifest, error))
    {
        return false;
    }
    // (the manifests' defaults, with the host's settings over them)
    values.clear();
    for (const auto& [id, info] : GameMods::SettingsOf(manifest))
    {
        auto setting = files.settings.find(id);
        values[id] = setting != files.settings.end() ? GameMods::CheckedSetting(info, setting->second) : info.value;
    }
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
    for (auto& [name, c] : l_Servers)
    {
        if (c.generation == generation)
        {
            c.inbox.push_back(text);
            return;
        }
    }
}

CORE_EXPORT void CoreGameModsServerStatus(int generation, bool connected, const std::string& why)
{
    bool was;
    std::string label;
    {
        std::lock_guard<std::mutex> lock(l_ServerMutex);
        auto c = std::find_if(l_Servers.begin(), l_Servers.end(),
                              [generation](const auto& s) { return s.second.generation == generation; });
        if (c == l_Servers.end())
        {
            return;
        }
        label = server_label(c->first);
        was = c->second.connected;
        c->second.connected = connected;
        // (a connection that keeps failing is logged once, until it works)
        if (!connected && !was && c->second.failReported)
        {
            return;
        }
        c->second.failReported = !connected;
    }
    if (connected)
    {
        log_message(CoreDebugMessageType::Info, "connected to " + label);
    }
    else
    {
        log_message(CoreDebugMessageType::Warning, (was ? "the connection to " + label + " closed" : "can't connect to " + label) +
                    " (" + why + "): trying again every 5 seconds");
    }
}

CORE_EXPORT std::filesystem::path CoreGetN64GameModsDirectory(void)
{
    return CoreGetUserDataDirectory() / "N64GameMods";
}

CORE_EXPORT std::filesystem::path CoreGetUserGameModsDirectory(void)
{
    return CoreGetUserDataDirectory() / "UserGameMods";
}

CORE_EXPORT std::string CoreGetN64GameModsVersion(void)
{
    const std::filesystem::path folder = CoreGetN64GameModsDirectory();
    GameMods::RecoverMods(folder);
    GameMods::ModsInfo info;
    std::string error;
    return GameMods::ReadModsInfo(folder, info, error) ? info.version : std::string();
}

CORE_EXPORT bool CoreInstallGameModsZip(const std::filesystem::path& zip, std::string& version, std::string& error)
{
    const std::filesystem::path target = CoreGetN64GameModsDirectory();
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

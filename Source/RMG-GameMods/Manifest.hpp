/*
 * RMG-GameMods - a package's manifest.lua: what the package is, which games it's for, its features and its settings.
 *
 * A package is a folder with a manifest.lua, its Lua modules (name.lua; init.lua is its main module, which
 * require("<the folder's name>") loads, also from the packages that require this one) and an assets folder (files
 * its scripts read with asset(name), and another package's as asset("<its folder's name>/<name>")). The manifest only returns a table of plain data; it's read in an empty Lua state, without any
 * library, and none of the package's scripts run then:
 *
 *   return {
 *     name = "Mario Golf",                      -- The package's name (what other packages require)
 *     api = 2,                                  -- The Game Mods API it needs (see GAME_MODS_API)
 *     games = {                                 -- The games it's for (none: a library, for packages that
 *                                               -- require it), by any of:
 *       {md5 = "903E6929666531D72D05D1E4C522E305"}, -- the ROM's MD5
 *       {crc = "0123ABCD-4567EF89"},                -- the ROM header's CRC1-CRC2
 *       {name = "MarioGolf64"},                     -- the ROM header's name (every build of a game)
 *     },
 *     requires = {"Mario Party"},               -- Packages whose modules these scripts require (optional)
 *     features = {                              -- In order: their hooks run in this order where two share an address
 *       {id = "auto_swing",                     -- Its module (auto_swing.lua), and its config.<id> (on or off)
 *        name = "Auto Swing", description = "...", on = false, -- (on: whether it's on by default)
 *        settings = {...}},                     -- Its own settings (optional)
 *     },
 *     settings = {...},                         -- The package's settings that aren't a feature's (optional)
 *     server = "bingo_url",                     -- The text setting with the address of the server the scripts talk
 *                                               -- to (a WebSocket URL: wss:// or https://, ws:// or http://; see
 *                                               -- server.send; optional; a feature's setting: only while the
 *                                               -- feature is on)
 *     sections = {                              -- How the settings window shows them: a tab each (optional; without
 *                                               -- sections, the features in order, then the package's settings)
 *       {name = "Mini-games", description = "...", -- (description: optional)
 *        items = {"auto_swing", "bingo_url"}},  -- Ids of features and of the package's settings (a group needs an id
 *     },                                        -- to be placed), in the order shown. Each is in one section.
 *   }
 *
 * A setting: {id = "ratio", name = "...", description = "...", type = ..., default = ..., host = true}, where id is
 * its config.<id>, and type is one of
 *   "toggle"  (on or off: true or false)
 *   "number"  (min, max, and optionally step, and integer = true for a whole number, or percent = true for a fraction
 *              shown as a percentage: 0.25 as 25%)
 *   "text"
 *   "choice"  (one of options = {"a", "b", ...}: the text)
 *   "choices" (several of options: a list of texts; options can also be under headings:
 *              options = {{name = "4-player", options = {"a", "b"}}, {name = "1 vs 3", options = {...}}})
 *   "group"   (settings = {...} shown together, with a name; no value of its own; an id only to place it in a section)
 * host (true by default): in netplay, everyone gets the host's value (it changes the game); false: each player's own
 * (like whether to save a state before each turn). The server's address is the host's, like what depends on it.
 *
 * The Game Mods API (GAME_MODS_API) is one number, for what the scripts can use (the host API, the standard library,
 * the manifest's fields). It only grows: functions are added, never removed or changed, so a package written for an
 * API runs on every RMG with that API or a later one. Whenever packages start using something new, the number goes up.
 * (The one exception: API 2 replaced API 1's saved{...}, saved_of, session{...} and session_of with state{...} and
 * state_of.)
 * RMG skips a package that needs a later API than its own (and says it needs a newer RMG).
 */
#ifndef RMG_GAMEMODS_MANIFEST_HPP
#define RMG_GAMEMODS_MANIFEST_HPP

#include "Runtime.hpp"

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace GameMods
{
// The Game Mods API this RMG has (see above)
constexpr int GAME_MODS_API = 2;

struct SettingInfo
{
    std::string id, name, description;
    std::string type; // "toggle", "number", "text", "choice", "choices" or "group"
    bool host = true;
    Setting value;    // The default (see Setting: Bool, Integer, Number, Text or List)
    double min = 0, max = 0, step = 0;
    bool percent = false; // (a number setting's) shown as a percentage
    std::vector<std::string> options;
    std::vector<std::string> headings; // (a choices setting's) each option's heading (empty: none)
    std::vector<SettingInfo> settings; // (a group's)
};

struct SectionInfo
{
    std::string name, description;
    std::vector<std::string> items; // Ids of features and of the package's settings
};

struct FeatureInfo
{
    std::string id, name, description;
    bool on = false;
    std::vector<SettingInfo> settings;
};

struct GameMatch
{
    std::string md5, crc, name; // (one of them)
};

struct Manifest
{
    std::string name;
    int api = 0; // The Game Mods API it needs
    std::vector<GameMatch> games;
    std::vector<std::string> required; // (the manifest's requires)
    std::vector<FeatureInfo> features;
    std::vector<SettingInfo> settings;
    std::string server; // The id of the text setting with the server's address (empty: none)
    std::vector<SectionInfo> sections;
};

// Reads a manifest.lua; false, with why, if it isn't one
bool ReadManifest(const std::string& text, Manifest& manifest, std::string& error);

// Whether the manifest is for the ROM (md5 and crc in hex, crc as "CRC1-CRC2"; any case)
bool ManifestMatches(const Manifest& manifest, const std::string& md5, const std::string& crc, const std::string& name);

// The features that are on and the settings' values by default (into game.features and game.config)
void DefaultConfig(const Manifest& manifest, Game& game);

// A game's package as one set of bytes: what a netplay host sends everyone, so that every machine runs the host's
// scripts and assets with the host's settings, from memory (whatever a guest has in its own GameMods folder doesn't
// matter)
struct Package
{
    int api = 0;                                // The Game Mods API it needs (its packages' highest)
    std::string manifest;                       // manifest.lua's text
    std::map<std::string, std::string> modules; // As Game::modules (the required packages' and the library's too)
    std::map<std::string, std::string> assets;   // As Game::assets
    std::map<std::string, std::string> packages; // As Game::packages
    std::map<std::string, Setting> settings;    // Settings' values (config.<id>), over the manifest's defaults
};
// (as bytes, the API comes first, so an RMG with an earlier one can tell it needs a newer RMG, whatever follows)
std::vector<uint8_t> WritePackage(const Package& package);
// False, with why, if the bytes aren't a package WritePackage wrote
bool ReadPackage(const uint8_t* data, size_t size, Package& package, std::string& error);
// The settings a manifest has, by id (config.<id>): each feature's switch (a toggle, on by default as the feature is),
// the features' settings and the package's (not the groups, but the settings in them)
std::map<std::string, SettingInfo> SettingsOf(const Manifest& manifest);

// A setting's value as it can be: of the setting's type (else the default), in its range (a whole number for an
// integer one), one of its options (else the default), or some of them (in the manifest's order)
Setting CheckedSetting(const SettingInfo& info, const Setting& value);

// The game's mods from a package: its modules and assets, its manifest's defaults with the package's settings over
// them (those the manifest has, checked), then this computer's own settings (`local`; only those that are each
// player's own, host = false), and the features that are on. False, with why, if the manifest isn't one.
bool GameOfPackage(const Package& package, const std::map<std::string, Setting>& local, Game& game, std::string& error);
} // namespace GameMods

#endif

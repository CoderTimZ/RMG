/*
 * RMG-GameMods - a package's manifest.lua: what the package is, which games it's for, its features and its settings.
 *
 * A package is a folder with a manifest.lua, its Lua modules (name.lua, the module "<the folder's name>.<name>"; init.lua
 * is its main module, which require("<the folder's name>") loads, also from the packages that require this one) and an
 * assets folder (files its scripts read with asset(name), and another package's as asset("<its folder's name>/<name>")).
 * Every package for a game runs (sorted by folder name, the packages each requires before it), and a package's id is
 * its folder's name, unique across the Game Mods folders. The manifest only returns a table of plain data; it's read in an empty Lua state, without any
 * library, and none of the package's scripts run then:
 *
 *   return {
 *     name = "Mario Golf",                      -- The package's name, as shown (its id is its folder's)
 *     api = 3,                                  -- The Game Mods API it needs (see GAME_MODS_API)
 *     games = {                                 -- The games it's for (none: a library, for packages that
 *                                               -- require it), by any of:
 *       {md5 = "903E6929666531D72D05D1E4C522E305"}, -- the ROM's MD5
 *       {crc = "0123ABCD-4567EF89"},                -- the ROM header's CRC1-CRC2
 *       {name = "MarioGolf64"},                     -- the ROM header's name (every build of a game)
 *     },
 *     version = 4,                              -- The package's version (optional, 1 if left out): what other
 *                                               -- packages can rely on in it (its interface) only grows, and each
 *                                               -- time it does, the version goes up
 *     requires = {"mp_lib",                     -- Packages (by folder name) whose modules its scripts require
 *                 {"marioparty3", version = 4}}, -- (optional), each by name, or with the version it needs at least
 *                                               -- (if an older one is there, this package is off and RMG says why)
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
 *     servers = {ai = "ai_url"},                -- More servers, each with a name (letters, digits and _) and the
 *                                               -- text setting with its address, each its own connection (optional;
 *                                               -- server.send(text, name), on_server_message(name, ...)). A name
 *                                               -- is the game's: a second package with the same one doesn't get it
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
 *   "number"  (optionally min and max, each a limit only if it's there; step; integer = true for a whole number, or
 *              percent = true for a fraction shown as a percentage: its min, max, step and default are in percent,
 *              and config.<id> is the fraction: default = 25 is 0.25, and 0% to 100% is min = 0, max = 100. The
 *              default's default is 0, or the limit nearest it)
 *   "text"    (sensitive = true masks the field in the dialog, independently of host and storage)
 *   Within a group, show_if = "earlier_toggle_id" shows a row only while checked.
 *   For an earlier choice, also supply show_values = {"a", "b"}. Hidden values are retained.
 *   "choice"  (one of options = {"a", "b", ...}: the text). Optional labels replace only the displayed
 *             text. Within a group, labels_by = "earlier_choice_id" and variants = {{value = "a",
 *             labels = {"A", "B"}}} can override the labels for a particular selection.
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
 * state_of.) API 3 runs several packages for a game: modules named after their package, config as each package sees it
 * (its own settings over the others') and config_of(package). API 4 adds server.send_screenshot and named servers
 * (the manifest's servers, server.send's and server.send_screenshot's name, on_server_message).
 * API 5 adds sensitive text settings. API 6 adds mem.word_check, mem.reader, mem.column and mem.hex.
 * API 9 adds children = {"child_id", ...} to features. Only roots appear in sections. A disabled
 * ancestor suppresses its descendants without changing saved settings or module load order.
 * API 8 replaces API 7's cross-package routes with local "feature/text_setting" entries in servers.
 * For example, servers = {log = "record/address"} uses address + "/log" only when record is enabled.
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
constexpr int GAME_MODS_API = 9;

struct SettingInfo
{
    std::string id, name, description;
    std::string type; // "toggle", "number", "text", "choice", "choices" or "group"
    bool host = true;
    bool sensitive = false; // Mask a text field in the settings dialog.
    Setting value;    // The default (see Setting: Bool, Integer, Number, Text or List)
    double min = 0, max = 0, step = 0;
    bool percent = false; // (a number setting's) shown as a percentage
    std::vector<std::string> options;
    std::vector<std::string> labels;
    std::string labelsBy;
    std::string showIf;
    std::vector<std::string> showValues;
    std::map<std::string, std::vector<std::string>> variants;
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
    std::vector<std::string> children;
    std::string parent;
};

struct GameMatch
{
    std::string md5, crc, name; // (one of them)
};

struct Manifest
{
    std::string name;
    int api = 0;     // The Game Mods API it needs
    int version = 1; // The package's own version (of what other packages can rely on in it)
    std::vector<GameMatch> games;
    std::vector<std::string> required;              // (the manifest's requires: the packages' folders, in order)
    std::map<std::string, int> requiredVersion;     // (... and the version each needs at least, where it says)
    std::vector<FeatureInfo> features;
    std::vector<SettingInfo> settings;
    std::string server; // The id of the text setting with the server's address (empty: none)
    std::map<std::string, std::string> servers; // The named servers: each one's text setting with its address
    std::vector<SectionInfo> sections;
    // (a merged manifest's: each package's name, by its folder, for the packages with something to show)
    std::map<std::string, std::string> packageNames;
};

// Reads a manifest.lua; false, with why, if it isn't one
bool ReadManifest(const std::string& text, Manifest& manifest, std::string& error);

// Whether the manifest is for the ROM (md5 and crc in hex, crc as "CRC1-CRC2"; any case)
bool ManifestMatches(const Manifest& manifest, const std::string& md5, const std::string& crc, const std::string& name);

// The features that are on and the settings' values by default (into game.features and game.config), for one manifest
// whose modules have no package (by their bare names, as in the runtime's tests)
void DefaultConfig(const Manifest& manifest, Game& game);

// Several packages run for a game. To RMG's settings dialog and its settings file they're one manifest: their
// manifests merged (MergeManifests), with every feature's and setting's id qualified by its package's folder,
// "<folder>/<id>" (QualifiedId; SplitId undoes it). The merged manifest's sections are the packages' tabs, merged by
// name in run order (a package without sections has a tab of its own, named after it), and its name the packages'.
std::string QualifiedId(const std::string& folder, const std::string& id);
// Whether a named server's name is one (the manifest's servers): 1 to 32 letters, digits and _
bool ValidServerName(const std::string& name);
// (false if the id isn't qualified)
bool SplitId(const std::string& qualified, std::string& folder, std::string& id);
Manifest MergeManifests(const std::vector<std::pair<std::string, Manifest>>& packages);

// A game's packages as one set of bytes: what a netplay host sends everyone, so that every machine runs the host's
// scripts and assets with the host's settings, from memory (whatever a guest has in its own Game Mods folders doesn't
// matter)
struct PackageManifest
{
    std::string folder;   // The package's id
    std::string manifest; // Its manifest.lua's text
};
struct Package
{
    int api = 0;                                // The Game Mods API it needs (its packages' highest)
    std::vector<PackageManifest> manifests;     // The packages that run, in run order (requirements first)
    std::map<std::string, std::string> modules; // As Game::modules (the required packages' and the library's too)
    std::map<std::string, std::string> assets;   // As Game::assets
    std::map<std::string, std::string> packages; // As Game::packages
    std::map<std::string, Setting> settings;    // Settings' values, by qualified id, over the manifests' defaults
};
// (as bytes, the API comes first, so an RMG with an earlier one can tell it needs a newer RMG, whatever follows; it's
// at least 3, the first API with several packages)
std::vector<uint8_t> WritePackage(const Package& package);
// False, with why, if the bytes aren't a package WritePackage wrote
bool ReadPackage(const uint8_t* data, size_t size, Package& package, std::string& error);
// The packages' manifests, merged (see MergeManifests); false, with why, if one isn't a manifest
bool ManifestOfPackage(const Package& package, Manifest& merged, std::string& error);
// The settings a manifest has, by id (config.<id>): each feature's switch (a toggle, on by default as the feature is),
// the features' settings and the package's (not the groups, but the settings in them)
std::map<std::string, SettingInfo> SettingsOf(const Manifest& manifest);

// A setting's value as it can be: of the setting's type (else the default), in its range (a whole number for an
// integer one), one of its options (else the default), or some of them (in the manifest's order)
Setting CheckedSetting(const SettingInfo& info, const Setting& value);

// The game's mods from a package: its modules and assets; each package's manifest's defaults with the package's
// settings over them (by qualified id, those the manifests have, checked), then this computer's own settings (`local`,
// by qualified id; only those that are each player's own, host = false); and the features that are on (their modules
// "<folder>.<id>", in run order). One (unnamed) server: a second package whose server is on doesn't talk to its own (an
// error in the log); and a named server is the first package's of that name. False, with why, if a manifest isn't one.
bool GameOfPackage(const Package& package, const std::map<std::string, Setting>& local, Game& game, std::string& error,
                   std::vector<std::string>* warnings = nullptr);
} // namespace GameMods

#endif

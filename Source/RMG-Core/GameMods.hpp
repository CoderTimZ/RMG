/*
 * Rosalie's Mupen GUI - https://github.com/Rosalie241/RMG
 *  Copyright (C) 2020-2026 Rosalie Wanders <rosalie@mailbox.org>
 *
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License version 3.
 *  You should have received a copy of the GNU General Public License
 *  along with this program. If not, see <https://www.gnu.org/licenses/>.
 */
#ifndef CORE_GAMEMODS_HPP
#define CORE_GAMEMODS_HPP

// Game Mods: sandboxed Lua scripts that change a game, the same way on every
// netplay machine (Source/RMG-GameMods runs them). They come in packages: the
// folders with a manifest.lua (RMG-GameMods/Manifest.hpp, which says which
// games a package is for) in the user data folder's N64GameMods (the mods'
// release, which RMG updates) and UserGameMods (everyone else's packages,
// which RMG never changes). A package's id is its folder's name, unique
// across both. N64GameMods/lib is the standard library (its name.lua is the
// module rmg.name). A game's mods run with it when it has a package.

#include "RomHeader.hpp"
#include "RomSettings.hpp"

#include <RMG-GameMods/Manifest.hpp>

#include <cstdint>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

// the game's package from the Game Mods folders (with the packages it requires and the standard library) and its
// host's settings (those everyone gets), as one set of bytes (RMG-GameMods/Manifest.hpp's Package): what a netplay host sends everyone. Empty if
// the game has no package; false if it has one that can't be read (the log says why).
bool CoreGetGameModsPackage(const CoreRomHeader& header, const CoreRomSettings& settings, std::vector<uint8_t>& package);

// the game's packages' manifest (from the Game Mods folders: the packages that run, merged, see
// GameMods::MergeManifests); false if the game has none (or none can be read). problems (if not null): why each of the
// game's packages that's off is off (it needs a newer RMG, a package it requires is missing...). With problems, a game
// whose packages are all off still has a manifest (theirs, to show them with why); without, it has none.
bool CoreGetGameModsManifest(const CoreRomHeader& header, const CoreRomSettings& settings, GameMods::Manifest& manifest,
                             std::vector<std::string>* problems = nullptr);

// whether a netplay host's package can run here; false, with why (it needs a newer RMG, say), if it can't
bool CoreCheckGameModsPackage(const std::vector<uint8_t>& package, std::string& error);

// the folder with the mods' release, which RMG installs and updates (N64GameMods in the user data folder; in a
// portable RMG, its Data folder), and its version (mods.json's: "r<number>" for a release, anything else, like "dev",
// for a build of the mods' repository; empty if there's none)
std::filesystem::path CoreGetN64GameModsDirectory(void);
std::string CoreGetN64GameModsVersion(void);

// the folder with everyone else's packages, which RMG never changes (UserGameMods in the user data folder)
std::filesystem::path CoreGetUserGameModsDirectory(void);

// installs the Game Mods of a release (its N64-Game-Mods.zip) in N64GameMods: unpacked next to it, checked
// (mods.json, the API), then swapped in whole; false, with why, if it can't (the installed ones stay then). version: the
// release's
bool CoreInstallGameModsZip(const std::filesystem::path& zip, std::string& version, std::string& error);

// a package's settings as this computer has them (its section of mupen64plus.cfg, "Game Mods - <name>"; the
// manifest's defaults where it has none), by id: each feature's switch and each setting. They apply from the next
// game on.
std::map<std::string, GameMods::Setting> CoreGetGameModsSettings(const GameMods::Manifest& manifest);
bool CoreSetGameModsSettings(const GameMods::Manifest& manifest, const std::map<std::string, GameMods::Setting>& values);

// a netplay host's package (see CoreGetGameModsPackage): its manifest, and the settings everyone gets (the host's,
// with the manifest's defaults for the others); false if it isn't one
bool CoreReadGameModsPackage(const std::vector<uint8_t>& package, GameMods::Manifest& manifest,
                             std::map<std::string, GameMods::Setting>& values);

// the next netplay games' mods: the host's package (empty: none) and the game's seed. In netplay, every machine runs
// these, from memory, and never its own Game Mods folders'. host: whether this machine is the host (the only one whose
// scripts save save states).
void CoreSetNetplayGameMods(std::vector<uint8_t> package, uint64_t seed, bool host);

// the connections to a game's servers (a package's manifest names the settings with their addresses), which the frontend
// makes: the core asks it to connect (to the URL; generation: this connection's, for what it passes back),
// disconnect (that connection) or send a text message on it, on the emulation thread. Outside netplay the core connects
// when a game whose package has a server starts; during netplay only the speaker does (see NETPLAY_FRAME_SPEAKER).
// Not in test mode.
struct CoreGameModsServer
{
    // (a game can have several servers, each its own connection, which its generation names: connect opens one,
    // disconnect closes it, send sends on it; generations are never used twice)
    void (*connect)(const std::string& url, int generation) = nullptr;
    void (*disconnect)(int generation) = nullptr;
    void (*send)(int generation, const std::string& text) = nullptr;
    // a screenshot for the server (server.send_screenshot): the scripts' text, the frame (width x height pixels of
    // 24-bit RGB, rows from the bottom up, as the core reads the screen) and the width the scripts want it at (0: as
    // it is). Called on the video plugin's render thread, so it copies what it keeps.
    void (*sendScreenshot)(int generation, const std::string& text, int maxWidth, int width, int height,
                           const std::string& rgb) = nullptr;
};
void CoreSetGameModsServer(const CoreGameModsServer& server);
// from the frontend, on any thread: a text message the server sent, or the connection opened (connected) or closed
// or failed (why), for the connection of that generation (else it's ignored)
void CoreGameModsServerReceived(int generation, const std::string& text);
void CoreGameModsServerStatus(int generation, bool connected, const std::string& why);

// Current Game Mods test, or empty between tests. Safe on the render thread.
std::string CoreGameModsTestName();

#ifdef CORE_INTERNAL
// called on the emulation thread right before a game starts: the core gets
// the Game Mods' callbacks, and starts them with the game
void CoreGameModsGameStarting(bool netplay);

// called on the emulation thread after the game ended
void CoreGameModsGameEnded(void);
#endif // CORE_INTERNAL

#endif // CORE_GAMEMODS_HPP

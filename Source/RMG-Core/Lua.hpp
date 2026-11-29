/*
 * Rosalie's Mupen GUI - https://github.com/Rosalie241/RMG
 *  Copyright (C) 2020-2026 Rosalie Wanders <rosalie@mailbox.org>
 *
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License version 3.
 *  You should have received a copy of the GNU General Public License
 *  along with this program. If not, see <https://www.gnu.org/licenses/>.
 */
#ifndef CORE_LUA_HPP
#define CORE_LUA_HPP

// Lua scripts written for BizHawk's Lua API (the part of it N64 scripts use,
// such as Archipelago's connector scripts), run on the emulation thread once
// per frame while a game runs, and about 60 times a second while it's paused.
// They don't run during the new netplay. A script that's on starts with every
// game, until it's stopped or removed.

#include <filesystem>
#include <functional>
#include <string>
#include <vector>

enum class CoreLuaScriptState
{
    Waiting = 0, // on, starts with the next game (no game runs, or it's a netplay game)
    Running,
    Stopped,     // off, or it finished
    Error,       // it stopped with an error (it starts again with the next game)
};

struct CoreLuaScriptInfo
{
    int Id = 0;
    std::filesystem::path Path;
    CoreLuaScriptState State = CoreLuaScriptState::Stopped;
};

// sets the functions that get a script's output (print, console.log and its
// errors; a form feed, "\f", when console.clear() clears it), its state changes (with the
// error, when it's Error), and the messages it shows with gui.addmessage, text,
// drawText and pixelText; they're called on the emulation thread while a game runs
void CoreLuaSetCallbacks(std::function<void(int, std::string)> outputCallback,
                         std::function<void(int, CoreLuaScriptState, std::string)> stateCallback,
                         std::function<void(std::string)> messageCallback);

// adds a script, which starts right away (when a game runs) or with the next game
// when start is true, and returns its id
int CoreLuaAddScript(std::filesystem::path path, bool start);

// stops and removes a script
void CoreLuaRemoveScript(int id);

// turns a script on, (re)starting it at the next frame when a game runs
void CoreLuaStartScript(int id);

// turns a script off, stopping it at the next frame when a game runs
void CoreLuaStopScript(int id);

// returns the scripts
std::vector<CoreLuaScriptInfo> CoreLuaGetScripts(void);

#ifdef CORE_INTERNAL
// called on the emulation thread right before a game starts
void CoreLuaGameStarting(bool netplay);

// called on the emulation thread after the game ended
void CoreLuaGameEnded(void);

// called when the core loaded (or saved) a savestate, for event.onloadstate
// (onsavestate) at the next frame
void CoreLuaStateEvent(bool loaded);
#endif // CORE_INTERNAL

#endif // CORE_LUA_HPP

/*
 * Rosalie's Mupen GUI - https://github.com/Rosalie241/RMG
 *  Copyright (C) 2020-2026 Rosalie Wanders <rosalie@mailbox.org>
 *
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License version 3.
 *  You should have received a copy of the GNU General Public License
 *  along with this program. If not, see <https://www.gnu.org/licenses/>.
 */
#ifndef CORE_LUASOCKET_HPP
#define CORE_LUASOCKET_HPP

struct lua_State;

// opens RMG's "socket" module (the package.preload function for it): the part of
// LuaSocket's TCP API that scripts like Archipelago's connectors use. It returns a
// table with both LuaSocket's helper functions (bind, connect, gettime, ...) and
// its core module as .socket (socket.socket.tcp4(), as Archipelago's socket.lua has it)
int CoreLuaOpenSocket(lua_State* L);

#endif // CORE_LUASOCKET_HPP

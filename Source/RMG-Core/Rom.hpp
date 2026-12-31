/*
 * Rosalie's Mupen GUI - https://github.com/Rosalie241/RMG
 *  Copyright (C) 2020-2026 Rosalie Wanders <rosalie@mailbox.org>
 *
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License version 3.
 *  You should have received a copy of the GNU General Public License
 *  along with this program. If not, see <https://www.gnu.org/licenses/>.
 */
#ifndef CORE_ROM_HPP
#define CORE_ROM_HPP

#include <filesystem>
#include <cstdint>
#include <vector>

enum class CoreRomType
{
    Cartridge = 0,
    Disk      = 1
};

// opens the given file as ROM
bool CoreOpenRom(const std::filesystem::path& file);

// (the new netplay) a cartridge ROM that's only in memory, as the core opens
// it: from now on CoreOpenRom opens it when it's given this name instead of
// a file (nothing is read or written); an empty name lets go of it
void CoreSetMemoryRom(std::filesystem::path name, std::vector<uint8_t> data);

// returns whether core has a ROM opened
bool CoreHasRomOpen(void);

// attempts to retrieve the ROM type
bool CoreGetRomType(CoreRomType& type);

// attempts to retrieve ROM path
bool CoreGetRomPath(std::filesystem::path& path);

// closes ROM
bool CoreCloseRom(void);

#endif // CORE_ROM_HPP
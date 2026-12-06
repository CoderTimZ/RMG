/*
 * Rosalie's Mupen GUI - https://github.com/Rosalie241/RMG
 *  Copyright (C) 2020-2026 Rosalie Wanders <rosalie@mailbox.org>
 *
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License version 3.
 *  You should have received a copy of the GNU General Public License
 *  along with this program. If not, see <https://www.gnu.org/licenses/>.
 */
#ifndef RMG_NETPLAY_NEW_MD5_HPP
#define RMG_NETPLAY_NEW_MD5_HPP

#include <cstddef>
#include <cstdint>
#include <string>

namespace NetplayNew
{
// MD5 (RFC 1321), to check a game the host sent against the MD5 the core
// gives the game (see RomMd5)
class Md5
{
  public:
    Md5(void);
    void Update(const uint8_t* data, size_t size);
    // the hash in upper case hex, like the core's; the object is spent after this
    std::string Final(void);

  private:
    uint32_t state[4];
    uint64_t length = 0;
    uint8_t buffer[64];
    size_t buffered = 0;

    void Block(const uint8_t* block);
};

// Hashes a ROM the way mupen64plus-core does: in the N64's byte order, so a
// .v64 (byte-swapped) or .n64 (word-swapped) ROM hashes like its .z64. Give
// it the ROM in parts whose sizes are multiples of 4, except the last.
class RomMd5
{
  public:
    void Update(const uint8_t* data, size_t size);
    std::string Final(void);

  private:
    Md5 md5;
    // 0: not known yet, 1: .z64, 2: .v64, 4: .n64
    int order = 0;
};
} // namespace NetplayNew

#endif // RMG_NETPLAY_NEW_MD5_HPP

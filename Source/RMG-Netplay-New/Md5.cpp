/*
 * Rosalie's Mupen GUI - https://github.com/Rosalie241/RMG
 *  Copyright (C) 2020-2026 Rosalie Wanders <rosalie@mailbox.org>
 *
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License version 3.
 *  You should have received a copy of the GNU General Public License
 *  along with this program. If not, see <https://www.gnu.org/licenses/>.
 */
#include "Md5.hpp"

#include <algorithm>
#include <cstring>
#include <utility>
#include <vector>

using namespace NetplayNew;

namespace
{
constexpr uint32_t K[64] = {
    0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
    0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
    0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
    0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
    0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
    0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
    0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
    0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391,
};

constexpr int R[64] = {
    7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
    5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20,
    4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
    6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21,
};

uint32_t rotate_left(uint32_t value, int bits)
{
    return (value << bits) | (value >> (32 - bits));
}
} // namespace

Md5::Md5(void)
{
    this->state[0] = 0x67452301;
    this->state[1] = 0xefcdab89;
    this->state[2] = 0x98badcfe;
    this->state[3] = 0x10325476;
}

void Md5::Block(const uint8_t* block)
{
    uint32_t m[16];
    for (int i = 0; i < 16; i++)
    {
        m[i] = uint32_t(block[i * 4]) | (uint32_t(block[i * 4 + 1]) << 8) | (uint32_t(block[i * 4 + 2]) << 16) |
               (uint32_t(block[i * 4 + 3]) << 24);
    }

    uint32_t a = this->state[0], b = this->state[1], c = this->state[2], d = this->state[3];
    for (int i = 0; i < 64; i++)
    {
        uint32_t f;
        int g;
        if (i < 16)
        {
            f = (b & c) | (~b & d);
            g = i;
        }
        else if (i < 32)
        {
            f = (d & b) | (~d & c);
            g = (5 * i + 1) % 16;
        }
        else if (i < 48)
        {
            f = b ^ c ^ d;
            g = (3 * i + 5) % 16;
        }
        else
        {
            f = c ^ (b | ~d);
            g = (7 * i) % 16;
        }
        uint32_t next = d;
        d = c;
        c = b;
        b = b + rotate_left(a + f + K[i] + m[g], R[i]);
        a = next;
    }

    this->state[0] += a;
    this->state[1] += b;
    this->state[2] += c;
    this->state[3] += d;
}

void Md5::Update(const uint8_t* data, size_t size)
{
    this->length += size;

    if (this->buffered > 0)
    {
        size_t take = std::min<size_t>(64 - this->buffered, size);
        std::memcpy(this->buffer + this->buffered, data, take);
        this->buffered += take;
        data += take;
        size -= take;
        if (this->buffered < 64)
        {
            return;
        }
        this->Block(this->buffer);
        this->buffered = 0;
    }

    for (; size >= 64; data += 64, size -= 64)
    {
        this->Block(data);
    }

    std::memcpy(this->buffer, data, size);
    this->buffered = size;
}

std::string Md5::Final(void)
{
    uint64_t bits = this->length * 8;
    uint8_t padding[72] = {0x80};
    size_t padSize = (this->buffered < 56) ? (56 - this->buffered) : (120 - this->buffered);
    for (int i = 0; i < 8; i++)
    {
        padding[padSize + i] = static_cast<uint8_t>(bits >> (8 * i));
    }
    this->Update(padding, padSize + 8);

    static const char hex[] = "0123456789ABCDEF";
    std::string text;
    for (uint32_t word : this->state)
    {
        for (int i = 0; i < 4; i++)
        {
            uint8_t byte = static_cast<uint8_t>(word >> (8 * i));
            text += hex[byte >> 4];
            text += hex[byte & 0xF];
        }
    }
    return text;
}

void RomMd5::Update(const uint8_t* data, size_t size)
{
    // the first bytes say the byte order (see is_valid_rom in mupen64plus-core)
    if (this->order == 0 && size >= 4)
    {
        this->order = (data[0] == 0x37 && data[1] == 0x80 && data[2] == 0x40 && data[3] == 0x12)   ? 2
                      : (data[0] == 0x40 && data[1] == 0x12 && data[2] == 0x37 && data[3] == 0x80) ? 4
                                                                                                     : 1;
    }
    if (this->order <= 1)
    {
        this->md5.Update(data, size);
        return;
    }

    std::vector<uint8_t> swapped(data, data + size);
    size_t whole = size - size % this->order;
    for (size_t i = 0; i < whole; i += this->order)
    {
        if (this->order == 2)
        {
            std::swap(swapped[i], swapped[i + 1]);
        }
        else
        {
            std::swap(swapped[i], swapped[i + 3]);
            std::swap(swapped[i + 1], swapped[i + 2]);
        }
    }
    this->md5.Update(swapped.data(), swapped.size());
}

std::string RomMd5::Final(void)
{
    return this->md5.Final();
}

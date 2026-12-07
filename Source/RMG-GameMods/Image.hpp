/*
 * RMG-GameMods - image functions the scripts call (image.*): what would take a script too long, done the same on every
 * machine (integer arithmetic only). The images are bytes, row by row from the top left, big-endian:
 *   "rgba5551": 16 bits a pixel (5 bits each of red, green and blue, then 1 of alpha), as the N64's RGBA16
 *   "rgba8888": 32 bits a pixel (8 bits each of red, green, blue and alpha), as the N64's RGBA32
 * and for remap(), any pixels of 4, 8, 16 or 32 bits (4: two to a byte, the first in the high bits).
 */
#ifndef RMG_GAMEMODS_IMAGE_HPP
#define RMG_GAMEMODS_IMAGE_HPP

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace GameMods
{
namespace Image
{
// Bits a pixel of a format ("rgba5551": 16, "rgba8888": 32), 0 if it isn't one
int FormatBits(const std::string& format);

// The image (w x h, in the format) made smaller (newW x newH, each no bigger than before): each new pixel is the
// average of the area of the image it covers, each channel on its own, with the pixels at the area's edges weighted by
// how much of them it covers, rounded to the nearest (halves up). Alpha too: a new rgba5551 pixel is see-through if
// most of its area is. False, with why, if the arguments don't fit.
bool Shrink(const uint8_t* pixels, size_t size, int w, int h, int newW, int newH, const std::string& format,
            std::string& result, std::string& error);

// The pixels (bits each, w x h) rearranged: new pixel (x, y) is pixel (columns[x], rows[y]) of the image (0-based).
// For 4 bits a pixel, the last byte's low bits are 0 when there's an odd number of pixels. False, with why, if the
// arguments don't fit.
bool Remap(const uint8_t* pixels, size_t size, int bits, int w, int h, const std::vector<int>& columns,
           const std::vector<int>& rows, std::string& result, std::string& error);
} // namespace Image
} // namespace GameMods

#endif

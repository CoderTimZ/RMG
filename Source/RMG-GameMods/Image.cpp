/*
 * RMG-GameMods - image functions the scripts call (see Image.hpp)
 */
#include "Image.hpp"

#include <algorithm>

namespace GameMods
{
namespace Image
{
namespace
{
// The images' limits: N64 textures and backgrounds are far smaller
constexpr int MAX_SIDE = 8192;

// For each new column (or row): the first source pixel it covers, and how much of each (in 1/newSize of a pixel)
struct Spans
{
    std::vector<uint32_t> first, count, start; // start: where its weights begin in weights
    std::vector<uint64_t> weights;
};

Spans spansOf(int size, int newSize)
{
    Spans s;
    s.first.resize(newSize);
    s.count.resize(newSize);
    s.start.resize(newSize);
    for (int i = 0; i < newSize; ++i)
    {
        uint64_t from = static_cast<uint64_t>(i) * size, to = static_cast<uint64_t>(i + 1) * size;
        s.first[i] = static_cast<uint32_t>(from / newSize);
        s.start[i] = static_cast<uint32_t>(s.weights.size());
        for (uint64_t p = from / newSize; p * newSize < to; ++p)
            s.weights.push_back(std::min(to, (p + 1) * newSize) - std::max(from, p * newSize));
        s.count[i] = static_cast<uint32_t>(s.weights.size() - s.start[i]);
    }
    return s;
}
} // namespace

int FormatBits(const std::string& format)
{
    if (format == "rgba5551")
        return 16;
    if (format == "rgba8888")
        return 32;
    return 0;
}

bool Shrink(const uint8_t* pixels, size_t size, int w, int h, int newW, int newH, const std::string& format,
            std::string& result, std::string& error)
{
    const int bits = FormatBits(format);
    if (bits == 0)
        return error = "no format " + format + " (rgba5551 or rgba8888)", false;
    if (w < 1 || h < 1 || w > MAX_SIDE || h > MAX_SIDE)
        return error = "the image's size isn't 1 to 8192 pixels a side", false;
    if (newW < 1 || newH < 1 || newW > w || newH > h)
        return error = "the new size isn't 1 pixel a side up to the image's", false;
    const size_t bytes = static_cast<size_t>(w) * h * (bits / 8);
    if (size != bytes)
        return error = "the pixels aren't " + std::to_string(bytes) + " bytes", false;

    // the channels, unpacked
    const size_t n = static_cast<size_t>(w) * h;
    std::vector<uint32_t> channels(n * 4);
    for (size_t i = 0; i < n; ++i)
    {
        uint32_t* c = &channels[i * 4];
        if (bits == 16)
        {
            uint32_t v = static_cast<uint32_t>(pixels[i * 2]) << 8 | pixels[i * 2 + 1];
            c[0] = v >> 11 & 31, c[1] = v >> 6 & 31, c[2] = v >> 1 & 31, c[3] = v & 1;
        }
        else
        {
            for (int k = 0; k < 4; ++k)
                c[k] = pixels[i * 4 + k];
        }
    }

    // each source row's sums for the new columns, then the new rows' sums of those: a pixel's weight is its column's
    // times its row's, so this is the sum over the area (exactly, in integers)
    const Spans xs = spansOf(w, newW), ys = spansOf(h, newH);
    std::vector<uint64_t> across(static_cast<size_t>(h) * newW * 4);
    for (int y = 0; y < h; ++y)
    {
        const uint32_t* row = &channels[static_cast<size_t>(y) * w * 4];
        uint64_t* out = &across[static_cast<size_t>(y) * newW * 4];
        for (int x = 0; x < newW; ++x)
        {
            uint64_t sum[4] = {0, 0, 0, 0};
            const uint32_t* p = row + static_cast<size_t>(xs.first[x]) * 4;
            const uint64_t* weight = &xs.weights[xs.start[x]];
            for (uint32_t i = 0; i < xs.count[x]; ++i, p += 4)
                for (int k = 0; k < 4; ++k)
                    sum[k] += p[k] * weight[i];
            for (int k = 0; k < 4; ++k)
                out[x * 4 + k] = sum[k];
        }
    }
    const uint64_t total = static_cast<uint64_t>(w) * h; // (a new pixel's weights add up to this)
    result.resize(static_cast<size_t>(newW) * newH * (bits / 8));
    uint8_t* out = reinterpret_cast<uint8_t*>(&result[0]);
    for (int y = 0; y < newH; ++y)
    {
        for (int x = 0; x < newW; ++x)
        {
            uint64_t sum[4] = {0, 0, 0, 0};
            const uint64_t* weight = &ys.weights[ys.start[y]];
            for (uint32_t j = 0; j < ys.count[y]; ++j)
            {
                const uint64_t* a = &across[(static_cast<size_t>(ys.first[y] + j) * newW + x) * 4];
                for (int k = 0; k < 4; ++k)
                    sum[k] += a[k] * weight[j];
            }
            uint32_t c[4];
            for (int k = 0; k < 4; ++k)
                c[k] = static_cast<uint32_t>((sum[k] + total / 2) / total);
            const size_t i = static_cast<size_t>(y) * newW + x;
            if (bits == 16)
            {
                uint32_t v = c[0] << 11 | c[1] << 6 | c[2] << 1 | c[3];
                out[i * 2] = static_cast<uint8_t>(v >> 8);
                out[i * 2 + 1] = static_cast<uint8_t>(v);
            }
            else
            {
                for (int k = 0; k < 4; ++k)
                    out[i * 4 + k] = static_cast<uint8_t>(c[k]);
            }
        }
    }
    return true;
}

bool Remap(const uint8_t* pixels, size_t size, int bits, int w, int h, const std::vector<int>& columns,
           const std::vector<int>& rows, std::string& result, std::string& error)
{
    if (bits != 4 && bits != 8 && bits != 16 && bits != 32)
        return error = "the pixels' bits aren't 4, 8, 16 or 32", false;
    if (w < 1 || h < 1 || w > MAX_SIDE || h > MAX_SIDE)
        return error = "the image's size isn't 1 to 8192 pixels a side", false;
    if (columns.empty() || rows.empty() || columns.size() > MAX_SIDE || rows.size() > MAX_SIDE)
        return error = "the new image's size isn't 1 to 8192 pixels a side", false;
    const size_t n = static_cast<size_t>(w) * h, bytes = (n * bits + 7) / 8;
    if (size != bytes)
        return error = "the pixels aren't " + std::to_string(bytes) + " bytes", false;
    for (int x : columns)
        if (x < 0 || x >= w)
            return error = "a column (" + std::to_string(x) + ") isn't in the image", false;
    for (int y : rows)
        if (y < 0 || y >= h)
            return error = "a row (" + std::to_string(y) + ") isn't in the image", false;

    const size_t newN = columns.size() * rows.size();
    result.assign((newN * bits + 7) / 8, '\0');
    uint8_t* out = reinterpret_cast<uint8_t*>(&result[0]);
    size_t o = 0;
    for (int y : rows)
    {
        const size_t row = static_cast<size_t>(y) * w;
        for (int x : columns)
        {
            const size_t i = row + x;
            switch (bits)
            {
            case 4: {
                uint8_t v = i % 2 == 0 ? pixels[i / 2] >> 4 : pixels[i / 2] & 15;
                out[o / 2] |= o % 2 == 0 ? v << 4 : v;
                break;
            }
            case 8:
                out[o] = pixels[i];
                break;
            default:
                std::copy_n(pixels + i * (bits / 8), bits / 8, out + o * (bits / 8));
                break;
            }
            ++o;
        }
    }
    return true;
}
} // namespace Image
} // namespace GameMods

#pragma once

#include <cstdint>

// Optional video plugin extension. The frontend owns the tightly packed,
// premultiplied RGBA pixels until the next call on the render thread.
// Null pixels hide the overlay. The key changes when the pixels change.
struct RmgOsdImage
{
    const void* pixels;
    std::uint64_t key;
    unsigned width, height;
    int x, y;
};

using RmgOsdCallback = void (*)(unsigned width, unsigned height, RmgOsdImage* image);

bool CorePluginsSetOsdCallback(RmgOsdCallback callback);

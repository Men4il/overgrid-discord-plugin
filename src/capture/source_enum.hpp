#pragma once

#include "core/models.hpp"
#include <vector>

namespace ogd {

// Fast native Win32 enumerator for monitors & visible capturable application windows
// with real app icons decoded to premultiplied 32bpp BGRA via WIC.
class SourceEnumerator {
public:
    static std::vector<CaptureSource> enumerate_all();
    static std::vector<CaptureSource> enumerate_monitors();
    static std::vector<CaptureSource> enumerate_windows();
};

} // namespace ogd

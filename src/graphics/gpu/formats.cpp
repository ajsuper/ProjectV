// graphics/gpu/gpu.h's format helpers: the same whichever backend draws.
#include "graphics/gpu/gpu.h"

#include <iterator>

namespace projv::gpu {
    uint32_t bytesPerTexel(Format format) {
        switch (format) {
            case Format::R8: case Format::R8I: case Format::R8U: return 1;
            case Format::R16I: case Format::R16U: case Format::R16F:
            case Format::RG8: case Format::RG8I: case Format::RG8U: return 2;
            case Format::RGB8I: case Format::RGB8U: return 3;
            case Format::R32I: case Format::R32U: case Format::R32F:
            case Format::RG16I: case Format::RG16U: case Format::RG16F:
            case Format::RGB10A2: case Format::RG11B10F:
            case Format::RGBA8: case Format::BGRA8: case Format::RGBA8I: case Format::RGBA8U:
            case Format::D24S8: case Format::D32F: return 4;
            case Format::RG32I: case Format::RG32U: case Format::RG32F:
            case Format::RGBA16: case Format::RGBA16I: case Format::RGBA16U: case Format::RGBA16F: return 8;
            case Format::RGBA32I: case Format::RGBA32U: case Format::RGBA32F: return 16;
            default: return 0;
        }
    }

    std::string_view formatName(Format format) {
        static constexpr std::string_view NAMES[] = {
            "Unknown", "R1", "R8", "R8I", "R8U", "R16I", "R16U", "R16F", "R32I", "R32U", "R32F",
            "RG8", "RG8I", "RG8U", "RG16I", "RG16U", "RG16F", "RG32I", "RG32U", "RG32F",
            "RGB8I", "RGB8U", "RGB10A2", "RG11B10F",
            "RGBA8", "BGRA8", "RGBA8I", "RGBA8U", "RGBA16", "RGBA16I", "RGBA16U", "RGBA16F", "RGBA32I", "RGBA32U", "RGBA32F",
            "D24S8", "D32F"};
        static_assert(std::size(NAMES) == size_t(Format::Count));
        return size_t(format) < std::size(NAMES) ? NAMES[size_t(format)] : "?";
    }
}

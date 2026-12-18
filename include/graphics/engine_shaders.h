#ifndef PROJV_ENGINE_SHADERS_H
#define PROJV_ENGINE_SHADERS_H

#include <cstdint>
#include <span>
#include <string_view>

#include "graphics/gpu/gpu.h"

// The engine's own shaders (shaders/engine/), compiled into the library for each profile the build
// targets (cmake/ProjectVEngineShaders.cmake). Nothing is staged or read from disk.
//
//     gpu::Shader vs = projv::graphics::loadEngineShader("vs_quad");   // the fullscreen quad
//
// Plan: docs/plans/shader-library.md, D3.
namespace projv::graphics {
    /**
     * The compiled bytes of an engine shader for a shader profile, ready for gpu::createShader.
     * @param name The shader's file base name ("vs_quad").
     * @param profile The profile it was compiled for ("spirv", "metal": gpu::caps().shaderProfile).
     * @return The binary, or an empty span when the library has no such shader for that profile.
     */
    std::span<const uint8_t> engineShader(std::string_view name, std::string_view profile);

    /**
     * engineShader for the running device's profile; the device must be up.
     */
    std::span<const uint8_t> engineShader(std::string_view name);

    /**
     * Creates a shader from an engine shader for the running device.
     * @return The handle, or invalid (logged) when there is no such shader.
     */
    gpu::Shader loadEngineShader(std::string_view name);

    namespace detail {
        struct EngineShaderEntry {
            const char* name;                  // nullptr ends the table
            const char* profile;
            const uint8_t* data;
            uint32_t size;
        };
        extern const EngineShaderEntry engineShaderTable[];
    }
}

#endif

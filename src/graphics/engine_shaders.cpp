#include "graphics/engine_shaders.h"

#include "core/log.h"

namespace projv::graphics {
    std::span<const uint8_t> engineShader(std::string_view name, std::string_view profile) {
        for (const detail::EngineShaderEntry* entry = detail::engineShaderTable; entry->name; ++entry) {
            if (profile == entry->profile && name == entry->name) {
                return {entry->data, entry->size};
            }
        }
        return {};
    }

    std::span<const uint8_t> engineShader(std::string_view name) {
        return engineShader(name, gpu::caps().shaderProfile);
    }

    gpu::Shader loadEngineShader(std::string_view name) {
        std::span<const uint8_t> bytes = engineShader(name);
        if (bytes.empty()) {
            core::error("No engine shader '{}' for shader profile {}", name, gpu::caps().shaderProfile);
            return {};
        }
        return gpu::createShader(bytes, name);
    }
}

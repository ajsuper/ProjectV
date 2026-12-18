#include "graphics/type_mapping.h"

namespace projv::graphics {
    gpu::UniformType mapUniformType(UniformType uniformType) {
        const std::unordered_map<UniformType, gpu::UniformType> uniformMap = {
            {UniformType::Vec4, gpu::UniformType::Vec4},
            {UniformType::Mat3x3, gpu::UniformType::Mat3},
            {UniformType::Mat4x4, gpu::UniformType::Mat4}
        };
        return uniformMap.at(uniformType);
    };

    UniformType getUniformType(std::string type) {
        const std::unordered_map<std::string, UniformType> typeMap = {
            {"vec4", UniformType::Vec4}, {"mat3x3", UniformType::Mat3x3},
            {"mat4x4", UniformType::Mat4x4}
        };

        auto it = typeMap.find(type);
        if (it != typeMap.end()) {
            return it->second;
        }
        throw std::invalid_argument("Unkown type: " + type + ". Supports: vec4, mat3x3, mat4x4");
    }

    gpu::Format getFormat(std::string format) {
        const std::unordered_map<std::string, gpu::Format> formatMap = {
            // Single-channel formats (R)
            {"R1_INT", gpu::Format::R1},
            {"R8_INT", gpu::Format::R8I},
            {"R8_UINT", gpu::Format::R8U},
            {"R16_INT", gpu::Format::R16I},
            {"R16_UINT", gpu::Format::R16U},
            {"R16_FLOAT", gpu::Format::R16F},
            {"R32_INT", gpu::Format::R32I},
            {"R32_UINT", gpu::Format::R32U},
            {"R32_FLOAT", gpu::Format::R32F},

            // Two-channel formats (RG)
            {"RG8_INT", gpu::Format::RG8I},
            {"RG8_UINT", gpu::Format::RG8U},
            {"RG16_INT", gpu::Format::RG16I},
            {"RG16_UINT", gpu::Format::RG16U},
            {"RG16_FLOAT", gpu::Format::RG16F},
            {"RG32_INT", gpu::Format::RG32I},
            {"RG32_UINT", gpu::Format::RG32U},
            {"RG32_FLOAT", gpu::Format::RG32F},

            // Three-channel formats (RGB)
            {"RGB8_INT", gpu::Format::RGB8I},
            {"RGB8_UINT", gpu::Format::RGB8U},

            // Four-channel formats (RGBA)
            {"RGBA8", gpu::Format::RGBA8},
            {"RGBA8_INT", gpu::Format::RGBA8I},
            {"RGBA8_UINT", gpu::Format::RGBA8U},
            {"RGBA16_INT", gpu::Format::RGBA16I},
            {"RGBA16_UINT", gpu::Format::RGBA16U},
            {"RGBA16_FLOAT", gpu::Format::RGBA16F},
            {"RGBA32_INT", gpu::Format::RGBA32I},
            {"RGBA32_UINT", gpu::Format::RGBA32U},
            {"RGBA32_FLOAT", gpu::Format::RGBA32F}};

        auto it = formatMap.find(format);
        if (it != formatMap.end()) {
            return it->second;
        }
        throw std::invalid_argument("Unkown format: " + format);
    }

    TextureOrigin getOrigin(std::string origin) {
        const std::unordered_map<std::string, TextureOrigin> originMap = {
            {"CPUBuffer", TextureOrigin::CPUBuffer},
            {"CreateNew", TextureOrigin::CreateNew}};

        auto it = originMap.find(origin);
        if (it != originMap.end()) {
            return it->second;
        }
        throw std::invalid_argument("Unkown origin: " + origin);
    }

    std::vector<std::pair<gpu::Uniform, uint32_t>> getDependenciesList(const std::vector<FrameBuffer>& frameBuffers, const std::unordered_map<uint32_t, gpu::Uniform>& textureSamplerHandles, const RenderPass &renderPass) {
        core::info("type_mapping: Loading resource dependencies...");
        std::vector<std::pair<gpu::Uniform, uint32_t>> dependencies;

        if (renderPass.frameBufferInputIDs.size() == 0 && renderPass.textureResourceIDs.size() == 0) {
            return dependencies;
        }

        // Adds the CreateNew/frame buffer texture ID's to the textureIDs.
        std::vector<uint32_t> textureIDs;
        for (size_t j = 0; j < renderPass.frameBufferInputIDs.size(); j++) {
            uint32_t frameBufferInputID = renderPass.frameBufferInputIDs[j];
            for (size_t i = 0; i < frameBuffers.size(); i++) {
                if (frameBuffers[i].frameBufferID == frameBufferInputID) {
                    for (size_t k = 0; k < frameBuffers[i].TextureIDs.size(); k++) {
                        textureIDs.emplace_back(frameBuffers[i].TextureIDs[k]);
                    }
                }
            }
        }
        
        core::info("# of resource textures: {}", renderPass.textureResourceIDs.size());
        // Adds the CPUBuffer/resourceTexture ID's to the textureIDs.
        for (size_t i = 0; i < renderPass.textureResourceIDs.size(); i++) {
            core::info("Added resource texture {} as a dependency.", renderPass.textureResourceIDs[i]);
            textureIDs.emplace_back(renderPass.textureResourceIDs[i]);
        }

        // Adds our texture handle and it's textureID as the std::pair. Actually getting the texture handles the pass depends on.
        for (size_t i = 0; i < textureIDs.size(); i++) {
            dependencies.emplace_back(textureSamplerHandles.at(textureIDs[i]), textureIDs[i]);
        }

        core::info("type_mapping: Successfully acquired all dependencies");
        return dependencies;
    } 
}

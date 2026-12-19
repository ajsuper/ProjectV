#ifndef PROJV_TEXTURE_H
#define PROJV_TEXTURE_H

#include <cstdint>
#include <string>
#include <unordered_map>

#include "core/math.h"
#include "graphics/gpu/gpu.h"

namespace projv{
    enum TextureOrigin { CreateNew, CPUBuffer };

    // How a texture's pixel size is decided. This replaced a `bool resizable`, which had come to mean
    // two different things depending on `origin`: with CreateNew it meant "follow the window", with
    // CPUBuffer it meant "don't resize" -- and the second was true only because the code that would
    // have resized it was unreachable. Every texture in every resources.json was declared resizable,
    // including 256x256 images that must never be resized, so the flag carried no information.
    enum class TextureSizeMode {
        // resolutionX/Y are the size, for the life of the renderer. For anything whose size is a
        // property of its contents rather than of the window: uploaded images, lookup tables.
        Fixed,
        // `scale` times the renderer's render resolution, rounded up. scale 1.0 is a full-resolution
        // target; 0.5 is half on each axis, so a quarter of the pixels.
        Relative,
    };

    struct Texture {
        unsigned int textureID;
        std::string name;
        gpu::Format format;
        int resolutionX;   // Fixed only; unread for Relative, whose size comes from the driver.
        int resolutionY;   // Fixed only.
        TextureSizeMode sizeMode = TextureSizeMode::Fixed;
        float scale = 1.0f; // Relative only.
        TextureOrigin origin;
        bool pingPongFlag = false; // Allows cyclic dependencies to be possible.
        // Opt-in: creates this texture with gpu::ReadBack | gpu::CopyDst so it can be copied into and
        // read back to the CPU with gpu::readback. Default false so every
        // existing resources.json (which never declares "readBack") is unaffected.
        bool readBack = false;
        // Written by a compute pass (docs/plans/compute-passes.md): made gpu::Storage. Not read from
        // resources.json; set at load for the textures of a compute pass's framebuffer.
        bool storage = false;
    };

    struct ConstructedTextures {
        std::unordered_map<uint32_t, gpu::Texture> textureHandles;
        std::unordered_map<uint32_t, gpu::Uniform> textureSamplerHandles;
        std::unordered_map<uint32_t, gpu::Texture> textureHandlesAlternate; // Used in ping-poing rendering.
        std::unordered_map<uint32_t, gpu::Uniform> textureSamplerHandlesAlternate; // Used in ping-pong rendering.
        // Scale factor per Relative texture. Presence in this map IS the sizing rule: a texture in
        // here follows the render resolution by its scale, one absent from it is Fixed. That is one
        // map instead of the two parallel bool maps this replaced, so a texture cannot be classified
        // inconsistently.
        std::unordered_map<uint32_t, float> relativeTextureScales;
        std::unordered_map<uint32_t, projv::core::ivec2> textureResolutions;
        std::unordered_map<uint32_t, gpu::Format> textureFormats;
        std::unordered_map<uint32_t, std::string> textureNames;   // resources.json's "name", for tools
        // The creation flags (gpu::TextureFlags) each texture was built with, so a resize can rebuild it
        // as the same kind of texture. Without this a resize recreates every target with
        // gpu::RenderTarget alone, which silently drops gpu::ReadBack | gpu::CopyDst -- a texture
        // that is both resizable and readBack stops being readable the first time the window moves,
        // and nothing reports it because the handle is still perfectly valid.
        std::unordered_map<uint32_t, uint32_t> textureFlags;
        std::unordered_map<uint32_t, bool> pingPongFlags;
        std::unordered_map<uint32_t, uint32_t> textureIDToFrameBufferID;
    };
}

#endif

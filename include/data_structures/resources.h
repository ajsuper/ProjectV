#ifndef PROJV_RESOURCES_H
#define PROJV_RESOURCES_H
#include <cstdint>
#include <string>
#include <vector>

#include "uniform.h"
#include "shader.h"
#include "texture.h"
#include "framebuffer.h"

namespace projv {
    // A storage buffer in resources.json's "buffers" (docs/plans/compute-passes.md, C2): memory compute passes
    // read and write, bound to the passes that list it in "bufferIDs".
    struct StorageBufferDesc {
        uint32_t bufferID = 0;
        std::string name;
        uint32_t elements = 0;        // a fixed count; unread when perPixel
        bool perPixel = false;        // "elements": "pixels": one per pixel of the largest output of a pass using it
        uint32_t stride = 4;          // bytes an element
        std::vector<uint32_t> clear;  // uints written at its start at the start of every frame (a counter, group counts)
    };

    struct Resources {
        std::vector<Uniform> uniforms;
        std::vector<Shader> shaders;
        std::vector<Texture> textures;
        std::vector<FrameBuffer> FrameBuffers;
        std::vector<StorageBufferDesc> buffers;
    };
}

#endif

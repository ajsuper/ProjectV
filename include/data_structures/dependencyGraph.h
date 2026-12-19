#ifndef PROJV_DEPENDENCY_GRAPH_H
#define PROJV_DEPENDENCY_GRAPH_H

#include <cstdint>
#include <vector>

namespace projv {
    struct RenderPass {
        uint32_t shaderID;
        std::vector<uint32_t> frameBufferInputIDs;
        std::vector<uint32_t> textureResourceIDs;
        int frameBufferOutputID;
        uint32_t multiPassPassNumber; // 0 if multipass is 0.
        uint32_t multiPass;
        // render.json's "kind": "compute" (docs/plans/compute-passes.md): the shader is a compute shader
        // writing the framebuffer's textures with imageStore, run in 8x8 groups over them.
        bool compute = false;
        // A compute pass's storage buffers ("bufferIDs", bound to PJV_BUFFER slots in order), and the
        // buffer its group counts are read from ("dispatchIndirect"; -1: 8x8 groups over its output).
        std::vector<uint32_t> bufferIDs;
        int dispatchIndirect = -1;
    };

    struct DependencyGraph {
        std::vector<RenderPass> renderPasses;
    };
}

#endif

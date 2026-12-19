#ifndef PROJV_CONSTRUCTED_RENDERER_H
#define PROJV_CONSTRUCTED_RENDERER_H


#include <string>
#include <utility>
#include <cstdint>
#include <unordered_map>
#include <string.h>
#include <vector>

#include "core/math.h"
#include "data_structures/texture.h"
#include "data_structures/framebuffer.h"
#include "data_structures/resources.h"
#include "data_structures/camera_view.h"
#include "graphics/gpu/gpu.h"

namespace projv {
    struct RendererResources {
        gpu::Shader defaultVertexShader;
        std::unordered_map<std::string, gpu::Uniform> uniformHandles;
        std::unordered_map<std::string, std::vector<uint8_t>> uniformValues;
        std::unordered_map<uint32_t, gpu::Shader> shaderHandles;
        ConstructedTextures textures;
        ConstructedFramebuffers framebuffers;
        // vec4(width, height, 1/width, 1/height) of the target the CURRENT pass is writing into, set
        // by performRenderPasses before each submit. Engine-owned: it is not declared in
        // resources.json, and a shader gets it just by declaring `uniform vec4 passTargetRes;`.
        //
        // This is what a shader must use for anything measured in its own pixels -- sub-pixel jitter,
        // a pixel coordinate for a noise hash, filter tap offsets, a radius converted from world units
        // into pixels. It replaces reading a renderer-wide `windowRes`, which is correct only while
        // every pass shares one resolution and silently wrong the moment one of them does not.
        //
        // One uniform name reused across passes rather than one per pass: the GPU layer snapshots uniform
        // values at submit time, so each pass's draw call carries whatever was set before it.
        // (Contrast multiPassPassNumber, which is created per pass under a numbered name -- see the
        // note in the scene editor's denoise.frag about why that makes it unreadable from one shader.)
        gpu::Uniform passTargetRes;
        // vec4(width, height, 1/width, 1/height) per BOUND INPUT of the current pass, indexed by the
        // sampler slot the engine bound it to -- so passInputRes[2] describes whatever texture is at
        // slot 2, matching the SAMPLER2D(..., 2) in the shader. Set alongside passTargetRes.
        //
        // This is what a pass needs once its inputs are not its own size. Two uses, both real:
        // POINT-SAMPLING a higher-resolution input (snap the UV to one source texel's centre, instead
        // of letting bilinear filtering average across a depth discontinuity and hand back a surface
        // that is not there), and UPSAMPLING a lower-resolution one (the tap offsets are the source's
        // texels, not the target's).
        gpu::Uniform passInputRes;
        // The animation motion table, and the time to sample it at. Engine-owned for the same reason
        // passTargetRes is: they are not a property of any one renderer's resources.json, and a
        // shader gets them by declaring them.
        //
        // Two vec4 per motion set, sixteen sets:
        //   [2i+0] = (kind, amplitude in voxels, spatial frequency, speed)
        //   [2i+1] = (direction.xyz, turbulence)
        // A row whose kind is 0 is unused, which is what every renderer that never sets one has.
        gpu::Uniform pjvMotionSets;
        gpu::Uniform pjvAnimTime;    // (seconds, 0, 0, 0)
        // The camera (CameraView) and the one this renderer last drew from, engine-owned like the
        // rest, in graphics::cameraUniformValues' order (CAMERA_UNIFORM_COUNT, camera_view.h).
        gpu::Uniform pjvCamera[CAMERA_UNIFORM_COUNT];
        // resources.json's "buffers", by bufferID: what each is, and the buffer (a per-pixel one is made, and
        // remade larger, when the passes using it first draw at a size it is too small for).
        struct Buffer {
            StorageBufferDesc desc;
            gpu::StorageBuffer handle;
        };
        std::unordered_map<uint32_t, Buffer> buffers;
    };

    // vec4 slots in the pjvMotionSets array: two per set, MAX_MOTION_SETS sets. Named here rather
    // than open-coded because the shader's own array declaration has to match it exactly.
    // Three vec4 per motion set, sixteen sets. The third row exists because ADVECTION needs parameters
// sway has no use for -- how fast a parcel burns out, how much its turbulence grows as it rises --
// and the first two rows had nothing spare. A sway set leaves it zero.
#define PROJV_MOTION_SET_VEC4S 48

    // Bound inputs a pass may describe through passInputRes. Sized to comfortably clear the widest
    // pass in the examples (the scene editor's shade, at five samplers); an input bound above this
    // slot still renders, it just cannot ask how big it is.
    #define PROJV_MAX_PASS_INPUTS 8

    // How many input textures a pass may bind before it starts destroying the scene. The GPU layer has sixteen
    // texture stages and addresses a binding by stage, so the later of two setTexture calls on one
    // stage simply replaces the earlier. The engine parks the scene (materialIDs, palette, looseList,
    // gridInfo, cellMap, tree64, headers) on stages 9..15, which leaves 0..8 -- nine -- for a pass's
    // own inputs, assigned in framebuffer-declaration order.
    //
    // A pass may bind more: input ten lands on stage 9 and replaces the scene texture there (the scene is
    // bound FIRST -- see the binding order note in performRenderPasses -- so the pass keeps its own input).
    // That is harmless for a compositing pass that never reads the scene, and wrong for one that does:
    // constructRenderPasses checks each overrunning pass's shader for the scene samplers it displaced, and
    // reports any as an error when the renderer is built.
    #define PROJV_MAX_PASS_SAMPLERS 9

    // NOTE: this deliberately carries no size. A pass's size is its OUTPUT framebuffer's size, looked
    // up per frame through resolveTargetSize; there used to be windowWidth/windowHeight fields here,
    // set to 1/1 at construction and never read. Caching the resolved size here would just be a second
    // copy to keep in step with the textures, which is the bug class this whole cleanup is removing.
    struct ConstructedPass {
        std::vector<std::pair<gpu::Uniform, uint32_t>> depdendencies; //UniformHandle = textureSampler, uint32_t = textureID;
        int targetFrameBufferID;
        gpu::Program shaderProgram;
        uint32_t renderPassID;
        uint32_t multiPassPassNumber;
        gpu::Uniform multiPassPassNumberUniform;
        // False skips the pass outright: nothing submitted, no ping-pong swap, its target keeps what it
        // last held. For a pass whose output the frame provably does not read -- a chain behind a
        // toggle that is off -- where an early-out in the shader would still cost a full-screen pass.
        // The application owns the decision, and owns invalidating any history the pass keeps when it
        // turns it back on.
        bool enabled = true;
        // A compute pass (render.json "kind": "compute"): dispatched over its target's textures, not drawn.
        bool compute = false;
        std::vector<uint32_t> bufferIDs;   // its storage buffers, by bufferID (RenderPass::bufferIDs)
        int dispatchIndirect = -1;
        // What the profiler calls it (gpu::setViewName, each frame it is drawn): its shader file's
        // name, numbered when a renderer runs one shader in more than one pass. "pass <i>" for a
        // shader with no file.
        std::string name;
        // The size it last rasterized at (its target's, resolved per frame); 0x0 until drawn.
        core::ivec2 drawnSize{0, 0};
    };

    struct ConstructedRenderer {
        RendererResources resources;
        std::vector<ConstructedPass> dependencyGraph;
        // What it draws from (graphics::setCamera), and what it drew from last: the previous frame,
        // for reprojection. A renderer's own history, so two renderers in one program (the editor's
        // viewport and its path tracer) each reproject against what they themselves drew.
        CameraView camera;
        CameraView drawnCamera;
        bool hasDrawnCamera = false;
        // Its window-relative targets are sized from the window times this (graphics::renderTargetSize);
        // the passes that write the back buffer still cover it, so they upscale. Below 1 trades
        // sharpness for time. A change is a resize: a renderer keeping histories restarts them.
        float renderScale = 1.0f;
    };
}

#endif

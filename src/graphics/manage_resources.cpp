#include "graphics/manage_resources.h"
#include "data_structures/texture.h"
#include "graphics/gpu/gpu.h"
#include <algorithm>
#include <cstring>
#include <filesystem>

namespace projv::graphics {
    // gpu::createTarget, saying so when it fails. The bgfx backend hands back an invalid target when its
    // framebuffer table is full (BGFX_CONFIG_MAX_FRAME_BUFFERS), and a pass whose target is invalid draws
    // into the window: nothing fails, the pass's output is simply missing and the window shows it.
    static gpu::Target createCheckedTarget(const std::vector<gpu::Texture>& attachments) {
        gpu::Target handle = gpu::createTarget(attachments, false);
        if (!gpu::isValid(handle)) {
            core::error("A render target could not be created (the backend's targets are used up). "
                        "Its pass will draw into the window instead.");
        }
        return handle;
    }

    std::vector<gpu::Texture> getTextureAttachments(const std::unordered_map<uint32_t, gpu::Texture>& textureHandles, const std::vector<uint32_t> textureIDs) {
        std::vector<gpu::Texture> textures;
        for (size_t i = 0; i < textureIDs.size(); i++) {
            textures.emplace_back(textureHandles.at(textureIDs[i]));
        }
        return textures;
    }

    gpu::Program createShaderProgram(const gpu::Shader& vertexShader, const gpu::Shader& fragmentShaderHandle) {
        gpu::Program shaderProgram = gpu::createProgram(vertexShader, fragmentShaderHandle, true);
        return shaderProgram;
    }

    ConstructedTextures constructTextures(const std::vector<Texture>& textures) {
        ConstructedTextures constructedTextures;
        for (size_t i = 0; i < textures.size(); i++) {
            Texture texture = textures[i];

            // Presence in relativeTextureScales is the sizing rule -- see ConstructedTextures.
            if (texture.sizeMode == TextureSizeMode::Relative) {
                constructedTextures.relativeTextureScales[texture.textureID] = texture.scale;
            }

            // A relative texture is created 1x1 and takes its real size from the driver's first
            // resizeRenderTargets, which every driver calls before it renders. Deliberately not
            // seeded from a declared resolution: the render resolution is the single source of truth
            // for these, and a plausible-looking placeholder is how a target ends up quietly stuck at
            // a size nobody asked for.
            int textureWidth = 1;
            int textureHeight = 1;
            if (texture.sizeMode == TextureSizeMode::Fixed) {
                textureWidth = std::max(1, texture.resolutionX);
                textureHeight = std::max(1, texture.resolutionY);
            }
            // ---- CLAMP AT THE EDGES, ALWAYS ---------------------------------------------------
            // The default addressing is REPEAT, and for a render target that is never what anyone
            // means. A render target holds a picture of the screen, so a filter tap that runs off one
            // side does not find "more image" over there -- it finds the OPPOSITE side, and whatever
            // was there gets blended in as if it were adjacent. Every screen-space filter in the tree
            // has this bug by default: blurs, bloom, god rays, temporal reprojection, the lot. It
            // shows up as a bright feature at the top of the frame reappearing along the bottom,
            // which is exactly how it was found.
            //
            // Clamping is the right default rather than a workaround. It makes an off-screen tap read
            // the nearest edge texel, which is the standard assumption every one of these filters is
            // written against -- and it removes a whole class of bug that is invisible until some
            // effect happens to be bright near an edge.
            //
            // Set at CREATION rather than per-bind: gpu::setTexture without flags means "use the
            // texture's own", so this reaches every pass without touching a single call site. It is also stored in
            // ConstructedTextures::textureFlags below, so a resize rebuilds the target the same way.
            //
            // Opt-in (Texture::readBack): lets this texture be copied into and read back to the CPU
            // with gpu::readback. Off by default so every other texture is unaffected.
            uint32_t textureFlags = gpu::RenderTarget | gpu::SampleClamp
                                  | (texture.readBack ? (gpu::ReadBack | gpu::CopyDst) : 0u)
                                  | (texture.storage ? gpu::Storage : 0u);
            if (texture.storage && !gpu::formatStorable(texture.format)) {
                core::error("Texture \"{}\" is written by a compute pass, and its format ({}) cannot be on this device",
                            texture.name, gpu::formatName(texture.format));
            }
            const gpu::TextureDesc desc{.width = textureWidth, .height = textureHeight, .format = texture.format, .flags = textureFlags};
            // Remembered so a resize can rebuild this texture as the same kind of texture. See
            // ConstructedTextures::textureFlags.
            constructedTextures.textureFlags[texture.textureID] = textureFlags;
            constructedTextures.textureHandles[texture.textureID] = gpu::createTexture(desc);
            constructedTextures.textureSamplerHandles[texture.textureID] = gpu::createUniform(texture.name, gpu::UniformType::Sampler);
            constructedTextures.textureHandlesAlternate[texture.textureID] = {};
            constructedTextures.textureSamplerHandlesAlternate[texture.textureID] = {};
            constructedTextures.pingPongFlags[texture.textureID] = false;
            if (texture.pingPongFlag == true) {
                constructedTextures.textureHandlesAlternate[texture.textureID] = gpu::createTexture(desc);
                constructedTextures.textureSamplerHandlesAlternate[texture.textureID] = gpu::createUniform(texture.name, gpu::UniformType::Sampler);
                constructedTextures.pingPongFlags[texture.textureID] = true;
            }
            constructedTextures.textureFormats[texture.textureID] = texture.format;
            constructedTextures.textureNames[texture.textureID] = texture.name;
            // The size the handle actually has, not the size that was declared. These two used to be
            // allowed to drift; resolveTargetSize reads this to decide a pass's view rect, so it has to
            // be what the texture is, always.
            constructedTextures.textureResolutions[texture.textureID] = projv::core::ivec2(int(textureWidth), int(textureHeight));
        }

        return constructedTextures;
    }
    
    ConstructedFramebuffers constructFramebuffers(const std::vector<FrameBuffer>& frameBuffers, const ConstructedTextures& constructedTextures) {
        ConstructedFramebuffers constructedFramebuffers;
        for (size_t i = 0; i < frameBuffers.size(); i++) {
            FrameBuffer frameBuffer = frameBuffers[i];
            // Bindings in GLSL are determined by the texture order.
            constructedFramebuffers.frameBufferHandles[frameBuffer.frameBufferID] = createCheckedTarget(getTextureAttachments(constructedTextures.textureHandles, frameBuffer.TextureIDs));
            constructedFramebuffers.frameBufferTextureMapping[frameBuffer.frameBufferID] = frameBuffer.TextureIDs;
            constructedFramebuffers.pingPongFBOs[frameBuffer.frameBufferID] = false;
            constructedFramebuffers.frameBufferTextureMapping[frameBuffer.frameBufferID] = frameBuffer.TextureIDs;
            core::info("Created frame buffer");
            constructedFramebuffers.frameBufferHandlesAlternate[frameBuffer.frameBufferID] = {};
            constructedFramebuffers.primaryWasLastRenderedToo[frameBuffer.frameBufferID] = true;
            if (frameBuffer.pingPongFBO == true) {
                core::info("Got alternate texture attachments");
                constructedFramebuffers.frameBufferHandlesAlternate[frameBuffer.frameBufferID] = createCheckedTarget(getTextureAttachments(constructedTextures.textureHandlesAlternate, frameBuffer.TextureIDs));
                constructedFramebuffers.frameBufferTextureMappingAlternate[frameBuffer.frameBufferID] = frameBuffer.TextureIDs;               
                constructedFramebuffers.pingPongFBOs[frameBuffer.frameBufferID] = true;
                core::info("Created alternate frame buffer");
            }
        }
        constructedFramebuffers.frameBufferHandles[-1] = {};
        constructedFramebuffers.pingPongFBOs[-1] = false;
        return constructedFramebuffers;
    }

    ConstructedTextures assignTexturesToTheirFramebuffers(const ConstructedFramebuffers& frameBuffers, const ConstructedTextures& textures) {
        ConstructedTextures texturesNew = textures;
        for (auto& frameBuffer : frameBuffers.frameBufferTextureMapping) {
            for (size_t i = 0; i < frameBuffer.second.size(); i++) {
                uint32_t textureID = frameBuffer.second[i];
                texturesNew.textureIDToFrameBufferID[textureID] = frameBuffer.first;
            }
        }
        return texturesNew;
    }

    std::unordered_map<std::string, gpu::Uniform> constructUniforms(const std::vector<Uniform>& uniforms) {
        std::unordered_map<std::string, gpu::Uniform> constructedUniformHandles;
        for (size_t i = 0; i < uniforms.size(); i++) {
            Uniform uniform = uniforms[i];
            constructedUniformHandles[uniform.name] = gpu::createUniform(uniform.name, mapUniformType(uniform.type));
        }
        return constructedUniformHandles;
    }

    std::unordered_map<uint32_t, gpu::Shader> constructShaders(const std::vector<Shader>& shaders) {
        std::unordered_map<uint32_t, gpu::Shader> constructedShaderHandles;
        for (size_t i = 0; i < shaders.size(); i++) {
            const Shader& shader = shaders[i];
            // A shader with no path is its contents: one built in memory, such as an engine shader.
            if (shader.filePath.empty()) {
                constructedShaderHandles[shader.shaderID] = gpu::createShader(
                    std::span(reinterpret_cast<const uint8_t*>(shader.shaderFileContents.data()), shader.shaderFileContents.size()));
            } else {
                constructedShaderHandles[shader.shaderID] = loadShader(shader.filePath);
            }
        }
        return constructedShaderHandles;
    }

    // The scene's samplers and the stages performRenderPasses binds them on (shaders/include: pjv_scene.sc,
    // pjv_voxel_pool.sc, pjv_material.sc). Must match the binding in performRenderPasses (perform_renderer.cpp).
    struct SceneSamplerStage { const char* name; size_t stage; };
    static constexpr SceneSamplerStage kSceneSamplerStages[] = {
        {"voxelBank1", 9}, {"materialPalette", 10}, {"looseList", 11}, {"gridInfo", 12},
        {"cellMap", 13}, {"voxelBank0", 14}, {"headerData", 15},
    };

    // A pass with more than PROJV_MAX_PASS_SAMPLERS inputs binds the extra ones over the scene's stages
    // (9..15), and its own input wins. That is only wrong when the pass's shader also reads the scene
    // texture it displaced: then it reads its input through the scene's sampler. A compiled shader lists the
    // samplers it uses (the compiler drops the ones it declares and never reads), so the check is exact:
    // compositing passes that never trace may take up to sixteen inputs, and a pass that collides is an
    // error, said once, when the renderer is built.
    static void checkSceneStages(const ConstructedPass& pass, uint32_t shaderID, gpu::Shader fragmentShader) {
        const size_t inputs = pass.depdendencies.size();
        if (inputs <= PROJV_MAX_PASS_SAMPLERS || !gpu::isValid(fragmentShader)) return;
        for (const gpu::UniformInfo& info : gpu::shaderUniforms(fragmentShader)) {
            for (const SceneSamplerStage& scene : kSceneSamplerStages) {
                if (scene.stage < inputs && info.name == scene.name) {
                    core::error("Render pass {} (shader {}) binds {} input textures, so input {} lands on stage {} -- "
                                "where the scene's {} is bound -- and the shader, which reads {}, reads that "
                                "input instead. Give the pass at most {} inputs, or split them across passes.",
                                pass.renderPassID, shaderID, inputs, scene.stage + 1, scene.stage, scene.name,
                                scene.name, scene.stage);
                }
            }
        }
    }

    std::vector<ConstructedPass> constructRenderPasses(const RendererResources& constructedResources, const std::vector<FrameBuffer>& frameBuffers, const std::vector<RenderPass>& renderPasses) {
        std::vector<ConstructedPass> dependencyGraphs;
        for (size_t i = 0; i < renderPasses.size(); i++) {
            const RenderPass &renderPass = renderPasses[i];
            if (constructedResources.framebuffers
                    .frameBufferHandles.at(renderPass.frameBufferOutputID)
                    .valid()) {
            }

            ConstructedPass dependencyGraph;
            dependencyGraph.depdendencies = getDependenciesList(frameBuffers, constructedResources.textures.textureSamplerHandles, renderPass); // Should be removed. We should only store the ID's.
            dependencyGraph.targetFrameBufferID = renderPass.frameBufferOutputID;
            dependencyGraph.renderPassID = uint32_t(i);
            // Before the program is made: it takes over the shader's handle.
            checkSceneStages(dependencyGraph, renderPass.shaderID, constructedResources.shaderHandles.at(renderPass.shaderID));
            dependencyGraph.compute = renderPass.compute && renderPass.frameBufferOutputID >= 0;
            dependencyGraph.bufferIDs = renderPass.bufferIDs;
            dependencyGraph.dispatchIndirect = renderPass.dispatchIndirect;
            dependencyGraph.shaderProgram = dependencyGraph.compute
                ? gpu::createComputeProgram(constructedResources.shaderHandles.at(renderPass.shaderID), true)
                : createShaderProgram(constructedResources.defaultVertexShader, constructedResources.shaderHandles.at(renderPass.shaderID));
            if (!gpu::isValid(dependencyGraph.shaderProgram)) {
                core::error("Render pass {} (shader {}): its program could not be made -- a {} pass needs a {} shader",
                            i, renderPass.shaderID, renderPass.compute ? "compute" : "fragment",
                            renderPass.compute ? "compute (.comp)" : "fragment (.frag)");
            }
            dependencyGraph.multiPassPassNumber = renderPass.multiPassPassNumber;
            dependencyGraph.multiPassPassNumberUniform = gpu::createUniform("multiPassPassNumber" + std::to_string(i), gpu::UniformType::Vec4);

            dependencyGraphs.push_back(dependencyGraph);
        }
        return dependencyGraphs;
    }

    // Each pass is named after its shader's file ("gbuffer_shade"), for the profiler; a shader used by
    // more than one pass numbers them ("blur 1", "blur 2").
    static void nameRenderPasses(std::vector<ConstructedPass>& passes, const std::vector<Shader>& shaders, const std::vector<RenderPass>& renderPasses) {
        std::unordered_map<uint32_t, std::string> stems;
        for (const Shader& shader : shaders) {
            if (shader.filePath.empty()) continue;
            std::string stem = std::filesystem::path(shader.filePath).stem().string();
            stems[shader.shaderID] = std::move(stem);
        }
        std::unordered_map<std::string, int> uses, seen;
        for (size_t i = 0; i < passes.size() && i < renderPasses.size(); i++) {
            auto stem = stems.find(renderPasses[i].shaderID);
            passes[i].name = stem != stems.end() ? stem->second : "pass " + std::to_string(i);
            uses[passes[i].name]++;
        }
        for (ConstructedPass& pass : passes) {
            if (uses[pass.name] > 1) pass.name += " " + std::to_string(++seen[pass.name]);
        }
    }

    std::shared_ptr<ConstructedRenderer> constructRendererSpecification(RendererSpecification &renderer, gpu::Shader vertexShader) {
        ConstructedRenderer constructedRenderer;
        constructedRenderer.resources.defaultVertexShader = vertexShader;
        // Engine-owned, so it exists for every renderer whether or not its resources.json mentions it.
        // See RendererResources::passTargetRes.
        constructedRenderer.resources.passTargetRes = gpu::createUniform("passTargetRes", gpu::UniformType::Vec4);
        constructedRenderer.resources.passInputRes = gpu::createUniform("passInputRes", gpu::UniformType::Vec4, PROJV_MAX_PASS_INPUTS);
        constructedRenderer.resources.pjvMotionSets = gpu::createUniform("pjvMotionSets", gpu::UniformType::Vec4, PROJV_MOTION_SET_VEC4S);
        constructedRenderer.resources.pjvAnimTime = gpu::createUniform("pjvAnimTime", gpu::UniformType::Vec4);
        static const char* cameraUniformNames[CAMERA_UNIFORM_COUNT] = {
            "pjvCameraPos",     "pjvCameraDir",     "pjvCameraLens",   "pjvCameraJitter",
            "pjvPrevCameraPos", "pjvPrevCameraDir", "pjvPrevCameraLens",
            "pjvCameraUp",      "pjvCameraFrustum", "pjvPrevCameraUp", "pjvPrevCameraFrustum",
            "pjvCameraFoveation"};
        for (int i = 0; i < CAMERA_UNIFORM_COUNT; i++) {
            constructedRenderer.resources.pjvCamera[i] = gpu::createUniform(cameraUniformNames[i], gpu::UniformType::Vec4);
        }
        const Resources &resources = renderer.resources;
        const std::vector<RenderPass> &renderPasses = renderer.dependencyGraph.renderPasses;

        constructedRenderer.resources.textures = constructTextures(resources.textures);
        core::info("Constructed textures!");
        constructedRenderer.resources.framebuffers = constructFramebuffers(resources.FrameBuffers, constructedRenderer.resources.textures);
        core::info("Constructed frame buffers!");
        constructedRenderer.resources.uniformHandles = constructUniforms(resources.uniforms);
        core::info("Constructed uniform handles!");
        constructedRenderer.resources.shaderHandles = constructShaders(resources.shaders);
        // Storage buffers: a fixed one now; a per-pixel one when its passes first draw (performRenderPasses).
        for (const StorageBufferDesc& desc : resources.buffers) {
            RendererResources::Buffer& buffer = constructedRenderer.resources.buffers[desc.bufferID];
            buffer.desc = desc;
            if (!desc.perPixel) buffer.handle = gpu::createStorageBuffer(size_t(desc.elements) * desc.stride, desc.name);
        }
        core::info("Constructed shaders!");
        constructedRenderer.dependencyGraph = constructRenderPasses(constructedRenderer.resources, resources.FrameBuffers, renderPasses);
        nameRenderPasses(constructedRenderer.dependencyGraph, resources.shaders, renderPasses);
        core::info("Constructed render passes!");
        constructedRenderer.resources.textures = assignTexturesToTheirFramebuffers(constructedRenderer.resources.framebuffers, constructedRenderer.resources.textures);

        return std::make_shared<ConstructedRenderer>(constructedRenderer);
    }

    // The size a pass writing to this framebuffer has to rasterize at. See the header for why this is
    // authoritative rather than advisory.
    //
    // A framebuffer has no size of its own -- FrameBuffer is a list of texture IDs -- so its size is
    // its attachments'. Reading the first attachment is sufficient because every attachment of a
    // framebuffer is required to be the same size (an API requirement, enforced at load).
    core::ivec2 resolveTargetSize(const ConstructedTextures& textures, const ConstructedFramebuffers& frameBuffers, int frameBufferID, core::ivec2 backBufferSize) {
        if (frameBufferID < 0) {
            return backBufferSize;   // The default framebuffer: whatever the driver last reset to.
        }
        auto mapping = frameBuffers.frameBufferTextureMapping.find(frameBufferID);
        if (mapping == frameBuffers.frameBufferTextureMapping.end() || mapping->second.empty()) {
            return backBufferSize;
        }
        auto resolution = textures.textureResolutions.find(mapping->second.front());
        if (resolution == textures.textureResolutions.end()) {
            return backBufferSize;
        }
        return resolution->second;
    }

    // Brings every window-relative render target to `renderWidth` x `renderHeight`, and rebuilds the
    // framebuffers that point at the ones which actually changed. Returns whether anything was
    // rebuilt, which is what a caller averaging frames needs: an accumulation or a reprojection
    // history cannot be carried across a resolution change, so the driver folds this into the same
    // condition a camera move goes through.
    //
    // Deliberately does NOT touch the back buffer. The back buffer's reset used to live here, which is correct
    // only when the render target *is* the window and wrong for any renderer drawing into a panel --
    // it shrinks the back buffer, and the interface with it. That coupling is the whole reason the
    // scene editor grew a private copy of this function; the back buffer belongs to the driver.
    //
    // Ownership is uniform: textures belong to ConstructedTextures and framebuffers to
    // ConstructedFramebuffers. Every createTarget here passes ownsTextures=false to match
    // constructFramebuffers -- passing true made the framebuffer co-own attachments this function
    // destroys itself.
    void scaleReducedTargets(ConstructedTextures& textures, float factor) {
        if (!(factor > 0.0f)) {
            core::warn("scaleReducedTargets: factor {} is not positive; nothing changed", factor);
            return;
        }
        for (auto& relativeTexture : textures.relativeTextureScales)
            if (relativeTexture.second < 1.0f) relativeTexture.second *= factor;
    }

    bool resizeRenderTargets(ConstructedTextures& textures, ConstructedFramebuffers& frameBuffers, int renderWidth, int renderHeight) {
        renderWidth = std::max(1, renderWidth);
        renderHeight = std::max(1, renderHeight);

        // Which textures actually moved. Only the framebuffers holding one of these need rebuilding;
        // the old code rebuilt every framebuffer in the renderer on any window change, including
        // fixed-size ones whose attachments had not been touched.
        std::vector<uint32_t> resizedTextureIDs;
        for (const auto& relativeTexture : textures.relativeTextureScales) {
            uint32_t textureID = relativeTexture.first;
            float scale = relativeTexture.second;

            // Rounded UP, in one place, so a half-resolution target of an odd-width image covers it
            // rather than falling a column short. Consumers must not re-derive a size by scaling --
            // they read the real one from passTargetRes, because ceil(w*s) is not w*s.
            int scaledWidth  = std::max(1, int(std::ceil(float(renderWidth)  * scale)));
            int scaledHeight = std::max(1, int(std::ceil(float(renderHeight) * scale)));

            core::ivec2 current = textures.textureResolutions.at(textureID);
            if (current.x == scaledWidth && current.y == scaledHeight) continue;

            gpu::Format format = textures.textureFormats.at(textureID);
            // The flags this texture was created with, not a fresh gpu::RenderTarget -- see
            // ConstructedTextures::textureFlags for what recreating with the wrong ones silently costs.
            const gpu::TextureDesc desc{.width = scaledWidth, .height = scaledHeight, .format = format,
                                        .flags = textures.textureFlags.at(textureID)};

            if (gpu::isValid(textures.textureHandles.at(textureID))) {
                gpu::destroy(textures.textureHandles.at(textureID));
            }
            textures.textureHandles.at(textureID) = gpu::createTexture(desc);

            // A ping-pong texture exists twice and both copies have to follow, or the pass reads one
            // resolution and writes another on alternating frames.
            if (textures.pingPongFlags.at(textureID)) {
                if (gpu::isValid(textures.textureHandlesAlternate.at(textureID))) {
                    gpu::destroy(textures.textureHandlesAlternate.at(textureID));
                }
                textures.textureHandlesAlternate.at(textureID) = gpu::createTexture(desc);
            }

            // Kept in step with the handles. This map is what resolveTargetSize reads to decide a
            // pass's view rect, so leaving it at the declared size (as this function used to) makes
            // every pass rasterize at a resolution its target no longer has.
            textures.textureResolutions.at(textureID) = core::ivec2(scaledWidth, scaledHeight);
            resizedTextureIDs.push_back(textureID);
        }

        if (resizedTextureIDs.empty()) {
            return false;
        }

        for (auto& frameBuffer : frameBuffers.frameBufferTextureMapping) {
            int frameBufferID = frameBuffer.first;
            const std::vector<uint32_t>& textureIDs = frameBuffer.second;

            bool holdsAResizedTexture = false;
            for (uint32_t textureID : textureIDs) {
                for (uint32_t resizedID : resizedTextureIDs) {
                    if (textureID == resizedID) { holdsAResizedTexture = true; break; }
                }
                if (holdsAResizedTexture) break;
            }
            if (!holdsAResizedTexture) continue;

            // Destroyed before being overwritten. Assigning over a live handle leaks the framebuffer
            // object, and a renderer resized on every frame of a splitter drag exhausts the backend's
            // targets in seconds.
            if (gpu::isValid(frameBuffers.frameBufferHandles.at(frameBufferID))) {
                gpu::destroy(frameBuffers.frameBufferHandles.at(frameBufferID));
            }
            // Bindings in GLSL are determined by the textureID order.
            frameBuffers.frameBufferHandles.at(frameBufferID) = createCheckedTarget(getTextureAttachments(textures.textureHandles, textureIDs));

            if (!frameBuffers.pingPongFBOs.at(frameBufferID)) continue;
            if (gpu::isValid(frameBuffers.frameBufferHandlesAlternate.at(frameBufferID))) {
                gpu::destroy(frameBuffers.frameBufferHandlesAlternate.at(frameBufferID));
            }
            frameBuffers.frameBufferHandlesAlternate.at(frameBufferID) = createCheckedTarget(getTextureAttachments(textures.textureHandlesAlternate, textureIDs));
        }

        return true;
    }
}

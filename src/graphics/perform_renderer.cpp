#include "graphics/perform_renderer.h"
#include "graphics/camera.h"
#include <algorithm>
#include <cmath>

namespace projv::graphics {
    void updateUniforms(const std::unordered_map<std::string, gpu::Uniform>& uniformHandles, const std::unordered_map<std::string, std::vector<uint8_t>>& uniformValues) {
#if defined(PROJV_ENABLE_RENDER)
        static bool uniformsLogged = false;
        if (!uniformsLogged) {
            for(auto& uniform : uniformHandles) {
                std::string name = uniform.first;
                core::render("Name: {}", name);
            }
            uniformsLogged = true;
        }
#endif
        for(auto& uniform : uniformHandles) {
            auto it = uniformValues.find(uniform.first);
            if (it == uniformValues.end()) {
                core::error("Missing uniform value: '{}'. Set it with setUniformToValue before drawing.", uniform.first);
                continue;
            }
            gpu::setUniform(uniform.second, it->second.data());
        }
    }

    void performRenderPasses(bool renderToPrimaryNotNeeded, std::shared_ptr<ConstructedRenderer> constructedRenderer, RenderInstance& renderInstance, int backBufferWidth, int backBufferHeight, core::mat4 viewMat, core::mat4 projMat, GPUData* gpuData) {
#if defined(PROJV_ENABLE_RENDER)
        static bool renderGraphLogged = false;
#endif
        // viewMat and projMat are unread: no renderer shader reads a view transform (the camera is the
        // pjvCamera uniforms). Kept in the signature for the programs that pass them.
        (void)viewMat;
        (void)projMat;
        const core::ivec2 backBufferSize(backBufferWidth, backBufferHeight);
        // The camera, and the one this renderer last drew from (itself, the first time).
        const std::array<core::vec4, CAMERA_UNIFORM_COUNT> camera = cameraUniformValues(
            constructedRenderer->camera,
            constructedRenderer->hasDrawnCamera ? constructedRenderer->drawnCamera : constructedRenderer->camera);

        // Storage buffers (docs/plans/compute-passes.md, C2): a per-pixel one sized to the largest output of the
        // passes using it, made again when that grows; then the words each is cleared to, every frame.
        if (!constructedRenderer->resources.buffers.empty()) {
            std::unordered_map<uint32_t, size_t> pixels;
            for (const ConstructedPass& pass : constructedRenderer->dependencyGraph) {
                if (!pass.enabled || !pass.compute) continue;
                const core::ivec2 size = resolveTargetSize(constructedRenderer->resources.textures, constructedRenderer->resources.framebuffers,
                                                           pass.targetFrameBufferID, backBufferSize);
                std::vector<uint32_t> used = pass.bufferIDs;
                if (pass.dispatchIndirect >= 0) used.push_back(uint32_t(pass.dispatchIndirect));
                for (uint32_t id : used) pixels[id] = std::max(pixels[id], size_t(std::max(size.x, 1)) * size_t(std::max(size.y, 1)));
            }
            for (auto& [id, buffer] : constructedRenderer->resources.buffers) {
                if (buffer.desc.perPixel && pixels.count(id) != 0) {
                    const size_t bytes = std::max(pixels[id] * buffer.desc.stride, buffer.desc.clear.size() * 4);
                    if (gpu::storageBufferSize(buffer.handle) < bytes) {
                        gpu::destroy(buffer.handle);
                        buffer.handle = gpu::createStorageBuffer(bytes, buffer.desc.name);
                    }
                }
                if (!buffer.desc.clear.empty() && buffer.handle.valid()) {
                    gpu::updateStorageBuffer(buffer.handle, 0,
                                             std::span(reinterpret_cast<const uint8_t*>(buffer.desc.clear.data()), buffer.desc.clear.size() * 4));
                }
            }
        }

        for (size_t i = 0; i < constructedRenderer->dependencyGraph.size(); i++) {
            ConstructedPass &renderPass = constructedRenderer->dependencyGraph[i];
            if (!renderPass.enabled) continue;
#if defined(PROJV_ENABLE_RENDER)
            if (!renderGraphLogged) {
                core::render("RenderPassID: {}", renderPass.renderPassID);
            }
#endif
            // The rasterized area comes from this pass's OWN target, not from one size shared by every
            // pass in the frame. That shared size is what made a target's declared resolution
            // advisory: a pass writing a half-size framebuffer still rasterized a full-size rect into
            // it and got clipped, so no target could differ from any other. Passes are free to differ
            // now, and each one covers exactly the framebuffer it writes.
            const core::ivec2 targetSize = resolveTargetSize(constructedRenderer->resources.textures,
                                                             constructedRenderer->resources.framebuffers,
                                                             renderPass.targetFrameBufferID,
                                                             backBufferSize);
#if defined(PROJV_ENABLE_RENDER)
            if (!renderGraphLogged) {
                core::render("Target size: {}x{}", targetSize.x, targetSize.y);
            }
#endif
            // Every frame, not once: two renderers in one program share view IDs, and the profiler
            // (gpu::frameStats().passes) should name whichever drew there.
            if (!renderPass.name.empty()) gpu::setViewName(gpu::ViewId(renderPass.renderPassID), renderPass.name);
            renderPass.drawnSize = targetSize;

            // What the shader must measure its own pixels against. See RendererResources::passTargetRes.
            const float passTargetRes[4] = {
                float(targetSize.x),
                float(targetSize.y),
                1.0f / float(std::max(targetSize.x, 1)),
                1.0f / float(std::max(targetSize.y, 1))
            };
            gpu::setUniform(constructedRenderer->resources.passTargetRes, passTargetRes);
            for (int c = 0; c < CAMERA_UNIFORM_COUNT; c++) {
                gpu::setUniform(constructedRenderer->resources.pjvCamera[c], glm::value_ptr(camera[c]));
            }

            // The animation motion table and the current time. Uploaded unconditionally so a shader
            // that declares them always reads something defined -- an all-zero table means "nothing
            // animates", which is exactly what a renderer that never configures one wants, and what
            // a null gpuData has to mean.
            {
                float motionSets[PROJV_MOTION_SET_VEC4S][4] = {};
                float animTime[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
                if (gpuData != nullptr) {
                    const AnimationState& anim = gpuData->animation;
                    animTime[0] = anim.time;
                    for (uint32_t i = 0; i < MAX_MOTION_SETS; i++) {
                        const MotionSet& m = anim.sets[i];
                        motionSets[3 * i + 0][0] = float(static_cast<uint32_t>(m.kind));
                        motionSets[3 * i + 0][1] = m.amplitude;
                        motionSets[3 * i + 0][2] = m.frequency;
                        motionSets[3 * i + 0][3] = m.speed;
                        // Normalised here rather than trusted from the caller: the traversal
                        // multiplies by this every step, and a direction that is not unit length
                        // silently rescales the amplitude the envelope was baked for -- which shows
                        // up as geometry displaced past its envelope and drawn nowhere.
                        core::vec3 d = m.direction;
                        float len = std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z);
                        if (len > 1e-6f) { d.x /= len; d.y /= len; d.z /= len; }
                        motionSets[3 * i + 1][0] = d.x;
                        motionSets[3 * i + 1][1] = d.y;
                        motionSets[3 * i + 1][2] = d.z;
                        motionSets[3 * i + 1][3] = m.turbulence;
                        // Advection's own row. Zero for a sway set, which never reads it.
                        motionSets[3 * i + 2][0] = m.dissolve;
                        motionSets[3 * i + 2][1] = m.turbulenceGrowth;
                        motionSets[3 * i + 2][2] = m.travel;
                    }
                }
                gpu::setUniform(constructedRenderer->resources.pjvMotionSets, motionSets, PROJV_MOTION_SET_VEC4S);
                gpu::setUniform(constructedRenderer->resources.pjvAnimTime, animTime);
            }

            gpu::Target target;
            // If its not a ping pong buffer, render to primary. If it is, then it depends on when they were last swapped.
            if (!(constructedRenderer->resources.framebuffers.pingPongFBOs.at(renderPass.targetFrameBufferID))) {
#if defined(PROJV_ENABLE_RENDER)
                if (!renderGraphLogged) {
                    core::render("Rendering to primary FBO (default): {}", renderPass.targetFrameBufferID);
                }
#endif
                target = constructedRenderer->resources.framebuffers.frameBufferHandles[renderPass.targetFrameBufferID];
            } else if (!constructedRenderer->resources.framebuffers.primaryWasLastRenderedToo.at(renderPass.targetFrameBufferID)) {
#if defined(PROJV_ENABLE_RENDER)
                if (!renderGraphLogged) {
                    core::render("Rendering to primary FBO: {}", renderPass.targetFrameBufferID);
                }
#endif
                target = constructedRenderer->resources.framebuffers.frameBufferHandles[renderPass.targetFrameBufferID];
            } else {
#if defined(PROJV_ENABLE_RENDER)
                if (!renderGraphLogged) {
                    core::render("Rendering to alternate FBO: {}", renderPass.targetFrameBufferID);
                }
#endif
                target = constructedRenderer->resources.framebuffers.frameBufferHandlesAlternate[renderPass.targetFrameBufferID];
            }
            // A pass that writes the window writes the frame texture instead while one is wanted (D18).
            if (renderPass.targetFrameBufferID < 0) {
                target = renderInstance.windowTarget(backBufferSize);
            }

            gpu::setView(gpu::ViewId(renderPass.renderPassID), target, targetSize);
            gpu::setViewClear(gpu::ViewId(renderPass.renderPassID), false);

#if defined(PROJV_ENABLE_RENDER)
            if (!renderGraphLogged) {
                core::render("Render pass # of dependencies: {}", renderPass.depdendencies.size());
            }
#endif
            // ---- SCENE TEXTURES ARE BOUND FIRST, AND THAT ORDER IS LOAD-BEARING ----------------
            // A texture binding is keyed by STAGE (bgfx: Frame::setTexture -> m_bind.m_bind[_stage]), so
            // two setTexture calls on one stage do not coexist -- the later call wins outright. The
            // scene occupies stages 9..15, which leaves 0..8 for a pass's own inputs; a pass that
            // declares a tenth input therefore lands on stage 9 and collides with the material bank.
            //
            // These used to be bound AFTER the input loop, so the scene won every such collision and
            // the pass's own tenth input was silently replaced by a uint scene texture read through a
            // float sampler. accumulate.frag was doing exactly that: its inputs are [6,7,1], gKey is
            // the tenth, and SAMPLER2D(gKey, 9) was reading the material IDs. The per-face identity gate
            // that file is built around had never actually run -- it had degraded to its geometric
            // fallback, which is why converged indirect light kept being thrown away.
            //
            // Binding the scene first inverts the tie-break: a pass that overruns its input budget now
            // loses the SCENE texture it collides with rather than its own input. That is the right
            // way round, because the passes that overrun (accumulate, compose) are compositing passes
            // that never trace a ray, while every pass that does trace one stays well inside nine
            // inputs. The check in constructRenderPasses is what keeps that from being an accident.
            // These stages are listed again in kSceneSamplerStages (manage_resources.cpp): change both.
            // The voxel pool's banks: the tables, and the material bytes.
            gpu::setTexture(14, gpuData->voxelBankSamplers[GPU_POOL_GEOMETRY], gpuData->voxelBanks[GPU_POOL_GEOMETRY]);
            gpu::setTexture(9, gpuData->voxelBankSamplers[GPU_POOL_MATERIALS], gpuData->voxelBanks[GPU_POOL_MATERIALS]);
            gpu::setTexture(10, gpuData->materialPaletteSampler, gpuData->materialPaletteTexture);
            gpu::setTexture(15, gpuData->headerSampler, gpuData->headerTexture);
            gpu::setTexture(12, gpuData->gridInfoSampler, gpuData->gridInfoTexture);
            gpu::setTexture(13, gpuData->cellMapSampler, gpuData->cellMapTexture);
            gpu::setTexture(11, gpuData->looseListSampler, gpuData->looseListTexture);
            if (gpuData->rayScene.valid()) gpu::setRayScene(gpuData->rayScene);   // ray queries (a prototype)

            // Nine inputs (stages 0..8) fit below the scene. A pass may take more -- they land on the scene's
            // stages and win -- as long as its shader does not read the scene textures they displace;
            // constructRenderPasses (manage_resources.cpp) checks that once, from the shader's own samplers.

            // Sizes of this pass's bound inputs, indexed by sampler slot. See
            // RendererResources::passInputRes. Filled in the binding loop below, where the slot is known,
            // and submitted once afterwards.
            float passInputRes[PROJV_MAX_PASS_INPUTS][4];
            for (int slot = 0; slot < PROJV_MAX_PASS_INPUTS; slot++) {
                passInputRes[slot][0] = 0.0f; passInputRes[slot][1] = 0.0f;
                passInputRes[slot][2] = 0.0f; passInputRes[slot][3] = 0.0f;
            }

            for (size_t j = 0; j < renderPass.depdendencies.size(); j++) {
                gpu::UniformInfo info;
                uint32_t textureID = renderPass.depdendencies.at(j).second;

                if (j < PROJV_MAX_PASS_INPUTS) {
                    auto inputResolution = constructedRenderer->resources.textures.textureResolutions.find(textureID);
                    if (inputResolution != constructedRenderer->resources.textures.textureResolutions.end()) {
                        const core::ivec2 size = inputResolution->second;
                        passInputRes[j][0] = float(size.x);
                        passInputRes[j][1] = float(size.y);
                        passInputRes[j][2] = 1.0f / float(std::max(size.x, 1));
                        passInputRes[j][3] = 1.0f / float(std::max(size.y, 1));
                    }
                }

                if (!(constructedRenderer->resources.textures.pingPongFlags.at(textureID))) {
#if defined(PROJV_ENABLE_RENDER)
                    if (!renderGraphLogged) {
                        core::render("Rendering from primary textureID (default): {}", textureID);
                    }
#endif
                    gpu::Uniform textureUniformHandle = constructedRenderer->resources.textures.textureSamplerHandles.at(textureID);
                    gpu::Texture textureHandle = constructedRenderer->resources.textures.textureHandles.at(textureID);
#if defined(PROJV_ENABLE_RENDER)
                    info = gpu::uniformInfo(textureUniformHandle);
#endif
                    gpu::setTexture(j, renderPass.depdendencies[j].first, textureHandle);
                } else if (!constructedRenderer->resources.framebuffers.primaryWasLastRenderedToo.at(constructedRenderer->resources.textures.textureIDToFrameBufferID.at(textureID))) {
#if defined(PROJV_ENABLE_RENDER)
                    if (!renderGraphLogged) {
                        core::render("Rendering from alternate textureID: {}", textureID);
                    }
#endif
                    gpu::Uniform textureUniformHandleAlternate = constructedRenderer->resources.textures.textureSamplerHandlesAlternate.at(textureID);
                    gpu::Texture textureHandleAlternate = constructedRenderer->resources.textures.textureHandlesAlternate.at(textureID);
#if defined(PROJV_ENABLE_RENDER)
                    info = gpu::uniformInfo(textureUniformHandleAlternate);
#endif
                    gpu::setTexture(j, renderPass.depdendencies[j].first, textureHandleAlternate);
                } else {
#if defined(PROJV_ENABLE_RENDER)
                    if (!renderGraphLogged) {
                        core::render("Rendering from primary textureID: {}", textureID);
                    }
#endif
                    gpu::Uniform textureUniformHandle = constructedRenderer->resources.textures.textureSamplerHandles.at(textureID);
                    gpu::Texture textureHandle = constructedRenderer->resources.textures.textureHandles.at(textureID);
#if defined(PROJV_ENABLE_RENDER)
                    info = gpu::uniformInfo(textureUniformHandle);
#endif
                    gpu::setTexture(j, renderPass.depdendencies[j].first, textureHandle);
                }

#if defined(PROJV_ENABLE_RENDER)
                if (!renderGraphLogged) {
                    core::render("Sampling from texture name: {}", info.name);
                    core::render("That texture is bound to: {}", j);
                }
#endif
            }

            gpu::setUniform(constructedRenderer->resources.passInputRes, passInputRes, PROJV_MAX_PASS_INPUTS);

            // Set multi pass pass number.
            float multiPassPassNumberVector[4] = {
                (float)renderPass.multiPassPassNumber,  // x component  
                0.0f,           // y component    
                0.0f,           // z component  
                0.0f            // w component  
            };

            gpu::setUniform(renderPass.multiPassPassNumberUniform, multiPassPassNumberVector);

            if (constructedRenderer->resources.framebuffers.pingPongFBOs.at(renderPass.targetFrameBufferID)) {
                constructedRenderer->resources.framebuffers.primaryWasLastRenderedToo[renderPass.targetFrameBufferID] = !constructedRenderer->resources.framebuffers.primaryWasLastRenderedToo[renderPass.targetFrameBufferID];
            }

            {
                float paletteDims[4] = {
                    static_cast<float>(gpuData->paletteWidth),
                    std::log2(static_cast<float>(gpuData->paletteWidth)),
                    0.0f, 0.0f
                };
                gpu::setUniform(gpuData->paletteDimsUniform, paletteDims);
            }

            if (renderPass.compute) {
                // Its framebuffer's textures as storage images, PJV_OUTPUT slot i for attachment i, and 8x8
                // groups over them (docs/plans/compute-passes.md).
                const auto mapping = constructedRenderer->resources.framebuffers.frameBufferTextureMapping.find(renderPass.targetFrameBufferID);
                const size_t outputs = mapping != constructedRenderer->resources.framebuffers.frameBufferTextureMapping.end() ? mapping->second.size() : 0;
                for (size_t slot = 0; slot < outputs; slot++) gpu::setImage(uint8_t(slot), gpu::targetTexture(target, uint8_t(slot)));
                auto& buffers = constructedRenderer->resources.buffers;
                for (size_t slot = 0; slot < renderPass.bufferIDs.size(); slot++) {
                    auto buffer = buffers.find(renderPass.bufferIDs[slot]);
                    if (buffer != buffers.end()) gpu::setStorageBuffer(uint8_t(slot), buffer->second.handle);
                }
                if (renderPass.dispatchIndirect >= 0) {
                    auto args = buffers.find(uint32_t(renderPass.dispatchIndirect));
                    if (args != buffers.end())
                        gpu::dispatchIndirect(gpu::ViewId(renderPass.renderPassID), renderPass.shaderProgram, args->second.handle);
                } else {
                    // Over the pass's output, in groups of the shader's size (8x8 unless it says otherwise).
                    const std::array<uint32_t, 3> group = gpu::groupSize(renderPass.shaderProgram);
                    const uint32_t gx = std::max(group[0], 1u), gy = std::max(group[1], 1u);
                    gpu::dispatch(gpu::ViewId(renderPass.renderPassID), renderPass.shaderProgram, (uint32_t(targetSize.x) + gx - 1) / gx,
                                  (uint32_t(targetSize.y) + gy - 1) / gy);
                }
            } else {
                gpu::drawFullscreen(gpu::ViewId(renderPass.renderPassID), renderPass.shaderProgram);
            }
        }
        constructedRenderer->drawnCamera = constructedRenderer->camera;
        constructedRenderer->hasDrawnCamera = true;
#if defined(PROJV_ENABLE_RENDER)
        renderGraphLogged = true;
#endif
    }

    void renderConstructedRenderer(RenderInstance &renderInstance, std::shared_ptr<ConstructedRenderer> constructedRenderer, GPUData* gpuData) {
        static int windowWidth = 0;
        static int windowHeight = 0;
        static int prevWindowWidth = 0;
        static int prevWindowHeight = 0;
        //static bool renderToPrimary = true;

        // Unless the platform system has taken over (graphics::installPlatform), this is where the
        // engine polls GLFW, so it is where a close request is observed. Record it; acting on it is
        // the application's decision (see the field's comment in render_instance.h).
        if (renderInstance.pollEventsInRender && renderInstance.window != nullptr) {
            glfwPollEvents();
            renderInstance.shouldClose = glfwWindowShouldClose(renderInstance.window) != 0;
        }

        {
            const core::ivec2 size = renderInstance.getWindowResolution();   // headless: the size it was given
            windowWidth = size.x;
            windowHeight = size.y;
        }

        projv::core::mat4 view = core::mat4(1.0f);
        projv::core::mat4 proj = core::mat4(1.0f);

        updateUniforms(constructedRenderer->resources.uniformHandles, constructedRenderer->resources.uniformValues);

        // This driver's renderer draws into the window, so the back buffer and the render targets are
        // the same size -- but they are now set separately, because only the driver knows that. A
        // renderer drawing into a panel (the scene editor) resets the back buffer to the window and
        // its targets to the panel, using these same two calls with different numbers.
        if (prevWindowWidth != windowWidth || prevWindowHeight != windowHeight) {
            gpu::resetBackBuffer({windowWidth, windowHeight}, renderInstance.vsync);
        }
        const core::ivec2 targets = renderTargetSize(core::ivec2(windowWidth, windowHeight), constructedRenderer->renderScale);
        resizeRenderTargets(constructedRenderer->resources.textures, constructedRenderer->resources.framebuffers, targets.x, targets.y);
        performRenderPasses(true, constructedRenderer, renderInstance, windowWidth, windowHeight, view, proj, gpuData);

        //renderToPrimary = !renderToPrimary;

        prevWindowWidth = windowWidth;
        prevWindowHeight = windowHeight;

        endFrame(renderInstance, core::ivec2(windowWidth, windowHeight));
    }

    core::ivec2 renderTargetSize(core::ivec2 window, float renderScale) {
        const float scale = renderScale > 0.0f ? renderScale : 1.0f;
        return core::ivec2(std::max(1, int(std::lround(float(window.x) * scale))), std::max(1, int(std::lround(float(window.y) * scale))));
    }

    int setPassEnabled(ConstructedRenderer& renderer, const std::string& name, bool enabled) {
        int named = 0;
        for (ConstructedPass& pass : renderer.dependencyGraph)
            if (pass.name == name) {
                pass.enabled = enabled;
                named++;
            }
        return named;
    }

    uint32_t endFrame(RenderInstance &renderInstance, core::ivec2 backBufferSize) {
        renderInstance.drawOverlays(backBufferSize);
        renderInstance.finishFrame(backBufferSize);   // D18: a redirected frame nobody drew from
        return gpu::frame();
    }
}

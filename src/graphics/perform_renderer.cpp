#include "graphics/perform_renderer.h"
#include "graphics/camera.h"
#include <algorithm>
#include <cmath>
#include <set>

namespace projv::graphics {
    void updateUniforms(const std::unordered_map<std::string, bgfx::UniformHandle>& uniformHandles, const std::unordered_map<std::string, std::vector<uint8_t>>& uniformValues) {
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
                core::error("Missing uniform value: '{}'. Maybe you are passing a const reference to setUniformToValue?", uniform.first);
                continue;
            }
            bgfx::setUniform(uniform.second, it->second.data());
        }
    }

    void performRenderPasses(bool renderToPrimaryNotNeeded, std::shared_ptr<ConstructedRenderer> constructedRenderer, RenderInstance& renderInstance, int backBufferWidth, int backBufferHeight, core::mat4 viewMat, core::mat4 projMat, GPUData* gpuData) {
#if defined(PROJV_ENABLE_RENDER)
        static bool renderGraphLogged = false;
#endif
        const core::ivec2 backBufferSize(backBufferWidth, backBufferHeight);
        // The camera, and the one this renderer last drew from (itself, the first time).
        const std::array<core::vec4, CAMERA_UNIFORM_COUNT> camera = cameraUniformValues(
            constructedRenderer->camera,
            constructedRenderer->hasDrawnCamera ? constructedRenderer->drawnCamera : constructedRenderer->camera);

        for (size_t i = 0; i < constructedRenderer->dependencyGraph.size(); i++) {
            BGFXDependencyGraph &renderPass = constructedRenderer->dependencyGraph[i];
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
            bgfx::setViewTransform(renderPass.renderPassID, glm::value_ptr(viewMat), glm::value_ptr(projMat));
            bgfx::setViewRect(renderPass.renderPassID, 0, 0, uint16_t(targetSize.x), uint16_t(targetSize.y));
            // Every frame, not once: two renderers in one program share view IDs, and the profiler
            // (bgfx::Stats::viewStats) should name whichever drew there.
            if (!renderPass.name.empty()) bgfx::setViewName(renderPass.renderPassID, renderPass.name.c_str());
            renderPass.drawnSize = targetSize;

            // What the shader must measure its own pixels against. See BGFXResources::passTargetRes.
            const float passTargetRes[4] = {
                float(targetSize.x),
                float(targetSize.y),
                1.0f / float(std::max(targetSize.x, 1)),
                1.0f / float(std::max(targetSize.y, 1))
            };
            bgfx::setUniform(constructedRenderer->resources.passTargetRes, passTargetRes);
            for (int c = 0; c < CAMERA_UNIFORM_COUNT; c++) {
                bgfx::setUniform(constructedRenderer->resources.pjvCamera[c], glm::value_ptr(camera[c]));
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
                bgfx::setUniform(constructedRenderer->resources.pjvMotionSets, motionSets, PROJV_MOTION_SET_VEC4S);
                bgfx::setUniform(constructedRenderer->resources.pjvAnimTime, animTime);
            }

            // If its not a ping pong buffer, render to primary. If it is, then it depends on when they were last swapped.
            if (!(constructedRenderer->resources.framebuffers.pingPongFBOs.at(renderPass.targetFrameBufferID))) {
#if defined(PROJV_ENABLE_RENDER)
                if (!renderGraphLogged) {
                    core::render("Rendering to primary FBO (default): {}", renderPass.targetFrameBufferID);
                }
#endif
                bgfx::setViewFrameBuffer(renderPass.renderPassID, constructedRenderer->resources.framebuffers.frameBufferHandles[renderPass.targetFrameBufferID]);
            } else if (!constructedRenderer->resources.framebuffers.primaryWasLastRenderedToo.at(renderPass.targetFrameBufferID)) {
#if defined(PROJV_ENABLE_RENDER)
                if (!renderGraphLogged) {
                    core::render("Rendering to primary FBO: {}", renderPass.targetFrameBufferID);
                }
#endif
                bgfx::setViewFrameBuffer(renderPass.renderPassID, constructedRenderer->resources.framebuffers.frameBufferHandles[renderPass.targetFrameBufferID]);
            } else {
#if defined(PROJV_ENABLE_RENDER)
                if (!renderGraphLogged) {
                    core::render("Rendering to alternate FBO: {}", renderPass.targetFrameBufferID);
                }
#endif
                bgfx::setViewFrameBuffer(renderPass.renderPassID, constructedRenderer->resources.framebuffers.frameBufferHandlesAlternate[renderPass.targetFrameBufferID]);
            }
            // A pass that writes the window writes the frame texture instead while one is wanted (D18).
            if (renderPass.targetFrameBufferID < 0) {
                bgfx::setViewFrameBuffer(renderPass.renderPassID, renderInstance.windowTarget(backBufferSize));
            }

            //bgfx::setViewClear(renderPass.renderPassID, BGFX_CLEAR_COLOR | BGFX_CLEAR_DEPTH, 0x000000FF, 1.0f, 0);
            bgfx::setViewClear(renderPass.renderPassID, BGFX_CLEAR_NONE, 0xFF00FFFF, 1.0f, 0);
            bgfx::setVertexBuffer(0, renderInstance.vertexBuffer);
            bgfx::setIndexBuffer(renderInstance.indexBuffer);

#if defined(PROJV_ENABLE_RENDER)
            if (!renderGraphLogged) {
                core::render("Render pass # of dependencies: {}", renderPass.depdendencies.size());
            }
#endif
            // ---- SCENE TEXTURES ARE BOUND FIRST, AND THAT ORDER IS LOAD-BEARING ----------------
            // bgfx keys a texture binding by STAGE (Frame::setTexture -> m_bind.m_bind[_stage]), so
            // two setTexture calls on one stage do not coexist -- the later call wins outright. The
            // scene occupies stages 9..15, which leaves 0..8 for a pass's own inputs; a pass that
            // declares a tenth input therefore lands on stage 9 and collides with materialIDs.
            //
            // These used to be bound AFTER the input loop, so the scene won every such collision and
            // the pass's own tenth input was silently replaced by a uint scene texture read through a
            // float sampler. accumulate.frag was doing exactly that: its inputs are [6,7,1], gKey is
            // the tenth, and SAMPLER2D(gKey, 9) was reading materialIDs. The per-face identity gate
            // that file is built around had never actually run -- it had degraded to its geometric
            // fallback, which is why converged indirect light kept being thrown away.
            //
            // Binding the scene first inverts the tie-break: a pass that overruns its input budget now
            // loses the SCENE texture it collides with rather than its own input. That is the right
            // way round, because the passes that overrun (accumulate, compose) are compositing passes
            // that never trace a ray, while every pass that does trace one stays well inside nine
            // inputs. The warning below is what keeps that from being an accident.
            bgfx::setTexture(14, gpuData->tree64Sampler, gpuData->tree64Texture);
            bgfx::setTexture(9, gpuData->materialIDSampler, gpuData->materialIDTexture);
            bgfx::setTexture(10, gpuData->materialPaletteSampler, gpuData->materialPaletteTexture);
            bgfx::setTexture(15, gpuData->headerSampler, gpuData->headerTexture);
            bgfx::setTexture(12, gpuData->gridInfoSampler, gpuData->gridInfoTexture);
            bgfx::setTexture(13, gpuData->cellMapSampler, gpuData->cellMapTexture);
            bgfx::setTexture(11, gpuData->looseListSampler, gpuData->looseListTexture);

            // Nine inputs (stages 0..8) is the budget: the scene needs 9..15 and bgfx has sixteen
            // stages. Overrunning it is legal but it costs a scene texture, so say so once.
            if (renderPass.depdendencies.size() > PROJV_MAX_PASS_SAMPLERS) {
                static std::set<uint16_t> warnedPasses;
                if (warnedPasses.insert(renderPass.renderPassID).second) {
                    core::warn("Render pass {} binds {} input textures. Only {} fit below the scene's "
                               "stages (9..15), so input {} onwards overwrite scene textures and the "
                               "shader will read them as garbage. Split the pass's inputs across "
                               "fewer framebuffers.",
                               renderPass.renderPassID, renderPass.depdendencies.size(),
                               PROJV_MAX_PASS_SAMPLERS, PROJV_MAX_PASS_SAMPLERS);
                }
            }

            // Sizes of this pass's bound inputs, indexed by sampler slot. See
            // BGFXResources::passInputRes. Filled in the binding loop below, where the slot is known,
            // and submitted once afterwards.
            float passInputRes[PROJV_MAX_PASS_INPUTS][4];
            for (int slot = 0; slot < PROJV_MAX_PASS_INPUTS; slot++) {
                passInputRes[slot][0] = 0.0f; passInputRes[slot][1] = 0.0f;
                passInputRes[slot][2] = 0.0f; passInputRes[slot][3] = 0.0f;
            }

            for (size_t j = 0; j < renderPass.depdendencies.size(); j++) {
                bgfx::UniformInfo info;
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
                    bgfx::UniformHandle textureUniformHandle = constructedRenderer->resources.textures.textureSamplerHandles.at(textureID);
                    bgfx::TextureHandle textureHandle = constructedRenderer->resources.textures.textureHandles.at(textureID);
                    bgfx::getUniformInfo(textureUniformHandle, info);
                    bgfx::setTexture(j, renderPass.depdendencies[j].first, textureHandle);
                } else if (!constructedRenderer->resources.framebuffers.primaryWasLastRenderedToo.at(constructedRenderer->resources.textures.textureIDToFrameBufferID.at(textureID))) {
#if defined(PROJV_ENABLE_RENDER)
                    if (!renderGraphLogged) {
                        core::render("Rendering from alternate textureID: {}", textureID);
                    }
#endif
                    bgfx::UniformHandle textureUniformHandleAlternate = constructedRenderer->resources.textures.textureSamplerHandlesAlternate.at(textureID);
                    bgfx::TextureHandle textureHandleAlternate = constructedRenderer->resources.textures.textureHandlesAlternate.at(textureID);
                    bgfx::getUniformInfo(textureUniformHandleAlternate, info);
                    bgfx::setTexture(j, renderPass.depdendencies[j].first, textureHandleAlternate);
                } else {
#if defined(PROJV_ENABLE_RENDER)
                    if (!renderGraphLogged) {
                        core::render("Rendering from primary textureID: {}", textureID);
                    }
#endif
                    bgfx::UniformHandle textureUniformHandle = constructedRenderer->resources.textures.textureSamplerHandles.at(textureID);
                    bgfx::TextureHandle textureHandle = constructedRenderer->resources.textures.textureHandles.at(textureID);
                    bgfx::getUniformInfo(textureUniformHandle, info);
                    bgfx::setTexture(j, renderPass.depdendencies[j].first, textureHandle);
                }

#if defined(PROJV_ENABLE_RENDER)
                if (!renderGraphLogged) {
                    core::render("Sampling from texture name: {}", info.name);
                    core::render("That texture is bound to: {}", j);
                }
#endif
            }

            bgfx::setUniform(constructedRenderer->resources.passInputRes, passInputRes, PROJV_MAX_PASS_INPUTS);

            // Set multi pass pass number.
            float multiPassPassNumberVector[4] = {
                (float)renderPass.multiPassPassNumber,  // x component  
                0.0f,           // y component    
                0.0f,           // z component  
                0.0f            // w component  
            };

            bgfx::setUniform(renderPass.multiPassPassNumberUniform, multiPassPassNumberVector);

            if (constructedRenderer->resources.framebuffers.pingPongFBOs.at(renderPass.targetFrameBufferID)) {
                constructedRenderer->resources.framebuffers.primaryWasLastRenderedToo[renderPass.targetFrameBufferID] = !constructedRenderer->resources.framebuffers.primaryWasLastRenderedToo[renderPass.targetFrameBufferID];
            }

            {
                float tree64Dims[4] = {
                    static_cast<float>(gpuData->tree64Width),
                    std::log2(static_cast<float>(gpuData->tree64Width)),
                    0.0f, 0.0f
                };
                bgfx::setUniform(gpuData->tree64DimsUniform, tree64Dims);
            }
            {
                float voxelTypeDims[4] = {
                    static_cast<float>(gpuData->materialIDWidth),
                    std::log2(static_cast<float>(gpuData->materialIDWidth)),
                    0.0f, 0.0f
                };
                bgfx::setUniform(gpuData->materialIDDimsUniform, voxelTypeDims);
            }
            {
                float paletteDims[4] = {
                    static_cast<float>(gpuData->paletteWidth),
                    std::log2(static_cast<float>(gpuData->paletteWidth)),
                    0.0f, 0.0f
                };
                bgfx::setUniform(gpuData->paletteDimsUniform, paletteDims);
            }

            bgfx::setState(BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A);  
            bgfx::submit(renderPass.renderPassID, renderPass.shaderProgram);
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
        if (renderInstance.pollEventsInRender) {
            glfwPollEvents();
            renderInstance.shouldClose = glfwWindowShouldClose(renderInstance.window) != 0;
        }

        glfwGetWindowSize(renderInstance.window, &windowWidth, &windowHeight);

        projv::core::mat4 view = core::mat4(1.0f);
        projv::core::mat4 proj = core::mat4(1.0f);

        updateUniforms(constructedRenderer->resources.uniformHandles, constructedRenderer->resources.uniformValues);

        // This driver's renderer draws into the window, so the back buffer and the render targets are
        // the same size -- but they are now set separately, because only the driver knows that. A
        // renderer drawing into a panel (the scene editor) resets the back buffer to the window and
        // its targets to the panel, using these same two calls with different numbers.
        if (prevWindowWidth != windowWidth || prevWindowHeight != windowHeight) {
            bgfx::reset(uint32_t(windowWidth), uint32_t(windowHeight), renderInstance.resetFlags, bgfx::TextureFormat::Count);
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
        for (BGFXDependencyGraph& pass : renderer.dependencyGraph)
            if (pass.name == name) {
                pass.enabled = enabled;
                named++;
            }
        return named;
    }

    uint32_t endFrame(RenderInstance &renderInstance, core::ivec2 backBufferSize) {
        renderInstance.drawOverlays(backBufferSize);
        renderInstance.finishFrame(backBufferSize);   // D18: a redirected frame nobody drew from
        return bgfx::frame();
    }
}

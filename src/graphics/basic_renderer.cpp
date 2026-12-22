#include "graphics/basic_renderer.h"

#include <span>

#include "core/application.h"
#include "core/log.h"
#include "data_structures/scene.h"
#include "graphics/camera.h"
#include "graphics/engine_shaders.h"
#include "graphics/gpu_interface.h"
#include "graphics/manage_resources.h"
#include "graphics/perform_renderer.h"
#include "graphics/render_instance.h"

namespace projv::graphics {
    namespace {
        // The uniforms basic.frag declares, in its order.
        const char* const basicUniformNames[] = {"pjvBasicSun",          "pjvBasicSunColour", "pjvBasicAmbientAbove",
                                                 "pjvBasicAmbientBelow", "pjvBasicSkyAbove",  "pjvBasicSkyBelow",
                                                 "pjvBasicShading",      "pjvBasicSpecular"};
    }

    std::shared_ptr<ConstructedRenderer> createBasicRenderer(bool transparency) {
        std::span<const uint8_t> fragment = engineShader(transparency ? "basic_transparent" : "basic");
        if (fragment.empty()) {
            core::error("No basic renderer for shader profile {}", gpu::caps().shaderProfile);
            return nullptr;
        }
        // What a renderer folder's resources.json and render.json would say: one shader, one pass to
        // the back buffer, no textures or framebuffers.
        RendererSpecification specification;
        for (const char* name : basicUniformNames) {
            specification.resources.uniforms.push_back(Uniform{0, UniformType::Vec4, name});
        }
        Shader shader;
        shader.shaderID = 1;
        shader.shaderFileContents.assign(fragment.begin(), fragment.end());
        specification.resources.shaders.push_back(std::move(shader));
        specification.dependencyGraph.renderPasses.push_back(RenderPass{1, {}, {}, -1, 0, 0});
        std::shared_ptr<ConstructedRenderer> renderer = constructRendererSpecification(specification, loadEngineShader("vs_quad"));
        if (renderer && !renderer->dependencyGraph.empty()) renderer->dependencyGraph[0].name = "basic";
        return renderer;
    }

    void setBasicRendererUniforms(const std::shared_ptr<ConstructedRenderer>& renderer, const BasicRendererOptions& options) {
        core::vec4 values[] = {
            core::vec4(glm::normalize(options.sunDirection), 0.0f),
            core::vec4(options.sunColour, 0.0f),
            core::vec4(options.ambientAbove, 0.0f),
            core::vec4(options.ambientBelow, 0.0f),
            core::vec4(options.skyAbove, 0.0f),
            core::vec4(options.skyBelow, 0.0f),
            core::vec4(options.smoothNormals ? 1.0f : 0.0f, options.refraction ? 1.0f : 0.0f, options.normalFalloff,
                       options.transparentDistance),
            core::vec4(options.specular ? 1.0f : 0.0f, 0.0f, 0.0f, 0.0f),
        };
        for (size_t i = 0; i < std::size(values); i++) {
            setUniformToValue(renderer, basicUniformNames[i], values[i]);
        }
    }

    void drawBasicRenderer(RenderInstance& renderInstance, const std::shared_ptr<ConstructedRenderer>& renderer,
                           GPUData& gpuData, const CameraView& camera, const BasicRendererOptions& options) {
        setBasicRendererUniforms(renderer, options);
        setCamera(*renderer, camera);
        renderConstructedRenderer(renderInstance, renderer, &gpuData);
    }

    bool installBasicRenderer(Application& app, RenderInstance& renderInstance, BasicRendererOptions options) {
        if (app.hasModule("basic renderer")) return true;
        std::shared_ptr<ConstructedRenderer> renderer = createBasicRenderer();
        if (!renderer) return false;
        renderInstance.setActiveRenderer(renderer);
        app.world.ctx().insert_or_assign(BasicRenderer{renderer, options});
        if (!app.world.ctx().contains<CameraView>()) app.world.ctx().emplace<CameraView>();

        app.addSystem(Stage::Render, "basic renderer", [&renderInstance](Application& app) {
            auto& context = app.world.ctx();
            GPUData* gpuData = context.find<GPUData>();
            if (!gpuData) {
                static bool warned = false;
                if (!warned) core::error("basic renderer: no GPUData in world.ctx(), so nothing is drawn");
                warned = true;
                return;
            }
            // The scene gpu module flushes (and must not be bypassed while it replaces the data).
            if (!app.hasModule("scene gpu"))
                if (Scene* scene = context.find<Scene>()) flushSceneUpdates(*scene, *gpuData);
            BasicRenderer& basic = context.get<BasicRenderer>();
            std::shared_ptr<ConstructedRenderer> drawn = basic.renderer;
            if (basic.options.transparency) {
                if (!basic.transparent) {
                    basic.transparent = createBasicRenderer(true);
                    if (!basic.transparent) basic.options.transparency = false;   // logged
                }
                if (basic.transparent) drawn = basic.transparent;
            }
            // The one drawn is the active one (the window's size, its frame texture).
            if (renderInstance.getActiveRenderer() != drawn &&
                (renderInstance.getActiveRenderer() == basic.renderer || renderInstance.getActiveRenderer() == basic.transparent))
                renderInstance.setActiveRenderer(drawn);
            drawBasicRenderer(renderInstance, drawn, *gpuData, context.get<CameraView>(), basic.options);
        }, {.before = "", .after = "", .group = "basic renderer"});
        app.addModule("basic renderer", [&renderInstance](Application& a) {
            a.removeSystems("basic renderer");
            if (const BasicRenderer* basic = a.world.ctx().find<BasicRenderer>()) {
                if (renderInstance.getActiveRenderer() == basic->renderer ||
                    (basic->transparent && renderInstance.getActiveRenderer() == basic->transparent))
                    renderInstance.setActiveRenderer(nullptr);
                a.world.ctx().erase<BasicRenderer>();
            }
        });
        return true;
    }

    void uninstallBasicRenderer(Application& app) { app.removeModule("basic renderer"); }
}

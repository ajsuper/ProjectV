#ifndef PROJV_XR_XR_H
#define PROJV_XR_XR_H

#include <array>
#include <functional>
#include <memory>
#include <string>

#include "core/math.h"
#include "data_structures/camera_view.h"

// VR through an OpenXR runtime (WiVRn, Monado, SteamVR), on the Vulkan backend.
//
//     projv::xr::prepareXr(app, renderInstance);           // before RenderInstance::initialize
//     renderInstance.initialize(1280, 720, "My game");      // the window becomes the mirror
//     ...build the scene and GPUData as for a flat program...
//     projv::xr::installXr(app, renderInstance, {left, right});   // two renderers, one per eye
//
// Each frame, PreUpdate's "xr frame" waits for the headset and fills the Headset resource (eyes,
// hands, in world space through its Rig); Render's "xr render" draws each eye with its renderer into
// the headset and mirrors the left eye in the window. A program reads Headset for input and moves
// Headset::rig to move the player; it must not also call renderConstructedRenderer.
//
// How it works, on the Vulkan backend (PROJV_XR needs PROJV_RENDER_BACKEND=vulkan): the runtime
// creates the backend's VkInstance and VkDevice (XR_KHR_vulkan_enable2) on the GPU wired to the
// headset; the backend renders on the calling thread, so it and the runtime never share the queue
// concurrently; each eye is drawn in its own GPU frame (a renderer's passes are views, and a view has
// one target per frame), and its output pass draws straight into the eye's swapchain image.
namespace projv {
    class Application;
    struct ConstructedRenderer;
    struct GPUData;
}

namespace projv::graphics {
    class RenderInstance;
}

namespace projv::xr {
    enum class HandSide { Left = 0, Right = 1 };

    /** A controller, in world space (through the Rig). */
    struct Hand {
        bool tracked = false;                         ///< Poses are valid this frame.
        core::vec3 gripPosition{0.0f};                ///< Where the hand holds the controller,
        core::quat gripOrientation{1.0f, 0.0f, 0.0f, 0.0f};
        core::vec3 aimPosition{0.0f};                 ///< and a ray out of its front: forward is -z.
        core::quat aimOrientation{1.0f, 0.0f, 0.0f, 0.0f};
        float trigger = 0.0f;                         ///< 0..1
        float squeeze = 0.0f;                         ///< 0..1, the grip button
        core::vec2 thumbstick{0.0f};                  ///< -1..1, +y away from you
        bool thumbstickClick = false;
        bool primaryButton = false;                   ///< A (right) or X (left)
        bool secondaryButton = false;                 ///< B (right) or Y (left)
    };

    /**
     * Where the play space sits in the world. The headset reports metres from the play space's
     * origin (the floor at its centre); the eyes and hands are placed in the world through this.
     */
    struct Rig {
        core::vec3 position{0.0f};        ///< The play space's origin, in world units.
        float yaw = 0.0f;                 ///< Radians about +y.
        float worldUnitsPerMetre = 1.0f;  ///< Larger makes the player a giant: the world shrinks.
    };

    /** The headset this frame: a world.ctx() resource once installXr has run. */
    struct Headset {
        bool sessionRunning = false;  ///< The runtime is showing this program.
        bool focused = false;         ///< ...and input reaches it (not behind the system menu).
        bool tracked = false;         ///< The head's pose is valid this frame.
        Rig rig;                      ///< Move this to move the player.
        core::vec3 headPosition{0.0f};                ///< World space.
        core::quat headOrientation{1.0f, 0.0f, 0.0f, 0.0f};
        std::array<CameraView, 2> eyes;               ///< Left, right: what each eye's renderer draws from.
        std::array<Hand, 2> hands;                    ///< Indexed by HandSide.
        core::ivec2 eyeResolution{0};                 ///< Each eye's image, in pixels.
        double displaySeconds = 0.0;                  ///< When this frame will be seen (runtime clock).

        const Hand& hand(HandSide side) const { return hands[size_t(side)]; }
    };

    struct Options {
        std::string applicationName = "ProjectV";
        /** Each eye's image as a fraction of the runtime's recommended size. The renderers' own
            renderScale then scales their targets within that image. */
        float resolutionScale = 1.0f;
        /** The display's refresh rate to ask for, in Hz (XR_FB_display_refresh_rate): what a frame has to fit
            in, both eyes together. 0 leaves it to the runtime and the headset's setting. Ignored (logged)
            when the runtime cannot change it or does not offer that rate. */
        float displayRefreshRate = 0.0f;
        /** Contrast-adaptive sharpening of each eye's image on its way to the headset, 0 (off) to 1. A
            headset magnifies softness: a renderer's upscaled image wants some. */
        float sharpen = 0.5f;
        /** Foveation (CameraView::foveation): each eye drawn into an atan-warped image, dense round its forward
            axis and sparse toward the edges, smaller than the swapchain's by as much as keeps the centre as sharp
            as an even image at resolutionScale; the output pass unwarps it. 1 halves the density 45 degrees out
            and draws about half the pixels; 0 is off. */
        float foveation = 0.0f;
        float nearPlane = 0.05f;      ///< Copied into each eye's CameraView, world units.
        float farPlane = 10000.0f;
    };

    /**
     * Step 1, before RenderInstance::initialize: starts OpenXR, finds the headset, and sets the
     * Vulkan backend up so the runtime creates its instance and device, on the headset's GPU, with
     * the backend rendering on this thread. Keeps its state in world.ctx().
     * @return False (logged) when there is no OpenXR runtime or no headset connected. Nothing is
     *         changed then, and the program can carry on flat. **Check it.**
     */
    [[nodiscard]] bool prepareXr(Application& app, graphics::RenderInstance& renderInstance, const Options& options = {});

    /** Called before each eye is drawn, to set the renderer's own uniforms (eye: 0 left, 1 right). */
    using EyeSetup = std::function<void(Application& app, int eye, const std::shared_ptr<ConstructedRenderer>& renderer)>;

    /**
     * Step 2, once the GPU device is up and the renderers exist: creates the session and the eyes' images,
     * emplaces Headset, and adds the "xr frame" (PreUpdate) and "xr render" (Render) systems, and
     * "xr shutdown". Two renderers built from the same specification, one per eye, so each keeps
     * its own history (a temporal pass would otherwise reproject one eye's frame into the other's).
     * Draws from world.ctx()'s GPUData, flushing its Scene first, as the basic renderer does.
     * @return False (logged) when prepareXr did not succeed or the session could not be created.
     */
    [[nodiscard]] bool installXr(Application& app, graphics::RenderInstance& renderInstance,
                                 std::array<std::shared_ptr<ConstructedRenderer>, 2> renderers, EyeSetup setup = {});

    /** A haptic pulse on a controller. amplitude 0..1. Ignored while the session is not focused. */
    void vibrate(Application& app, HandSide side, float amplitude, float seconds);
}

#endif

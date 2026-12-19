# xr

VR through an OpenXR runtime (WiVRn, Monado, SteamVR), on the Vulkan backend. Namespace `projv::xr`. Built with
`PROJV_XR` (off by default; the `xr` preset turns it on, with `PROJV_RENDER_BACKEND=vulkan`, which it needs), which
defines `PROJV_XR` for consumers. Only `src/xr/xr.cpp`
includes OpenXR and Vulkan. Plan: [xr.md](../plans/xr.md); the program that uses it all:
[`examples/73-vr`](../../examples/73-vr/README.md).

| Belongs in xr? | |
|---|---|
| ✅ The session, the eyes' images, the headset's and controllers' poses and buttons, haptics | Talking to the runtime |
| ❌ What the hands do, locomotion, a renderer's settings per eye | The program (73-vr: `move`, `sculpt`) |

```text
 prepareXr ──▶ RenderInstance::initialize (the runtime makes the backend's VkInstance and VkDevice) ──▶ installXr
 PreUpdate  "xr frame":  wait for the headset ──▶ Headset (eyes, hands, in the world through its Rig)
 Update     the program reads Headset, moves Headset::rig
 Render     "xr render": flush the Scene ──▶ left eye's renderer ──▶ swapchain ──▶ right eye's ──▶ swapchain ──▶ window mirror
```

"xr render" flushes the `Scene`'s edits itself unless the `"scene gpu"` module (`graphics/scene_gpu.h`) is
installed; then the module flushes, and "xr render" runs after it.

## `xr/xr.h`

[`include/xr/xr.h`](../../include/xr/xr.h)

| Name | What |
|---|---|
| `prepareXr(app, renderInstance, Options)` | Before `RenderInstance::initialize`: starts OpenXR, finds the headset, and has the runtime create the backend's Vulkan device on the headset's GPU. False (logged) with no runtime or headset: carry on flat. `[[nodiscard]]` |
| `installXr(app, renderInstance, {left, right}, EyeSetup)` | Once the renderers exist: the session, the eyes' images, `Headset` in `world.ctx()`, and the systems "xr frame" (PreUpdate), "xr render" (Render), "xr shutdown". Two renderers from one specification, so each eye keeps its own history |
| `EyeSetup` | Called before each eye is drawn (0 left, 1 right) to set the renderer's own uniforms |
| `vibrate(app, side, amplitude, seconds)` | A haptic pulse; ignored while unfocused |
| `Headset` | This frame: `sessionRunning`, `focused`, `tracked`, `rig`, the head's pose, `eyes` (each a `CameraView`), `hands`, `eyeResolution`, `displaySeconds` |
| `Hand`, `HandSide` | A controller in world space: grip and aim poses (aim's forward is -z), trigger, squeeze, thumbstick, A/X, B/Y |
| `Rig` | Where the play space sits in the world: `position`, `yaw`, `worldUnitsPerMetre`. Move it to move the player |
| `Options` | `applicationName`, `resolutionScale`, `displayRefreshRate`, `sharpen` (CAS on the way out, 0..1), `foveation` (`CameraView::foveation`), `nearPlane`, `farPlane` |

```cpp
if (!projv::xr::prepareXr(app, renderInstance, {.foveation = 1.0f})) { /* flat */ }
renderInstance.initialize(1280, 720, "My game");           // the window becomes the mirror
// ...the scene, GPUData, and two renderers from one specification...
projv::xr::installXr(app, renderInstance, {left, right});
// Update: read app.world.ctx().get<projv::xr::Headset>(); move its rig. Never renderConstructedRenderer.
```

What the engine gained for it, documented where it lives:

| Where | What |
|---|---|
| [`CameraView`](data-structures.md) | `up` (a camera that rolls), `frustum` (off-centre, as tangents), `foveation`; `CAMERA_UNIFORM_COUNT` |
| [graphics](graphics.md) | `RenderInstance::Config::gpuVendorId`/`gpuDeviceId`, `setFrameOutput`/`clearFrameOutput`, `scaleReducedTargets`, `setBasicRendererUniforms` |
| [Shader library](shader-library.md) | `pjv_camera.sc`: `pjvViewUV`, `pjvFrustumRay`/`pjvFrustumUV`, `pjvFoveatedTangent`/`pjvFoveatedCoord`; the camera uniforms in `pjv_engine.sc` |
| `shaders/engine/xr_output.frag` | An eye's image to its swapchain: unwarps foveation, sharpens (CAS) |

Environment variables, for working without looking through the headset:

| Variable | What |
|---|---|
| `PROJV_XR_SIMULATE=1` | No OpenXR at all: the backend's device made as for any program, two Quest 3-sized eyes drawn every frame exactly as for a headset, nothing submitted, not paced -- the headset's rendering, tested and timed with none. A standing head, no hands (a self-test writes `Headset::hands` itself) |
| `PROJV_XR_SIMULATE_SWAY=1`, `PROJV_XR_SIMULATE_LOOK=<yaw>,<pitch>` | The simulated head turns slowly side to side; or looks that way (degrees, yaw to the left, pitch up) |
| `PROJV_XR_CAPTURE=<dir>` | On `SIGUSR1`, the next frame's eyes to `xr_left.ppm` and `xr_right.ppm`, read back from the swapchain images and written once the GPU hands them back; `PROJV_XR_CAPTURE_TEXTURES=<id,...>` adds those renderer textures |
| `PROJV_XR_ALWAYS_RENDER=1` | Draw and submit even while the runtime says nobody is looking (a headset off a face draws nothing otherwise) |
| `XR_RUNTIME_JSON=<manifest>` | The OpenXR loader's own: a runtime that registers none, as WiVRn's flatpak (its `share/openxr/1/openxr_wivrn.json`, by its resolved path, not through `current/active`) |

Needs the Vulkan backend: the runtime creates its instance and device through hooks the backend offers `src/xr/`
(`gpu::vk::setDeviceHooks`), and each eye's swapchain images are wrapped as backend textures (`gpu::vk::wrapImage`), drawn
into by the output pass and handed back as colour attachments. The OpenXR loader is an installed
`OpenXR` package or, failing that, the Khronos SDK fetched at a pinned tag.

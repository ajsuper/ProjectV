<p align="center">
  <a href="examples/96-logo-demo/README.md"><img src="docs/images/logo/projectv-logo-1280.png" width="100%" alt="ProjectV: each letter a pastel light on a plaster wall, rendered by ProjectV" /></a>
</p>

<p align="center">
  <a href="docs/images/showcase/01-city-blast.mp4"><img src="docs/images/showcase/01-city-blast.gif" width="96%" alt="A city block blown apart, every brick a rigid body" /></a>
</p>
<p align="center">
  <img src="docs/images/showcase/05-santa-fe-sunset.jpg" width="48%" alt="The Santa Fe mountains at sunset, path traced" />
  <img src="docs/images/showcase/04-island-pickaxe.jpg" width="48%" alt="The island demo with its HUD and pickaxe" />
  <a href="docs/images/showcase/13-ultra-crystal-water.mp4"><img src="docs/images/showcase/13-ultra-crystal-water.gif" width="48%" alt="A 1 mm voxel diorama: a glowing crystal over water" /></a>
  <a href="docs/images/showcase/02-mayhem-wall-blowout.mp4"><img src="docs/images/showcase/02-mayhem-wall-blowout.gif" width="48%" alt="A brick and timber wall blown out" /></a>
</p>
<p align="center">
  <a href="docs/images/showcase/17-vr-sculptor.mp4"><img src="docs/images/showcase/17-vr-sculptor.gif" width="40%" alt="Sculpting voxels in VR: writing in the air, finishing a cat, carving a crater" /></a>
</p>
<p align="center">
  Destruction from voxels, mountains to a 130 km horizon, a playable island, a 1 mm diorama, and sculpting in VR
  through OpenXR. <a href="docs/showcase.md">More in the showcase</a>.
</p>

# ATTENTION!
ProjectV is under very early development, data structures and functionalities will change frequently so don't currently invest too much time into generating data or programs unless you plan on sticking with a version.

# ProjectV

ProjectV is a voxel framework: the parts for making voxel games and tools -- storage, editing, rendering, physics,
networking -- with neutral defaults, put together by your program. Choices of look, feel and game rules are
left to the program, or to an engine layer built on top of it ([plan](/docs/plans/framework-reframe.md)).

# Contents

- [Documentation](#documentation)
- [Goals of ProjectV](#goals-of-projectv)
- [Compatibility](#compatibility)
- [Installation](#installation)
- [Uninstallation](#uninstallation)
    - [Entire library](#entire-library-completely-deletes-the-library)
    - [Only build files](#only-build-files-keeps-the-source-code-and-file-structure)
- [Dependencies](#dependencies)
- [Modules](#modules)
- [Usage](#usage)
- [Contributing](#contributing)

### Documentation

---

Everything is in [docs/](/docs/README.md): plain Markdown, readable with `cat` and `grep`.

| | |
|---|---|
| [Getting started](/docs/getting-started/README.md) | Build, run the examples, write a first program |
| [Concepts](/docs/concepts/README.md) | How the framework works |
| [Guides](/docs/guides/README.md) | One task each |
| [Reference](/docs/reference/README.md) | Per-module API map, file formats, glossary |
| [Showcase](/docs/showcase.md) | Screenshots and clips from the examples, with the commands that made them |

The same files are the searchable web site, with the API reference, at
<https://ajsuper.github.io/ProjectV/> (rebuilt when `main` changes). To build it yourself:
`cmake --build build --target docs`, then open `build/docs/site/index.html`.

### Goals of ProjectV

---

Voxels have unique properties that make them ideal for advanced rendering while providing a unique and charming aesthetic. This project aims to:

- Allow inexperienced programmers to experiment with rendering beautiful scenes without being reliant on a complex or high level game engine.
- Allow experienced programmers to leverage the provided functionalities to achieve performant and graphically impressive scenes. 
- Simplify the process of rendering 3D scenes.
- Create an open source voxel framework to allow people to test their ideas.

### Compatibility

---

| Platform | Status | Verified on |
|---|---|---|
| **Linux** | Supported, verified | Fedora 42, NVIDIA RTX 3070, GCC: every example and demo, the unit, net and soak tests. The main development platform |
| **Windows** | Supported, verified | Windows 11, NVIDIA RTX 4070 SUPER (driver 32.0.16.1088), MSVC 14.44, GLFW from vcpkg: every example and demo draws; the unit, net and soak tests, Voxel Mayhem's self-test and the scene editor's self-tests pass. CI builds and tests every push to `main` with MSVC |
| **macOS** | Not a target: the Vulkan backend would need MoltenVK, untried | -- |
| **VR** | Supported through OpenXR, on Vulkan; verified on Linux | Meta Quest 3 through [WiVRn](https://github.com/WiVRn/WiVRn) on Fedora 42 and an RTX 3070: the [VR sculptor](/examples/73-vr/README.md). Any OpenXR runtime with `XR_KHR_vulkan_enable2` (Monado, SteamVR) should work; Windows has a `windows-xr` preset, not yet tried with a headset |

Linux and Windows draw with Vulkan, through ProjectV's own backend. Physics is deterministic across them: the same
session replays bit for bit on GCC and MSVC (`tests/unit/data/physics_golden.rec`). VR is the
optional `xr` module (`cmake --preset xr`): each eye drawn by ProjectV's renderers, the left eye
mirrored in the window.

### Installation

---

Linux and Windows, both drawing with Vulkan. On Linux the default
GLFW backend is Wayland; configure with `-DPROJV_USE_X11=ON` for X11. On Windows, build with MSVC and
GLFW from vcpkg (`cmake --preset windows-examples`): see
[docs/getting-started/build.md](/docs/getting-started/build.md#windows).

Fedora:
```bash
sudo dnf install gcc-c++ cmake git glfw-devel wayland-devel

git clone https://github.com/ajsuper/ProjectV.git
cd ProjectV
git submodule update --init --recursive

cmake --preset dev
cmake --build --preset dev -j$(nproc)
```

The first build compiles glslang and SPIRV-Tools (for the shader compiler, `projv_glslc`) from
source, so it takes a while. Subsequent builds do not.

Examples land in `build/examples/<name>/` with their renderer folders and scenes staged beside the
binary. Run them from there — ProjectV resolves relative paths against the working directory:

```bash
cd build/examples/hello_voxel && ./hello_voxel
```

The examples are numbered in reading order. Feature examples (`00`–`72`) each teach one part of the
framework: `00-hello-voxel` is the smallest thing that draws a voxel, and `60-scene-editor` is a complete tool.
Demos (`80` and up, named `_demo`) put many features together to show what the framework can do. See
[examples/README.md](/examples/README.md).

#### Build options

| Option | Default | Effect |
|---|---|---|
| `PROJV_BUILD_EXAMPLES` | `OFF` (`ON` in the `dev` preset) | Build the bundled examples |
| `PROJV_USE_X11` | `OFF` | X11 instead of Wayland for GLFW on Linux |
| `PROJV_LOG_MINIMAL` | `OFF` | Compile out every log category except WARN and ERROR |
| `PROJV_LOG_TRACE` / `PERF` / `EDIT` / `RENDER` / `INFO` / `WARN` / `ERROR` | `ON` | Individual log categories |
| `PROJV_INSTALL` | `ON` | Generate install/export rules (see below) |

Presets: `dev` (submodule dependencies, examples on), `release` (optimised, minimal logging),
`windows` / `windows-examples` (MSVC and Ninja), `vcpkg` (dependencies via `find_package`).

For everything else — platform notes, the shader rule, troubleshooting — see
[docs/getting-started/build.md](/docs/getting-started/build.md).

**On installing.** `cmake --install build --prefix <dir>` produces a config package a consumer
finds with `find_package(ProjectV CONFIG REQUIRED)`. A submodule build installs the vendored
dependencies alongside ProjectV so the prefix is self-contained — give it a prefix of its own
rather than one that already carries glm or spdlog from elsewhere. A `vcpkg` build resolves every
dependency through `find_package` and installs only ProjectV.

### Uninstallation

---

#### Entire library (Completely deletes the library):

> **Warning** rm -r can be dangerous when used incorrectly. Ensure it is used on the desired file path.
```bash
rm -r /path/to/ProjectV
```

#### Only build files (Keeps the source code and file structure):

```bash
cd /path/to/projectV/build
make clean
```

### Dependencies

---

Vendored as submodules and built automatically — nothing to install:

- [Vulkan-Headers](https://github.com/KhronosGroup/Vulkan-Headers), [volk](https://github.com/zeux/volk), [VulkanMemoryAllocator](https://github.com/GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator), [SPIRV-Reflect](https://github.com/KhronosGroup/SPIRV-Reflect) — ProjectV's Vulkan backend (the loader is found at run time)
- [glslang](https://github.com/KhronosGroup/glslang), [SPIRV-Tools](https://github.com/KhronosGroup/SPIRV-Tools), [SPIRV-Headers](https://github.com/KhronosGroup/SPIRV-Headers) — `projv_glslc`, which compiles the shaders to SPIR-V
- [stb](https://github.com/nothings/stb) — `stb_image` and `stb_image_write`: loading and saving images
- [glm](https://github.com/g-truc/glm) — maths
- [spdlog](https://github.com/gabime/spdlog) — logging
- [nlohmann/json](https://github.com/nlohmann/json) — renderer and scene descriptions
- [EnTT](https://github.com/skypjack/entt) — the entity registry the runtime is built on (header-only, pinned at v4.0.0)
- [doctest](https://github.com/doctest/doctest) — the unit tests (`ctest --preset dev`)

From the system:

- A C++20 compiler, CMake ≥ 3.20, git
- **GLFW** — the one hard system dependency (`glfw-devel` on Fedora), plus `wayland-devel` on Linux
- Up-to-date graphics drivers with a Vulkan-capable GPU (Linux, Windows)
- For VR: an OpenXR runtime (WiVRn, Monado or SteamVR) and a headset

Two examples carry submodules of their own and are skipped, with a message, when they are not
checked out: `20-mesh-voxelizer` needs Assimp, and `60-scene-editor` needs ImGui and Lua. `git submodule
update --init --recursive` gets everything.

### Modules

ProjectV is organised into groups of headers under `include/`, all built into a single
library. There is one target to link, `ProjectV::projectV` — the per-module archives and their
hand-ordered link lists are gone.

| Group | Header example | What it provides |
|---|---|---|
| **Core** | `#include "core/application.h"` | `projv::Application`: the stages, the game loop, `Time` and `Events`. The world is an [EnTT](https://github.com/skypjack/entt) registry. Also maths, logging, `executableDirectory()`. See [docs/reference/core.md](/docs/reference/core.md) |
| **Utils** | `#include "utils/voxel_math.h"` | Voxel data: scene composition and I/O, materials, editing, picking, animation, scene queries. See [docs/reference/utils.md](/docs/reference/utils.md) |
| **Graphics** | `#include "graphics/render_instance.h"` | Window and GPU setup, renderer specifications, GPU upload, the render loop. See [docs/reference/graphics.md](/docs/reference/graphics.md) |
| **Data structures** | `#include "data_structures/scene.h"` | The plain types the three above operate on — `Scene`, `Chunk`, `GPUData`, `RendererSpecification` |
| **XR** (optional, `PROJV_XR`) | `#include "xr/xr.h"` | VR through OpenXR on Vulkan: the headset's pose, hands and controllers, each eye drawn by a renderer and handed to the runtime. See [docs/reference/xr.md](/docs/reference/xr.md) |
| **Runtime** | `#include "runtime/scene_bridge.h"`, `runtime/entities.h` | Entities linked to voxel components (`Transform`, `VoxelComponent`), and authored entities: ECS components saved as themselves in an `entities.json` beside each `compose.json`, and prefabs. The one layer that sees both EnTT and the Scene |

Everything lives under the `projv` namespace, with `projv::core`, `projv::utils`,
`projv::graphics` and `projv::runtime` for the functional groups. The voxel layer (`utils`,
`data_structures`) never includes EnTT or the runtime, so a tool with no game loop can still load,
edit and save scenes; a ctest check enforces it.

### Usage

With ProjectV installed, a consumer needs no include or library paths of its own:

```cmake
find_package(ProjectV CONFIG REQUIRED)

add_executable(my_game src/main.cpp)
target_link_libraries(my_game PRIVATE ProjectV::projectV)

# Compiles this renderer's .sc/.frag shaders to .spv with projv_glslc (installed with ProjectV),
# against ProjectV's own shader library so <pjv_scene.sc> resolves.

projv_compile_shaders(TARGET my_game SHADER_DIRS myRenderer/shaders)
```

A minimal application adds systems to stages and runs the loop:

```cpp
#include "core/application.h"
#include "graphics/input.h"
#include "graphics/render_instance.h"

void startup(projv::Application& app) {
    auto& renderInstance = app.world.ctx().emplace<projv::graphics::RenderInstance>();
    renderInstance.initialize(1920, 1080, "My Game");
    // Polls the window each frame, fills projv::Input, and turns the close button into a
    // CloseRequested event -- which ends the application unless you set app.closeOnRequest = false.
    projv::graphics::installPlatform(app, renderInstance);
    // ... load a scene, build a renderer, upload it to the GPU
}

void update(projv::Application& app) {
    const auto& input = app.world.ctx().get<projv::Input>();
    float step = 10.0f * app.time().delta;          // units per second, whatever the frame rate
    if (input.down(projv::Key::W)) { /* move by step */ }
}

int main() {
    projv::Application app;
    app.addSystem(projv::Stage::Startup, "startup", startup);
    app.addSystem(projv::Stage::Update,  "update",  update);
    app.addSystem(projv::Stage::Render,  "render",  render);
    app.run();
}
```

The stages run Startup once, then every frame PreUpdate, FixedUpdate (zero or more times, at
`Time::fixedDelta`), Update, PostUpdate, the event pump and Render, then Shutdown once. Several
systems can share a stage; they run in the order they were added. Global resources live in the
registry's context (`app.world.ctx()`), and entities are ordinary EnTT entities. To link them to
voxel components, use the Scene bridge (`runtime/scene_bridge.h`); `examples/15-entities` shows it
end to end.

Assets are ordinary paths. ProjectV's load functions open what they are given, resolving a
relative path against the working directory, so an application whose assets sit beside its binary
composes them from `projv::core::executableDirectory()`:

```cpp
const auto assets = projv::core::executableDirectory() / "assets";
scene = projv::utils::loadComposeFromDisk((assets / "scenes/Castle").string());
```

For worked examples, see [examples/README.md](/examples/README.md): thirteen feature examples, ordered so
that reading them in sequence teaches the framework, and five demos.

### Contributing

This is my first time open sourcing any project, and my first project on this scale. If there is anything that I should've done differently, or if something could be greatly improved, please feel free to change it or let me know! ProjectV is open source under the [MIT License](/LICENSE) and is welcoming as many contributors as possible! All contributions are welcome, whether it's features additions, optimizations, or just spelling corrections. If you choose to contribute, please visit the [MIT License](/LICENSE) and make sure you read the [CODE_OF_CONDUCT.md](/CODE_OF_CONDUCT.md). Also be sure to visit [CONTRIBUTING.md](/CONTRIBUTING.md) to get instructions on how to contribute! Thank you!!

#### Citations

Contributors must cite sources that require it in our [SOURCES.md](/SOURCES.md). You are not required to cite ProjectV when using it; however, it is highly recommended as the credit is appreciated and it helps people find out about the project!

Thank you for using ProjectV!!

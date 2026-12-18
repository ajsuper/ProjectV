# Build

Requirements, presets, options, installing, troubleshooting.

## Requirements

| | |
|---|---|
| Compiler | C++20. GCC and Clang (Linux) and MSVC (Windows) are tested. |
| CMake | 3.20 or newer |
| GPU | Vulkan (Linux, Windows) or Metal (macOS) |
| System packages | **GLFW**, plus `wayland-devel` on Linux (or X11 headers with `PROJV_USE_X11=ON`); on Windows, vcpkg's `glfw3:x64-windows` |
| Everything else | Submodules, built for you: bgfx/bx/bimg (+ shaderc), glm, spdlog, nlohmann/json, EnTT, Jolt, doctest |

```bash
sudo dnf install gcc-c++ cmake git glfw-devel wayland-devel     # Fedora
```

| Platform | Status |
|---|---|
| Linux | Primary. Wayland by default; `-DPROJV_USE_X11=ON` for X11. Vulkan backend. |
| macOS | Works, Metal backend, less exercised. |
| Windows | Works ([plan](../plans/windows.md)): MSVC and Vulkan, GLFW from vcpkg. CI builds the library and every example and runs the unit, socket and soak tests (`.github/workflows/windows.yml`). Tried on a real GPU (2026-12-07: RTX 4070 SUPER, driver 32.0.16.1088, MSVC 14.44, vcpkg GLFW 3.5.1): every demo drew correctly, `MAYHEM_SELFTEST=1` and `ctest --preset windows-soak` passed. See [below](#windows). |

## First build

```bash
git clone https://github.com/ajsuper/ProjectV.git
cd ProjectV
git submodule update --init --recursive

cmake --preset dev
cmake --build --preset dev -j$(nproc)
```

**Always build in parallel** (`-j$(nproc)`): the presets use the Makefile generator and set no job
count, so a build without `-j` runs on one core. The first build is slow, since it compiles bgfx, bx, bimg
and shaderc.

### Windows

From a Developer Command Prompt for VS (or after `vcvars64.bat`), with GLFW from vcpkg:

```bat
git clone https://github.com/ajsuper/ProjectV.git C:\dev\ProjectV
cd C:\dev\ProjectV
git submodule update --init --recursive
vcpkg install glfw3:x64-windows

cmake --preset windows-examples -DCMAKE_PREFIX_PATH=%VCPKG_ROOT%/installed/x64-windows
cmake --build --preset windows-examples
```

- **Clone to a short path** (`C:\dev`): the submodules' nested paths pass Windows' 260-character `MAX_PATH`
  under a deep folder. Or enable long paths (`git config --global core.longpaths true`, and the
  `LongPathsEnabled` registry setting).
- The build copies `glfw3.dll` beside every example and `projv_unit_tests.exe`, so they run from their own
  folders without vcpkg's `bin\` on `PATH` (CMake 3.21+).
- Git for Windows' default `core.autocrlf=true` is fine: configure applies its patches from LF copies.

## Presets

| Preset | Build dir | For |
|---|---|---|
| `dev` | `build/` | Day to day. Submodule deps, `RelWithDebInfo`, examples and tests on. |
| `release` | `build-release/` | Optimised, optional log categories compiled out (`PROJV_LOG_MINIMAL=ON`), Jolt asserts off. |
| `xr` | `build-xr/` | `dev` with `PROJV_XR`: the OpenXR module and the VR example ([73-vr](../../examples/73-vr/README.md)). Needs the Vulkan SDK's headers and loader (`vulkan-headers`, `vulkan-loader-devel`); OpenXR's loader is an installed package or fetched, pinned. To run: an OpenXR runtime (WiVRn, Monado, SteamVR). |
| `vulkan` | `build-vk/` | `dev` on the [Vulkan backend](../plans/vulkan-backend.md) (`PROJV_RENDER_BACKEND=vulkan`), with the validation layer on by default. Shaders are compiled by `projv_glslc` to `.spv` beside the bgfx build's `.bin`. Needs the `Vulkan-Headers`, `volk`, `VulkanMemoryAllocator` and `SPIRV-Reflect` submodules; the loader is found at run time. Test preset `gpu`: four renderers drawn headless against references ([`tests/gpu/`](../../tests/gpu/README.md); `gpu-bgfx` on `dev`). Not yet drawn: the user layer; `PROJV_XR` is refused. |
| `clang` | `build-clang/` | `dev` with Clang: the golden physics recording must replay bit for bit on a second compiler (`ctest --preset clang`). |
| `windows` | `build-windows/` | `dev` on Windows: MSVC and Ninja, GLFW through `CMAKE_PREFIX_PATH`. Library and tests (test presets `windows`, `windows-net`, `windows-soak`). |
| `windows-examples` | `build-windows-examples/` | `windows` with the examples. |
| `windows-vulkan` | `build-windows-vulkan/` | `windows-examples` on the Vulkan backend (test preset `windows-vulkan`). CI builds it and runs its unit tests. |
| `vcpkg` | `build-vcpkg/` | Every dependency through `find_package` from a vcpkg toolchain. Needs `VCPKG_ROOT`. |

```bash
cmake --preset release && cmake --build --preset release -j$(nproc)
```

## Targets

| Target | What |
|---|---|
| `projectV` | The library. One target, `ProjectV::projectV` for consumers. |
| `hello_voxel`, `entities`, `sandbox`, ... | The [examples](../../examples/README.md). Target names are not directory names: `30-renderers` builds `renderer_gallery`. |
| `projv_unit_tests` | The unit tests. See [Testing](../guides/testing.md). |
| `docs`, `docs-serve` | This documentation as a web site. See [Writing docs](../contributing/writing-docs.md). |

## Options

| Option | Default | Effect |
|---|---|---|
| `PROJV_BUILD_EXAMPLES` | `OFF` (`ON` in `dev`) | Build the examples |
| `PROJV_BUILD_TESTS` | `OFF` (`ON` in `dev`) | Build `tests/unit/`; run with `ctest --preset dev` |
| `PROJV_BUILD_MANUAL_TESTS` | `OFF` | Build the windowed harnesses in `tests/manual/` |
| `PROJV_PHYSICS_ASSERTS` | `ON` (`OFF` in `release`) | Jolt's own assertions |
| `PROJV_INSTALL` | `ON` | Install and export rules |
| `PROJV_USE_X11` | `OFF` | X11 instead of Wayland for GLFW |
| `PROJV_RENDER_BACKEND` | `bgfx` (`vulkan` in `vulkan`) | What draws: `bgfx` or `vulkan` ([plan](../plans/vulkan-backend.md)). Defines `PROJV_GPU_BGFX` or `PROJV_GPU_VULKAN` inside the library |
| `PROJV_VK_VALIDATION_DEFAULT` | `ON` (`OFF` in `release`) | On Vulkan: the validation layer is on unless `PROJV_VK_VALIDATION=0` (when the layer is installed) |
| `PROJV_XR` | `OFF` (`ON` in `xr`) | The [xr](../reference/xr.md) module: VR through OpenXR, Vulkan only. Defines `PROJV_XR` for consumers; builds `73-vr` |
| `PROJV_BGFX_STAGING_MB` | `128` | bgfx's Vulkan staging buffer, per frame in flight (three, in VRAM where resizable BAR exposes it: 384 MB at 128); a flush uploads at most three quarters of it ([known-latent-issues](../plans/known-latent-issues.md) #45). Only when bgfx is built from the submodule; an installed bgfx keeps its 32 MB |
| `PROJV_LOG_MINIMAL` | `OFF` | Compile out every log category except `WARN` and `ERROR` |
| `PROJV_LOG_TRACE` `PERF` `EDIT` `RENDER` `INFO` `WARN` `ERROR` | `ON` | One switch per [log category](../guides/logging.md) |

**The options are `PUBLIC` on the target**, so consumers inherit them. The log macros compile call
sites out, so a consumer built with a different set behaves differently, not just logs differently.

## Running what you built

Examples land in `build/examples/<name>/` with their assets staged beside them. **Run each from its
own directory**: `resources.json` names shader paths relative to the working directory.

Assets are staged on every build of the example, changed files only (CMake 3.26+; older CMake copies
them after each link, so an asset-only edit needs a relink). A file edited in the build folder -- a UI
document being reloaded live -- is overwritten by the next build if its source differs: copy back what
you keep.

To be independent of the working directory, build asset paths from
`projv::core::executableDirectory()` ([`core/paths.h`](../../include/core/paths.h)):

```cpp
const auto assets = projv::core::executableDirectory() / "assets";
scene = projv::utils::loadComposeFromDisk((assets / "scenes/Castle").string());
```

## Shaders

`projv_compile_shaders()` ([`cmake/ProjectVShaders.cmake`](../../cmake/ProjectVShaders.cmake)) runs
bgfx's `shaderc` over `vs_*.sc` and `*.frag`, writing each `.bin` beside its source, with
`pjv_scene.sc` and bgfx's headers on the include path.

```cmake
projv_compile_shaders(TARGET my_app SHADER_DIRS myRenderer/shaders)
```

By hand:

```bash
build/bin/shaderc -f shader.frag -o shader.bin --type f \
    --platform linux --profile spirv -i external/bgfx/src -i include
```

## Using ProjectV from your own project

```bash
cmake --install build --prefix /path/to/prefix
```

```cmake
find_package(ProjectV CONFIG REQUIRED)
add_executable(my_game src/main.cpp)
target_link_libraries(my_game PRIVATE ProjectV::projectV)
projv_compile_shaders(TARGET my_game SHADER_DIRS myRenderer/shaders)
```

- Headers install under `<prefix>/include/projv/`; includes stay `"core/application.h"`.
- **A submodule build installs the vendored dependencies too.** Give it a prefix of its own, not one
  that already has bgfx or glm.
- A `vcpkg` build installs only ProjectV.
- The `install_consumer` ctest does exactly this: installs the build to a fresh prefix, then builds and
  runs [`tests/install/consumer`](../../tests/install/consumer/) against it, with nothing but
  `find_package(ProjectV)`.

## Patched submodules

Configure applies these patches from `cmake/patches/` to their submodules when they are not in place
already (with `git apply`, the two bgfx ones in the table's order; a dependency found through `find_package`
instead, as in `vcpkg`, has none):

| Patch | Submodule | What |
|---|---|---|
| `jolt-applied-impulses.patch` | `external/JoltPhysics` | The solver's contact impulses, for breaking under load. Without it, breaking is on impact energy alone. |
| `bgfx-frame-timer-opt-in.patch` | `external/bgfx` | Vulkan's whole-frame GPU timer runs only while bgfx's profiler is on (`BGFX_DEBUG_PROFILER`), as the per-view timers already do. The NVIDIA driver segfaults in that timer now and then ([known issue #25](../plans/known-latent-issues.md)). |
| `bgfx-vulkan-hooks.patch` | `external/bgfx` | With `PROJV_XR` only: hooks through which the OpenXR runtime creates bgfx's `VkInstance` and `VkDevice`, and a texture's `VkImage` ([xr](../reference/xr.md)). Unset, the hooks change nothing, so a build without `PROJV_XR` that finds them applied (the submodule is shared between build folders) keeps them. |

**GPU times are opt-in.** With the profiler off, `bgfx::Stats::gpuTimerFreq` is 0 and no timer query
is recorded. Everything that reads GPU times turns the profiler on first: the dev layer while shown,
the `*_GPU` switches, `SANTA_FE_BENCH`, `ISLAND_BENCH`, `SANTA_FE_FRAMES`, the gallery's `--bench`. The driver's crash can still
happen while one of them runs. A program of your own: `bgfx::setDebug(BGFX_DEBUG_PROFILER)`, then read
`bgfx::getStats()` a few frames later.

Configure applies an LF copy of each patch (written to `<build>/patches/`), so a patch checked out with CRLF line
endings -- Git for Windows' default, `core.autocrlf=true` -- still applies. `.gitattributes` keeps `*.patch`
byte for byte in new checkouts.

The patches show as changes in their submodule (`git status`); that is expected. To take one off,
`git checkout .` in the submodule and delete the patch from `CMakeLists.txt`.

## Troubleshooting

| Symptom | Cause and fix |
|---|---|
| `bgfx was not found and external/bgfx.cmake is missing` | Submodules not checked out: `git submodule update --init --recursive`. |
| Windows: `Filename too long`, or a submodule checkout or build fails under a deep folder | Windows' 260-character `MAX_PATH`. Clone to a short path (`C:\dev\ProjectV`), or enable long paths: `git config --global core.longpaths true` and the `LongPathsEnabled` registry value (Windows 10+). |
| Windows: a program exits at once with `0xc0000135` | `glfw3.dll` is not beside it. The build copies it there (CMake 3.21+); with an older CMake, put vcpkg's `installed\x64-windows\bin` on `PATH`. |
| Configure skips `20-mesh-voxelizer` or `60-scene-editor` | They need their own submodules (Assimp; ImGui and Lua). Same command. |
| CMake error naming `external/bimg/3rdparty` or `l-smash` | `bgfx.cmake` has drifted from the `bgfx`/`bx`/`bimg` pins. The four move together: `git submodule update --init --recursive`. |
| `Could not apply cmake/patches/...patch` | The submodule is not at its pinned commit: `git submodule update --init --recursive`. |
| Windows: `patch failed: src/renderer_vk.cpp:8624` and configure stops at `CMakeLists.txt`, on a commit before 2026-12-07 | The patches were checked out with CRLF line endings (`core.autocrlf=true`). Update: configure now applies an LF copy. Or, in an old checkout, `git config core.autocrlf false` and check `cmake/patches/` out again. |
| An example renders nothing | Check the `Loaded N chunk(s)` line. Some bundled scenes are `.data` version 1, which the loader rejects. See [known latent issues](../plans/known-latent-issues.md). |
| MSVC: `'auto': no variable declared before '='`, `no members defined using this type`, `syntax error: '.'` | A variable or member named `near` or `far`: `<windows.h>` (pulled in through the dependencies) defines both as empty macros, so `auto far = ...` compiles as `auto = ...`. Rename it (`farField`, `nearRing`). Likewise `small`, `interface`, `ERROR`, `OPAQUE`, `TRANSPARENT`, `ABSOLUTE`, `RELATIVE`, `IN`, `OUT`. GCC and Clang on Linux accept the code, so only the Windows CI catches it. |
| After a killed build (Ctrl-C, OOM, a crash): `undefined reference` to a function plainly defined, or `cmGccStyleDependency ... Assertion '!this->empty()' failed` | The kill left zero-byte objects or dependency files, which make trusts. Configure deletes them (`cmake --preset dev`, then build), or without configuring: `cmake -DBUILD_DIR=build -P cmake/scrub_truncated_build.cmake`. Run either between builds, not during one. |
| Shaders don't rebuild after an edit | `projv_compile_shaders` tracks the sources and shared `.sc` files in the same directory only. Delete the `.bin` files to force it. |

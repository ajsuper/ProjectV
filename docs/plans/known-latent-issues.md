# Known latent issues

Real defects that are not currently triggered, found while packaging the engine
(see the tooling/packaging plan). Each is recorded here rather than fixed in place
because fixing it is a change of its own scope.

---

## 1. `assignSystemStage` captures a dangling reference — **resolved**

The old `assignSystemStage` stored `app.Startup = [=, &app]() { system(app); };` -- a lambda that
captured `app` by reference and lived inside `app` -- so an `Application` could not be moved,
copied or returned from a factory without every stage pointing at the old object.

**Fixed by the runtime spine (`14678cb`).** `core/ecs.h` and `assignSystemStage` are
gone. `projv::Application` (`core/application.h`) stores `std::function<void(Application&)>`
systems and passes itself in when it runs them, so nothing captures it. It is also deliberately
neither copyable nor movable: it keeps pointers to its own `Time` and `Events` and connects a
`CloseRequested` handler to itself. `tests/unit/test_application.cpp` `static_assert`s both.

---

## 2. `core::perf` is unqualified in two examples' profiler blocks

`docs/examples/PathTracer/main.cpp:269` and `docs/examples/edit_demo/main.cpp:467` (now
`examples/30-renderers/main.cpp` and `tests/manual/edit_demo/main.cpp`) call
`core::perf(...)` where the enclosing scope has no `core` — it needs `projv::core::perf`,
which is what `ScenePreviewer` and `terrain_generator` correctly use.

Both sites sat inside `#if defined(PROJV_ENABLE_PERF)`, and neither example's Makefile defined
that macro, so the block was never compiled and the error never surfaced.

**Resolved.** It surfaced on the first build after the examples moved to the unified CMake
build, which puts the log definitions on the target with `PROJV_LOG_PERF` on by default —
exactly as predicted here. Both are now `projv::core::perf`.

---

## 3. Public headers leak implementation dependencies

`<iostream>` is included by eight public headers (`graphics/`: `disk_io.h`, `gpu_interface.h`,
`manage_resources.h`, `perform_renderer.h`, `render_instance.h`, `type_mapping.h`; `utils/`:
`voxel_math.h`, `voxel_management.h`); `nlohmann/json.hpp` by six (`graphics/disk_io.h`,
`runtime/entities.h`, `runtime/loading.h`, `runtime/net.h`, `runtime/physics.h`,
`utils/attachments.h`); and `render_instance.h` pulls in `GLFW/glfw3.h` and `glfw3native.h`.

The consequence is that any consumer of the graphics API needs spdlog, glm, bx, bgfx,
GLFW and nlohmann on its include path — which is exactly what the example Makefiles were
forced to encode by hand.

Deferred deliberately: removing them means moving definitions into the `.cpp` files and
touching many call sites.

**Resolved.** No public header includes `<iostream>` (none used it) or `<fstream>`, and `render_instance.h` no
longer brings in `glfw3native.h` and the platform's window headers (`<windows.h>`, X11, Wayland) with their
macros: `render_instance.cpp` does. `nlohmann/json.hpp` stays where it is part of the API (component and
attachment traits, `loadUniformTypes`), and so does `GLFW/glfw3.h` (`RenderInstance::window`).

---

## 4. `core/math.h` forced bx's debug configuration on every consumer

`include/core/math.h` opened with an unconditional `#define BX_CONFIG_DEBUG 1` before including
`bx/math.h`. bx does require the macro to be set before its headers, but defining it
unconditionally in a public header meant every translation unit that included `core/math.h` --
which is most of the engine and every example -- compiled bx with assertions and debug
configuration on, **including release builds**.

It went unnoticed because the old build never set the macro itself, so there was nothing to
collide with. bgfx.cmake sets it per configuration, which turned it into a visible
`BX_CONFIG_DEBUG redefined` warning on every file.

**Resolved.** The definition is now guarded by `#ifndef` and falls back to deriving from
`NDEBUG`. Note this is a **behaviour change** for release builds: they now get bx's release
configuration, which is what they should always have had.

---

## 5. Most bundled scenes are `.data` version 1 and load as zero chunks

The loader accepts container versions 2 to 4 and rejects version 1 with a clear message, then
skips the block. A scene whose every `.data` is v1 therefore *parses* — its `compose.json` is
fine, its components are counted — and contains no geometry at all.

Nine bundled `.data` files are still v1, about 210 MB (fourteen, 250 MB, before the trees went):

| Asset | Consequence |
|---|---|
| `examples/30-renderers/SponzaScene/model.data` | **The renderer gallery renders an empty scene.** All six renderers start, submit frames and show nothing. (`40-advanced-renderer` no longer embeds it; it takes a scene as an argument.) |
| `examples/30-renderers/QuadSponza/sponza_{a,b,c,d}/model.data` | Same, for the four-instance scene. |
| `tests/manual/edit_demo/SponzaScene/model.data` | Same. |
| ~~`MeshVoxelizer/trees/*` (8 assets)~~ | **Resolved:** removed. The terrain generator's trees are now grown by the scene editor's tree brush (`50-terrain-generator/biomes/<biome>/assets/`, current format). |
| `examples/10-scene-previewer/scenes/{Sibenik,LostEmpire}/model.data` | Already documented in that example's README. |
| `examples/10-scene-previewer/scenes/StonehillCastle/model.data` | Unreferenced leftover; that scene loads from its v2 components. |

This is pre-existing content rot — the files have not changed since 2026-08-01 — and it is
invisible from the outside because nothing fails loudly. An example that starts, renders and
exits cleanly looks fine; only the chunk count in the log says otherwise.

Fixing it means re-voxelizing from the source meshes, which are not in the repository. Until
then, "the example runs" is not evidence the example works: check the `Loaded N chunk(s)` line.

## 6. `editing_p1` fails 6 of its 86 self-checks

It compiles again ([#16](#16-editing_p1-and-edit_demo-no-longer-compile), resolved), but has not been run since,
so this is still the last result it gave.

Against a scene that loads (`examples/10-scene-previewer/scenes/SmallVox`), the driver reports 80 `[OK]` and
6 `CHECK FAILED`:

```
Sponza grid dims unchanged after in-bounds edit
programmatic: seed has 5 voxels
programmatic: voxel count grew by 3
p3-convert: cell 0 has 6 voxels (5 seed + 1 add)
grid-test: chunk 0 has 5 voxels (3 seed + 2 adds)
grid-test: chunk 1 has 3 voxels (2 seed + 1 add)
```

The first is expected — it names Sponza, and Sponza cannot be loaded (issue 5 above), so the
substitute scene has different dimensions. The other five build **synthetic** scenes in the
driver itself and are independent of which scene was loaded: they are voxel counts after an
edit, in the editing subsystem.

**Not caused by the build work.** Verified by stashing every `include/` and `src/` change from
this effort, rebuilding, and re-running: identical results, the same 80 pass and the same 6 fail.

Plausibly these have been failing for some time without being seen: the driver's default scene is
one of the v1 assets, so it could not run at all without being handed a different scene by hand.
Worth a real look when the editing phases resume.

---

## 7. A relative symlink across the example tree

`tests/manual/edit_demo/include/stb_image.h` was a symlink to
`../../PathTracer/include/stb_image.h` -- a relative path into a *different* example's vendored
copy. It broke the moment either directory was renamed, and surfaced as
`fatal error: stb_image.h: No such file or directory` rather than as anything mentioning a symlink.

**Resolved.** Vendored properly, which is what the other two consumers of that header already do.

Worth noting as a pattern to avoid: sharing a vendored header between examples by symlink couples
their directory layouts together invisibly, and a broken symlink reports as a missing file.

## 8. `edit_demo` baked its author's source tree into the binary

It called `fs::current_path(fs::path(__FILE__).parent_path() / "../PathTracer")` -- resolving
`__FILE__` at runtime, so the binary only worked on a machine that still had the source checkout
at the path it was compiled on, with that directory name.

**Resolved.** It now derives its own location with `projv::core::executableDirectory()` and enters
the renderer gallery's staged directory, because the renderer it borrows names its shaders relative
to the working directory.

---

## 9. `setUniformToValue` rejects const arguments, at runtime

`setUniformToValue` is a template that dispatches on the deduced type. Handed a `const vec3` --
which is what you get from an ordinary `const` local, not just from a const struct member -- the
dispatch finds no match and logs:

```
Function: setUniformToValue. Typename T for data is unknown.
Missing uniform value: 'cameraDir'.
```

The uniform then silently never reaches the shader. It is a **runtime** failure for what is a
type-level mistake, and the diagnostic, while unusually helpful, only fires once the program is
running.

Hit while writing `00-hello-voxel`, whose uniform locals were declared `const` out of habit.

**Worth fixing properly** by decaying the deduced type (`std::remove_cv_t<std::remove_reference_t<T>>`)
before the dispatch, so const and reference arguments simply work. That is a small change to a
template in `gpu_interface.h`, deliberately not made as part of the build/docs work.

**Resolved.** It takes `const T&`, so const values, references and temporaries dispatch by their type, and a
type it cannot upload is a `static_assert`, not a runtime error (`test_render_passes.cpp`).

## 10. `RelWithDebInfo` silently dropped optimisation from -O3 to -O2

The pre-CMake-rewrite build hard-appended `-O3` to `CMAKE_CXX_FLAGS` for every configuration.
Moving to proper build types meant `RelWithDebInfo` -- what the `dev` preset uses -- became CMake's
stock `-O2`, a silent slowdown against what this code was developed and profiled against.

**Resolved.** `CMAKE_CXX_FLAGS_RELWITHDEBINFO` now defaults to `-O3 -g -DNDEBUG`, overridable.

## 11. Two examples carried paths that did not survive the directory rename

- `50-terrain-generator` looked for tree assets at `../MeshVoxelizer/trees`. Corrected to
  `../mesh_voxelizer/trees` (the build-tree sibling); the assets there were version 1 and did not
  load. **Resolved:** the example now has its own trees (`50-terrain-generator/biomes/<biome>/assets/`, staged beside
  the binary), grown by the scene editor's tree brush through `terrain_asset_baker`.
- `30-renderers` had its camera hardcoded to `(1018, 413, -330)`, a position tuned for the Sponza
  scene. With `--scene` now accepting anything, that meant every other scene opened inside the
  geometry or in the void. **Resolved** by porting the automatic framing from `10-scene-previewer`.

It also printed the camera position via `core::warn` on **every frame** -- leftover debugging that
made the log unreadable. Removed.

---

## 12. A killed build leaves zero-byte objects that survive the next build

Killing a compiler mid-write (`pkill cc1plus`, a hard Ctrl-C, an OOM kill) can leave a **zero-byte
`.o`**. Its timestamp is newer than its source, so make considers it up to date and never rebuilds
it -- and `ar` will happily archive an empty object.

The symptom is a link error that makes no sense: an undefined reference to a function that is
plainly declared in the header and defined in the `.cpp`, with matching signatures.

```
undefined reference to `projv::utils::loadComposeFromDisk(std::string const&)'
```

Check for it before doubting the code:

```bash
find build -name '*.o' -size 0
```

Deleting the empty objects is enough; the next build recompiles them. A full `rm -rf build` also
works but is not necessary.

Seen in this repository after a build was killed with `pkill`: three objects were truncated
(`compose_io.cpp.o` and two Lua translation units), and the resulting `libprojectV.a` was missing
every symbol from `compose_io.cpp` while containing 173 other `projv::utils::` symbols.

**Also (2026-11-02):** a machine that went down mid-build left zero-byte **dependency files** --
`*.o.d` and the link step's `link.d` -- and CMake's dependency scan aborts on them, not make:

```
cmGccStyleDependency ... Assertion '!this->empty()' failed.
```

`find build \( -name '*.o.d' -o -name 'link.d' \) -size 0 -delete` (with the `.o` beside each `.o.d`)
clears it. Do not delete `compiler_depend.make` by hand: configure writes it, and the build fails without
it until the next `cmake --preset dev`.

**Resolved.** Configure deletes zero-byte `.o`/`.obj`, `.o.d` (with its object) and `link.d` files in its build
tree (`cmake/scrub_truncated_build.cmake`, also runnable as `cmake -DBUILD_DIR=build -P ...`); a build that is
not reconfigured still trusts them, so [build.md](../getting-started/build.md#troubleshooting) says to configure
after a killed build.

---

## 13. `50-terrain-generator` keeps its own chunk free list

Found while writing the docs (2026-10-15). The streamer creates chunk rows with
`scene.chunks.push_back` and recycles them through its own `freeChunkSlots`
(`examples/50-terrain-generator/main.cpp`, around line 2583), instead of `utils::allocateChunkSlot`
and `Scene::slots`. It works because nothing else in that example frees chunk rows, but it skips the
engine's free list and its `headerDirty`/`chunkID` setup, and it is the pattern AGENTS.md says not
to copy. Fix: allocate through `allocateChunkSlot` and drop `freeChunkSlots`.

**Resolved.** The streamer allocates with `utils::allocateChunkSlot` and frees with the new `utils::freeChunkSlot`,
so its rows go through `Scene::slots` and carry `chunkID` = row like every other chunk; `freeChunkSlots` is gone.

## 14. Turning `PROJV_LOG_MINIMAL` off does not bring the categories back

`PROJV_LOG_MINIMAL=ON` writes `PROJV_LOG_TRACE/PERF/EDIT/RENDER/INFO` into the cache as `OFF` with
`FORCE` (top-level `CMakeLists.txt`). Reconfiguring with `PROJV_LOG_MINIMAL=OFF` leaves them `OFF`.
Workaround: pass the categories explicitly (`-DPROJV_LOG_INFO=ON ...`) or delete the cache. Fix:
derive the effective set without writing the user-facing options.

**Resolved.** `PROJV_LOG_MINIMAL` masks the optional categories when `PROJV_LOG_DEFS` is worked out and writes
nothing to the cache, so turning it off restores what the `PROJV_LOG_<CATEGORY>` switches say.

## 15. `ConstantVelocity`'s spin calls libm, which feeds a kinematic pose

`runtime/physics.cpp` turns a kinematic body flying on a `ConstantVelocity` with
`glm::angleAxis(turn, axis)` (about line 2471), which calls `sin` and `cos`. Those can differ in the
last bit between glibc and the Windows C runtime, and the result is the pose given to Jolt each step,
so a spinning body on Linux and on Windows would drift apart. The rule is that nothing feeding a step
calls libm ([windows.md](windows.md), D4; the same cause was found in a strike's `cbrt` and fixed). Not
hit by the golden recording, which has no spinning kinematic body, so nothing checks it. Fix: a
quaternion from an angle built from `+ - * /` only (a Taylor series, or Jolt's deterministic `Sin`/`Cos`
reached through `PhysicsWorld`), and a golden session that spins one.

**Resolved.** The turn is `turnAbout` (`src/runtime/physics.cpp`): the half angle reduced by `nearbyint`
and Taylor series in `+ - * /`; the golden session now spins a kinematic body on a `ConstantVelocity`.

## 16. `editing_p1` and `edit_demo` no longer compile

Found 2026-10-30, building the manual tests (`-DPROJV_BUILD_MANUAL_TESTS=ON`) during shader-library S2.
Both still read a `GeometryBlob`'s `materialIDs` and `geometry` vectors, which the tile-table storage
replaced ([voxel-storage-tiles.md](voxel-storage-tiles.md)); `edit_demo` also uses them in its own
code (`main.cpp:264`, `:325`). Nothing in the default build compiles them, so nothing noticed. Fix: read
and write through `utils/blob_voxels.h` as the engine does. `exit_path` is unaffected.

**Resolved.** Both read and write a blob's voxels through `utils/blob_voxels.h` (`blobTreeMaterials` for voxel
counts, `blobEmpty`, `setBlobTreeMaterials`, `setBlobTree`) and build with `-DPROJV_BUILD_MANUAL_TESTS=ON`; neither
has been run since. `editing_p1` is CPU only, so [#6](#6-editing_p1-fails-6-of-its-86-self-checks) can be checked again.

## 17. One hit in the physics example's first demo wakes every block, and the frame stalls

Found 2026-11-02 by hand, with the dev layer's Physics panel open (`./physics`, first demo: two towers
and a pyramid of blocks). Hitting one box sets every block awake -- the panel's awake count jumps to
the whole stack -- though most of them do not move, and the frame takes a large spike while they are.
Not yet looked into. Candidates: the blocks resting on one another form a single island, so one
contact wakes all of it (Jolt's islands, as designed, but then the stack should fall back asleep
quickly); or the engine wakes bodies itself (a break, an impact-load pass, `teleport`/`setVelocity`
on a group) more widely than the hit. Reproduce with the Physics panel's awake count and step time;
`DEMOS_ONLY=1` for that demo alone.

## 18. A scene's GPU data cannot be replaced under a running renderer

Plan: [application-lifecycle.md](application-lifecycle.md) (D5).

Found 2026-11-02 in the island demo (`examples/97-island-demo`, docs/plans/island-demo.md, I4). Its start
screen drew an empty scene, then loaded the chosen world into the same `Scene`, called
`graphics::destroyGPUData` on the old `GPUData` and `createTexturesForScene` for the new, and drew on
with restir-pt. A few seconds in, twice in two tries, the process died in the NVIDIA driver (the stack in
\#25, after a fault). Making the `GPUData` once, before the first frame, has never failed. Not
investigated; the likely cause is that a renderer (restir-pt at least) keeps the handles of the textures it
was first given -- in its uniforms or samplers -- and draws with them after they are destroyed. The demo
now restarts the program into the chosen world. Fix: either renderers re-bind the `GPUData` they are handed
each frame (and the engine says replacing it is supported), or the engine says plainly that a `GPUData` is
made once per renderer. Reproduce: the island demo before commit `f3dd8d6`, a world chosen on its start
screen.

**Resolved** (2026-12-09, [application-lifecycle.md](application-lifecycle.md) M4). `graphics::installSceneGpu`
replaces the GPU data in two phases: the old destroyed and an empty scene's drawn for three frames, while
bgfx frees the old textures, then the new built -- never both resident. Film and restir-pt start their
histories over on `GPUData::generation`. The island demo enters a world chosen on its start screen in place,
without restarting.

## 19. Systems cannot be uninstalled

Plan: [application-lifecycle.md](application-lifecycle.md) (D1-D4).

`Application::addSystem` has no inverse, and `installPhysics`, `installSceneBridge`, `installUi`,
`installImpactFracture` add systems for good, with no teardown for the state they keep in `world.ctx()`.
So a program cannot leave one world and enter another -- a "back to the title screen" -- without
restarting; the island demo restarts itself (#18 is the other half of why). Fix: an uninstall per
install (or a way to reset the physics world and the bridge for a new scene), and a way to remove a
system by name.

**Resolved** (2026-12-08, [application-lifecycle.md](application-lifecycle.md) M1-M3): `removeSystems`,
`removeSystem`, a module record with an uninstall per install, `closeWorld`. `examples/19-lifecycle` goes
between worlds, sessions and the UI without restarting.

## 20. Cheap debris does not say which voxels it took

`BodyBroken` lists every body piece's voxels (`pieceVoxels`, in the broken component's voxel space) and
the dust's (`dust`), but the pieces made cheap debris only as entities (`debris`), with no voxels. A game
that must react to exactly what a break removed -- the island demo clears the plants standing on removed
ground -- cannot for a break that became debris, which with `PhysicsConfig::debris` on is most of a
strike's shards. The demo looks in a sphere round `BodyBroken::at` instead. Fix: `debrisVoxels` beside
`pieceVoxels` (or one list for all pieces, debris marked), filled where `pieceVoxels` is
(`src/runtime/physics.cpp`, the break pass).

**Resolved.** `BodyBroken::debrisVoxels[i]` holds `debris[i]`'s voxels, in the broken component's voxel
space, filled in the break pass beside `pieceVoxels`.

## 21. No physics material that does not collide

Every palette entry with a physics material collides; one without collides with its body's own values.
So decoration that should be passed through -- grass, flowers, reeds -- cannot live in the ground's grid,
and the island demo keeps it in a second component with no collider. Then a break of the ground does not
touch it, and the demo clears floating plants by hand (#20). Fix: a material flag (`"collides": false`)
that leaves those voxels out of the collision shapes and the support pass, and lets a break take them with
the ground.

## 22. A strike's reach under half a voxel breaks nothing, silently

`runtime::Strike::reach` is in metres; the fracture turns it into voxels and returns at once if that is
under 0.5 (`src/runtime/physics.cpp`, about line 877: "not enough to break a voxel"). The header says
nothing of it, and nothing is logged, so a strike meant to break one voxel -- the island demo's chisel, at
0.45 voxels -- breaks nothing and looks like a bug elsewhere. Fix: say it in `Strike::reach`'s comment
(and that between 0.5 and 1 voxel breaks just the struck one), or log the refusal once.

**Resolved.** `Strike::reach` says it (under half a voxel nothing, half to one the struck voxel), and the
first such strike that is not an impact's is logged as a warning.

## 23. Support is flooded through edges and corners, and the docs do not say so

The support pass (`localSupport`, `src/runtime/physics.cpp`) joins voxels through faces, edges and
corners. `StaticCollider::splits` says "face-connected island". So two things that only touch at an edge
or a corner hold each other up: the island demo's trees, crowns touching diagonally, stood when a trunk was
cut through, until the generator kept a one-voxel gap round each tree in all 26 directions. Fix: correct
`splits`' comment (and `BodyBroken`'s, which also says face-connected), or flood through faces only if
that was the intent.

**Resolved.** Joining through edges and corners is meant (`aroundVoxel`: a diagonal brace is a staircase
of corners); `StaticCollider::splits`, `BodyBroken` and the concepts page now say a static collider's
islands join that way and a moving body's by faces. Behaviour unchanged.

## 24. Pieces of a static collider keep its link policy

A piece that breaks off is linked with the broken entity's `OnUnlink` (`src/runtime/physics.cpp`, about
line 1011), which for a static collider is usually the default `Keep`. Destroying such a piece's entity
leaves its voxels in the scene, drawn and orphaned. Cheap debris, by contrast, is always linked
`OnUnlink::Destroy`. A game that removes pieces (the island demo gathering rubble) has to delete the
component itself (`utils::deleteComponent`) for one kind and not the other. Fix: pieces linked
`OnUnlink::Destroy` (they are made by the break, owned by nothing else), or say in `BodyBroken` which
policy pieces get.

**Resolved.** Every piece is linked `OnUnlink::Destroy`, whatever the broken body's link (`BodyBroken`
says so); the island demo's gathering no longer deletes a body piece's component itself.

## 25. bgfx's Vulkan frame timer crashes now and then on the NVIDIA driver — **gone** (bgfx removed, V7)

`bgfx::vk::TimerQueryVK::begin`, called from `RendererContextVK::submit`, segfaults inside
`libnvidia-glcore.so.580.119.02` in about one run in five, on any program, after start-up, with no
profiler on (the dev layer's `BGFX_DEBUG_PROFILER` is not the cause: this is bgfx's always-on frame
timer). Seen across many builds and programs (the advanced renderer, the island demo). The same driver
also kills runs on exit, after a capture (a segfault or a floating-point exception in `SwapChainVK::present`).
Not the engine's code, but every program pays for it: the island demo autosaves every minute because a
crash saves nothing. Fix: a bgfx upgrade, a patch that lets the frame timer be turned off (as the
Jolt submodule carries one, `cmake/patches/`), or a report upstream.

**Mitigated.** `cmake/patches/bgfx-frame-timer-opt-in.patch` (applied at configure time, as Jolt's is)
runs the frame timer only while bgfx's profiler (`BGFX_DEBUG_PROFILER`) is on, and reports
`gpuTimerFreq` 0 when it did not run; a program that does not ask for GPU times records no timer
query at all. The crash is the driver's and is not fixed: the dev layer (while shown) and the GPU
benchmarks turn the profiler on and can still meet it. Upstream bgfx (to 2026-12) has no switch or
fix for it; its one timer fix since the pin (`de332e593`, per-view queries inside a render pass)
does not apply here, as the pinned code already ends the pass before each view's query.

**Gone** 2026-12-19 with bgfx (docs/plans/vulkan-backend.md, V7): the Vulkan backend writes timestamps only
while profiling (`vk_frame.cpp`), and the patch is deleted.

## 26. The physics example's walker checks depend on how F's blow happens to break

Demo 11's self-test sends a walker at "the biggest piece F threw past the wall" and expects it to be
stopped or to climb. Which pieces F makes depends on the session's step timing: windowed (steps paced
by the real clock) the piece is big enough, but `./physics --headless` (one step a frame) leaves a
32-voxel piece, which the walker shoves 2.8 m along, so the check fails, before and after the
2026-11-05 support change alike. "F's shards went on through the wall" (more than 60% of them) is as
borderline: 50-60% in some windowed runs. Fix: build the walker's obstacle and the shards' target
for the test (a piece of known size, a strike of known energy) rather than picking from what F made.

**Resolved** for the walker: the self-test builds a concrete block on a one-voxel stem, cuts the stem, and
sends the walker at the 216-voxel cube that comes away (`--headless`: stopped 0.7 m short). "F's shards
went on through the wall" still reads F's own break (92 of 147 headless); left as it is.

## 27. The Teardown converter corrupts the heap on some levels unless it runs on one thread

`mesh_voxelizer --td-level evertidesmall --no-transparent` (with or without water) died in all three
multi-threaded runs tried, while writing `world.data`: `corrupted size vs. prev_size in fastbins` or a segfault, in
`~BrickData` freeing a worker's brick map (`teardown/writer.cpp` `buildData`, the block-building
threads). The same level converts cleanly with `--threads 1`, under gdb, and without
`--no-transparent`, and the same conversion succeeded on 2026-10-22, so it is a race (or an
out-of-bounds write on a worker thread) that came in since then. Not found: no sanitizer runtime is
installed on the machine where it was seen. Workaround: `--threads 1` (the output is the same bytes).
Next step: an ASan/TSan build of `mesh_voxelizer` on that level.

## 28. The NVIDIA driver's shader compiler dies with SIGBUS in the Santa Fe demo

Found 2026-11-23 in `examples/56-santa-fe` (`./santa_fe`, commit `1c17693`), on the NVIDIA 580.119.02
driver. After about 90 s still on the Plaza (11.7 ms/frame, every ring generated) the camera flew ~6 km
east and up to 4 km; as it slowed and ~1,400 chunks streamed back in, the process died of SIGBUS
(exit 135). The faulting thread was in the driver's SPIR-V compiler (`libnvidia-glcore` ->
`libnvidia-glvkspirv` `_nv002nvvm` -> `libnvidia-gpucomp`), building a pipeline; every engine thread
was idle in its pool. The same code has run hundreds of times on an AMD laptop with no crash, so it is
taken as a driver bug, like #25. The driver's shader cache (`~/.cache/nvidia`, 1.1 GB, over its
default limit) was cleared afterwards in case a truncated cache file was involved; whether that matters
is not known: the next run, on an empty cache, died after ~4 min instead (SIGSEGV, exit 139), after
flying ~8 km east at 3 km, again with every ring generated -- this time on bgfx's render thread inside
`vkQueueSubmit` (`libnvidia-glcore`, from `bgfx::vk::CommandQueueVK::kick`, `renderer_vk.h:313`). The
kernel logged no Xid for either. A third (S21's build, after three clean capture runs of it): SIGSEGV 10 s in,
on the Plaza with every ring just generated, the faulting frame in `libnvidia-glvkspirv` (the stack
unreadable below it); the relaunch died ~3 min in, after a flight to the snow 12 km out, in
`bgfx::vk::SwapChainVK::present` (`libnvidia-glcore`) -- the site #25 sees on exit. A fifth (S21 with the rock shine, 2026-11-24): after ~2 hours idle on the Plaza with no
trouble, SIGSEGV once the camera flew far out to the mountains (chunks streaming in), on a driver thread in `libnvidia-glvkspirv` (`_nv002nvvm`, from `libnvidia-glcore`):
the compiler again, now with a readable stack. A sixth (S22, 2026-11-24): the same frame in `libnvidia-glvkspirv`, ~1 min in while the user switched the
panel's settings (camera still, 3 km up) -- a setting that changes the passes' state compiles pipelines late. A seventh: at start-up, compiling a rebuilt trace.frag
(`libnvidia-glvkspirv`); the same build started cleanly the next time. Next step: `__GL_SHADER_DISK_CACHE=0`, and find which pipeline is compiled
that late (a bgfx pipeline made on first use of a new state or framebuffer size).

## 29. Santa Fe passes bind more inputs than fit below the scene's sampler stages — **resolved**

`./santa_fe` warns at start-up that some passes bind more than the 9 input textures that fit below the scene's
stages (9..15; `src/graphics/perform_renderer.cpp`, `PROJV_MAX_PASS_SAMPLERS`): since S23 `reflect.frag` binds 13,
`clouds.frag` 11 (gPos and gNormal through fbo 17, its own two, six far-field textures, the sky's light),
`shadow_soft.frag` and `display.frag` 11, `glow.frag` and `resolve.frag` 10. The engine binds
the scene's textures first, so a pass's own inputs win the collision and only the scene textures on those stages
are lost; none of these passes reads the scene, so nothing is drawn wrong today. It becomes a bug if one of them starts to
trace the voxels. Fix if so: fewer inputs (split the trace's eight targets, or read what is needed from a smaller
target).

**Resolved (2026-12-07): the warning is now a check of what the shader reads.** A Windows install (RTX 4070 SUPER) saw
the warning and asked whether it was a Windows problem: it is not. The budget is the engine's constant (bgfx has
sixteen stages on every backend), so Linux printed the same lines for passes 13, 14, 21, 22 and 32. An audit of
every renderer in `examples/` found no overrunning pass that reads a scene sampler (Santa Fe's five, the film
renderer's `gi_sample`, the advanced renderer's `accumulate` and `display`). `constructRenderPasses`
(`src/graphics/manage_resources.cpp`) now asks bgfx which samplers an overrunning pass's shader uses and logs an
error, once, when the renderer is built, for any scene sampler one of its inputs displaced; the per-frame warning in
`performRenderPasses` is gone. A pass that starts to trace the voxels with too many inputs now says so instead of
reading garbage.


## 30. The dev layer's Log panel crashed formatting the log

Found 2026-11-23 in `./santa_fe` (S21's build), 6 s in, while the world generated and the renderer logged
heavily: SIGSEGV in `fmt::detail::buffer::append`, from `spdlog::sinks::ringbuffer_sink_mt::last_formatted`,
from `logPanel` (`src/ui/dev/dev_layer.cpp`, the Log window). The message it was formatting looked intact
(`[PRF] uploadTexelSpan: ...`). The sink is the thread-safe one (4000 messages), so this is either a spdlog
defect or memory corrupted elsewhere; one crash, not reproduced. Note also that the panel formats the whole
ring every frame (`last_formatted(0)`), which is slow with a full ring. Next step if it recurs: an ASan build
of the demo.

**The cost is fixed; the crash stays open.** The panel's sink (`LogLineSink`) formats each line once, as it is
written, and the panel copies only the lines that arrived since it last looked, so `last_formatted` and the
per-frame formatting are gone. The crash was never reproduced, so this does not claim to fix it.

## 31. The island self-test's "pieces pulled in are gone" fails now and then

Found 2026-11-29: `ISLAND_SELFTEST=1 ./island_demo` failed one run in three with `FAIL and the pieces pulled in
are gone`, on a change that touched only rendering. Step 21 checks `gather::Gather::pulling` is empty a fixed 30
frames after the gather (step 20); the pull is timed in seconds, so a slow frame or two (a first frame of a pass,
the driver) leaves a piece still in flight. Fix: wait on the pull's own time, or until `pulling` empties with a
frame limit.

**Resolved.** Step 21 waits until `pulling` empties, up to 600 frames past the 30, and reports how many frames it
took (needs an `ISLAND_SELFTEST=1` run to confirm).

## 32. A voxel pool bank growing near the budget can pass the GPU's memory

Found 2026-12-04: `./ultra_res_demo --renderer film` with a 5.5 GB voxel budget on an 8 GB card froze the
machine while flying (a GPU hang, then a reboot). `growBank` (`src/graphics/gpu_interface.cpp`) makes a bank
twice the size and blits the old one across, so for a frame it holds old + new: a bank of half the budget doubling
to the whole needs 1.5x the budget, beside the desktop and the renderer's targets. `VoxelMemory::budgetBytes`
documents the copy, but nothing bounds it by what the GPU has. The ultra-res demo works around it
(`safeVoxelBudget`: free memory less 1.5 GB, over 1.5). Fix in the engine: bound a grow by
`budget - other - old` once near the budget, or by the GPU's free memory (`bgfx::Stats::gpuMemoryMax`), and
grow by less than double there.

**Resolved.** `growBank` sizes a grow with `bankGrowth` (`graphics/voxel_pool_sizing.h`, unit-tested): doubling
while `other + old + new` fits the budget, down to `budget - other - old` near it, a quarter past half of it, and
never past the GPU's free memory (`gpuMemoryMax - gpuMemoryUsed`, less 512 MB, less a grow the stats may not
have seen yet); with no room on the GPU the old bank stays, the blob waits, and it is logged once -- no repack,
which would hold two banks just the same. Found on the way: `dataTextureBudget` took `gpuMemoryMax` as the free
bytes and added the pool to it, but Vulkan's memory budget (and D3D12's) already includes what the process holds,
so the default budget counted the pool twice and grew with it, past the card; it is now 85% of free plus the
pool. The ultra-res demo's `safeVoxelBudget` (free less 1.5 GB, over 1.5) stays: harmless, and still the safer
choice for a budget the program sets. Not covered: a repack (`packPool`, when the budget is spent) resizes banks
the same create-then-destroy way, bounded by the budget only.

## 33. The ultra-res demo faulted the GPU's copy engine, and later froze the machine — **gone** (bgfx removed, V7)

Found 2026-12-04, not reproduced. The kernel logged `NVRM: Xid 31 ... name=ultra_res_demo ... MMU Fault: ENGINE CE0
... faulted @ 0x0_00000000 ... ACCESS_TYPE_VIRT_WRITE` while the demo streamed with film: the copy engine wrote to
address 0, as an upload (`bgfx::updateTexture`) or a bank grow's blit into a texture already destroyed would. Two
hours later, with the demo open again (streaming full-detail blocks, film's probe grid on), the machine froze and
rebooted with nothing logged. Suspects: `growBank` (#32) destroying the old bank while an upload into it is queued
in the same frame, and the async blob prep (`BlobPrepQueue`, `gpu_interface.cpp`) handing a flush more uploads
than before. Next: run with `PROJV_VALIDATE_GPU_RANGES`, log each grow and the uploads around it, and fly with
`ULTRA_FLY` to reproduce -- with nothing else on the GPU.

Looked into 2026-12-06, no GPU run: no use-after-destroy found in the engine. `growBank` destroys the old bank
after recording the blit from it, and bgfx runs a frame as texture updates (cmdPre's creates first), then the
views (the blit at view 0), then cmdPost's destroys, with Vulkan deferring the release until the GPU is done;
`uploadDirtyBlobs` stops after a grow and every later upload reads `voxelBanks[bank]` afresh (`uploadPoolSpan`),
so nothing is queued into a destroyed bank; `BlobPrepQueue` jobs hold CPU data only. A likelier path to a
copy-engine write at address 0 is #32 itself: the pinned bgfx's `TextureVK::create` ignores a failed
`vkAllocateMemory` outside debug builds (`VK_CHECK` compiles to the bare call), so a bank created past the GPU's
memory exists with no memory bound, and the blit or uploads into it write through a null address; upstream's
`06ce1de92` (2026-12-02, "VK: Don't recycle failed allocations") touches the same path. `bgfx::isValid` on the
handle cannot see it. With #32's bound in place that allocation should not fail; if the fault comes back, check
the log for a grow just before it, and try a bgfx upgrade.

**Gone** 2026-12-19 with bgfx (docs/plans/vulkan-backend.md, V7): the Vulkan backend checks every allocation (VMA)
and logs one that fails rather than binding nothing (`src/graphics/gpu/vk_resources.cpp`), and the pool grows
on sparse memory a page at a time where the device has it (V4). Reopen it if the copy engine faults again.

## 34. The gallery's restir-pt looks much darker and greyer than fast (seen on Windows)

Found 2026-12-07 on the Windows install (RTX 4070 SUPER, driver 32.0.16.1088): in `renderer_gallery` at the same
sun (49.3° elevation), restir-pt's image is much darker and greyer than fast's. Not yet compared on Linux at the
same view, and there is no reference capture, so it is not known whether it is Windows-specific, restir-pt's look
as designed (it has an auto exposure and a grade, `examples/shared/restir_pt.h` `Post`; fast has neither), or a
defect. Next: on Linux, the same `--look` and `GALLERY_SUN` for both renderers and pt-reference (the ground truth),
captured with `--capture`; then the same on Windows, compared with `projv_imgdiff`. Turning restir-pt's post off
(its panel) separates the exposure and grade from the light itself.

## 35. Santa Fe's window was white for ~20 s while the world generated

Found 2026-12-07 on the Windows install: a pure white window for about 20 s at start-up, then 250 ms frames at
first, settling to ~21 ms. `startup` (`examples/56-santa-fe/main.cpp`) builds the landform, grows the trees with the
editor's brush (no cache on a first run: longer) and builds the prop library before the first frame, and nothing
had painted the window, which Windows shows white. **Mitigated (2026-12-07):** two frames cleared to a sky colour
right after the window opens, so the wait shows a colour, not an unpainted window. Not checked on a GPU (none free
when it was made). Still open: the window does not answer events during the setup (Windows may call it
"Not responding"), and the first seconds of rings at 250 ms a frame show the world filling in. A loading screen
would need the setup off the main thread, or split across frames.

## 36. Ultra-res frames spike to 30-102 ms while blocks stream in

Found 2026-12-07 on the Windows install: 8-10 ms frames on average, with spikes of 30-102 ms while full-detail
blocks stream in. Not measured yet on Linux at the same view. Candidates, unmeasured: a voxel pool bank growing
(a copy of the whole bank, #32), a frame's uploads (`uploadDirtyBlobs`) over budget, the loader installing many
blocks in one frame, and the renderer's histories resetting on new blocks. Next: `ULTRA_FLY` with the dev layer's
Frame panel (or `PROJV_LOG_PERF`) to see which frames spike and what ran in them.

## 37. The explosion demo dropped 5 physics steps at start-up — **resolved** (the message)

Found 2026-12-07 on the Windows install: "the simulation is running slower than real time (5 steps dropped)" at
start-up, though a physics step took 0.59 ms. Not the simulation: `Time::advance` (`src/core/time.cpp`) clamps a
frame to `maxDelta` (0.25 s) and runs at most `maxFixedStepsPerFrame` (8) steps of it, dropping the rest, so 5
dropped steps is one frame of ~0.22 s -- a hitch in the first frames (pipelines built, the scene uploaded). That is
the guard doing its job: excluding or clamping the first frames further would only change how many of those 83 ms
of simulated time are skipped, before anything has happened. The demos' message (explosion, Voxel Mayhem) claimed
a slow simulation from one dropped batch; it now says a frame fell behind the physics clock, and that once at
start-up that is a loading hitch. The engine's own warning already said where the time went.

## 38. MSVC reports 1,189 warnings under /W4

Found 2026-12-07 on the Windows install (MSVC 14.44, the `windows-examples` build): 1,189 warnings at `/W4`. Not
triaged: most are likely conversions (`size_t` to `int`, `double` to `float`) and unreferenced parameters, the
kinds GCC's `-Wall -Wextra` does not report. A pass over them is its own change; until then a new warning is hard
to see among them.

## 39. `pickVoxel` returns a hit at a NaN distance for a ray along an axis from a chunk's face

Found 2026-12-03 by `examples/73-vr`'s `findSpawn`: a ray straight down, `(0, -1, 0)`, through the arena's centre
came back as a hit with a NaN distance. The path read from the code (not traced in a debugger): `pickVoxel`'s slab test (`intersectBox`, `src/utils/picking.cpp`) takes
`1 / direction`, infinity on a zero component ("intended"), and multiplies it by `bound - origin`: for a ray whose
origin lies on a chunk's face on that axis, `0 * inf` is NaN. Every comparison with NaN is false, so the
candidate's `exitDistance < entryDistance` rejection does not reject it, and the DDA starts from a NaN entry point.
Not triggered by the editor or the demos (their rays are never exactly axis-aligned through a face); 73-vr tilts its
ray by 1e-4 instead. Fix: treat a zero direction component as its own case in `intersectBox` (inside the slab: the
whole ray; outside: no hit), and a test with a ray along each axis from a chunk's face.

## 40. A submodule build's install cannot be consumed: ENet and RmlUi are not in it — **resolved**

Found 2026-12-04, checking the xr module's install rules with a consumer project (`find_package(ProjectV)`, link
`ProjectV::projectV`) against a `dev`-style install (submodules, not vcpkg); on `main` too, not the xr branch's.
Two gaps, each enough to stop the consumer:

- **ENet**: `external/enet` is added `EXCLUDE_FROM_ALL` and never installed, but `ProjectVConfig.cmake` asks for
  `find_dependency(unofficial-enet CONFIG)`, which fails; and the export names the library by its build-tree
  target, so a consumer links a bare `-lenet` that is not in the prefix.
- **RmlUi** (`PROJV_BUILD_UI`, on by default): the export's link interface names `RmlUi::Core`, which the config
  never finds (no `find_dependency(RmlUi)`), so configuring the consumer fails.

A vcpkg build has neither (every dependency is a package). With `PROJV_BUILD_UI=OFF`, a stand-in ENet package and
`-L` to the build tree's `libenet.a`, the consumer builds, links and runs -- so the rest of the install, the xr
module's included, holds. Fix: install ENet as the other vendored dependencies are (a target in an export set and
an `unofficial-enetConfig.cmake` for it), and the same, or a `find_dependency`, for RmlUi; then a ctest that
installs to a temporary prefix and builds a consumer, so it stays fixed.

**Resolved** (2026-12-08). A third cause sat under both: the private links were written `$<LINK_ONLY:name>`, and
the export copies a name inside that verbatim, so it recorded the build tree's names (`enet`, `bimg_decode`, the
alias `RmlUi::Core`) rather than exported ones. `projv_link_only()` (top-level `CMakeLists.txt`) writes them
through `$<TARGET_NAME:>` with the alias resolved, and the export now checks them. Vendored ENet, RmlUi and
FreeType install into ProjectV's own export (`ProjectV::enet`, `ProjectV::rmlui_core`, `ProjectV::freetype`);
found as packages instead, `ProjectVConfig.cmake` finds them again (`unofficial-enet`, `RmlUi`, or `Freetype` for a
system FreeType under a vendored RmlUi). The `install_consumer` ctest (`tests/install/`) installs the build to a
fresh prefix and builds, links and runs a program against it (on Windows, builds and links only).

## 41. The VR window stretches the left eye to the window's shape

Found 2026-12-07 filming `examples/73-vr` on a Quest 3: the window mirrors the left eye's whole image
(`src/xr/xr.cpp`, the last eye's `setFrameOutput` into the window), and the eye is nearly square (1858x1946 at the
default 0.6 scale) while the window is 16:9, so the mirror is about 1.86x too wide -- a sphere reads as an ellipse.
The showcase clip was scaled back by hand. Fix: draw the mirror at the eye's aspect, letterboxed or pillarboxed
(or cropped to the window's aspect from the eye's centre, an option for recording), and keep it so on resize.

## 42. `getComponentWorldRotation` is not a rotation under a scaled ancestor

Found 2026-12-08 building `createComponentFromVoxelSet` (promotion P6). `utils::getComponentWorldRotation`
(`src/utils/scene_query.cpp`) is `quat_cast(mat3(getComponentWorldMatrix(...)))`, and that matrix carries every
ancestor's `localScale`: for a scale other than 1, `quat_cast` of it is neither unit length nor the rotation. A
child placed with `inverse(getComponentWorldRotation(parent)) * worldRotation` under a folder at scale 2 came out
turned and displaced. The editor's own `latticeAtNode` normalises the basis first, which is why its fold was right;
its `parentWorldRotation` (snapping) does not, so a quarter-turn snap under a scaled asset is likely off too. Not
hit by the demos (their assets are at scale 1). `createComponentFromVoxelSet` normalises its own. Fix: divide the
basis by its column length before `quat_cast` in `getComponentWorldRotation`, and a test with a scaled parent.

**Resolved** (2026-12-09). `getComponentWorldRotation` divides the basis by the scale the chain multiplies in
-- the ancestors' `localScale`, so at scale 1 it is untouched and physics' results stay bit for bit (the golden
recordings and the soak pass) -- and a test turns a child under a parent at scale 2.5.

## 43. Nothing in the framework shuts bgfx down

Plan: [application-lifecycle.md](application-lifecycle.md) (D6).

`RenderInstance::initialize` starts bgfx and GLFW; nothing in the framework stops them. A program that does not
call `bgfx::shutdown()` itself leaves it to process exit, where the NVIDIA driver's libraries are unloaded while
bgfx's render thread may still be submitting -- a segfault in `libnvidia-glcore` from `BufferVK::create` on the
render thread, the main thread in `_dl_fini`. Voxel Mayhem, the explosion, party and playground demos and the
scene editor found it one by one and each stops bgfx in its own `"shutdown"`; the feature examples do not, and
exit cleanly only by luck. `19-lifecycle` lost every time (2026-12-09) once its UI was in at the end, and now
stops bgfx itself. Fix: the platform module (or `RenderInstance`) stops bgfx and GLFW at the very end --
a Shutdown system after `"shutdown"`, or in its uninstall when `tearingDown()` -- and the programs' own
`bgfx::shutdown` calls go; every module's GPU objects are already released in Shutdown before `"shutdown"`
(scene gpu, UI), and `ConstructedRenderer` frees nothing on destruction.

**Resolved** (2026-12-09). `RenderInstance::shutdown()` stops bgfx and GLFW once; the platform module's
uninstall calls it at the end (`tearingDown()`), after the modules installed later have gone. Voxel Mayhem,
the explosion, party and playground demos and `19-lifecycle` no longer stop bgfx themselves; the scene
editor, which does not install the platform, still does.

## 44. Film's `gi_sample` binds ten inputs, one more than fit below the scene's stages

Found 2026-12-06 from the terraformer demo's log; every program that draws with film logs it once at start-up
(the island demo's logs carry it too): "Render pass 4 binds 10 input textures. Only 9 fit below the scene's
stages (9..15)". Pass 4 is `gi_sample`: fbo 6 (the four reservoir targets) plus gPos, gNormal, gMotion and the
candidate's three targets, so `cand2` lands on stage 9, the voxel pool's material bank. The engine binds the scene
first, so the pass's own input wins and `cand2` reads correctly; `gi_sample` traces no ray ("No ray is traced
here"), so the lost bank is never read and nothing is drawn wrong today -- the same class as #29. It becomes a bug
if `gi_sample` ever traces. Fix if so: read `cand2`'s channels from fewer targets, or split the reservoir fbo.

## 45. A big voxel upload in one frame stalled the CPU for seconds -- **resolved**

Found 2026-12-06 in the terraformer demo, started close to the ground: the frame after a flush of
full-detail cells took about 0.85 s per MB -- 41 s for 46 MB in one flush, 13 s for 16 MB, 8 s for a later
2,961-blob flush. The time looked like a GPU wait; it was not.

**Cause** (found with gdb stacks of the stalled frame and a counter in bgfx's staging path): the pinned bgfx
stages a frame's texture updates in a 32 MB scratch buffer (`BGFX_CONFIG_PER_FRAME_SCRATCH_STAGING_BUFFER_SIZE`)
and, once it is full, gives *every* further `updateTexture2D` a staging buffer of its own
(`allocFromScratchStagingBuffer` -> `createStagingBuffer`: a `vkAllocateMemory`, 45-75 us and growing with the
count, then a `vkFreeMemory` in `CommandQueueVK::consume`). The engine wrote **one 96-byte update per chunk
header** -- 57 k of them when a whole world is dirty -- besides each blob's spans, so a big flush overflowed the
scratch buffer and then allocated tens of thousands of buffers: 46-60 s on the render thread (bgfx's
`waitRender` counts that as waiting; the GPU's own views took ~10 ms). A 16 MB flush still stalled because its
headers and cell map took it past 32 MB.

**Fix** (`gpu_interface.cpp`): consecutive dirty header slots in a row go up as one update (`HeaderRun`), and a
flush stages at most 24 MB of blobs (`FLUSH_STAGING_BYTES`, counted on the prepared bytes, whatever
`uploadBytesPerFrame` asks; the rest waits for the next flush). After it, the terraformer's whole first load
(74 MB of pool, 13,834 blobs) goes up in 4 flushes of up to 24 MB, 50-100 ms of CPU each, and is on the GPU
~0.4 s after the world is taken in, with no slow frame. Still possible: the very first frame's
`createTexturesForScene` uploads plus a full flush pass 32 MB by a few hundred updates (no stall measured).
Anything that calls `updateTexture2D` many times a frame outside the flush should still mind the 32 MB.

*Later (2026-12-06):* the buffer is now 128 MB a frame in flight when bgfx is built here
(`PROJV_BGFX_STAGING_MB`, a compile definition on the bgfx target; bgfx's `config.h` takes it under `#ifndef`), and a
flush stages at most three quarters of it, 96 MB. Three are allocated, in VRAM where resizable BAR exposes it: the
terraformer's own VRAM was 1,328 MiB at 32, 1,616 at 128, 2,000 at 256; bgfx's init took 226-256 ms at each. The
ultra-res demo, which asks for 128 MB a frame, loads in the same 17.1-17.4 s at every size (18.0 s under the 24 MB
cap): its loading is bound by generation. An installed bgfx keeps its 32 MB, and the cap follows it (24 MB).

## 46. The physics demo's composite-wall check sits at the edge of what a windowed run gives

`examples/17-physics` demo 11 asks F's blow to break more than 2,000 voxels out of the composite wall. Headless,
or with only that demo (`DEMOS_ONLY=11`), it breaks 2,353 every time. A full windowed `DEMOS_SELFTEST=1` steps
physics by the wall clock after ten other demos, and has given 1,957, 2,143 and 2,166 (2026-12-08, both support
floods): one run in three fails. Not caused by a change in what breaks. Fix when it next bites: a lower bound with
room (1,500), or the check run on a step count rather than the clock.

## 47. A `ConstructedRenderer` gives its GPU objects back to nobody

Found 2026-12-09 running `19-lifecycle` under ASan (plan [application-lifecycle.md](application-lifecycle.md),
M5). `ConstructedRenderer` (`graphics/perform_renderer.h`) has no destructor: its shaders, programs, textures,
framebuffers and uniforms stay in bgfx until `bgfx::shutdown`, which is why the program exits clean (bgfx frees
them, and LeakSanitizer sees only the basic renderer's shader name, 42 bytes). A program that makes renderers
once does not notice. One that makes them again -- a graphics menu that switches renderers, a renderer rebuilt
on a resize -- keeps every earlier one's GPU memory until it ends; bgfx's handle limits (4096 textures) bound
how often. Not hit by the examples: the island's Graphics menu switches between renderers it made once. Fix: a
destructor (or a `destroy`) that releases what `constructRendererSpecification` made, guarded for after
`bgfx::shutdown` (`RenderInstance::isRunning`), with a test that makes and drops one many times.

## 48. The gallery's clouds differ between NVIDIA and Mesa

Found 2026-12-18 by the GPU check (`tests/gpu/`, [vulkan-backend](vulkan-backend.md) V3). `pathHash`
(`examples/30-renderers/sharedShaders/pjv_path_light.sc`) hashes the cloud layer's lattice with `fract` of
floats in the hundreds, and the last bits round differently on NVIDIA and on Mesa (the Intel iGPU, lavapipe):
pt-reference's sky differs on 2.5% of pixels, by up to 47/255, the clouds the same shapes with other texture.
Everything that draws the gallery's sky (restir-pt, film, pt-reference, the demos that use them) looks a little
different by vendor; the GPU check's pt-reference passes on NVIDIA only. Fix: an integer hash of the lattice
cell (`pjvHashSeed`), as the voxel renderer's probes now use -- which changes the clouds' texture, so it is the
look's owner's call.


## 49. The falling-sand demo's tool glyphs are not in its font

`examples/92-falling-sand-demo/ui/hud.rml` labels the tools with symbols (`&#9670;` and others) that LatoLatin, the only
font the demo loads, does not have: RmlUi draws the missing-glyph box for each, on both backends (seen while checking
the Vulkan UI, [vulkan-backend](vulkan-backend.md) V6). Fix: a font with those symbols loaded as a fallback, or
images; how they should look is the demo's call.

## 50. The voxel pool still keeps limits bgfx set

Found 2026-12-19, removing bgfx (docs/plans/vulkan-backend.md, V7). `src/graphics/gpu_interface.cpp` sizes and
refuses things by bgfx's limits, and says so in about fifteen comments: a copied bank stops at the 3 GB a bgfx
texture could address, a texture over 4 GB is an error ("bgfx stores texture size in a uint32"), copies are banded
because bgfx's copy size was a uint32, and the flush budget is bgfx's staging buffer's (kept at 96 MB on purpose).
Nothing is wrong today: the limits are only tighter than the Vulkan backend needs. Fix: for each, check what the
Vulkan backend allows (maxImageArrayLayers, VMA's allocation limits) and lift or keep it, with a pool test past
the old limit; reword the comments either way.

## 51. RT-core queries miss bricks on lavapipe

Found 2026-12-20, checking RT-core queries against GPU edits ([gpu-compute](gpu-compute.md)). The ray scene's bottom
levels built from the CPU's tables (`syncRayScene`, `src/graphics/gpu_interface.cpp`) mark an occupied block's empty
bricks inactive with a NaN minimum, as the Vulkan spec allows; lavapipe does not honour it, and its walk misses bricks
the software walk finds (1,317 of 9,216 rays in `projv_gpu_edit`'s check, with the GPU-written level turned off; a
level mostly of NaN boxes misses everything). NVIDIA is right. The GPU-written levels already avoid it (an empty
block's box is a point at the cube's origin). Fix: the same for the CPU's empty bricks, a point the march finds
nothing in, measured on NVIDIA first (they are many: a box each, where NaN boxes cost the build nothing).

---

## 52. Film draws a black line along every step of a stepped water surface (fixed)

**Fixed** (b3691c9, from the transparency lab): the step's riser voxels cast their sun ray from just under the next
voxel's water and were shadowed by it. Water is now lit per voxel, its sun ray from the voxel's centre across
water (`FILM_KIND_SHADOW_WATER`), and film draws from inside water (`filmPointInWater`). The original report:


Film's see-through water (`docs/plans/film-water.md`) on water whose surface is not flat -- the transparency
lab's ocean, waves a voxel or more high -- draws the side faces of the steps black, a contour line along
every terrace. The same with the old peel and the new (`PJV_PEEL_CLASSIC`), so it is film's water, not the
peel; flat water (the island's sea) never shows it. Seen with `transparency_lab --map ocean --renderer
film-fast`. Film's water also cannot start a camera ray inside water: underwater the view is the water's
colour and nothing else.

---

## 53. The `edit_demo` manual test does not compile

Found 2026-12-23, building with `PROJV_BUILD_MANUAL_TESTS=ON`. [`tests/manual/edit_demo/main.cpp`](../../tests/manual/edit_demo/main.cpp)
still calls `bgfx::`, which left with 05d26cb (Vulkan is the only backend). Nothing builds it by default, so nothing
noticed; the other manual targets build when named (`--target audio_circle`). Fix: draw through `gpu::`, or drop it
if the scene editor covers what it showed.

---

## 54. `teleport` does nothing to a character

Found 2026-12-23. `runtime::teleport` on an entity with a `CharacterController` is queued, applied to no body and dropped,
without a word ([`physics.cpp`](../../src/runtime/physics.cpp), `Kind::Teleport`). `PhysicsWorld::setCharacterPosition` is
there to be called. Until then: set its `Transform`, remove its `PhysicsCharacter` and `CharacterController`, and
add the controller again (`74-audio`'s `putWalker`). Fix: move the character in the same command, with a test.

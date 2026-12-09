# Application lifecycle: leaving a world and entering another

Status: **done** (agreed 2026-12-08, with the proposed answers to the open questions; M1-M6 built, the example run under ASan, `73-vr` on the scene gpu module, 2026-12-09).

## What this is

A program built on ProjectV can start once and stop once. It cannot go from a title screen into a
world, back out, into a second world, host a session, leave it and go back, without restarting:
the island demo restarts itself to change worlds. This plan is the review of the whole lifecycle
(`Application`, the installers, the world, the GPU data, teardown), what is missing, and an example
that runs a long lifecycle under a self-test. It answers known-latent-issues #18 and #19.

It stays on the framework's side of the line ([framework-reframe.md](framework-reframe.md)):
removal, closing and swapping are mechanisms. A title screen, a state machine of game modes and a
loading screen's look belong to the program, or later the engine layer.

## What there is today

| Piece | Start | Run | Leave / replace | End |
|---|---|---|---|---|
| `Application` (`core/application.h`) | `addSystem`, `runStartup` | `runFrame` | **none**: no `removeSystem` (#19) | `runShutdown`; destructor drops systems, then `world` |
| `Events` | `on<T>` | `pump` after PostUpdate | `disconnect(id)` exists; no installer keeps or uses its ids | with `world.ctx()` |
| `installPhysics` | `PhysicsRuntime` in ctx, 21 registry signals, "physics", "physics: present" | | none | Jolt goes with ctx |
| `installSceneBridge` | `BridgeState`, 4 signals, "scene bridge" | | none | |
| `installImpactFracture` | `ImpactFracture`, one FixedUpdate system | | none | |
| `installServer` / `installClient` | session in ctx, 2 signals, 2 event handlers capturing `&world`, 3 to 6 systems | | none: a session cannot end and another begin | |
| `installUi` | `Host`, 2-3 systems, its own Shutdown system | | none | its Shutdown system |
| `installPlatform` | `Input`, "platform" | | none | |
| `installBasicRenderer` | `BasicRenderer` (`insert_or_assign`), `CameraView`, "basic renderer" | draws `world.ctx()`'s GPUData by pointer each frame | a second install adds a second system | |
| `openWorld` (`runtime/loading.h`) | `Scene` "made, or replaced", `WorldLoading`, "world loading" once | | a second call makes a new loader but **opens into the same Scene without clearing it** (to verify, M2) | |
| `GPUData` | `createTexturesForScene`, by the program, into ctx | `flushSceneUpdates` | `destroyGPUData` + `createTexturesForScene` in one frame **crashed** the island demo (#18) | the program's Shutdown system calls `destroyGPUData` by hand (every example) |
| GPU blob prep threads | detached, per dirty blob | | safe: each job owns its inputs (shared tiles, `shared_ptr` job), a stale one finishes into nothing | |

What the scene editor already learned, which the framework does not offer: **release the
GPUData, let frames pass, then build** (`examples/60-scene-editor/main.cpp`, "two-phase load").
bgfx frees a destroyed texture only once the frames that may reference it have rendered. Building
the new scene in the same frame keeps both resident (a 3.2 GB scene reloaded that way asked an
8 GB card for 6.4 GB), and handles destroyed before any frame was submitted were sampled after
being freed. The editor waits 8 frames and has opened and closed scenes this way for months. The
island demo's crash (#18) was the one-frame version. Every renderer is handed the `GPUData` by
pointer each frame (`performRenderPasses` binds its textures per draw), so "a renderer keeps stale
handles" is the less likely cause. A full renderer's *histories* (restir-pt's reservoirs, film's
accumulation) are still of the old scene, though, and need to be told.

## Decisions

**D1. Systems belong to a group, and a group can be removed.** `addSystem` takes an optional
group (`SystemOrder::group`, or a fourth argument); every installer puts its systems in one group
named after it (`"physics"`, `"net"`, `"ui"`). `app.removeSystems(group)` removes them all, and
`app.removeSystem(stage, name)` removes one. *Why:* modules add several systems across stages,
and names are not unique across modules (server and client both have "net: receive"). The caller
thinks in "take physics out", not in system names.

**D2. Removal is deferred to the end of the stage that is running.** A removed system is marked
and does not run again. The vector is compacted when no stage is running. *Why:* `runStage` walks
by index, and a system may remove itself or a neighbour (a "leave session" button runs inside
Update). The same rule already covers additions mid-stage.

**D3. Every installer has an uninstall, and installing after uninstalling is the same as
installing the first time.** `uninstallPhysics`, `uninstallSceneBridge`, `uninstallImpactFracture`,
`uninstallServer`/`uninstallClient`, `uninstallUi`, `uninstallBasicRenderer`, `closeWorld`. Each
removes its group, disconnects the registry signals and event handlers it connected (installers
keep their `Events::Connection` ids), and erases its ctx state. *Why:* #19, and the only honest
test of an uninstall is that install, uninstall, install leaves nothing different behind.

**D4. Leaving a world is `closeWorld`, not uninstalling everything.** `runtime::closeWorld(app)`
destroys every entity the world loaded or spawned, empties the `Scene` (components, chunks, pool,
grids; the slots reset), drops the loader, and resets physics to an empty `PhysicsWorld` with the
same settings. Systems stay installed and run on the empty world. `openWorld` into a world that is
open closes it first. *Why:* title screen to world to title screen is the common case and keeps
the same modules; uninstall (D3) is for leaving a *mode* (a multiplayer session ends, the UI goes
away). An empty world must be a valid state every system tolerates, and the tests say so.

**D5. Replacing the GPUData is two-phase, in the framework.** `graphics::replaceGPUData(app)` (or a
`GpuSceneSwap` resource the renderer system drives) releases the old textures, lets the renderer
draw N frames with no scene (N = 3 by default: bgfx's queue depth plus one; the editor's 8 is a
measured-safe ceiling), then builds from the Scene. `GPUData` gains a `generation` counter,
bumped on every build. A renderer whose state is of the scene (histories, reservoirs) resets when
it changes. *Why:* #18. The editor's measured rule becomes everyone's, and "replacing the GPUData
is supported" becomes true and tested.

**D6. Teardown has one written order, and the framework does it.** Shutdown runs program systems,
then module systems in reverse install order. `~Application` erases ctx resources in reverse
install order, not in `entt`'s map order (unspecified today: Jolt, the Scene and the GPUData go
in whatever order the hash map holds them). A `GPUData` in ctx is destroyed by the framework
(`destroyGPUData` in its ctx deleter, or a Shutdown system the renderer installs). *Why:* every
example destroys the GPUData by hand today, and one that forgets leaks; an order nobody wrote is
an order nobody tested.

**D7. No world rollback, and no state machine.** Closing a world does not save it, and the
framework does not model "title", "playing", "paused". `closeWorld` is a mechanism. A program
that wants to come back to a world as it was saves it first (`entities.json`, the voxel data).
*Why:* the framework rule, and the physics plan's D9.

**D8. An install is one contract, recorded on the Application.** Every `installX`:

- is idempotent, and has an `uninstallX` (D3);
- puts its systems in a group named after it (D1);
- records itself, `app.addModule(name, uninstall)`, so `app.modules()` lists what is installed in
  install order, `app.removeModule(name)` uninstalls by name, and teardown (D6) runs in reverse;
- is a convenience over plain functions a program can call from a loop of its own
  (`drawBasicRenderer` under `installBasicRenderer`, `updateWorldLoading` under `openWorld`).

New: **`installSceneGpu`** owns the `GPUData` in ctx: built from the Scene at install, flushed each
frame before the renderers, replaced in two phases on request (D5), destroyed at uninstall or
teardown. Every example's hand-written create / flush / `destroyGPUData` goes. Audio, when it
comes, is an install from the start.

Not installs: `utils/`, `data_structures/`, `net/` (no Application, the layering rule), the
`PhysicsWorld` core, and cameras, controllers or game modes (policy). No dependency resolution
between modules: `SystemOrder` and an install calling the one it needs are enough until a case
says otherwise. *Why:* the installs differ today in every one of these (a second
`installBasicRenderer` adds a second system; the UI tears itself down, physics leaves it to the
ctx's unordered destruction), and D6's order needs to know what was installed and when.

## The example: `19-lifecycle`

A feature example (the basic renderer), number 19, after world loading, which it builds on.
It is a small program that **goes through every transition under a self-test**, and, run by
hand, shows each with a line of text saying where it is.

```
title (empty Scene, basic renderer drawing nothing, a prompt)
  -> world A (openWorld, physics, bridge, a stack of bodies falling)
  -> title                                   closeWorld; GPUData replaced (empty)
  -> world B (a second folder, other materials)
  -> host session (installServer on a loopback transport, a bot client in-process)
  -> leave session                           uninstallServer; world B still open
  -> world A again                           closeWorld + openWorld; bodies fall again
  -> UI in, UI out                           installUi / uninstallUi
  -> quit                                    the D6 order
```

`LIFECYCLE_SELFTEST=1` runs the loop N times (`LIFECYCLE_ROUNDS`, default 10) without input. After each transition it
checks:
- the system lists are exactly what that state installs;
- ctx holds exactly that state's resources;
- entity, body and component counts are zero after a close and what the world holds after an open;
- a body dropped in world A lands where it landed the first time (the reset is complete);
- the GPU texture count and memory (`bgfx::getStats`) come back to the title screen's after each
  round, so twenty rounds show no growth.

`--headless-check` runs everything but the GPU half, in ctest.

## Milestones

| # | What | Tests |
|---|---|---|
| M1 | `Application`: groups, `removeSystems`, `removeSystem`, removal deferred to the stage's end; the module record (`addModule`, `modules`, `removeModule`) | unit: removal mid-stage, self-removal, add-after-remove, order constraints kept, modules in order |
| M2 | `closeWorld`, and `openWorld` closing first; physics reset to empty | unit: open, close, open again; counts; a body's landing bit-identical across reopen |
| M3 | Every installer to the D8 contract: uninstalls for physics, bridge, impact fracture, replication, UI, platform, basic renderer; installers keep their connections | unit: install/uninstall/install 100 times, signal and handler counts, ctx keys |
| M4 | `installSceneGpu` with two-phase replacement and `generation`; renderers resetting histories (basic, the gallery's film and restir-pt); the examples moved onto it | the example's GPU half; then the island demo changes worlds in place (its restart dropped) |
| M5 | Teardown order (D6) | unit: ctx destruction order; the example under ASan |
| M6 | `examples/19-lifecycle`, its self-test, a guide (`docs/guides/`) and reference rows | `LIFECYCLE_SELFTEST=1`, `--headless-check` in ctest |

M1-M3 and M5 are CPU only. M4 and M6 need the GPU.

## As built

- **M1** (9b75e70): `SystemOrder::group`, `removeSystems`, `removeSystem`; a removed system is skipped
  at once and compacted out (names and seconds together) when no stage runs. `addModule`,
  `hasModule`, `removeModule`, `modules`.
- **M2**: `closeWorld` in `runtime/loading.h`, with `WorldClosed` and `WorldOpened`; `openWorld`
  closes a world it opened. `resetPhysics` keeps the install's settings (now kept in the runtime),
  the material library (copied into the new `PhysicsWorld` at the same indices) and the groups.
  `resetNetIds`. Not in the plan, found building it: a `ComponentRef` from a closed world resolved
  into the next one, because every Scene numbered row generations from 0. Each Scene now draws a
  `generationBase` from a process-wide counter (steps of 65536), so a ref never crosses Scenes.
  Physics steps on in an empty world after a close, from zero; a reopened world matches the first
  bit for bit when it is opened after the same number of empty steps.

- **M3**: physics, impact fracture, scene bridge, world loading, server, client, platform, UI and the
  basic renderer are modules: idempotent on `hasModule`, their systems grouped under the module's
  name, recorded with an uninstall. Physics' 21 registry signals are one list connected or
  disconnected (`physicsSignals`); the server keeps its two event handlers' connections; the UI its
  overlay's id (`RenderInstance::addOverlay` now returns one, `removeOverlay` takes it). Uninstalling
  physics takes impact fracture with it. Leaving a session disconnects every peer and polls once so
  the transport sends it; a client whose connect failed no longer leaves its session behind,
  blocking another try. Found: `installPhysics` made no body for an entity that had its `RigidBody`
  before the install (no signal fires for it) -- silently, for a first install too. It now queues
  them, which is also what makes uninstall-then-install whole. Tests run the headless modules 50
  rounds and a session left and rejoined from both sides; platform, UI and the renderer wait for
  the example (M6), which has a window.

- **M5**: the end is the Shutdown stage, then -- in `~Application` -- every module uninstalled in
  reverse install order, then the systems, then `world`. Not at the end of `runShutdown`, as first
  built: a program reads its results after `run()` returns (the install consumer reads a body's
  pose), so the modules stay until the Application goes. `tearingDown()` is true while they go;
  programs may have shut bgfx and GLFW down in their own `"shutdown"` by then, so the platform's
  uninstall leaves the window's callbacks alone, and the UI's finds its layers already released
  by its own Shutdown system. The rest of `world.ctx()` (the program's resources) still goes in
  EnTT's order; `installSceneGpu` (M4) takes the GPUData out of it.
  **Under ASan** (2026-12-09; a scratch build with `-fsanitize=address` throughout): the unit suite
  (503 cases), `19-lifecycle --headless-check` (10 rounds) and its windowed self-test (5 rounds) run
  with no memory error. It found one, in a test: `test_ui.cpp` declared its `Application` before
  its `RenderInstance`, so `~Application` uninstalled the UI into a destroyed instance (fixed: the
  instance first, as programs have it). The leaks left at exit are fontconfig's, GLFW's Wayland
  proxies and a GTK module, plus one of ours: a `ConstructedRenderer` gives nothing back
  (known-latent-issues #47). To repeat it: configure with `-B build-asan -DCMAKE_C_FLAGS=...
  -DCMAKE_CXX_FLAGS="-fsanitize=address -fno-omit-frame-pointer"` and the linker flag, then copy an
  uninstrumented `bin/shaderc` over the built one -- bgfx's shaderc has a stack overflow of its own
  that ASan stops on while compiling the engine shaders.

- **M4, in part**: `graphics/scene_gpu.h`. `installSceneGpu` builds the GPUData at install and
  flushes it in Render before `"basic renderer"` (which stops flushing when the module is there);
  `replaceSceneGpu` destroys the old data at once and puts an empty scene's in its place -- a few
  kilobytes -- so renderers keep drawing and frames keep being submitted while bgfx frees the old
  textures, then builds the new after `retireFrames` (3). The stand-in means no renderer needs a
  null check. `closeWorld` and `openWorld` call it directly rather than through `WorldClosed`: events
  pump after PostUpdate, and the release must come before that frame's Render. Graphics does not
  include runtime; runtime calls graphics. `GPUData::generation` is a process-wide build count.
  The release runs in Shutdown before the program's `"shutdown"`, where programs shut bgfx down.
- **M4, the rest**: film and restir-pt start every history over -- accumulation, reservoirs, the
  world-space probes -- when `GPUData::generation` changes (`examples/shared/scene_rebuilt.h`, asked in
  `upload`, which already had the World; programs change nothing). Moved onto the module: the
  basic-renderer examples (10, 15, 16, 17, 18, 70's client, 72) and the demos (80, 85, 90, 95, 96, 97,
  98). A demo's `"render"` orders itself `.after = "scene gpu"` and no longer flushes; what has to come
  before the flush -- the logo's recolouring, the streaming focus in 97 and 98 -- is a small Render system
  `.before = "scene gpu"`; the benches read the flush's time from `systemSeconds`. Kept by hand, on purpose:
  `00-hello-voxel` (it teaches the steps), the gallery, the advanced renderer, the terrain generator, the
  mountains, Santa Fe and the scene editor (each owns its frame and its upload: renderer switching,
  streaming budgets, the editor's own measured swap). `73-vr` not yet: it builds only in the `xr` preset.
  **The island demo enters a world chosen on its start screen in place**; the restart (`execv`) is gone
  (known-latent-issues #18 and #19 resolved). Its self-test passes, and a world picked on the start screen
  (`ISLAND_START_PICK`) was entered and played without a fault. Then **Save and exit to main menu**: the
  island goes back to its start screen (`closeWorld`, its gameplay resources erased, the tools' break
  handler disconnected) and any world can be entered again; seven trips by hand, one into a new world,
  and `ISLAND_ROUNDTRIP` twice, with the menu's texture memory flat after the first.
  Found while testing: `19-lifecycle` crashed at exit, every time, once its UI was in at the end --
  nothing in the framework shuts bgfx down, and the driver unloaded under bgfx's render thread. The
  example stops bgfx in its `"shutdown"`, as four demos already do; the framework fix is
  known-latent-issues #43 (the platform module stopping bgfx last, D6).
- **#43, after M4**: the platform module stops bgfx and GLFW at the end (`RenderInstance::shutdown`, in
  its uninstall when `tearingDown()`), the last of the drawing modules to go; the programs' own
  `bgfx::shutdown` calls are gone (the scene editor, without the platform, keeps its own).
- **M6**: `examples/19-lifecycle`, a feature example. Title, world A (three crates toppling), UI in
  and out, world B, a session hosted over `LoopbackNetwork` with a guest `Application` in the same
  process joining and leaving, back to the title. Each checkpoint is compared with round 0's
  (modules, every stage's system names, entities, live components, bodies). Found building it: the
  crates landed differently in round 1 -- physics makes bodies without NetIds in entity order, and
  EnTT reuses entity ids in a different order once some have been freed. Not a defect (local-only
  bodies are not promised to be history-independent), so the crates carry NetIds, and the guide says
  so. 20 rounds with the GPU: 528 checks pass, the title's texture count and memory do not grow.
  `--headless-check` (no window, scene gpu, UI) is `lifecycle_check` in ctest. The UI starts in
  (an RmlUi title card and HUD), so U takes it out and puts it back; modules and systems are compared
  as sets, since a reinstalled module is listed later, and texture counts from round 1, after the
  font atlas has seen every place's text once. Found by hand: a user layer made mid-frame drew one
  frame at 1280x720 (its RmlUi context was sized only in the next input()); it is now made at the
  back buffer's size.

## Open questions (answered 2026-12-08)

1. Groups are a `SystemOrder::group` field, so existing calls stay as they are.
2. `closeWorld` keeps no entities; the program spawns again what it carries between worlds (a
   `Persistent` tag later, if a program needs one).
3. The example includes the UI module and a loopback session, built under `PROJV_BUILD_UI` like
   `72-user-interface`.
4. After M4 the island demo changes worlds in place, and its restart goes.

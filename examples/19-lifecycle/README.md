# 19 — Lifecycle

One program that leaves worlds and enters others without restarting: a title screen (an empty world),
two worlds written beside the binary at startup, a multiplayer session hosted over an in-process
loopback network with a guest that joins and leaves, and the UI put in and taken out.

```bash
cd build/examples/lifecycle && ./lifecycle
```

| Key | Goes to |
|---|---|
| T | The title (`closeWorld`) |
| 1 / 2 | World A (crates falling) / world B (a tower and a block) |
| H | In world B: host a session, a guest joins; again: the guest leaves, the session ends |
| U | The UI out, or back in (it starts in) |
| Esc | Quit |

The UI ([`ui/lifecycle.rml`](ui/lifecycle.rml)) shows a title card at the title, and where you are and the
installed modules in a corner elsewhere; the log lists the modules too.

## Every transition is undoable

```cpp
runtime::openWorld(app, "world_b");      // closes the world it opened first
runtime::closeWorld(app);                // entities, voxels, bodies, NetIds: gone; modules stay
graphics::installSceneGpu(app);          // the GPU data follows the Scene, in two phases
runtime::installServer(app, endpoint, config);  runtime::uninstallServer(app);
ui::installUi(app, window);              ui::uninstallUi(app);
// ~Application: the modules out, last installed first
```

## The self-test

```bash
LIFECYCLE_SELFTEST=1 LIFECYCLE_ROUNDS=20 ./lifecycle   # with the window and GPU
./lifecycle --headless-check                           # no window: ctest's lifecycle_check
```

Plays the loop on a fixed clock and checks every checkpoint against the first round: the same
modules and systems (as sets: a UI taken out and put back is listed later), entities, components and bodies; the crates in world A landing bit for bit where
they did (they carry NetIds, so physics makes their bodies in the same order however the program got
there); the guest seen joining and leaving; and, with a GPU, the data rebuilt for each world and no
more textures or texture memory at the title after twenty rounds than after round 1 (round 0's
font atlas still grows with the first text each place draws).

Guide: [Change worlds](../../docs/guides/change-worlds.md). Plan:
[application lifecycle](../../docs/plans/application-lifecycle.md).

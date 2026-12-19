# Change worlds

You end up with a program that goes from a title screen to a world, to another, and back, without
restarting -- and leaves nothing behind. Example: [`19-lifecycle`](../../examples/19-lifecycle/).
Plan: [application lifecycle](../plans/application-lifecycle.md).

## Install once, open and close many times

Install the modules in Startup. They stay across worlds; only the world's content changes.

```cpp
void startup(projv::Application& app) {
    app.world.ctx().emplace<projv::Scene>();
    runtime::installSceneBridge(app);
    runtime::installPhysics(app);
    graphics::installPlatform(app, window);
    graphics::installSceneGpu(app);              // the GPU data follows the Scene
    graphics::installBasicRenderer(app, window);
}

void enterWorld(projv::Application& app, const std::string& folder) {
    runtime::openWorld(app, folder);             // closes the one it opened first
    runtime::settleWorld(app.world);
    runtime::spawnEntities(app.world);
}

void toTitle(projv::Application& app) { runtime::closeWorld(app); }
```

| `closeWorld` takes | It keeps |
|---|---|
| Every entity (`world.clear()`), the Scene's content, the loader | The modules and their systems |
| Physics' bodies (a fresh `PhysicsWorld`, step 0) | Physics' settings, material library and groups |
| NetIds (numbering starts again) | The program's own `world.ctx()` resources |
| The GPU data, with `installSceneGpu` (replaced in two phases) | The window, the renderer |

`runtime::WorldClosed` and `runtime::WorldOpened` are sent through `Events` for anything of yours
that holds world state.

## The GPU data

`installSceneGpu` replaces the GPU data when a world closes or opens: the old textures are destroyed at
once and an empty scene's drawn for `retireFrames` frames (3), then the new world's built. Building
in the same frame kept both resident and crashed the driver on a large scene. After replacing the
Scene some other way, call `graphics::replaceSceneGpu(app)`. A renderer that keeps a history watches
`GPUData::generation`.

## Taking a module out

Every `installX` has an `uninstallX`; a second install does nothing. Out and in again is whole:

```cpp
runtime::installServer(app, endpoint, config);   // a session
runtime::uninstallServer(app);                    // peers disconnected, the world still open
ui::uninstallUi(app);  ui::installUi(app, window);
```

At the end, after Shutdown, `~Application` takes the modules out last-installed first.

## Checking it

Run the same transitions many times and compare each checkpoint with the first:
`app.modules()`, `app.systemNames(stage)`, entity and body counts, and with a GPU
`gpu::frameStats().counts.textures`. A body that lands bit for bit where it did the first time
shows the reset is complete -- give it a NetId, so its body is made in the same order whatever
the history. `19-lifecycle`'s `LIFECYCLE_SELFTEST=1` is this.

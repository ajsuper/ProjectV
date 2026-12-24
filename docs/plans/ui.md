# UI: a developer layer and a user layer

Status: **in progress**: approved 2026-11-01 (RmlUi, D5; one shared demo style sheet, D13); U0 and U1 built 2026-11-01, U2-U5 2026-11-02; U6 (gamepad, in-world screens) not started. Follows [shader-library.md](shader-library.md): the
UI's shaders are engine shaders (its S0) and its blur is the library's filters (its S1).

**Mechanism, not policy** (as in the shader library): the engine provides the two layers, the render
backends, routing, binding and panels; it ships no look. The user layer's default style sheet is a
reset, nothing more -- every look lives in a program's `ui/` folder.

Goal: two kinds of interface, drawn by the engine rather than by each program.

| Level | Who sees it | What it is for | Library |
|---|---|---|---|
| **Developer** | whoever runs a dev build | stats, inspectors, tweakables, the log; tools like the scene editor | Dear ImGui (already in `external/imgui`, docking branch) |
| **User** | the player | HUD, menus, pause, settings, scoreboards, prompts | RmlUi (recommended, D5) |

## Why: where it stands (2026-10-27)

- **The engine draws no text.** ImGui exists only inside the scene editor, with its own bgfx backend
  (`imgui_impl_bgfx.h`, since promoted to `src/ui/dev/imgui_bgfx.cpp`, and in V7 of the Vulkan plan replaced by ImGui's own Vulkan renderer, [src/ui/dev/imgui_vulkan.cpp](../../src/ui/dev/imgui_vulkan.cpp))
  and shaders staged in its renderer folder. No other program can use it without copying both.
- **Player-facing UI is a fragment shader.** The party and playground demos draw their HUDs in
  `hudShaders/hud.frag` (266 and 279 lines): a 3x5 dot font, 24 characters a line packed six bits a
  character into two `vec4` uniforms, two dozen named uniforms (`hudTop0` ... `hudAim`). Every new
  line of text is a new uniform pair; there is no layout, no lower case, no mouse.
- **The networking overlay waits on this.** [networking.md](networking.md): "the engine draws no
  text ... an overlay waits on physics R13 or a text pass". Stats are logged instead.
- `Input` already has `wantCaptureKeyboard` / `wantCaptureMouse`, left for the program to fill.
- `renderConstructedRenderer` calls `bgfx::frame()` itself, so nothing can draw after the renderer's
  passes without owning the whole frame as the editor does.

## Decisions

**D1. One engine module, `ui/`, two levels on one host.** `include/ui/`, `src/ui/`, built as
`projv_ui` (optional, `PROJV_BUILD_UI`, on by default). `ui::installUi(app, renderInstance)` adds the
host: it feeds both levels from the platform's events, orders their draws, and answers `Input`'s
capture flags. *Why:* both levels need the same three things (events in, a view on top, capture out);
doing them once is what keeps a click from reaching the menu, the inspector and the game at once.

**D2. Layering, as Jolt and ENet are done.** Only `src/ui/dev/` includes ImGui; only `src/ui/user/`
includes RmlUi; no public header names either library's types except `ui/dev.h`, which includes
`imgui.h` on purpose (panel code *is* ImGui code). `utils/`, `data_structures/`, `net/` never include
`ui/`. The `layering` ctest gains these rules. *Why:* the user layer's library is the decision most
likely to be revisited; keeping it behind engine types means revisiting it touches `src/ui/user/` only.

**D3. A draw hook after the renderer, before `bgfx::frame()`.** `renderConstructedRenderer` splits
into submitting the passes and ending the frame, with `RenderInstance` holding a list of overlay
callbacks run between them. Views: the renderer's passes as now, then the user layer, then the dev
layer (`ui::USER_VIEW`, `ui::DEV_VIEW`, at the top of bgfx's view range). The back buffer is the
target, at window size. *Why:* bgfx orders by view ID; the editor already does this by hand
(`EDITOR_IMGUI_VIEW_ID`), and the HUD shader works around its absence by re-drawing the frame.

**D4. Events in from the engine's platform layer, not from ImGui's GLFW backend.** The platform system
(`graphics::installPlatform`) already polls GLFW; it gains a per-frame text-input queue (codepoints,
from `glfwSetCharCallback`, chained as the scroll callback is) and the host translates `Input` into
`ImGuiIO::Add*Event` and RmlUi's `Context::Process*`. Routing order each frame: dev layer (when shown)
first, then the user layer, then the game; each layer that wants an event takes it, and the host sets
`Input::wantCapture*` from what was taken. *Why:* one event stream, one owner; `imgui_impl_glfw`
installs its own callbacks and would bypass the user layer. It also makes both layers drivable from a
test with no window.

**D5. The user layer is RmlUi** (MIT, C++17, HTML/CSS-like documents, data bindings, spatial
keyboard/gamepad navigation, used in shipped games). Its 6.x styling has what a polished, modern UI
needs as *style*, not code: transitions, keyframe animations, transforms, gradients, `box-shadow`,
`filter` and `backdrop-filter: blur()`, and decorators that run a program's own shaders. The engine
writes its bgfx render interface **in full** -- geometry, textures, scissor, clip masks, transforms,
and the layer and filter calls that blur, shadows and backdrops need (offscreen layers, downsample and
separable blur from `pjv_filter.sc`, composite) -- and its system interface (time from `Time`, logging
through `core/log.h`). Exact names are checked against the RmlUi 6 headers when it lands. *Why over the
others:*

| Option | Blur, animation | Customising | Why not |
|---|---|---|---|
| **RmlUi** | in the style sheet | RCSS, templates, custom elements, shader decorators | we write the bgfx backend, and its layers and filters are the larger half |
| Dear ImGui, styled | no animation system; blur only by hand-written draw callbacks | colours and spacing, in code | tool-shaped; right for the dev layer |
| Our own UI | what we build | total | layout, text, focus, scrolling, animation, filters: RmlUi again, slower |
| Clay, Nuklear | none | Clay is layout only; Nuklear looks like a tool | we would still write text, input, focus, effects |
| Ultralight (HTML) | real CSS, blur included | total | closed source, licence capped by revenue, we still write its GPU driver |
| NoesisGUI (XAML) | strong, blur included | XAML tooling | commercial, closed source |

**D6. User UI is data beside the program**, as renderer folders are: `ui/` in an example's folder with
`.rml` documents, `.rcss` styles and fonts, staged by `projv_add_example(... ASSET_DIRS ui)`. Dev
builds reload a document when its file changes. *Why:* layout and look change without a rebuild, and
the engine already resolves data against the working directory.

**D7. Gameplay talks to the user layer through data models and Events, never callbacks.** A program
binds values (`ui::user::Model model = ui::user::model(app, "hud"); model.bind("score", &score);`)
and marks them dirty; a UI action (`data-event-click="pause"`) arrives as a `ui::UiAction{document,
name, args}` event, handled in Update like any other. *Why:* the simulation must stay deterministic
and networkable: a button press is input, like a key, and becomes a command the same way; nothing in
the UI runs inside a step.

**D8. Fonts: FreeType**, a new submodule and vcpkg port, used by both layers (RmlUi's default font
engine; ImGui through `imgui_freetype`).

| | FreeType | stb_truetype | MSDF (msdfgen) |
|---|---|---|---|
| Small text (10-14 px) | best: hinted, sharp | softer, unhinted | worst |
| Scaled, animated, in-world text | re-rasterised per size | same | best: one atlas, any size |
| Outline, glow, shadow | RmlUi's font effects | same, through our own font engine | nearly free in the shader |
| RmlUi | its default font engine | a font engine to write | a font engine and a text shader to write |
| ImGui | `imgui_freetype` | its default | no |
| Dependency | new | already in bgfx's `3rdparty` | new, plus atlas baking |

MSDF is the addition if text must scale in 3D (U5). Complex scripts (shaping) would be HarfBuzz, which
RmlUi supports; not planned.

**D9. The dev layer is the editor's backend, promoted.** `imgui_impl_bgfx.cpp` moves to
`src/ui/dev/`, its shaders become engine shaders (shader-library D3), and the scene editor switches to
it in the same commit: one copy. Most examples and demos install it. It is **shown with F1**
(configurable), hidden by default, and a program adds panels:

```cpp
projv::ui::dev::addPanel(app, "Mayhem", [](projv::Application& app) {
    ImGui::SliderFloat("blast radius", &app.world.ctx().get<Tuning>().radius, 1.0f, 20.0f);
});
```

The engine ships panels for what it owns: frame time and per-stage system timings, the log (an spdlog
sink, filterable by category), physics (bodies, islands, step time, debris), networking
(`clientStats`/`sessionStats`: the overlay networking.md deferred), the renderer (its uniforms,
editable; its passes and targets), and an entity inspector (entities, their components by name).
*Why:* the panels are the reason to want a dev layer in every program, not just the editor.

**D10. In every build, behind `--dev-ui`.** The dev layer is compiled into release builds too; in
`dev` it is available by default, in `release` only when the program is started with `--dev-ui`
(read by the host from the command line, `ui::UiOptions::devLayer` to set it in code). Without it, F1
does nothing and panels cost nothing (`addPanel` registers, nothing draws).

**D11. Tests are headless.** RmlUi runs with a recording render interface (no GPU): tests load a
document, drive it with synthetic `Input`, and check layout boxes, data-binding updates and the
`UiAction`s that come out. ImGui runs with no backend (`ImGui::NewFrame` on a fake display size) to
check the panel registry and capture routing. Nothing new needs a display.

**D12. Colour.** UI colours are authored in sRGB, as stored colours are
([color-convention.md](color-convention.md)); both layers draw after the display transform, into the
same back buffer it writes, and U0 settles which conversion (if any) the UI shaders apply.

**D13. The demos share one look.** `examples/shared/ui/` holds a common style sheet and fonts that the
`_demo`s use; each demo adds its own documents beside it. *Why:* one look to polish, and the demos read
as one project. It is the demos', not the engine's (the engine's default sheet stays a reset).

### U2: the engine's panels (agreed 2026-11-02)

**D14. The engine's panels live in the dev layer, which may see the runtime.** `src/ui/dev/panels.cpp`:
physics, networking, renderer, entities. `ui/` sits on core, graphics *and* runtime; runtime never
includes `ui/` (a new `layering` rule). A panel whose subject is absent draws nothing and has no
window -- no physics, no Physics panel. *Why:* the alternative, runtime registering its own panels,
puts `#ifdef PROJV_UI` and ImGui code into runtime, the layer that must stay deterministic; the dev
layer is optional and reading-only by default, so it is the right side of the dependency.

**D15. Every number is a `Meter`, every series a graph** -- the Frame panel's form: physics step time,
bodies (awake of all), round trip and loss per client, bytes a second. The physics panel is counters
and timings only in U2 (decided 2026-11-02): no tuning, no picking.

**D16. The entity inspector reads components through what already names them** (read-only in U2,
decided 2026-11-02). The list: every
entity, named by its `Authored` name, else its id; a filter by name or component. Per entity: every
component type it has, by EnTT's type name (`projv::Transform`), and for those with a codec
(`ComponentTraits`, the entities.json key) their value as JSON. *Why:* no second reflection system;
a component a program registers for saving is inspectable for free.

**D17. The renderer panel shows the active renderer, and edits only what the program offers.** Its
uniforms read-only (vec4s as four numbers, matrices as rows), its passes (name, target, size, on/off,
GPU time from the Frame panel), each target as a thumbnail, click for full size. A program makes a
value editable by binding *its own variable*, the one it writes the uniform from:

```cpp
ui::dev::editable(app, renderer, "sunDir", &sun.height, {.min = 0.0f, .max = 1.5f});
```

The row then has a control for that variable (float, int, bool, vec3, vec4; an optional range). *Why:*
a program writes most uniforms every frame, so an edit to the uniform table is overwritten before it
is uploaded; and a value forced past the program (an override at upload) is one it never sees change,
so what it derives from it -- restir-pt's "the sun moved", which resets its accumulation -- goes
stale and the image smears. Editing the program's own variable has neither problem. Decided
2026-11-02: no overrides, no pins; unbound uniforms are read-only.

| Panel | Proven by |
|---|---|
| Physics | `physics` (`DEMOS_SELFTEST=1` unchanged), Voxel Mayhem |
| Networking | `mp_client` against `mp_server`; the party demo's server and clients |
| Renderer | `renderer_gallery`, every renderer |
| Entities | the sandbox, Voxel Mayhem |

Headless tests (D11): each panel absent without its subject and drawn with it; the inspector lists a
registered component's JSON; the layering rule.

### U4: layers, filters and backdrops (agreed 2026-11-02, "keep going")

**D18. The frame as a texture, while the UI is up.** `backdrop-filter: blur()` blurs what is behind a
panel, and RmlUi reads that from the layer it draws into -- so the layer must start with the scene in
it, and bgfx cannot read the back buffer. While the user layer has a document shown it asks
(`RenderInstance::wantFrameTexture`), and the renderer's passes that write the window write an engine
frame texture instead. The user layer starts from a copy of it and writes the whole window -- scene
and UI -- in its final composite; a frame where it did not draw is copied by `endFrame`. *Why:* the
alternatives are a backdrop that blurs only other UI, or every renderer learning about the UI. One
full-window copy, only while UI is shown.

**D19. The user layer draws in a range of views (128-254), a new one at each framebuffer switch.**
bgfx gives a view one framebuffer, and runs views in order; RmlUi's layer stack switches target at
every push, filter pass and composite. Layers are window-sized RGBA8 targets sharing one stencil
(the clip masks), made on first use and remade with the window. A frame that runs out of views
draws what it has and logs it once.

**D20. Filters and shaders are RmlUi's GL3 backend, ported to bgfx:** opacity, blur (halving
downsamples, then a separable 7-tap Gaussian), drop-shadow, the colour-matrix filters (brightness,
contrast, invert, grayscale, sepia, hue-rotate, saturate), mask images; linear, radial and conic
gradients, repeating or not. Decorators that run a program's own shaders wait for a program that
needs one.

### U5: the demos' HUDs as documents (agreed 2026-11-02, "keep going")

**D21. A model binds lists:** `bind(name, &std::vector<std::string>)` and `bind(name,
&std::vector<std::vector<std::string>>)`, compared each frame like the rest. A scoreboard is
`data-for="row : scores"` with `{{row[0]}}`; a row's colour is a string a style reads
(`data-style-background-color="row[3]"`). *Why:* the HUDs' lists (players, tools) are rows of text;
a typed struct registry would be a second reflection system for no gain yet.

**D22. A marker in the world is an element where it lands.** The program projects the point
(`graphics::cameraWorldToUV`, the CPU twin of the shader library's) and binds the element's centre
and radius in pixels; the ring is style. *Why:* the HUD shaders drew rings by marching each pixel's
view ray; projecting one point is the same picture for a ring that faces the camera.

**D23. The networked demos share one menu**, `examples/shared/ui/menu.rml`: Esc opens it (modal,
the cursor freed) -- Resume, Settings (mouse sensitivity, invert Y, the frame rate shown), Leave.
It does not pause: the game is the server's.

**D24. The crosshair leaves the basic renderer** (shader-library S4 said it would): the sandbox, the
physics example and the multiplayer client draw it as a document, `examples/shared/ui/crosshair.rml`.

## Milestones

| | What | Proven by |
|---|---|---|
| **U0** | `ui/` module and `projv_ui` target; overlay hook in `renderConstructedRenderer` (D3); text-input queue in `Input`; host with routing and capture (D4); layering rules | unit tests: routing order, capture flags, text queue; every example still runs unchanged |
| **U1** | Dev layer: backend promoted (D9), F1, `--dev-ui` (D10), `addPanel`, frame/systems/log panels; the scene editor on the engine's backend; installed in most examples and demos | editor unchanged in use; F1 in each |
| **U2** | Engine panels: physics, networking, renderer, entity inspector | `physics`, `mp_client` and `renderer_gallery` show them |
| **U3** | User layer: RmlUi and FreeType as submodules and vcpkg ports; the render interface with geometry, textures, scissor, clip masks and transforms; data models, `UiAction`, hot reload | headless tests (D11) |
| **U4** | The render interface's layers and filters: blur, `backdrop-filter`, drop shadows, shader decorators. A dedicated example, `72-user-interface`: a polished, animated UI over a live scene -- frosted panels, a main menu, settings bound to values, a HUD -- its look entirely in its `ui/` folder | the example; its look checked by the user |
| **U5** | The party and playground HUDs rebuilt as documents, `hud.frag` and its uniforms deleted; a pause menu and settings in both. The basic renderer's `crosshair` option goes ([shader-library.md](shader-library.md) S4): the sandbox, physics and multiplayer client draw their own | `selftest.sh` for both; look checked by the user |
| **U6** | Gamepad navigation (needs gamepads in `Input` first); a document rendered to a texture, for in-world screens; MSDF text if those need it | each with an example |

Docs with each milestone: `docs/reference/ui.md` (a row per public header), a concept page
(`docs/concepts/ui.md`: the two levels, routing, the views), a guide for each level (adding a dev
panel; a HUD from a document), and `engine-promotion-candidates.md` gaining the ImGui backend as
ruled.

## As built

**U0** (2026-11-01).
- `projv_ui`: an object library folded into `projectV`, as `projv_physics` is, behind `PROJV_BUILD_UI`
  (on), which defines `PROJV_UI` for consumers. It holds the host now; the two layers join it, each
  compiled with its own library's include paths.
- `ui/ui.h`:
  - `Host` (in `world.ctx()`) holds one `Layer` per `Level` (`Dev`, `User`). `route(input)` offers the
    input to the visible layers in that order, telling each what the ones before it took, and writes
    `Input::wantCaptureKeyboard`/`Mouse` from the union. It is recomputed every frame.
  - `draw(size)` draws the user layer in `USER_VIEW` (254), then the dev layer in `DEV_VIEW` (255).
  - `installUi(app, renderInstance)` routes in a PreUpdate system ordered after `"platform"`, and draws
    as an overlay. The overlay looks the host up each frame rather than holding it: `world.ctx()` may
    move a small resource as it grows.
- D3: `RenderInstance::addOverlay(order, fn)` / `drawOverlays(size)`. `graphics::endFrame(instance,
  size)` draws the overlays, then `bgfx::frame()`; `renderConstructedRenderer` ends with it. The scene
  editor, which submits its own frame, moves onto `endFrame` with its ImGui in U1.
- D4: `Input::text`, the frame's typed code points, from GLFW's character callback, chained as the
  scroll callback is. The translation into ImGui's and RmlUi's events is each layer's (U1, U3).
- Layering (D2, `ctest -R layering`): core, graphics, utils, data_structures and net never include
  `ui/`; in the engine, ImGui only from `src/ui/dev/` and `ui/dev.h`; RmlUi only from `src/ui/user/`,
  anywhere in the tree.
- Tests (`ui:*`, 7 cases, no window): routing order, a hidden layer skipped, capture reaching the next
  layer and the game and reset each frame, text reaching the layers, draw order and views, overlay
  order, and `installUi` routing after the platform system and drawing as an overlay. The GLFW
  character callback itself needs a window and is not unit-tested.
- Docs: `docs/reference/ui.md` (new module page, in the header check and the site), `Input::text`,
  `endFrame` and the overlays in `graphics.md`.
- Checked: Hello Voxel and the sandbox self-test run as before, with no overlay installed.

**U1** (2026-11-01).
- **ImGui, once.** Dear ImGui (`external/imgui`, 1.92.9b docking) is compiled into `projv_ui`; its
  headers are public on `projectV` (and installed under `third_party/imgui`), because `ui/dev.h`
  includes `imgui.h`. The scene editor's own build of it is gone: it keeps ImGui's GLFW platform
  backend only.
- **The backend, promoted (D9).** The editor's `imgui_impl_bgfx` is `src/ui/dev/imgui_bgfx.cpp`
  (`ui::dev::initRenderer`, `renderDrawData`, `textureID`, `shutdownRenderer`).
  - Its shaders are engine shaders (`shaders/engine/imgui/`). `projv_embed_engine_shaders` now takes
    several directories, each with its own `varying.def.sc`.
  - Its state is per ImGui context (`io.BackendRendererUserData`), so the editor's context and the
    dev layer's cannot clobber each other.
  - The editor draws through it. Its UI screenshot (`EDITOR_UI_SHOT`) shows the whole interface as
    before.
- **The dev layer (`ui/dev.h`, `ui/dev_layer.h`).** Its own ImGui context, fed from `Input`, not
  ImGui's GLFW callbacks (D4): keys and modifiers on their edges, typed text, the cursor, buttons and
  the wheel.
  - F1 (`UiOptions::devToggle`) shows it. Showing releases a captured mouse-look cursor, and hiding
    gives it back. While shown, a click on the scene captures it again and play goes on with the
    panels up: a captured cursor is the game's, and the panels see no mouse until Esc releases it.
    (The first version kept releasing it, which left no way back into the game with the panels
    shown. Found by hand in Voxel Mayhem.)
  - Panels: `addPanel(app, name, fn)`, each a window built in Render while shown; registered panels
    cost nothing otherwise.
  - The engine's panels: **Frame** (frame time and its graph; every system's time by stage, from the
    new `Application::systemSeconds`) and **Log** (an spdlog ring-buffer sink, 4000 lines, by
    category, filterable).
  - Its GPU resources go in a Shutdown system ordered before `"shutdown"`, since Voxel Mayhem shuts
    bgfx down in its own. It exits cleanly with the layer shown.
- **D10.** `PROJV_DEV_UI_DEFAULT` (on; off in the `release` preset). Off, only `--dev-ui` installs the
  layer: `ui::setCommandLine(argc, argv)` from `main`. `PROJV_DEV_UI_SHOWN=1` starts it shown, for
  captures.
- **Where it differs from D4: the host removes what a layer took.** D4 had it only set
  `Input::wantCapture*`, leaving each program to check. The ten programs read input in about 200
  places, so `Host::route` also masks the taken mouse or keyboard out of `Input`
  (`Input::maskMouse`, `maskKeyboard`). A click on a panel never reaches the game, with no change to
  any program. The mask is a view: the keys' and buttons' state underneath is kept. (The first
  version cleared it, so a button released after a masked frame had no release edge, and a panel
  resize stayed held for good. Found by hand; `ui: a button released over a panel still ends its
  drag` is the regression test.)
- **The UI writes colour, not alpha.** The backend blended alpha like colour, so a 95%-opaque panel
  left the back buffer's alpha at 0.95 (127 at the panel's edge), and a compositor showed the desktop
  through the panel. Found by hand. It now writes RGB only: the sandbox's capture under a panel and
  the editor's whole window read alpha 255.
- **Installed in** Hello Voxel, entities, the sandbox, physics, world loading, the multiplayer
  client, Voxel Mayhem, the explosion demo, and the party and playground clients: every program on the
  engine's platform layer. Not in the gallery, the advanced renderer, the terrain generator or the
  scene previewer, which poll GLFW themselves. They move onto `installPlatform` first.
- **Tests** (`ui:*`, 12 cases, headless):
  - U0's, and the masking;
  - a panel registered before the layer exists, drawn only while shown;
  - a real ImGui context with no GPU that takes the mouse over its panel and not elsewhere, nor
    over it while the cursor is captured;
  - `--dev-ui`;
  - `systemSeconds`.
- **Checked by eye:** the sandbox's capture with `PROJV_DEV_UI_SHOWN=1` shows the Frame and Log
  panels over the scene. F1 by hand in each program is still to do.
- **Docs:** `docs/concepts/ui.md` (new), the guide [Add a dev panel](../guides/dev-panel.md), and
  `ui/dev.h`, `ui/dev_layer.h` and the options in `docs/reference/ui.md`.

**Frame panel, a profiler** (2026-11-02, between U1 and U2). Asked for: readings that hold still,
colour in the graph, and the GPU by pass.
- **`ui::dev::Meter`** (public, for programs' panels too): the mean, least and greatest over the last
  complete period, republished once a period. Every reading in the panel is one; the period is chosen
  in the panel (0.25-2 s, default 0.5 s). A max over 1.5x the average shows orange.
- **Sampled in the layer, not the window**: `DevLayer::Profiler` samples every frame the layer is
  shown, before the panels, so a collapsed Frame window keeps its history. `pause` freezes it.
- **Stacked graphs**, drawn with ImGui's draw list: CPU by stage plus time in no system, GPU by pass
  plus the gap between passes; 240 columns, scaled to the 97th percentile (a hitch is cut and marked
  red), guides at 120/60/30 fps, a tooltip per column. Stage and pass colours match the tables'
  swatches; passes take a palette by view, so they keep their colours.
- **GPU by pass**: showing the layer sets `BGFX_DEBUG_PROFILER`, hiding clears it (hidden costs
  nothing). GPU samples are taken when `Stats::gpuFrameNum` moves, not every frame. Passes are named
  for the profiler: `BGFXDependencyGraph::name` (its shader file's stem, numbered when a shader is
  in several passes; the basic renderer's is "basic"), given to `bgfx::setViewName` each frame the
  pass draws, since renderers in one program share view IDs. `drawnSize` is the size it last drew
  at. The table lists the active renderer's passes in order, an `enabled = false` one as "off",
  then any other view ("dev ui"). A view whose name changes (the gallery switching renderers)
  starts its readings over.
- **bgfx** section: backend, back buffer, draws/computes/blits, render-thread submit and waits,
  texture, target and GPU memory.
- Tests (`ui:*`, 15 cases): a Meter's period, a sample longer than its period, and 300 headless frames
  shown.
- **Fixed with it: the dev layer's scissors on a scaled display.** The layer took
  `DisplayFramebufferScale` from `glfwGetFramebufferSize`, but the engine resets bgfx's back buffer
  to the window's (logical) size, so at 170% Wayland scaling every scissor came out 1.7x too large
  and too far down: a window's first line cut off, the Log's contents clipped away entirely (since
  U1), and ImGui's font rasterised at 1.7x and drawn shrunk. The scale is now the back buffer's
  (`bgfx::Stats::width`/`height`) over the window's. Found from the panel's captures; bgfx's
  Vulkan scissors, logged, showed the 1.7x. The scene editor resets bgfx to the framebuffer size and
  has its own ImGui, so it was never affected.
- Checked by eye: sandbox (one pass) and Voxel Mayhem (restir-pt), live and in captures.

**U2** (2026-11-02).
- **Four panels**, `src/ui/dev/panels.cpp`, sharing the Frame panel's widgets and its profiler
  through `src/ui/dev/internal.h` (not public): Physics, Network, Renderer, Entities, as D14-D17.
  A **Panels** menu bar opens and closes every window; the four start closed, and a panel whose
  subject is absent (`hasPhysics`, `sessionRole`, an active renderer) has no window.
- **Runtime, for the panels**: `sessionRole(world)` and `registeredComponents(world, entity)` (the
  codecs' JSON). `layering`: runtime never includes `ui/`.
- **Renderer**: `editable(app, renderer, uniform, &value, range)` binds a program's variable (D17);
  the gallery offers the fast renderer's six settings. Targets draw through `opaqueImage` (a draw-list
  marker the backend reads: no blend), so a target whose alpha is data still shows; integer and depth
  formats are listed, not drawn. Textures keep their resources.json names
  (`ConstructedTextures::textureNames`) for the labels.
- **Entities**: EnTT 4's storages name every type (`storage.info().name()`); the list is clipped
  (`ImGuiListClipper`), sorted by index. Read-only, as decided.
- `PROJV_DEV_UI_OPEN=Physics,Renderer` opens windows from the start, for captures.
- Tests (`ui:*`, 19 cases): the four start closed and open from the menu; each absent without its
  subject; Physics drawn over 30 frames of a real physics world; `registeredComponents` and the
  inspector on it.
- Checked in captures: the gallery's fast renderer (Renderer: passes, uniforms, the bound settings),
  the sandbox (Physics, Entities). Network checked live by the user: the party demo hosting with
  bots, and a second window joined to it as a client.

**U3** (2026-11-02).
- **Dependencies (D5, D8).** RmlUi 6.3 and FreeType 2.14.3 as submodules (`external/RmlUi`,
  `external/freetype`), found first as packages (vcpkg's `rmlui`, `freetype`), else built static:
  FreeType without its optional codecs, aliased as `Freetype::Freetype` for RmlUi. `projv_ui_user`, an
  object library apart from `projv_ui`, is the only code with RmlUi's include paths.
- **The render interface (D5)**, `src/ui/user/render_bgfx.cpp`: geometry in static buffers, textures
  (generated, and PNG/TGA/JPEG files through bimg, premultiplied on load), scissor, clip masks in the
  back buffer's stencil (cleared at the view's start; Set and SetInverse rewrite it with a full-screen
  draw, Intersect increments it), transforms. One engine shader pair (`vs_rmlui`, `rmlui`), premultiplied
  blend, RGB only. Without shaders (no bgfx: the `installUi` test) it makes nothing on the GPU and
  documents still work through the recording interface. Layers, filters and shaders are U4.
- **The system interface**: time (unscaled), RmlUi's log through `core/log.h`, the clipboard from GLFW.
- **Input (D4)**: from `Input` -- the cursor (window pixels, which are the back buffer's: the dev
  layer's U1 lesson), buttons, wheel, keys with modifiers, typed text. It takes the mouse while RmlUi
  says it is interacting (`IsMouseInteracting`: over an element that takes pointer events), the keyboard
  while a text field has focus, and both while a `modal` document is shown.
- **Values in (D7)**: `ui::user::model(app, name).bind(...)` for `float`, `int`, `bool`, `std::string`.
  The layer compares each bound value every frame and dirties what changed, so a program never marks
  anything dirty. Controls bound to one write it.
- **Actions out (D7), where it differs:** an element's `on<event>="name args"`, not
  `data-event-click="name"`. RmlUi's data events call callbacks registered by name in a model, so every
  action would need registering first; its inline listeners reach one engine-wide instancer, which
  sends `UiAction{document, name, args, event}` for any name.
- **Hot reload (D6)**: every 30 frames, in a dev build (`UiOptions::userReload`): a document whose
  `.rml` or a sibling `.rcss` changed is reloaded (style sheet and template caches cleared), shown as it was.
- **D13**: `examples/shared/ui/` holds `base.rcss` (a reset and plain controls; RmlUi has no built-in
  style) and Lato (SIL OFL, its licence beside it). `projv_add_example(... SHARED_UI)` stages it as
  `shared_ui/`.
- **The example, `72-user-interface`**, started here rather than in U4: a HUD with bound values, a
  menu with buttons, a slider, a checkbox and a text field. Plain until U4 makes it polished.
- Tests (`ui:*`, 8 new, headless): shown and hidden; a bound value shown and followed; an `onclick`'s
  UiAction; a checkbox writing its bound bool; the mouse over an element and not through
  `pointer-events: none`; modal and text-field capture; a reload on a file change; the calls failing
  without the UI.
- Checked in a capture, and live by the user: the menu, its buttons, slider, checkbox and name field,
  the HUD's bound values. The user's one find, descenders clipped in the text field, was base.rcss (its
  content box shorter than Lato's line) -- and behind it, that an example's assets were staged only on
  a relink, so the fixed style never reached the build folder. `projv_add_example` now stages on every
  build, changed files only (CMake 3.26+).
- Not in the UI's scope, noted by the user: the basic renderer casts no sun shadows (one primary ray
  by design, shader-library D6).
- Not done: installing RmlUi and FreeType with the vendored dependencies (`PROJV_INSTALL` with the
  submodules) is untested, as is the vcpkg preset with the `rmlui` and `freetype` ports.

**U4** (2026-11-02).
- **D18, the frame as a texture**: `RenderInstance::wantFrameTexture`, read by `performRenderPasses`
  for passes with `frameBufferOutputID` -1 (`windowTarget`); `endFrame` copies a frame nobody
  consumed (`finishFrame`, the engine's `frame_copy.frag` over `vs_quad`, view 127). The user layer
  asks for it in `input` while a document is shown, starts its base layer from it with a blit, and
  writes the window from the base layer (replace). Released by the UI's shutdown system.
- **D19, views**: 128-254 (`USER_VIEWS_FIRST`..`USER_VIEW`), a new one at each change of framebuffer
  or of view size (a blur's half-size downsamples). Running out logs once and drops the rest of the
  frame's UI. Layers: window-sized RGBA8 (`RT | BLIT_DST`), one shared stencil (D24S8 where it can be
  rendered to, else D0S8), remade with the window. Blits (layer copies, save-as-texture) each take a
  view of their own, since a blit runs at its view's start.
- **D20, filters and gradients**: `render_bgfx.cpp` follows RmlUi's GL3 backend step for step --
  four postprocess targets, the blur's halvings and seven taps, drop-shadow, the colour matrices,
  mask images; six new engine fragment shaders (`rmlui_pass`, `_matrix`, `_mask`, `_blur`,
  `_shadow`, `_gradient`). bgfx has no float-array uniforms: the stop positions pack into four vec4s,
  the blur's four weights into one. Where it differs: the blur's upscale is one bilinear draw into
  the region, not GL's two framebuffer blits.
- **The example** is the polished one now: a frosted menu (backdrop blur and saturate, a gradient
  sheen, a box shadow) over a vignette; hover transitions on the controls; HUD text with a drop
  shadow; a frosted chip. The look is the demos' shared `base.rcss` (D13). `UI_CAPTURE_MENU=0`
  captures with the menu closed, `UI_CAPTURE_AT=n` at frame n.
- **Fades, from the user's check.** The menu first slid in on a keyframe animation; the user found
  it too sudden and wanted a fade in and out. Hiding a document removed it at once, so a fade out
  needed a mechanism: the layer sets `ui-shown` on a shown document's body the frame after it is
  shown and removes it on `hide`, and `DocumentOptions::fadeOut` keeps it drawn that long. The look
  stays the style sheet's: the menu fades its opacity with a 6 dp rise. A backdrop filter is
  composited apart from opacity (a capture mid-fade showed the blur at full strength while the panel
  was half faded), so the menu transitions its blur radius too.
- Checked in captures: the backdrop blurs the pillar behind the panel, the panel's shadow, the
  gradient button, the HUD text's shadow, the chip, the fade's midpoint. Live by the user: the look,
  the blur, the frame rate (good); the fade asked for above.
- Not built: decorators running a program's own shaders (D20); OpenGL.

**U5** (2026-11-02).
- **D21**: `Model::bind` takes `std::vector<std::string>` and `std::vector<std::vector<std::string>>`
  (RmlUi's arrays, registered once a model), compared each frame. Test: rows and a list followed as
  they change and grow.
- **The party and playground HUDs are documents** (`ui/hud.rml`, `ui/hud.rcss` in each), filled each
  frame by `updateHud` from the client's state: the scoreboard / who is here (rows with each player's
  colour), the game and clock, the fuse (its colour and pulse), banners (a keyframe on creation), the
  hint, cooldowns, the charge, the tools (rows: number, name, readiness). `hud.frag` (twice), its
  pass, its two dozen uniforms and `packText` are gone; the shared renderer draws to the window.
- **D22**: the landing ring, the aim ring and the playground's tool ring are elements at
  `graphics::cameraWorldToUV`'s projection, their radius the projected offset of a point that far to
  the camera's right. The shove flash is a full-window radial gradient, its opacity bound.
- **D23**: `examples/shared/ui/menu.rml` (model "menu": game, sensitivity, invertY, showFps;
  actions resume, leave), opened modal with a fade out; Esc toggles it in both demos and frees the
  cursor; sensitivity and invert Y feed the camera, showFps a readout in the HUD.
- **D24**: `BasicRendererOptions::crosshair`, its uniform and its shader code are gone; the sandbox, the
  physics example and the multiplayer client open `examples/shared/ui/crosshair.rml`, and the UI
  example's checkbox shows and hides it. The shared voxel renderer's own crosshair (Voxel Mayhem) is
  left as it is.
- **Found on the way: filters are views.** The first playground HUD put a drop-shadow filter on every
  line of text and a backdrop blur on each of the eight tool boxes; each costs about ten views, the
  frame ran out of the user layer's 127, and the tool row was not drawn (logged once). The text
  shadows are `font-effect: shadow` now -- drawn with the glyphs, no layer -- the tool boxes plain, and
  the range is 64-254 (`USER_VIEWS_FIRST`; the frame copy moved to view 63).
- `PARTY_CAPTURE`, `PLAY_CAPTURE` (with `_AT`, `_MENU`): unattended looks at each HUD.
- **Found by the user: square backdrops and jagged corners.** A frosted panel's blur showed past its
  rounded corners to its square box, and every rounded edge stepped. Two causes, both the render
  interface's: RmlUi composites a backdrop back through the element's rounded clip mask, and
  `CompositeLayers` drew without the stencil test (RmlUi's GL3 backend leaves it on for that draw) --
  it applies it now; and RmlUi's rounded geometry and clip masks are hard-edged, which its backends
  smooth with multisampled layers -- the layers and their shared stencil are 4x MSAA now where the GPU
  can render and resolve both (`layerSamples`). A multisampled target cannot be blitted, so layer
  copies, the frame into the base layer and save-as-texture draw (sampling resolves) instead. On the
  way: `BGFX_TEXTURE_RT_MSAA_X4` includes the RT bit, and masking it off gave the stencil 2x under a
  4x colour attachment -- a crash in the driver's draw.
- Checked: the party and playground self-tests, the multiplayer self-test, the sandbox's self-test,
  the unit suite; captures of both HUDs, the party's menu, the sandbox's crosshair. Not run: the
  physics example's `DEMOS_SELFTEST` (the user stopped it; only its startup changed). Live, by the
  user: the party's HUD and menu ("pretty good"), then the corners after the fix below.

## Open questions

None open. Answered 2026-11-01: RmlUi for the user layer (D5); the demos share one style sheet (D13);
engine shaders are embedded in the library (shader-library D3).

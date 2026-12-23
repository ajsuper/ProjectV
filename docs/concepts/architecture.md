# Architecture

Six modules in one library, with strict rules about which may see which.

## Framework, and what sits above it

ProjectV is a **framework**: it provides mechanisms, and a program puts them together. The rule for
what belongs in it:

| Belongs in the framework | Belongs above it (an engine layer, or the program) |
|---|---|
| A mechanism more than one kind of program needs: storage, editing, loading, physics, fracture, networking, the ECS, UI and XR hosts, renderer folders | A choice of look, feel, tuning or game rule: a renderer's look, quality tiers, physics presets, a player and camera, gathering and building |
| A default only where any choice would serve every program equally | A default that picks a side |
| Behaviour a program asks for (`breaksOnImpact`, `restitution`, `PhysicsConfig::debris` are off until set) | Behaviour that is assumed |

The test is the one [engine-promotion-candidates](../plans/engine-promotion-candidates.md) applies: a
piece is promoted only if *vastly different* uses are served by the same machinery. Failing it, it
stays with the program (`examples/`, `examples/shared/`). Neutral does not mean bare: the basic
renderer draws `00-hello-voxel` with no configuration. The layer above, which collects the showcase
renderers and presets for programs that want them, is planned in
[framework-reframe](../plans/framework-reframe.md).

## Modules

```text
include/                      namespace            sees
├── core/              ───▶   projv, projv::core   EnTT, glm, spdlog            (no voxels, no GPU)
├── data_structures/   ───▶   projv                core, gpu:: handles           (plain data)
├── utils/             ───▶   projv::utils         core, data_structures         (the voxel layer)
├── net/               ───▶   projv::net           core                          (transport, wire format)
├── graphics/          ───▶   projv::graphics      everything below runtime      (window, GPU)
└── runtime/           ───▶   projv::runtime       everything                    (entities, physics, sessions)
```

| Module | What it is | Start with |
|---|---|---|
| **core** | The application, its loop and clock, events, maths, logging, paths. Knows nothing about voxels or the GPU. | [`core/application.h`](../../include/core/application.h) |
| **data_structures** | The plain types the rest operate on: `Scene`, `Chunk`, `GeometryBlob`, `GPUData`, renderer specifications. | [`data_structures/scene.h`](../../include/data_structures/scene.h) |
| **utils** | Everything voxel: compose I/O, the component tree, tile tables, editing, materials, picking, animation, collision geometry, loading part of a scene. | [`utils/compose_io.h`](../../include/utils/compose_io.h) |
| **net** | Moving bytes between machines: ENet and an in-process loopback behind one `Transport`, and the bit-level wire format. No EnTT, no runtime. | [`net/transport.h`](../../include/net/transport.h) |
| **audio** | Clips, voices and a listener, mixed by miniaudio and spatialized by Steam Audio's HRTF. No EnTT, no runtime. | [`audio/mixer.h`](../../include/audio/mixer.h) |
| **graphics** | Window, input, the GPU (`gpu::`, on Vulkan), renderer descriptions,
 uploading the scene, drawing. | [`graphics/render_instance.h`](../../include/graphics/render_instance.h) |
| **runtime** | Entities linked to voxel components, authored entities, prefabs, network ids, world loading, replication (server and clients), physics. | [`runtime/scene_bridge.h`](../../include/runtime/scene_bridge.h) |

Per-header detail: [Reference](../reference/README.md).

## Layering rules

These are enforced by the `layering` ctest ([`tests/unit/check_layering.cmake`](../../tests/unit/check_layering.cmake)).
The compiler can't enforce them because EnTT is linked `PUBLIC`.

- **`utils/` and `data_structures/` never include EnTT, `core/world.h`, `core/application.h`,
  `core/events.h` or `runtime/`**, so tools without a game loop can load, edit and save scenes.
- **`runtime/` is the one layer that sees both** the voxel `Scene` and the entity `World`.
- **`net/` follows the same rule** (no EnTT, no runtime), and **only `src/net/transport_enet.cpp` includes ENet**.
- **`audio/` does too**, and **only `src/audio/` includes miniaudio or Steam Audio**.
- **Only `src/runtime/physics/` includes Jolt** (the `projv_physics` object library, built with
  Jolt's flags). No public header names a Jolt type.

```text
             ┌──────────────────────────── runtime ───────────────────────────┐
             │  bridge · entities.json · prefabs · NetId · loading · physics   │
             └───────┬─────────────────────────────────────────────┬──────────┘
                     │ sees                                        │ sees
   ┌─────────────────▼─────────────────┐            ┌──────────────▼──────────┐
   │ voxel layer: utils/ + data_struct │            │ core/world.h (EnTT)     │
   │ Scene, compose I/O, editing ...   │   ✗ never  │ core/application.h      │
   │                                   │ ─────────▶ │ core/events.h           │
   └───────────────────────────────────┘            └─────────────────────────┘
```

## Two worlds, linked

The framework keeps **what things are made of** apart from **what they are doing**:

| | The `Scene` | The `World` |
|---|---|---|
| Type | `projv::Scene` ([`data_structures/scene.h`](../../include/data_structures/scene.h)) | `projv::World` = `entt::registry` ([`core/world.h`](../../include/core/world.h)) |
| Holds | Voxel components in a hierarchy, their geometry and palettes | Entities and their ECS components |
| Saved as | `compose.json` + `.data` | `entities.json` |
| Used by | Every tool, with or without a game loop | Running programs |
| Joined by | The [Scene bridge](entities.md): an entity *links* one component; it never absorbs it | |

The `Scene` usually lives in `world.ctx()`.

## Conventions worth knowing early

- **Handles are rows, and freed rows are reused**: hold a `ComponentRef` across frames. See
  [The scene](scene.md#handles-refs-and-slot-reuse).
- **Create through the framework**: `utils::addComponent`, `reserveComponentSlot`/`placeComponent`,
  `allocateChunkSlot`, never `push_back`, so freed rows are reused.
- **What crosses machines is a `NetId`**, never an `Entity`, a handle or a body id. See
  [Entities](entities.md#netid-the-name-that-crosses-machines).
- **Physics input is checked, never asserted on**: everything reaches Jolt through `PhysicsWorld`,
  which refuses, clamps or logs first. See [Physics](physics.md).
- **Coding style**: [`CODING_STYLE.md`](../../CODING_STYLE.md).

# Direction: where ProjectV goes next

Status: **proposal** (2026-12-05). Nothing agreed. This page sets out the engine's direction and the order
in which to fill its gaps, from a review of the engine against other voxel engines.

## Where it stands

| | Status |
|---|---|
| **Built and unusual** | Tile-table voxels down to 1 mm, ray-marched with no meshing; several renderers (restir-pt, film, fast) and frame generation; LOD and streaming out to 130 km; Jolt physics built from the voxels themselves, with fracture by impact energy and load share, structural support, joints, debris; bit-exact deterministic replay; server-authoritative networking tested with a hundred clients; an editor with CSG and Lua brushes |
| **Missing** | Audio, gameplay scripting, character animation, navigation |
| **Not gaps** | The driver crashes and VRAM ceilings in [known-latent-issues](known-latent-issues.md) (#25, #28, #32, #33) and [world-scale](world-scale.md) all came from deliberately pushing the engine past realistic use. Testing on AMD and Intel GPUs and on macOS takes hours, not a project |

The comparison with other engines, at review time:

| Engine | ProjectV is ahead on | ProjectV is behind on |
|---|---|---|
| Teardown | Voxel size, world size (LOD, streaming), deterministic replay, networking built in from the start | A shipped game's polish, audio, fire and water, its modding API |
| Block engines (Luanti, Veloren, Vintage Story) | Resolution, lighting, rigid-body destruction | Gameplay systems, modding, AI, audio, players |
| Voxel plugins (Voxel Plugin for Unreal, godot_voxel) | A renderer made for voxels; micro-voxel destruction | Everything their host engine gives them |
| Hobby micro-voxel engines | Completeness: physics, networking, ECS, editor, tests, docs | Possibly raw trace speed. Not measured: compare against their published numbers before claiming either way |

The comparison is from published knowledge of those engines, not from benchmarks.

## Decisions

**D1. Lean into what nobody else has; don't chase a general-purpose engine.** The combination is fine-detail
destructible voxels with deterministic, networked simulation. *Why:* matching Unreal or Godot feature for feature
is years of work toward what they already do better. The unusual part is built.

**D2. One flagship game drives what gets built.** The [island demo](island-demo.md) (break, gather, build,
saved worlds) is the closest to one. A system is built when that game needs it, and only to the extent it needs.
*Why:* every system gets a real user the day it lands, which is the nearest thing to the outside users the engine
lacks.

**D3. Destruction is the identity.** Every new system reacts to the world changing: sound from what broke,
navigation that repairs itself after a break, scripts that see breaks as events. *Why:* that is where ProjectV
beats both Teardown (small static levels) and block engines (no real physics).

**D4. The general-engine parts only have to be good enough for the game.** Audio, scripting and animation
serve this kind of game, not every game.

## The gaps, in order

| # | System | Difficulty | Effort | Shape |
|---|---|---|---|---|
| G1 | **Audio** | Easy | ~1 week basic, +1 week voxel-aware | miniaudio as a submodule, 3D positional sound. The part only ProjectV can do: impact sounds from physics, made from the material, the impact energy and the piece size the fracture code already computes. Occlusion from voxel rays through the scene query |
| G2 | **Gameplay scripting** | Moderate | 2–3 weeks | Lua (already a submodule in the scene editor) bound to the ECS, sandboxed, reloaded live. Determinism is the hard part: Lua's `math` calls libm, which nothing feeding a step may use. Scripts act through commands and stay out of the simulation (see open question 1) |
| G3 | **Rigid-part animation** | Easy | 1–2 weeks | Characters and creatures whose limbs are voxel components in the hierarchy, with keyframed transforms. The hierarchy, transforms and scene bridge exist. Planned as track A of [animation](animation.md) (proposal), ahead of its advection research |
| G4 | **Navigation** | Moderate to hard | 2–4 weeks for walking agents | Not a Recast navmesh: it goes stale on every break. Walkable cells read from the tile table's occupancy masks, a hierarchical A* over its 16³ blocks, and local repairs from the edit queue, which already names the blocks an edit changed. Climbing and flying come later |

All four at a usable level: about 1.5–3 months. **Order:** G1 first (cheapest, and the biggest gain in how
things feel: destruction without sound reads as unfinished), G2 (content and rules without recompiling), G3 when
the game has characters, G4 when it has NPCs.

**Not planned:** bent or skinned voxels. Ray marching deformed voxels needs inverse deformation or cages,
which is research. Build it only if the game demands it.

## Milestones

| | What | Plan |
|---|---|---|
| M0 | This direction agreed; the flagship game named | this page |
| M1 | Audio, with physics-driven impact sounds | [audio.md](audio.md), in progress |
| M2 | Gameplay scripting | to write |
| M3 | Rigid-part animation | to write |
| M4 | Navigation over tile tables | to write |

## Open questions

1. **Where scripts run.** (a) Only on the server, or only outside FixedUpdate, acting through commands; or
   (b) everywhere, with a deterministic math library swapped into the Lua state. (a) is simpler and fits the
   existing command ordering; (b) allows client-side prediction of scripted behaviour.
2. **Is the island demo the flagship**, or a new game built on it?
3. **Audio occlusion cost.** How many voxel rays per sound per frame, and on which thread?

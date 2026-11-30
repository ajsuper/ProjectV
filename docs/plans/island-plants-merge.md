# The island's plants in the island's own voxels

Status: **proposed** (2026-11-29). Asked for: merge the plants into the island, and make collision ignore their
material. Why: film-island-60fps.md -- the plants are a second grid laid over the island's on the same 8 m cells,
so every ray marches each cell twice (7.5 chunk marches a camera ray on the forest view; 4.2 with the plants grid
not drawn, 16.6 -> 13.9 ms, part of that the plants' own content).

## Today

| | island | plants |
|---|---|---|
| what | terrain, rock, trees (trunks, crowns), boulders | grass blades, dry grass, flowers, reeds, cattails, vines, glowcaps, pebbles, shells |
| model | grid `island`, 24 x 7 x 24 cells of 64^3 | grid `plants`, the same cells |
| palette | one, shared slot for slot | the same |
| physics | collides as its tile tables (`Tiles`), breaks, supports | none (D12): drawn only |
| edits | strikes, chisel, building | cleared over a strike (`plantsCleared`) |
| saved | `island.data` | `plants.data` |

The plants' slots name physics materials `leaves`, `mushroom` and `stone` -- **not** `grass`, which is the ground's
turf (and must keep colliding).

## Decisions

1. **One grid.** The generator writes a plant voxel into the island's own column (where it puts it into `plants`
   now: always in air, so nothing is overwritten); `plants.data` goes away. A world saved before is merged on load
   (its plants written into the island's blobs where empty), then saved as one. One march a cell; one blob a cell
   to upload and edit.
2. **What does not collide is a physics material's property.** The physics material library gains
   `"collides": false` (default true); the island's `physics_materials.json` gains `foliage` (collides false), and
   every slot only the plants use names it. The ground's `grass`, the crowns' `leaves`, wood and stone collide as
   now. A material, not a slot flag: physics already reads materials by name, and any program gets it.
3. **The engine leaves non-colliding voxels out of collision, in one place.** `utils/collision_geometry.h` is where
   voxels become what they collide as: `Boxes` skips them when it builds pieces; `Tiles` reads a **collision tile
   table** -- the blob's own when no slot in use is non-colliding, else a copy without those voxels, made from the
   tile table and cached by the blob's `contentStamp` (as shapes are). Static and moving bodies, queries, the
   support flood and fracture all read through it, so a grass blade never holds a block up, never takes a hit, and
   never rides along on a broken piece (its voxels in a piece are dropped from the piece's blob).
4. **Strikes clear what grew on the ground** as now: the plant voxels over a broken spot, in the same blob.
5. **Deterministic as before.** No non-colliding materials in the golden recording, so it replays unchanged; new
   unit tests cover the material flag (a body resting on grass blades falls to the ground under them; a piece
   broken off with plant voxels in it carries none; the collision table follows an edit).

## Milestones

| | What | Proven by |
|---|---|---|
| **M1** | Engine: `collides` on physics materials, the collision tile table and its cache, `Boxes` skipping; docs (physics materials format, collision guide) | unit tests; `ctest`, soak, `DEMOS_SELFTEST`, golden unchanged |
| **M2** | Island: one grid -- generation, load-time merge of old saves, saving, strikes clearing plants, `foliage` material | `ISLAND_SELFTEST`; an old world loads and saves as one |
| **M3** | Measure: `ISLAND_BENCH` on the four views, before and after | film-island-60fps.md's table |

## Open questions

1. "The grass material": read here as **the plants** (blades, flowers, reeds, vines, glowcaps, pebbles, shells:
   none collide, as today), not the ground's turf. Right?
2. Glowcaps, pebbles and shells are small solid things. Keep them non-colliding (as today), or make them solid now
   that they can be?

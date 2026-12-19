# Showcase figures

Six explanatory figures for the docs and social posts. Each is a hand-authored SVG, 1600x900 (16:9, so a
1200x675 crop is a plain scale), with a PNG rendered at 2x (3200x1800). One style for all of them: dark
ground `#0f1115`, voxel orange `#f39237`, cool blue `#4ea8ff`, neutrals, and red only for "never". Inter,
with DejaVu Sans and system sans fallbacks. Code is in JetBrains Mono, DejaVu Sans Mono or Noto Sans Mono.

Regenerate every figure (needs `rsvg-convert`):

```bash
PYTHONDONTWRITEBYTECODE=1 python3 docs/images/showcase/figures/make_figures.py            # all
PYTHONDONTWRITEBYTECODE=1 python3 docs/images/showcase/figures/make_figures.py 02-tile-table
```

`svgkit.py` holds the palette, type and shapes; `make_figures.py` has one function per figure.

| Figure | Shows | Checked against |
|---|---|---|
| `01-engine-layering` | The modules and what each may include: `runtime/` the one layer that sees both the voxel layer and the EnTT side; `utils/`, `data_structures/` and `net/` never include `core/world.h`, `application.h`, `events.h`, `ecs.h` or EnTT; Jolt only in `src/runtime/physics/`, ENet only in `transport_enet.cpp`, ImGui only in `src/ui/dev/`, RmlUi only in `src/ui/user/`, nothing beneath includes `ui/`; `graphics/` never includes `runtime/` | `docs/concepts/architecture.md`, `tests/unit/check_layering.cmake`, the includes of `include/graphics` and `src/graphics` |
| `02-tile-table` | Region 64³ → block 16³ → brick 4³. Each entry is one RGBA32U texel holding two 64-bit masks (occupied, full). A full child is a one-byte tile with nothing below it; only partly filled bricks have leaves (a voxel mask and materials). The worked-out memory ratio against tree64 for a solid cube: ~8x at 256³, ~20x at 1024³, ~30x at 4096³ (18 GB against 0.6 GB) | `include/utils/tile_table.h` (layout comment), `docs/plans/voxel-storage-tiles.md` ("The design", Phase 0b "Memory, worked out") |
| `03-world-lod` | `loadByDistance` bands, using the header's own example (`{64,0,Active},{256,0},{1024,1},{4096,2}`); coarse blocks are drawn only. `.data` v5 levels, each 4x coarser per axis, at most 4, read alone: 15.1 / 0.67 / 0.11 KB, measured on the `world_loading` terrain. The detail budget: past 90% (`budgetHigh`) the farthest Kept blocks go coarser, under 80% (`budgetLow`) the nearest come back, Active never coarsens. The pool: two banks (geometry, materials), up to 12 pages of 256 MB, grown by GPU copy (`gpu::copyTexture`) or on sparse memory | `include/utils/scene_loading.h` (HEAD), `docs/plans/scene-optimization.md` (D3, D8-D11, S4/S5 as built), `docs/reference/formats/data-file.md`, `include/data_structures/gpuData.h` (`GPU_POOL_*`, `VoxelMemory`) |
| `04-break-pipeline` | Strike → reach (energy ÷ strength, capped at 64 voxels, `maxReachVoxels`) → pattern (shatter, splinter, crumble, seams) → islands (face-connected parts) and support (a flood through edges and corners that stops at an anchor) → `BodyBroken` in the step, before the pieces' bodies exist → a Jolt body or cheap debris (`≤ maxVoxels`, 64 in Voxel Mayhem, only for bodies without a NetId). The step order: new bodies in NetId order, commands in (tick, issuer, sequence), step, breaks. The golden recording. The marina barrage numbers (753 of 935 pieces; 9.0-9.5 → 5.9-6.2 ms a step) | `docs/concepts/physics.md`, `include/runtime/physics.h` (`PhysicsConfig::debris`, `fracture`), `docs/plans/cheap-debris.md` ("Why", "Delivered"), AGENTS.md (golden recording, determinism rules) |
| `05-networking` | Dedicated server owns everything but input. It orders commands by (tick, issuer, sequence), runs the support and island passes alone, and runs the load rule for each client (interest: Active / Kept / Absent). Snapshots go out at 30/s, unreliable, within 64,000 B/s a client. World changes are sent as results, reliable and in order. Input goes up every fixed step, the last few repeated. The client predicts only its own character (corrected past 1 mm or 1 cm/s by replaying the inputs since), shows everything else as a `NetProxy` 0.1 s behind, and runs its clock up to 5% fast or slow. A NetId is what crosses machines | `docs/plans/networking.md` (N1-N7), `include/runtime/replication.h` (header comment, `ServerConfig`, `ClientConfig`) |
| `06-renderer-folder` | The gallery's `fast` renderer: `resources.json`, `render.json`, `shaders/`. Its six passes in order, with the framebuffers they write (fbo 1: a 7-target G-buffer at half resolution, ..., -1: the window), the double-buffered resolve feedback, and the library includes each pass uses. Sampler slots: 0-8 for the pass, 9-15 for the scene and the pool | `examples/30-renderers/renderers/fast/{render,resources}.json` and its `.frag` includes, `docs/reference/formats/renderer-folder.md`, `docs/reference/shader-library.md`, `shaders/include/*.sc` (`pjv_scene` → `pjv_material` → `pjv_voxel_pool`, banks at slots 14 and 9) |

Notes:

- Figure 1 draws `graphics/` reaching the voxel layer only. `graphics/` also includes `core/application.h`,
  which the figure does not draw.
- Figure 3's distance rings are not to scale, and its terrain slices are drawings. The KB figures are
  measured. Each coarse cell is solid when any voxel under it is solid, which is `downsampleTileTable`'s
  rule.
- Figure 2's memory bars are the plan's worked estimate, not a measurement. The plan's measured result on
  real scenes is smaller: geometry texels were 14-17% below tree64 plus block tables.
- In figure 6, `pjv_sun_sky.sc` (included by two passes) belongs to the example's `sharedShaders/`, not
  the engine library, so it is left out.

# Scanned models: photogrammetry boulders, roots and plants in the ultra-res demo

Status: **in progress** (2026-12-05): M1 built; M2 next. Asked for by the user after the scanned surfaces (rock, soil, moss, bark from
ambientCG height maps, `examples/98-ultra-res-demo/assets/`) "looked excellent": real assets for detail that
is cheap to make.

## Why

The scanned surfaces give the island's rock and soil real relief, but everything standing on it is still drawn
from primitives (capsules, ellipses, prisms): boulders are warped spheres, roots are capsules, ferns and grass
clumps are blades. Poly Haven has CC0 photogrammetry models of exactly these, made for close viewing.

Candidates (Poly Haven, CC0, glTF with 1K-4K textures):

| Use | Models |
|---|---|
| Boulders and stones | `boulder_01`, `namaqualand_boulder_02`..`06`, `namaqualand_stones_01`, `stone_01`, `rock_07`, `rock_09` |
| Rock with moss | `rock_moss_set_01`, `rock_moss_set_02`, `moss_01` |
| Roots and stumps | `root_cluster_01`, `root_cluster_02`, `pine_roots`, `single_root`, `tree_stump_01`, `tree_stump_02`, `dead_tree_trunk` |
| Plants | `fern_02`, `grass_medium_01`, `grass_medium_02`, `shrub_01`..`04`, `celandine_01`, `dandelion_01`, `nettle_plant` |

No CC0 mushroom scan was found (ambientCG, Poly Haven); mushrooms stay drawn.

## Decisions

**D1. The source models are committed; what is made from them is cached on disk.** Each model's glTF, its
`.bin` and its colour texture (1K) go in `examples/98-ultra-res-demo/assets/models/<name>/` (the normal and
roughness maps are not used: voxels carry no normal). At startup each is made into what the generator reads
(D2, D3) at the run's voxel size and saved in `cache/` beside the program, named by the model, the voxel
size and a hash of its source files and of the format; a run that finds it loads it, one that does not (a
new `--voxel-mm`, a changed model, a new format) makes it again. *Why (the user's):* a voxelized model
committed is only good for one voxel size. About 20 MB for the seven models below at 1K, most of it meshes.

**D2. A solid model is a shape in the density, not a stamp.** Rocks, stumps and roots become a signed distance
field, sparse: 8³ bricks of distances (int8, a cell's 1/32 steps, clamped to the band) where the surface
passes, the other bricks only marked inside or outside (from a flood fill from the grid's edge). Its cell is
the generator's lattice spacing (4 voxels). The density takes the greatest of the island's shapes and each
model near the point (unwarped, so the scan keeps its shape), before the noise. *Why:* stamping a 1 m boulder
tests every voxel of its box, a billion a block; in the density the lattice decides its solid and empty bricks
whole, as it does the island's. And the rest comes free: the scanned relief and the moss, soil and rock by
facing, plants growing on it, a boulder sunk into the ground blending with it. A distance's slope is 1, inside
the shapes' bound (2.2): the generator's skipping stays right.

**D3. A card model is a stamp.** Ferns, grass and shrubs are alpha-tested quads: a voxel wherever a triangle
crosses a cell and the colour texture's alpha there is over half, a voxel thick, kept as a sparse set of cells
and stamped as primitives are (`Prim::MODEL`). *Why:* they are small (their box is cheap to test) and thin (a
distance field at the lattice's spacing would lose them).

**D4. Colour: the nearest of the diorama's families.** A model's colour texture is sampled where the surface is;
each sample becomes the family nearest its colour (the rocks, soil, moss, bark, the greens, petals) and a shade
from its brightness, stored with the distance field's surface bricks (a solid's voxels near it take the nearest)
or with a card's cells. *Why:* the palette is full; new families would cost shades everywhere.

**D5. Placed at any angle, at a scale.** An instance is a model, a position, a rotation (any: a fallen stone, a
root reaching sideways) and a scale (0.6-1.4). A solid model sinks a share of its height into the ground; roots
flare from a tree's foot; stumps and fallen trunks replace some trees; cards go among the drawn plants. A spatial
grid of instance bounds finds those near a point. *Why:* the user's; nearest-cell sampling hides the turn.

## Milestones

| | What | Check |
|---|---|---|
| **M1** | cgltf (the demo's `external/`), the cache, a solid model's distance field; `boulder_01` and `namaqualand_boulder_02` in the density, a dozen placed in the basin | `--bench-gen`; plain and AVX2 agree; the user's look |
| **M2** | Cards: `fern_02`, `grass_medium_01`, stamped among the meadow | The same |
| **M3** | Roots, stumps, rock-with-moss: `root_cluster_01`, `tree_stump_01`, `rock_moss_set_01` | The same |
| **M4** | The cost measured: generation, memory, the cache's size and making time | `--bench-gen`, `--headless-check` |

## Open questions

Answered (2026-12-05): sources committed and the made models cached, not committed (D1); any angle (D5); about
1 mm (the voxel size the user runs at: the cache follows `--voxel-mm`).

- Q1. The repository grows by about 20 MB with the seven models. Git LFS for `assets/models/` if it matters.
- Q2. Mesh detail below the lattice's spacing (4 voxels) is lost in the distance field; the scanned rock relief
  replaces it. If the models' own fine relief is wanted, a second, finer field near the surface for the fine stage.

## As built

**M1** (2026-12-05, uncommitted). `boulder_01` and `namaqualand_boulder_02` (Poly Haven, 1K glTF, 3.8 and 3.2 MB)
in `assets/models/`; `models.h` reads them with cgltf (v1.15, `external/cgltf`), builds the field on every
thread and caches it in `cache/` beside the program (`<name>_<cell in um>_<hash>.sdf`). At 1 mm voxels (4 mm
cells): 0.25 and 0.28 s to make, 17 k and 21 k surface bricks; from the cache, 5-7 ms. `placeModels` puts 16 in
the basin at 0.25-0.6 of their size, a fifth of them tumbled, a third of their height sunk; their tops grow
nothing. `--bench-gen`: 3.23 s a block on one thread (3.08 before), plain and AVX2 still agree (0 of 3 M
points differ). A brick within two brick-widths of a model's surface takes its colour (the nearest family) and
half the rock scan's relief.

- Fixed (2026-12-05), three faults that made the boulders look corrupt:
  - `namaqualand_boulder_02` is open underneath (396 open edges): the flood fill from the grid's edge came in
    through the hole and hollowed it out. Bricks the surface does not reach are now signed column by column from
    the top (the sign of the cells under each surface brick), and the field is cut flat at the mesh's lowest point.
  - The field read every point past its band as only just past it (a few millimetres once scaled down), so the
    fine noise filled the box round each boulder with specks. Each cell also stores its Chebyshev steps to the
    band (a two-pass chamfer), and the density keeps growing past the band by them; off the grid it is at least
    the distance to the mesh's bounds. Cache format 3.
  - Each brick on a boulder took the relief of its colour's family (soil, moss, rock: 5-16 mm), so neighbouring
    bricks stepped and left brick-shaped holes. A brick the model decides now takes the boulder scan at 4 mm.
  - Thin posts and sticks in the air by the boulders: a brick that counted as terrain (its centre off the
    model's box, or past the band where the model's density steps between bricks) took the rock's 16 mm relief and
    lifted points a centimetre off the model. Whether a brick is on a model is now its density against the
    terrain's at the brick's centre, and wherever the model's density decides a voxel it takes the model's own
    surface and relief, whatever its brick took. The cells of the band all keep their surface's colour (not only
    those within 1.5 cells), and each voxel on a model takes its own: colour no longer comes a brick at a time.
  - A scan open underneath is never placed tumbled (its flat underside showed the rock's strata).
  - `--boulders`: the models alone, in a 4 x 4 grid on a flat floor, to look at them; `ULTRA_STRAY=1` (or `all`)
    `--bench-gen --boulders` lists solid voxels a model says are well outside it, and `ULTRA_TRACE=x,y,z` how one
    voxel was decided.
  - `ULTRA_LOD_CHECK=1 ULTRA_LOD_MODELS=1 --bench-gen` checks the boulders' blocks (`ULTRA_LOD_SLICE`: a
    full-detail cross-section); `ULTRA_MODEL_SLICE=path --bench-gen` writes each model's field across its middle.
- The colour match turns the boulders' warm browns to ochre and sandstone in patches; their greys and lichen read
  as limestone and moss.


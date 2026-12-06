# A river through the ultra-res island

Status: **M1-M3 built** (2026-12-05, uncommitted). Asked for by the user: "a river that runs through the middle of
every generated map", in `examples/98-ultra-res-demo`.

## Why

The basin is a meadow ringed by cliffs. A river through it gives the island a line to follow, a reason for its
shape, and the one thing at this scale that shows how small the voxels are: water standing against pebbles a few
millimetres across.

## Decisions

**D1. One river, across the middle, from the seed.** Its course is a curve from one side of the ring of cliffs
to the other, through the middle third of the basin: a straight line across at an angle from the seed, bent by
two or three meanders (a sum of sines along it, also from the seed). Every map has one; no two run the same way.
*Why:* the user's "through the middle of every map"; a curve the generator can measure the distance to cheaply.

**D2. Carved into the density, before the noise.** The bed is a channel round the curve: its depth falls from the
banks to the middle (a smooth U, 0.3-0.5 m wide, 8-15 cm deep), and the island's density is the lesser of its own
and the channel's (air inside the channel). The banks blend into the ground over a few centimetres. Shapes that
cross it (the walls' blobs, the holes) are cut too. The same in the plain and the eight-wide paths, bit for bit,
as everything in the density. *Why:* the bed then takes the soil, rock and moss by facing, the scanned relief and
the coarse levels like any other surface, and editing later carves it the same way.

**D3. Water as voxels of one material, filled to a level.** Below the water's surface and inside the channel, a
voxel the density leaves empty is water: a palette entry film already draws as water (see-through, polished almost
to a mirror: `filmIsWaterMaterial`, transparency over 0.3 and glossiness 0.85 or more), so it takes film's moving
waves on its upward faces and its reflections. The level falls slowly along the course, so it reads as running
downhill. *Why:* film has the material and the waves; a voxel of water is no different to the loader, the levels
of detail, physics or editing.

**D4. The palette makes room.** It is full (17 families x 15 shades = 255). Water takes one family of a few
shades (deep to shallow); the room comes from the colour families with the fewest uses (`PALE` and one of the
three greens, or 13 shades a family instead of 15). *Why:* a new family needs slots; which to give up is a look
call, measured in captures.

**D5. Where it goes in and out of the ring.** The cliffs enclose the island, so the river must come from and go
somewhere. Proposed: it comes out of a cave mouth at the foot of the cliffs on one side and goes into another on
the far side, both cut by the channel continuing into the wall. *Why:* keeps the enclosed feel the user asked for
earlier. The alternative (a gap through the wall, the river falling off the island's edge) is open question Q1.

**D6. The banks.** Within half a metre of the water: no trees; more moss, reeds (tall thin blades, darker) and
pebbles at the edge; stepping stones (small boulders, or the scanned ones at a small scale) here and there across.
Crystals keep to their zones. *Why:* a river through a meadow reads as one by its banks.

**D7. Still water, moving surface.** The water's voxels never move; film's waves move its surface. No simulated
flow, no foam. *Why:* cheap and stable for streaming and editing; a flowing look (the waves' drift along the
course) is open question Q3.

## Milestones

| | What | Check |
|---|---|---|
| **M1** | The course (D1) and the carved bed (D2), no water yet | `--bench-gen` (cost, plain and AVX2 agree), `--headless-check`, a capture down the river |
| **M2** | The water (D3, D4), the level along the course | Captures: the water reads as water, its edges against the bed |
| **M3** | The ends in the cliffs (D5) and the banks (D6) | Captures; the user's look |

**D8. The waves drift with the current, by a setting.** Film's waves take a drift (a direction on x and z and a
speed, metres a second) from a uniform; the river's is its course's overall direction, its speed a setting the
demo changes at run time (0: still water, as film's other users keep). *Why:* the user's answer to Q3; one
direction for the whole river, as its meanders are gentle, keeps it a uniform and not a field.

## Open questions

Answered (2026-12-05): Q1 caves in the cliffs (D5); Q2 0.3-0.5 m wide, 8-15 cm deep (D2); Q3 the waves drift
with the current, controllable (D8).

## As built

M1-M3 (2026-12-05, uncommitted), `examples/98-ultra-res-demo/diorama.h` (`River`, `planRiver`, `riverKeeps`).

- **Course:** a line at an angle from the seed through a point within 0.4 m of the middle, two meanders
  (0.25-0.45 m over 2.6-3.6 m, 0.08-0.18 m over 1-1.6 m); its own random stream, so the rest of the island is
  drawn as before. Width 0.4 m, swelling and narrowing by a quarter; 12 cm deep in the middle; banks at 1.2.
- **Level:** 3 cm under the lowest ground on the course (found by walking down at 5 cm steps), falling 2 cm a
  metre downstream. Where a hole crosses the course the water passes over it.
- **Cut:** `riverCut` takes the lesser of the density and the channel's, after the noise, in both paths (the
  eight-wide one calls it a lane at a time): plain and AVX2 still agree (0 of 3 M points differ).
- **Water:** a block in the channel fills its empty voxels below the level with `WATER` (it took the mushroom
  caps' family; the caps now use the red petals'), see-through 0.6 and glossy 0.95 in film: film draws it as
  water, its waves and reflections. Coarse levels fill it the same way.
- **Caves:** from 0.45 m inside the cliffs a roof comes down to 24 cm over the water, arched across, and the
  channel runs on 0.55 m into the wall.
- **Banks:** within 12 cm of the water: reeds (new: 4-9 tall dark blades, half with a brown head), sedge,
  pebbles, clover; no meadow. No trees within half a metre. Boulders keep 25 cm off the water; stepping stones
  (the scanned boulders, 16-22 cm tall, sunk 15%) cross it in twos and threes every 0.9-1.5 m.
- **Current (D8):** `film::Settings::waterFlowX/Z` (world units a second, 0 by default) drift the waves:
  film sums the offset (`filmNormals.zw`) so a change of speed does not jump. The demo sets it along the course,
  0.06 m/s; `,` and `.` change it by 0.02 (0 to 0.3).
- **Cost:** `--bench-gen` 649 ms a block at 0.75 mm on 8 threads (625 before the banks and stones).

# SIMD generation: the ultra-res demo's density eight points at a time

Status: **M1-M3 built** (2026-12-04, uncommitted). Asked for by the user after the generator's profile: a full-detail block
(1024³ at 1 mm) took 5.5 s on one thread, 1.07 s on eight.

## Why

`--bench-gen` (examples/98-ultra-res-demo) makes the 18 full-detail blocks round the start. Per block, one thread:

| | Count | Cost |
|---|---|---|
| Density samples (a 4 mm lattice: the shapes, the noise to 16 mm) | 8.7 M | 320 ns each: ~2.8 s |
| Fine octaves on the voxels near the surface | 37 M | ~1 s |
| Plants and crystals stamped | 290 k | ~1 s |

A sample's 320 ns is mostly Perlin noise: the warp (6 calls), the octaves (6), the island's column (3) -- straight
arithmetic and table lookups. The rest (blobs, holes, rings, the wall) is branchy and cheap where it is skipped.
Threads past eight help little (eight P-cores; the E-cores and a core's second thread add ~20%).

The generator stays on the CPU: physics and edits read voxels there, and a custom generator should stay a plain
C++ function (the user's reasons against GPU generation).

## Decisions

**D1. AVX2, eight lanes, chosen at run time.** The i9-14900K has AVX2, not AVX-512. The 8-wide functions are
compiled with `__attribute__((target("avx2")))` (MSVC: AVX2 intrinsics need no flag), so the rest of the program
keeps the default instruction set, and run only where `__builtin_cpu_supports("avx2")` (MSVC: `__cpuid`) says
so; elsewhere the scalar path. *Why:* no build flag that changes every other function's code.

**D2. Bit-for-bit the scalar result.** The 8-wide code does the scalar code's operations in its order: divisions
stay divisions, no FMA (AVX2 without the `fma` target cannot contract), the same `floor`, `fade`, gradient table
and hash. The bench hashes each block's table; the 8-wide generator must match the scalar one exactly. *Why:*
a check that needs no judgement, and the scalar path stays the reference.

**D3. Wide where it is arithmetic, a lane at a time where it branches.** `perlin8`, `warp8`, `noise8` and
`column8` are 8-wide. The blobs, holes, rings and the wall's skip test run per lane on the wide results (the wall
itself only for the lanes past its bound). *Why:* those are lists and early-outs; vectorising them gains little.

**D4. The same samples, grouped.** A region's block centres together, a block's octant centres together, an
octant's brick centres together, and the lattice corners of the bricks those leave undecided together -- the
samples the scalar generator takes, eight at a time. *Why:* a different set of samples (all corners at once,
say) would decide bricks differently near the surface, and D2 would be lost.

**D6. Hashed noise, not a permutation table** (asked for: exact voxels no longer required). A noise corner's
gradient comes from its coordinates times three odd constants, mixed with the seed, then one multiply (its top
four bits): eight multiplies a call in place of fourteen table gathers. The same gradients and blend, so its range
and slope bounds hold; the pattern is new, so the island is reshaped (trees land elsewhere). The plain and AVX2
paths still agree bit for bit. *Tried and left out:* the warp, column and two longest octaves from a 2 cm grid
(0.06 mm off on average, 0.4 at worst; densities 24% faster, a block 2% on one thread and nothing measurable on
eight, for 150 lines and a full-detail level unlike the coarse ones), and fused multiply-add (1%, and the paths
would differ in 43% of samples -- a world would depend on the CPU).

**D5. Eight threads a block, two blocks at once** in the demo (`GEN_THREADS`, `maxDetailReads`): the block nearest
the viewer first and fastest.

## Milestones

| | What | Check |
|---|---|---|
| **M1** | `perlin8`, `noise8`, `warp8`, `column8`, the shapes (`shapesAt8`, `wall8`); `densities`; the batched samples; 8 threads a block | `--bench-gen`: tables identical to the scalar path's; time a block |
| **M2** | The fine octaves 8 voxels at a time (a brick's undecided voxels) | The same |
| **M3** | The stamps: each row of a primitive's box cut to the slabs its test implies (not SIMD: 99% of the box was tested for nothing) | The same |

## Open questions

- Q1. Whether a generator API (`BlockGenerator`) should offer an 8-wide density hook for other programs, or this
  stays the demo's. For now the demo's.

## As built

**M1-M3** (2026-12-04, uncommitted). `--bench-gen`, the 18 full-detail blocks round the start, one thread unless
said:

| | A block | Densities | Fine octaves and the voxel loop | Stamps |
|---|---|---|---|---|
| Scalar, before | 5.50 s | 50.7 s | ~21 s | 19.1 s |
| + wide density (M1) | 3.66 s | 17.7 s | ~21 s | 19.1 s |
| + wide fine octaves (M2) | 3.18 s | 17.7 s | 12.4 s | 19.1 s |
| + stamps cut to slabs (M3) | **2.69 s** | 17.7 s | 12.4 s | 10.2 s |
| The same, 8 threads | **0.48 s** (was 1.07) | | | |
| The same, 16 threads | 0.36 s | | | |

(Totals over the 18 blocks except "A block".) Every block's table hashes the same as the scalar generator's from
before this work, with ULTRA_SIMD on and off, at 1, 4, 8 and 16 threads; `--bench-gen` also compares the two
densities at three million random points, bit for bit (0 differ). The scalar path alone, with M3, is 0.77 s a block
at 8 threads.

- Densities are 112 ns each wide (372 scalar). The wide part (warp, column, noise) is ~70 ns; Perlin's 14 gathers
  a call are most of it.
- Stamps by kind after M3 (18 blocks): leaves 4.0 s (2.0 M stamps, 463 M voxels tested for 17 M drawn; were
  3,102 M tested), grass blades 3.2 s, branches 2.2 s, crystals 0.5 s. A leaf skips its edge noise where the
  edge's bounded wobble cannot change the answer.
- The demo makes a full-detail block on 8 threads, two at once (`GEN_THREADS`, `DETAIL_AT_ONCE`).
- Checked on GCC, Linux, AVX2 only. Not built locally with Clang or MSVC (the Windows CI builds the examples), and
  not run on a machine without AVX2 (ULTRA_SIMD=0 runs the same scalar code).

**D6** (2026-12-04): densities 17.7 -> 12.3 s over the 18 blocks, one thread; a block 2.50 s on one thread (the
new island has more bark to stamp: 59 M branch voxels against 29 M), 0.46-0.51 s on eight (the machine shared with
another program). Plain path and AVX2 agree on every table.

Where a block's time goes now (one thread): stamps ~30%, the fine octaves and voxel loop ~25%, densities ~25%,
encoding the table's blocks (`builder.add`) ~13%. Eight threads give only ~5x on one block. Next, if wanted: the
stamps' per-stamp cost (2.8 M grass-blade stamps of ~90 voxels), `builder.add`, and the scaling past five threads.

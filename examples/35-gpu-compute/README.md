# 35 — GPU compute

Voxels edited on the GPU as the CPU edits them ([`graphics/gpu_edit.h`](../../include/graphics/gpu_edit.h)): a
terrain of 16×16 chunks of 256³, four deep (tunnels, caverns, ore, slate and magma under the grass), carved and filled by a brush up to 256 voxels across -- bigger than the CPU can edit in
real time -- and written back to the CPU; over it a shape animated in a 512³ box every frame, shown only. Both are
ordinary tile tables, re-encoded compactly on the GPU each frame they change and drawn by the basic renderer as any
chunk is. No voxel is uploaded. Plan: [gpu-compute.md](../../docs/plans/gpu-compute.md) (E5).

```bash
cd build/examples/gpu_compute && ./gpu_compute
./gpu_compute --terrain 24 --depth 6    # chunks a side (1 to 32) and deep (1 to 8)
./gpu_compute --size 1024                # the animation's box (a multiple of 16, 64 to 1024)
./gpu_compute --headless-check           # no window: both against the CPU
./gpu_compute --frame-check              # no window: every frame after a stroke drawn as the settled one
./gpu_compute --bench                    # no window: what each costs
```

| Input | Does |
|---|---|
| Left button | Carve |
| Right button | Fill with clay |
| Wheel | Brush radius, 8 to 128 voxels |
| A / D, W / S, R / F | Orbit, zoom, tilt |
| Space | Pause the animation |
| N | Smooth normals on / off |
| Esc | Quit |

## How

```cpp
// A chunk made GPU-edited when the brush first reaches it:
graphics::GpuEditable edit(scene, chunk, settings);

// Each frame, between the scene's flush and the basic renderer: a block stage -- a classify job a 16^3 block
// (clear, solid or cells), and a cells job for the blocks it hands on, a voxel an invocation.
classify.uniform("brush", {x, y, z, r});
edit.editBlocks(classify, blocksTheBrushReaches, cells, /*writeBack=*/true);
edit.finish(scene, gpuData);   // re-encoded, copied into the pool, the kept table read back into the blob

// Two seconds after the brush has left it:
edit.release(scene);           // the blob the CPU's again, trimmed to its table
```

* **The brush** ([`brush_classify.comp`](shaders/brush_classify.comp), [`brush_cells.comp`](shaders/brush_cells.comp)):
  a sphere a stroke, a block inside it solid (filling) or clear (carving), a block its surface crosses voxel by
  voxel. Written back: the CPU's blobs hold every stroke a few frames later, so physics, saves and the pick that aims
  the brush see them. A stroke is the same on the CPU, `editTileBlocks` per chunk; `--headless-check` makes both and
  compares the blobs byte for byte.
* **The animation** ([`anim_classify.comp`](shaders/anim_classify.comp), [`anim_cells.comp`](shaders/anim_cells.comp),
  the shape in [`shape.sc`](shaders/shape.sc)): every block of the box each frame, a block settled by its eight octant
  centres when the surface is far from them (the shape changes by at most `GPU_SHAPE_STEEPEST` a unit), the surface's
  shell voxel by voxel. Not written back: the CPU keeps the chunk as made (empty), and the chunk holds one table.

## What it costs

`--bench` (RTX 3070, shared with a desktop; 1280×720, the basic renderer, medians of 120 frames):

| | GPU ms a frame | Drawing ms |
|---|---:|---:|
| Animation, 512³ as a dense box (`GpuVoxels`, C2: every brick a leaf) | 0.88 (the job) | 5.47 |
| Animation, 512³ as a tile table | 3.24 (stages and encode) | **0.52** |

The table draws ten times faster than the dense box -- empty space is skipped by region and block, not marched
brick by brick -- and costs more to make, as the whole 1024³ cube is re-encoded every frame. In all, 3.8 ms against
6.4.

| Brush radius | Chunks a stroke | GPU ms a stroke | CPU `editTileBlocks` ms a stroke (the most) |
|---:|---:|---:|---:|
| 32 | 1.9 | 0.18 | 1.27 (4.0) |
| 64 | 2.5 | 0.37 | 2.95 (7.1) |
| 128 | 3.8 | 0.73 | 5.79 (16.4) |

The CPU's times are the edit alone: it would then upload every blob it touched (megabytes a stroke). The GPU's are
the stages, the encodes and the copy into the pool; the read back to the CPU is a frame or more behind and costs the
frame nothing.

Memory: a chunk keeps its table and room for it to grow (twice what it is expected to hold, G11) while it is
GPU-edited -- a brushed 256³ chunk about 1 MB of material, the animation's about 2 MB -- and nothing past its own
table once released.

## What it cannot do yet

* **Ray queries on RT cores.** A query asking for them (`pjvQueryRTCores`) misses what the GPU edited until the chunk is released: the ray scene's
  bottom level is built on the CPU.
* **Encode less.** Every encode is the whole cube; a 1024³ chunk costs about 3 ms however little changed.

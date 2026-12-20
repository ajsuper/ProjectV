# 35 — GPU compute

Voxels animated on the GPU: a compute job reshapes a 512³ chunk -- 134 million voxels -- every frame, and the voxel pool takes its work
straight from the GPU, with no CPU edit and no upload. This is the compute path in code
([`graphics/compute.h`](../../include/graphics/compute.h)), not a renderer folder's: the basic renderer draws the
chunk as it draws any other. Plan: [gpu-compute.md](../../docs/plans/gpu-compute.md).

```bash
cd build/examples/gpu_compute && ./gpu_compute
./gpu_compute --size 896           # the box, a multiple of 16 voxels a side: 896 (719 million voxels) is the most
./gpu_compute --headless-check     # no window: the job's voxels against the CPU's, and the pool against the job
```

| Key | Does |
|---|---|
| Space | Pause the animation |
| W / S | Closer / further |
| Esc | Quit |

## How

```cpp
// A chunk whose every 4^3 brick of a box is a leaf: the brick budget, reserved up front.
auto voxels = graphics::makeGpuVoxels(scene, chunk, {128, 128, 128}, paletteSlots);
graphics::ComputeJob animate("shaders/animate.spv");

// Each frame, before the basic renderer:
animate.buffer(0, voxels.leaves).uniform("animParams", {time, 128, 128, 128}).run({128, 128, 128});
graphics::publishGpuVoxels(gpuData, voxels);   // the leaves into the pool, on the GPU, before the views
```

[`shaders/animate.comp`](shaders/animate.comp) runs an invocation a brick (`PJV_GROUP_SIZE_X/Y/Z` 4: groups of
4³), evaluates the shape at its 64 voxels and writes one leaf: a 64-bit mask and a material offset (one colour a
brick), with [`pjv_gpu_voxels.sc`](../../shaders/include/pjv_gpu_voxels.sc). The shape
([`shaders/shape.sc`](shaders/shape.sc)) is a wobbling ball with three smaller ones orbiting and merging into it;
the colour climbs it in bands. It is drawn in a 128³ frame and scaled to the box, so a bigger box is the same
shape in finer voxels. A brick far from the surface is settled by one evaluation at its centre: the shape changes by
at most `GPU_SHAPE_STEEPEST` a unit, so past that times the brick's half-diagonal it is all solid or all empty
(the job 4.0 → 1.0 ms at 512³, the voxels unchanged).

What it costs (RTX 3070), the job and its copy into the pool, `--headless-check --size n`:

| Box | Bricks | Voxels | ms a frame |
|---|---:|---:|---:|
| 256³ | 262,144 | 17 million | 0.15 |
| **512³** (default) | 2.1 million | 134 million | **0.99** |
| 768³ | 7.1 million | 453 million | 3.2 |
| 896³ | 11.2 million | 719 million | 5.1 |

The log says so each second, with the bytes uploaded: the scene's own small tables, nothing for the voxels. 896³
is the most: a chunk's table must fit one page of the voxel pool (2^24 texels) with the room the pool keeps beside a
blob, and 960³ does not.

## What it cannot do yet

* **Grow.** The job changes which voxels in the box are solid, never the box: its bricks are reserved when the
  chunk is made (a fixed budget, the agreed first version).
* **Tell the CPU.** What the CPU holds is the first frame's shape: physics collides with that and a save keeps it.
  `gpu::readback(voxels.leaves, ...)` brings the voxels back if a program needs them.
* **Per-voxel colour.** A leaf is uniform: one material a brick.

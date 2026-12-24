# The GPU check

`projv_gpu_check` ([`gpu_check.cpp`](gpu_check.cpp)) draws one renderer with no window, on a scene it builds
(a floor, a hollow sphere, a pillar, a block) from a fixed camera, and compares the frame with
[`refs/`](refs/)`<renderer>.tga` within `projv_imgdiff`'s tolerance. It draws twelve frames: three at 320x180,
then nine at 256x144, so each renderer's relative targets are made and then resized. The frame comes back
through `gpu::readback`, which must be ready within a few frames without anything waiting for it.
Plan: [`docs/plans/vulkan-backend.md`](../../docs/plans/vulkan-backend.md) (D13, V3.4).

| Renderer | Runs in | From |
|---|---|---|
| `basic` | anywhere | the library's own |
| `basic-scaled` | anywhere | the same at `renderScale` 0.5, the window rebuilt |
| `fast`, `pt-reference` | `build*/examples/renderer_gallery` | the renderer gallery's folders |
| `voxel` | `build*/examples/voxel_mayhem_demo` | `examples/shared/voxelRenderer` |

`--pool` checks the voxel pool as well (`gpu_pool`, and `gpu_pool_copied` with `PROJV_VK_SPARSE=0`): six chunks
out of view added after the first build, each filling pages of its own (`PROJV_POOL_TEST_PAGE_TEXELS`), then
deleted. The frame must still match, and on sparse banks the pages must have been given memory one by one and
given back; elsewhere the banks must have grown by copy.

`projv_gpu_compute` ([`gpu_compute.cpp`](gpu_compute.cpp), `gpu_compute`) checks compute jobs
([`docs/plans/gpu-compute.md`](../../docs/plans/gpu-compute.md), C1): two `graphics::ComputeJob`s, one before the
views (64x1x1 groups) and one after (32x2), their workgroups read from the SPIR-V, the buffers read back and
checked over two frames.

`gpu_voxels_written` runs [`35-gpu-compute`](../../examples/35-gpu-compute/)'s `--headless-check`: a job's voxels
copied into the voxel pool, read back from the pool, and matched against the job's and the CPU's.

`projv_gpu_rays` ([`gpu_rays.cpp`](gpu_rays.cpp), `gpu_rays`) checks ray queries, a prototype
([`docs/plans/ray-queries.md`](../../docs/plans/ray-queries.md)): two bottom levels of boxes, three instances, a ray a
texel cast at them by [`rays/rays.comp`](rays/rays.comp), and the hits compared with the CPU's exactly; then one
instance is taken out. A device without ray queries (the Intel iGPU) skips it.

```bash
ctest --preset gpu
```

It needs a GPU (or Mesa's lavapipe, `PROJV_VK_DEVICE=llvmpipe`) and no display. The other presets leave the
label `gpu` out.

**The references were the bgfx backend's**, made on an NVIDIA GPU before bgfx was removed (V7). A change that
is meant to change a renderer's image makes them again, from the folder in the table:

```bash
<build>/bin/projv_gpu_check <renderer> --write <repo>/tests/gpu/refs/<renderer>.tga
```

On Mesa (the Intel iGPU, lavapipe) `pt-reference` differs in its clouds (a float hash that rounds
differently: [known-latent-issues](../../docs/plans/known-latent-issues.md) #48), and `voxel` sits at the edge
of the tolerance on lavapipe and just past it on an AMD iGPU (RADV); `basic` and `fast` match.
`basic-scaled`'s reference was made on that AMD iGPU.

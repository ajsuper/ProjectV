# GPU compute outside drawing

Status: **in progress** (2026-12-19). Agreed with the user 2026-12-19; C1 and C2 built; C3 next.

## Why

`gpu::` has compute programs, storage buffers and dispatches ([compute-passes.md](compute-passes.md)), but
only a renderer folder uses them, and it shows:

* a dispatch belongs to a render view (`gpu::dispatch(view, ...)`), so work that is not drawing is dressed as a pass;
* the workgroup is 8x8, fixed by `pjv_compat.glsl`, and a folder dispatches over its output's pixels;
* nothing reads a storage buffer back to the CPU;
* a program cannot touch the scene's voxels on the GPU: every edit goes through the CPU and an upload.

## Decisions

| | Decision | Why |
|---|---|---|
| G1 | **Two paths** (the user's call). The **portable** one is the renderer folder: its compute passes grow to what a renderer's own GPU work needs (probe lighting, animation), declared in JSON, so the work travels with the folder. The **versatile** one is `graphics::ComputeJob` in code: less portable, anything a program wants, readback and headless work included | A renderer's probes or animations should move with the renderer; a program's own GPU work should not have to be dressed as one |
| G2 | **Jobs run before or after the views** (`gpu::COMPUTE_BEFORE`, `gpu::COMPUTE_AFTER`: two view slots past the 256 that run first and last), not in a view the program picks. The frame orders them and places the barriers, as it does a pass's dispatches | No view id to choose or collide with; "before the renderer" is what a simulation feeding the image needs |
| G3 | **The workgroup is the shader's own**: `#define PJV_GROUP_SIZE_X 64` (and `_Y`, `_Z`) before `pjv_compat.glsl`, 8x8 when it says nothing; read back from the SPIR-V (`gpu::groupSize(program)`), so a job is run over a count of invocations and the groups are worked out | A buffer of particles wants 64x1x1; a hand-kept copy of the size in C++ drifts |
| G4 | **`gpu::readback(StorageBuffer, offset, bytes)`** returns a `Pending<std::vector<uint8_t>>`, like a texture's: copied after the frame's views, ready a frame or two later, never waited for | The frame never stalls on the CPU |
| G5 | **A job edits voxels on the GPU through a buffer** (G10 of the draft): a chunk made *GPU-written* gets a blob whose every 4^3 brick in a box is a leaf (the brick budget, reserved up front: the user's call for a first version), and a storage buffer of those leaves, one texel each. A job writes the buffer; the engine copies it into the voxel pool on the GPU (a buffer-to-image copy, no CPU upload) | Writing the pool directly would make its 3 GB of textures storage images, and every shader's view of them change; a copy of the edited leaves is a few hundred kB |
| G6 | **What the CPU holds of a GPU-written chunk is its reserved shape**, so physics collides with it and a save keeps it. The example draws only. Honouring the flag in physics and saving (or reading the voxels back, G4) is later, if a program needs it | Says plainly what is true, rather than a flag half the framework ignores |
| G7 | **No async compute queue** until a job is measured waiting on the frame | One queue keeps barriers simple |

## Milestones

| | What | Check |
|---|---|---|
| **C1** | `COMPUTE_BEFORE`/`COMPUTE_AFTER`, shader-set workgroups, `readback(StorageBuffer)`, `graphics::ComputeJob` | A GPU test: a 64x1x1 job sums a buffer, the sum read back (llvmpipe and NVIDIA) |
| **C2** | GPU-written chunks (G5) and a new feature example, `35-gpu-compute` (`gpu_compute`): a voxel animation written by a job every frame, drawn by the basic renderer | No renderer folder; no voxel upload while it runs; the job's ms in the log |
| **C3** | The folder path: a compute pass's groups from its shader's size (G3), its storage buffers sized in `resources.json` | Film's probe update as a compute pass in its folder |
| C4 | A real user moves onto it, if it fits: the falling-sand automaton | -- |

## C1 as built (2026-12-19)

* `vk_backend.h`: `VIEW_SLOTS` (258): views 256 and 257 are `gpu::COMPUTE_BEFORE` and `COMPUTE_AFTER`, recorded
  first and last; they take dispatches (and names, and timings) like any view.
* `pjv_compat.glsl`: `PJV_GROUP_SIZE_X/_Y/_Z`, 8x8x1 when unset; `ShaderVk::groupSize` from SPIR-V reflection
  (`gpu::groupSize`). A folder's compute pass now covers its output in groups of its shader's size (C3's first part).
* `gpu::readback(StorageBuffer, offset, bytes)`: copied after the views, in the frame's readback buffer.
* `graphics::ComputeJob` (`graphics/compute.h`): bindings kept between runs, uniforms by name, `scene()`.
* `gpu_compute` passes on NVIDIA and llvmpipe, validation clean. (On llvmpipe `gpu_voxel` and `gpu_pt-reference`
  differ from their references, which are NVIDIA's.)

## C2 as built (2026-12-19)

* `utils::denseTileTable`, `denseTileLeafIndex` (unit test: well-formed, every brick its own leaf).
* `gpu::copyBufferToTexture(view, buffer, offset, texture, layer, x, y, w, h)`, recorded after the view's dispatches.
* `graphics/gpu_voxels.h`: `makeGpuVoxels`, `publishGpuVoxels` (the leaves' run of pool texels, a row piece or a
  band of whole rows a copy), `pjv_gpu_voxels.sc` for the job's side.
* `35-gpu-compute` (`gpu_compute`): a wobbling ball and three orbiting ones, 128³, the basic renderer. The job and
  its copy: **0.037 ms** a frame (RTX 3070, 32,768 bricks). `--headless-check` (NVIDIA and llvmpipe, validation
  clean): the pool holds exactly the job's leaves, the job's voxels are the CPU's shape (0 of 183,568 differ), and
  the job adds no upload. (The scene's flush sends its cell map, 64 kB, every frame whatever changed: the known
  cost noted in `syncSceneTables`.)
* The user, in a window: "very cool, scale the size up greatly". Now 512³ by default (`--size`, up to 896³: a
  chunk's table must fit a pool page with the pool's room to grow), the shape scaled to the box; bricks far from
  the surface settled from their centre (4.0 → 1.0 ms at 512³). 896³: 719 million voxels, 5.1 ms.

## Open questions

- Answered: two paths (G1); C2 a new example, a GPU voxel animation (G5); a fixed brick budget is fine at first.

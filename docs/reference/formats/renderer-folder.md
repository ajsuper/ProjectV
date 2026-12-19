# Renderer folder

A renderer is a folder: `resources.json` declares what exists, `render.json` says what runs in which
order, and the shaders do the work. Loaded by `graphics::loadRendererSpecification(folder)`
([`graphics/disk_io.h`](../../../include/graphics/disk_io.h)). Concepts:
[Rendering](../../concepts/rendering.md). Walkthrough: [Write a renderer](../../guides/write-a-renderer.md).

```text
myRenderer/
├── resources.json      uniforms, shaders, textures, framebuffers, buffers
├── render.json         the passes, in order
└── shaders/
    ├── main.frag  →  main.spv      compiled by projv_compile_shaders()
    └── post.frag  →  post.spv
```

## resources.json

```json
{
  "uniforms": [
    { "name": "sunDir",    "type": "vec4" },
    { "name": "viewProj",  "type": "mat4x4" }
  ],
  "shaders": [
    { "shaderID": 1, "path": "./myRenderer/shaders/main.spv" },
    { "shaderID": 2, "path": "./myRenderer/shaders/post.spv" }
  ],
  "textures": [
    { "texID": 1, "name": "blueNoise", "format": "RGBA8",        "sizeMode": "fixed", "resX": 256, "resY": 256, "origin": "CPUBuffer" },
    { "texID": 2, "name": "color",     "format": "RGBA16_FLOAT", "sizeMode": "relative", "scale": 1.0, "origin": "CreateNew" },
    { "texID": 3, "name": "normal",    "format": "RGBA16_FLOAT", "sizeMode": "relative", "scale": 1.0, "origin": "CreateNew" }
  ],
  "framebuffers": [
    { "fboID": 1, "textureIDs": [2, 3] }
  ]
}
```

### `uniforms`

| Key | Values |
|---|---|
| `name` | The name the shader declares (`uniform vec4 sunDir;`) and `setUniformToValue` sets. The engine's own uniforms (`pjv_engine.sc`: the camera, `passTargetRes`, ...) are not listed |
| `type` | `"vec4"`, `"mat3x3"`, `"mat4x4"` |

Engine uniforms (`passTargetRes`, `passInputRes`, `pjvMotionSets`, `pjvAnimTime`, the scene's
`tree64Dims` etc.) are **not** declared here. See [Rendering](../../concepts/rendering.md#engine-owned-uniforms).

### `shaders`

| Key | Values |
|---|---|
| `shaderID` | > 0, referenced by passes |
| `path` | The compiled `.spv`, **relative to the working directory**, not to this folder; read as given |

### `textures`

| Key | Required | Values |
|---|---|---|
| `texID` | yes | > 0 |
| `name` | yes | The sampler name. A shader reads it as `SAMPLER2D(<name>, slot)`. |
| `format` | yes | `RGBA8`, `RGBA8_INT`, `RGBA8_UINT`, `RGBA16_FLOAT`, `RGBA16_INT`, `RGBA16_UINT`, `RGBA32_FLOAT`, `RGBA32_INT`, `RGBA32_UINT`, `RGB8_INT`, `RGB8_UINT`, `RG8_INT`, `RG8_UINT`, `RG16_FLOAT`, `RG16_INT`, `RG16_UINT`, `RG32_FLOAT`, `RG32_INT`, `RG32_UINT`, `R1_INT`, `R8_INT`, `R8_UINT`, `R16_FLOAT`, `R16_INT`, `R16_UINT`, `R32_FLOAT`, `R32_INT`, `R32_UINT` |
| `sizeMode` | yes | `"relative"`: `scale` × the render resolution, rounded up. `"fixed"`: `resX` × `resY` for life. |
| `scale` | relative | > 0, default 1.0. 0.5 is half on each axis. |
| `resX`, `resY` | fixed | Pixel size |
| `origin` | yes | `"CreateNew"`: a render target, created by the engine. `"CPUBuffer"`: filled from the CPU with `graphics::setTextureToData`. |
| `readBack` | no | `true` creates it blit-able and readable back to the CPU (`gpu::readback`) |

### `framebuffers`

| Key | Values |
|---|---|
| `fboID` | Referenced by passes. `-1` is reserved for the window. |
| `textureIDs` | The attachments, **in order**: output 0, 1, 2, ... All must share one size rule. |

### `buffers`

Optional. Storage buffers, which compute passes read and write ([below](#buffers-and-indirect-dispatch)).

```json
"buffers": [
  { "bufferID": 1, "name": "args",   "elements": 4, "stride": 4, "clear": [0, 1, 1, 0] },
  { "bufferID": 2, "name": "pixels", "elements": "pixels", "stride": 4 }
]
```

| Key | Required | Values |
|---|---|---|
| `bufferID` | yes | Referenced by passes' `bufferIDs` and `dispatchIndirect` |
| `name` | no | For the logs |
| `elements` | yes | A count, or `"pixels"`: one per pixel of the largest output of the passes using it (made again when that grows) |
| `stride` | no | Bytes an element, a multiple of 4; default 4 |
| `clear` | no | uints written at its start at the start of every frame: a counter's zero, an indirect dispatch's `(0, 1, 1)`. A buffer starts zeroed |

## render.json

```json
{
  "renderer": [
    { "shaderID": 1, "frameBufferInputIDs": [],  "resourceTexturesIDs": [1], "frameBufferOutputID": 1,  "multiPass": 0 },
    { "shaderID": 2, "frameBufferInputIDs": [1], "resourceTexturesIDs": [],  "frameBufferOutputID": -1, "multiPass": 0 }
  ]
}
```

| Key | Values |
|---|---|
| `shaderID` | The shader this pass runs: a fragment shader (`.frag`), or a compute shader (`.comp`) with `"kind": "compute"` |
| `frameBufferInputIDs` | Framebuffers whose textures this pass reads |
| `resourceTexturesIDs` | Other textures it reads (typically `CPUBuffer` ones) |
| `frameBufferOutputID` | Where it writes; `-1` is the window |
| `multiPass` | Run this pass this many extra times. Each copy gets a `multiPassPassNumber<i>` uniform (`i` = its index in the expanded pass list) holding its repeat number. |
| `kind` | Optional. `"fragment"` (the default): the shader is drawn over the output. `"compute"`: it is dispatched in 8×8 groups over the output, which it writes with `imageStore` ([below](#a-compute-pass)); not the window |
| `bufferIDs` | Optional, compute only. Its storage buffers, bound to `PJV_BUFFER` slots 0, 1, ... in order |
| `dispatchIndirect` | Optional, compute only. A `bufferID`: the pass runs as many groups as that buffer's first three uints say, written by an earlier pass, instead of covering its output |

Every key but `kind`, `bufferIDs` and `dispatchIndirect` is required. Passes run in array order, every frame. A pass draws at the size of its
output.

### Ping-pong (feedback)

A framebuffer that some pass **both reads and writes** is detected at load and double-buffered:
the pass reads last frame's copy and writes the other. Nothing to declare.

## Binding rules in shaders

### Reading

Inputs bind to sampler slots `0, 1, 2, ...` in this order:

1. each framebuffer in `frameBufferInputIDs`, in order, its textures in its `textureIDs` order;
2. then each texture in `resourceTexturesIDs`, in order.

```text
pass:  frameBufferInputIDs [1]   resourceTexturesIDs [1]
fbo 1: textureIDs [2, 3]

slot 0 = texture 2 "color"    slot 1 = texture 3 "normal"    slot 2 = texture 1 "blueNoise"
```

```glsl
SAMPLER2D(color,     0);
SAMPLER2D(normal,    1);
SAMPLER2D(blueNoise, 2);
// integer formats: USAMPLER2D / ISAMPLER2D, read with texelFetch
```

Slots 0–8 are yours; 9–15 hold the scene. A tenth input overwrites a scene texture (the engine warns
once).

### Writing

| Output | Write with |
|---|---|
| A framebuffer | `pjv_FragData[i]` (declared `layout(location = 0) out vec4 pjv_FragData[N];`), where `i` is the texture's **position in that framebuffer's `textureIDs`**, not its `texID` |
| `-1` (the window), or one texture | `pjv_FragColor` (declared `layout(location = 0) out vec4 pjv_FragColor;`) |

```glsl
layout(location = 0) out vec4 pjv_FragData[2];   // before #include <pjv_compat.glsl>
...
pjv_FragData[0] = vec4(litColor, 1.0);   // texture 2, "color"
pjv_FragData[1] = vec4(normal, 0.0);     // texture 3, "normal"
```

Declaring them: [shader library](../shader-library.md#the-dialect).

### A compute pass

A pass with `"kind": "compute"` reads as a fragment pass does (the same slots, the scene, the uniforms) and
writes its framebuffer's textures as storage images: output *i* (its position in `textureIDs`) is
`PJV_OUTPUT(i, format, name)`, the format GLSL's name for the texture's (`rgba8`, `rgba16f`, `rgba32f`,
`r32ui` with `PJV_UOUTPUT`, ...). The engine makes those textures storage textures at load (a format the
device cannot write is an error). One invocation a pixel; `pjvComputePixel` gives the pixel and the uv a
fragment pass's `v_texcoord0` would hold there, and is false past the edge. Plan:
[compute-passes](../../plans/compute-passes.md).

```glsl
#include <pjv_compat.glsl>
#include <pjv_scene.sc>

PJV_OUTPUT(0, rgba16f, s_colour);

void main() {
    ivec2 pixel;
    vec2 uv;
    if (!pjvComputePixel(pixel, uv)) return;
    ...
    imageStore(s_colour, pixel, vec4(colour, 1.0));
}
```

What a compute pass gains is control over which invocations do work: one that traces for a few pixels in
a tile wastes less of the GPU than the same fragment pass does. A whole-screen pass that does the same work
for every pixel draws at about the same speed either way. The GPU check's
[`basic-compute`](../../../tests/gpu/renderers/basic-compute/) is the basic renderer as one.

### Buffers and indirect dispatch

A compute pass that lists `bufferIDs` reads and writes them as `PJV_BUFFER(slot)` blocks; one declared
`readonly` is only read, which lets passes that only read it run without waiting on each other. Passes using
one buffer run in order, each seeing what the last wrote. With `dispatchIndirect`, the pass's group count
comes from a buffer, so a pass can work on a list another made: **compaction**. One pass appends the pixels
that need a ray, and adds a group to the count every 64th; the next runs one invocation an entry, in full
groups. Its pixel is then the list's, not `pjvComputePixel`'s.

```glsl
// the first pass: its "bufferIDs": [1, 2]
PJV_BUFFER(0) Args   { uint groups[3]; uint count; } args;   // "clear": [0, 1, 1, 0]
PJV_BUFFER(1) Pixels { uint pixels[]; } list;

    uint i = atomicAdd(args.count, 1u);
    if (i % 64u == 0u) atomicAdd(args.groups[0], 1u);
    list.pixels[i] = uint(pixel.x) | (uint(pixel.y) << 16);

// the second: "bufferIDs": [1, 2], "dispatchIndirect": 1
readonly PJV_BUFFER(0) Args   { uint groups[3]; uint count; } args;
readonly PJV_BUFFER(1) Pixels { uint pixels[]; } list;

    uint i = gl_WorkGroupID.x * 64u + gl_LocalInvocationIndex;
    if (i >= args.count) return;
```

The whole of it: [`tests/gpu/renderers/compaction`](../../../tests/gpu/renderers/compaction/).


## What the loader refuses

`loadRendererSpecification` throws `std::runtime_error` with the texture or framebuffer named, for:

| Problem | Message says |
|---|---|
| A texture still has `"resizable"` | Replaced by `sizeMode`; how to migrate (window-following → `relative`, everything else → `fixed`) |
| No `sizeMode` | Use `relative` or `fixed` |
| Unknown `sizeMode` | Expected `relative` or `fixed` |
| `relative` with `scale` ≤ 0 | A scale must be greater than zero |
| `fixed` with no `resX`/`resY` | Nothing to be fixed at |
| A framebuffer lists a `textureID` no texture declares | Which one |
| A framebuffer's attachments have different size rules | The two textures; all must share `sizeMode` and `scale` or `resX`/`resY` |
| A shader file can't be opened | `failed to open file!` |
| A buffer with `elements` neither a count nor `"pixels"`, a `stride` not a multiple of 4, or a `clear` longer than it | The buffer |
| A pass names a buffer `buffers` does not declare, or a fragment pass names one | Which one |

A `shaderID` or `texID` ≤ 0 is logged as an error but not refused.

## Examples

| Renderer | Shows |
|---|---|
| [`examples/00-hello-voxel/renderer`](../../../examples/00-hello-voxel/renderer/) | One pass, no textures, no uniforms of its own |
| [`examples/30-renderers/renderers/restir-pt`](../../../examples/30-renderers/renderers/restir-pt/) | G-buffer, reservoirs, history ping-pong, denoise, post; its reflections are compute passes, compacted (`reflect_classify`, `reflect_trace`) |
| [`examples/40-advanced-renderer/advancedRenderer`](../../../examples/40-advanced-renderer/) | Fourteen passes |

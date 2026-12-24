# Falling sand on the GPU

Status: **agreed** (2026-12-24): the user takes different motion, and the CPU fixes first, then G0. The CPU's are in ([below](#the-cpu-first)); G0 is next. The falling-sand demo's automaton ([falling-sand](falling-sand.md)) as
compute shaders: [gpu-compute](gpu-compute.md)'s C4, and the last of falling-sand's F12.

In short: moving only the sweep is not worth it. The whole tick has to live on the GPU, with a movement rule made for
it, so the sand will not move exactly as it does now. G0 is a small prototype that decides whether to go on.

## What a tick costs now

`--bench`, 12 threads, Ryzen AI 7 350, 2026-12-24. Lakes is 1024 x 256 x 1024; two runs with the spouts agree within 2%.

| ms a tick | Basin, spout | Lakes, no spouts | Lakes, every spout |
|---|---|---|---|
| **Total** | **4.5** | **25** | **57** |
| Sweep (the eight phases) | 2.5 | 5.6 | 24 |
| Pressure (D18), averaged over its four ticks | 1.3 | 8.4 | 12 |
| Bookkeeping: start, wake, normalise, put away | 0.7 | 11 | 21 |
| Worst pressure pass | 6 | -- | 51 to 60 |
| Blocks run / cells updated | -- | -- | 5,600 / 0.2 M |

(falling-sand's 24 ms for the last column was a faster desktop, a 14900K.)

* **The sweep is 42% of the busy tick.** Were it free, the tick would still be 33 ms, twice a 60 Hz tick.
* **Bookkeeping follows the world, not what moves**: several passes over all 65,536 blocks, some looking at 125
  neighbours. It is nearly half of the quiet lakes tick. Lists of active blocks would fix most of it on the CPU.
* **The tick ran on the main thread** (`simulate` in `window.cpp`), though D10 says beside the frame. A 57 ms tick was
  a 57 ms stall, up to twice a frame.
* The small maps already hold 60 Hz. This is about big worlds.

## Why not port the sweep as it is

Within a block the sweep is serial: each cell sees what the one before it did (bottom up, order flipped by tick), and
the eight phases run one after another. On a GPU a block would be one lane working through its cells, about 700 lanes
a phase in the busiest case above, each phase as long as its slowest block. A GPU lane is far slower than a CPU core,
and thousands more would sit idle. The cells would also cross to the GPU and back each tick for pressure and the
bookkeeping.

## Decisions (proposed)

| | Decision | Why |
|---|---|---|
| P1 | **The whole tick is on the GPU**: which blocks run, movement, reactions, sleep and drawing. Cells are not uploaded or read back each tick | The table above: the sweep alone leaves 33 ms |
| P2 | **Movement is propose, claim, swap**, one cell a step, up to 8 steps a tick. Each moving cell picks a target; it claims its own cell and the target with `atomicMax`; it moves only if it won both | Every cell in parallel, no phases. A swap that owns both cells cannot lose or copy one |
| P3 | **A claim's key is a hash of (cell, tick), then the direction it came from** | Two claims on one cell always differ, so the winner does not depend on thread order (gpu-compute's G17) |
| P4 | **Integers only**: a 32-bit hash for the 64-bit one, an integer square root for `splash`'s | The same result on every GPU, as D3 asks |
| P5 | **Awake blocks hold cells in a pool of slots; the voxels are a `GpuEditable`** | It already decodes, encodes, draws and reads back blocks, and its output is checked byte for byte against the CPU's. A cell packs to 12 bytes: 8,192 slots are 400 MB |
| P6 | **Reactions and gas use the same claims**: a cell changes a neighbour only if it won it | `react` and `compress` write to neighbours today, safe only because of the phases |
| P7 | **Pressure is split**: the GPU summarises each block's liquid, the CPU joins the bodies on a worker, and the moves are applied a fixed number of ticks later. A late answer holds the tick | The joining is awkward on a GPU and only ~2.5 ms on the CPU. A fixed delay keeps it deterministic |
| P8 | **The CPU reads materials from the written-back table**, a frame or two late, and changes cells by command (pour, erase, blast, put) | The walker, the cursor's ray, spawners and structure (D20) all read cells today |
| P9 | **A plain single-threaded CPU version of the new rule, for tests only** | The GPU is compared with it cell by cell, as the encoder was. CI has no GPU |

## What gets worse

* **It will move differently.** The user signed off on today's motion. A falling column is the known risk: a cell
  cannot enter one that is only now being left, so columns stretch unless a run of cells moves together. G0 tests this.
* **It competes with film**, which is itself GPU-bound at 1440p ([film-island-60fps](film-island-60fps.md)).
* **An integrated GPU may be slower than today's CPU version.** G0 runs on both kinds.
* **Structure's cells** (a burning log keeps its heat, D20) must be read back when a body breaks off: a frame or two late.

A rough guess for the busiest case on the RTX 3070, from [gpu-compute](gpu-compute.md) E6's figures: 0.4 us a block
published and 1.6 ms fixed gives ~4 ms before any simulation, so perhaps 5 to 8 ms a tick. Not measured.

## Milestones

| | What | Check |
|---|---|---|
| **G0** | Prototype, kept local: P2 to P4 on a dense 256^3 box, sand and water only, beside the CPU version | **Go on only if** 5,600 busy blocks move in 3 ms or less on the 3070, the count of each material never changes, two GPUs give one hash, and the user likes how it falls |
| G1 | The slot pool, waking and sleeping, drawn through `GpuEditable` (P1, P5) | Equal to P9's version cell by cell; a settled world costs only its fixed part; no voxel upload |
| G2 | Every kind, reactions, heat, gas amounts (P6) | The demo's headless checks for each, on the GPU |
| G3 | Pressure (P7) | U-tube, fountain and sealed tank checks; the same hash with the CPU's answer delayed |
| G4 | Tools, walker, spawners, blasts, structure (P8) | The grove: a burnt tree falls and lights the next; the user plays it |
| G5 | The lakes map, every spout, with film | 60 fps at 1440p on the 3070 |

## The CPU first

Same motion, held to the same world hash on four maps (basin, cascade, grove, lakes; every spout) and on 1 to 16
threads. As above, 12 threads on a Ryzen AI 7 350.

| ms a tick, every spout | Before | After |
|---|---|---|
| **Lakes** | **57** | **35** |
| -- sweep | 24 | 21 |
| -- pressure | 12 | 8 |
| -- bookkeeping | 21 | 5 |
| **Basin** | **4.3** | **3.5** |
| **Grove** | **3.8** | **3.2** |

* **Per-block flags are dense arrays** rather than members of 65,536 scattered blocks, and "within a block or two of"
  is a mask grown an axis at a time rather than 27 or 125 looks a block.
* **Decoding, putting away and clearing marks run on the workers.** The pool hands out blocks without its lock.
* **A block's liquid is summarised by rows of 16 cells as bits**: only a body's surface is looked at cell by cell.
* **The sweep goes from due cell to due cell** by its bits, and marks already up are not written again.

Tried, no gain, taken out: a summary made again only when what it reads changed (moving water changes it anyway); a
small table of kinds and densities; classifying a row's cells in bulk (the pass is bound by reading ~300 MB of cells).

**Not done: pressure over its four ticks.** It changes the motion, which this was not to. A pass is still ~35 ms at
worst on lakes, so the busiest ticks still miss 60 Hz.

**The tick beside the frame** (D10, `beside.h`): on a thread of its own, two ticks at most. While it runs the
automaton is its alone. Clicks and switches wait for it, a held pour goes on at the next free frame, the walker and the
cursor look at what is drawn (`peekDrawn`), and it reads the record from tables held for it (`holdRecord`). A piece
breaking off in the physics step waits for it, the one stall left. The `beside` check: 400 ticks beside end as in line;
no races under ThreadSanitizer (the check, not the window).

The window, every spout, 960 x 540 on this laptop's integrated GPU (on a virtual screen):

| | Before | After |
|---|---|---|
| Basin | 31 fps, 51 ticks a second | 38 fps, 57 ticks |
| Lakes | 6 fps, 12 ticks | 14 fps, 16 ticks |

What holds a lakes frame now is the GPU and the write-back (~14 ms a frame, on the main thread).

## Questions, answered

* **Q1. Which first?** The CPU fixes, then G0 (user, 2026-12-24).
* **Q2. Is different motion acceptable**, if it looks as good? Yes (user, 2026-12-24); how it falls is still theirs to
  judge in G0.
* **Q3. Does today's CPU version stay** once the GPU one works? Open. Proposed: until G5, then only P9's.
* **Q4. Which GPU is the target?** Open. Proposed: the RTX 3070, as E6; integrated GPUs keep the small maps.

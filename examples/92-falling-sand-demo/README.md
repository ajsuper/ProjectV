# 92 — Falling sand (demo)

A 3D falling-sand sandbox: sand, water, oil, lava, steam and fire as cells 5 cm across, each with a velocity --
falls accelerate, pours arc, water splashes and finds its level, everything sorts itself by density, steam and
fire rise and fade. Plan: [falling-sand](../../docs/plans/falling-sand.md).

**So far:** the automaton (F1) and the test scene in a window with a spout (F3, first cut); the tools come in F4.

```bash
cd build/examples/falling_sand_demo && ./falling_sand_demo   # the test scene, drawn with film
./falling_sand_demo --headless-check                         # or FALLING_SAND_SELFTEST=1: the automaton's checks, no window
./falling_sand_demo --bench                                  # the test scene for 30 s without a window: ms a tick by thread count (SAND_THREADS=1,4,8)
```

## Controls

| | |
|---|---|
| Right or middle drag, wheel | orbit, zoom |
| W/A/S/D, Q/E | pan, turn |
| Space | the spout on or off |
| 1-6 | its material: sand, water, oil, lava, steam, fire |
| `[` `]` | its speed, 0-8 cells a tick |
| P, Backspace | pause; start the scene over |
| Arrows, C | the sun; print the camera (`SAND_LOOK`) |
| V | the water's waves: per voxel, smooth, off (film's `waterWavesPerVoxel`, `waterWaves`) |
| T | the water see-through or opaque (film's `waterClear`; `SAND_CLEAR=0` starts opaque) |
| L | the indirect light: film's own, or the probe grid's |

`SAND_SPOUT=1` starts with the spout on, `SAND_RUN_SECONDS=n` closes after n seconds, `SAND_SIZE=WxH` the window, `SAND_PROBES=1` starts with the probe grid.

| File | What |
|---|---|
| `automaton.h/.cpp` | The cells, the materials' kinds and properties, and the tick: velocity first, then the classic rules for a cell at rest |
| `main.cpp` | The headless scenarios (a sand cone, water levelling in a basin, a mixed tank sorting by density, gases rising and expiring, a splash, determinism on any thread count and with sleep off) and `--bench` |
| `window.cpp` | The window: camera, spout, the tick at 60 Hz, film |
| `sand_scene.h` | The cells as a grid component of 128^3 chunks, and the write-back of changed blocks |
| `test_scene.h` | The test scene: basin, ledge and dune, pool, oil cup, lava pit; the spout |
| `workers.h` | The thread pool the phases run on |

## The rules, briefly

| Kind | Materials | Does |
|---|---|---|
| static | stone | nothing |
| powder | sand | falls (gravity, up to 24 m/s); landing, keeps a little sideways speed; at rest, rolls off diagonally |
| liquid | water, oil, lava | falls; landing, turns its fall sideways (a splash); at rest, flows a cell a tick toward a drop, and wanders the surface until it has found its level |
| gas | steam, fire | rises and spreads under a ceiling; gone after its life |

A cell moves into air, or into a lighter cell, swapping with it: lava under sand under water under oil.
Every random choice is a hash of the cell and the tick, so a run repeats exactly.

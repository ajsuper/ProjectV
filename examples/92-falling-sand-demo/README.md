# 92 — Falling sand (demo)

A 3D falling-sand sandbox: sand, water, oil, lava, steam and fire as cells 5 cm across, each with a velocity --
falls accelerate, pours arc, water splashes and finds its level, everything sorts itself by density, steam and
fire rise and fade. Plan: [falling-sand](../../docs/plans/falling-sand.md).

**So far (F1): the automaton alone**, checked headless. The window, film and the test scene come in F3, the
tools in F4.

```bash
cd build/examples/falling_sand_demo && ./falling_sand_demo --headless-check   # or FALLING_SAND_SELFTEST=1
```

| File | What |
|---|---|
| `automaton.h/.cpp` | The cells, the materials' kinds and properties, and the tick: velocity first, then the classic rules for a cell at rest |
| `main.cpp` | The headless scenarios: a sand cone, water levelling in a basin, a mixed tank sorting by density, gases rising and expiring, a splash, determinism |

## The rules, briefly

| Kind | Materials | Does |
|---|---|---|
| static | stone | nothing |
| powder | sand | falls (gravity, up to 24 m/s); landing, keeps a little sideways speed; at rest, rolls off diagonally |
| liquid | water, oil, lava | falls; landing, turns its fall sideways (a splash); at rest, flows a cell a tick toward a drop, and wanders the surface until it has found its level |
| gas | steam, fire | rises and spreads under a ceiling; gone after its life |

A cell moves into air, or into a lighter cell, swapping with it: lava under sand under water under oil.
Every random choice is a hash of the cell and the tick, so a run repeats exactly.

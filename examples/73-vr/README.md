# 73 — VR

A voxel sculptor in a headset, through OpenXR ([xr](../../docs/reference/xr.md); plan:
[xr.md](../../docs/plans/xr.md)): a brush in the right hand, an eraser in the left, a menu of colours and sizes over
the left hand, and a small floating island to carve. It starts in the sandbox's arena, each eye drawn with the
gallery's film.

```bash
cmake --preset xr && cmake --build --preset xr -j$(nproc)
cd build-xr/examples/vr && ./vr                  # connect the headset first (WiVRn, Monado, SteamVR)
./vr --empty                                     # no island: start from nothing
./vr <compose folder>                            # a scene instead (a Teardown map: 10 units to the metre)
PROJV_XR_SIMULATE=1 VR_SELFTEST=1 ./vr           # no headset: scripted hands paint, erase, use the menu, undo; exit status
```

| Control (Touch) | |
|---|---|
| Right trigger | Paint, at the sphere on the controller's tip |
| Left trigger | Erase |
| Y | The menu: point with the right hand, pull its trigger for a colour, the brush's or the eraser's size, Undo, Clear |
| B | Undo the last stroke (32 kept) |
| Right stick | Left/right turns; up/down sizes the brush |
| Left stick | Flies the way you look (click: 3x); with the left grip held, rises and sinks |
| A / X | Back to the start |

| File | What |
|---|---|
| `sculpt.h` | The sculpture (stamps, strokes, undo, clear, a loaded piece), the menu's layout and voxels, the hands' voxels. Pure CPU; `tests/unit/test_vr_sculpt.cpp` |
| `terrain.h` | The island: hash-noise hills, a pond, trees, solid down to a rough underside, in the sculpture's 1 cm voxels |
| `main.cpp` | The headset (`xr::prepareXr`, `installXr`), the sculpture as a component edited through the edit queue, the hands, menu and pointer as components moved every frame, locomotion, the self-test |

| Argument | |
|---|---|
| `--renderer <name>` | film-fast (default): film with its lean light; film: its ReSTIR GI and reflections, about twice the cost; basic: the engine's one pass |
| `--scale <f>`, `--film-internal <f>` | Each eye's image as a fraction of the headset's; film's lighting as a fraction of that (default 0.5) |
| `--foveation <k>`, `--sharpen <f>` | Each eye dense in the middle (film: 1; 0 off); sharpening, 0 to 1 (0.5) |
| `--no-stereo` | Film without borrowing the other eye's image |
| `--units-per-metre <f>` | A scene at another scale (the arena: 1; a folder: 10) |

Without a headset and without `PROJV_XR_SIMULATE` it says why and shows the arena flat.

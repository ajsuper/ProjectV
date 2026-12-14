# 92 — Falling sand (demo)

A 3D falling-sand sandbox: sand, water, oil, lava, steam and fire as cells 5 cm across, each with a velocity --
falls accelerate, pours arc, water splashes and finds its level, everything sorts itself by density, steam and
fire rise and fade, and they react: fire burns oil and wood, lava and water make stone and steam. Plan: [falling-sand](../../docs/plans/falling-sand.md).

**Built** (the plan is done): the automaton (F1), the record (F2: only moving blocks are dense cells, the rest live in the scene's tile tables), the test scene in a window (F3), the tools, HUD and dev panel (F4), the reactions (F5), pressure (F6: connected water finds one level, through pipes of any length), blasts (F7: the Blast tool and gunpowder; what breaks is flung), structure that falls (F8: what stands on nothing falls through the engine's physics and is baked back where it lands), compression (F9: gases carry an amount, burning makes pressure, some gases sink), walking (F10) and a big world (F11-F12: `--world`, the lakes map, cells run only when something they read changed). Needs `PROJV_BUILD_UI` (on by default): the HUD is RmlUi.

```bash
cd build/examples/falling_sand_demo && ./falling_sand_demo   # the basin map, drawn with film
./falling_sand_demo --map cascade                            # or SAND_MAP: basin, cascade, empty, grove, lakes
./falling_sand_demo --map lakes --world 1024x256x1024        # the stress test (D23): a 51 m world; SAND_WORLD too
./falling_sand_demo --bench --map lakes --world 1024x256x1024   # its ms a tick; SAND_SPOUT=1 pours all twelve spouts
./falling_sand_demo --headless-check                         # or FALLING_SAND_SELFTEST=1: the automaton's checks, no window
./falling_sand_demo --bench                                  # the test scene for 30 s without a window: ms a tick by thread count (SAND_THREADS=1,4,8),
                                                             # working blocks and memory; SAND_SPOUT=1 pours water all the while,
                                                             # SAND_PRESSURE=0 without pressure, SAND_SPOUT_STEAM=1 the spout pours steam
```

## Controls

| | |
|---|---|
| Left button | the tool at the cursor: pour (falls from above where it points), place a ball, erase a ball, or a spawner (a click: a glowing block that pours the material out every tick; erase it to stop it) |
| Tab, or the bar | the tool: pour, place, erase, spawner, blast (a click: a blast of the brush's radius) |
| 1-9, 0, -, =, G, or the bar | the material: sand, water, oil, lava, steam, fire, stone, wood, glass, burning wood, oxygen, fuel gas, gunpowder (stone to burning wood are placed, never poured) |
| `[` `]` | the brush's radius, 1-16 cells |
| Space | the spout over the pool, in the current material (its speed in the dev panel); walking, a jump |
| F, Esc | walk in the world where the orbit looks: the mouse looks, W/A/S/D walk, Shift runs, Space jumps (swims up in water), the wheel sizes the brush, the tools point at the crosshair; F or Esc back to the orbit |
| Right or middle drag, wheel | orbit, zoom |
| W/A/S/D, Q/E | pan, turn |
| P, N | pause; one tick while paused |
| R | reactions on or off |
| M, or the HUD | the map: basin (a pool, a dune, oil, lava), cascade (no pool: a tower, chutes, terraces, a funnel, a house), empty, grove, lakes (dunes, a lake, a reservoir, twelve spouts: for a big world) |
| Backspace | start the map over |
| K, F1 | fold the controls; the dev panel (figures, switches, film's water) |
| Arrows, C | the sun; print the camera (`SAND_LOOK`) |
| V | the water's waves: per voxel, smooth, off (film's `waterWavesPerVoxel`, `waterWaves`) |
| T | the water see-through or opaque (film's `waterClear`; `SAND_CLEAR=0` starts opaque) |
| L | the indirect light: film's own, or the probe grid's |

`SAND_SPOUT=1` starts with the spout on, `SAND_RUN_SECONDS=n` closes after n seconds, `SAND_SIZE=WxH` the window, `SAND_PROBES=1` starts with the probe grid.

| File | What |
|---|---|
| `automaton.h/.cpp` | The cells, the materials' kinds and properties, and the tick: velocity first, then the classic rules for a cell at rest; working blocks decoded from the record and put back |
| `main.cpp` | The headless scenarios (a sand cone, water levelling in a basin, a U-tube, a reservoir's jet, a sealed tank, a gas tank's jet, a burnt chamber, exhaust in a pit, gas lifting water, a blast at a wall, a gunpowder pile, a bridge that falls in two, a tree that falls and lights the next, a mixed tank sorting by density, gases rising and expiring, a splash, determinism on any thread count and with sleep off, oil burning, lava meeting water, steam's rain) and `--bench` |
| `window.cpp` | The window: camera, the tools and the cursor's ray, the spout, the tick at 60 Hz, film, the HUD's model and the dev panel |
| `ui/hud.rml` | The HUD: the tool and material bar, the status, the controls |
| `sand_scene.h` | The cells as a grid component of 128^3 chunks, the write-back of changed blocks, and those chunks as the automaton's record |
| `test_scene.h` | The test scene (the basin map): basin, ledge and dune, pool, oil cup, lava pit; the spout |
| `maps.h` | The maps: the basin, the cascade, the empty one, the grove, the lakes; the plot's place in a bigger world; each map's spouts |
| `workers.h` | The thread pool the phases run on |

## The rules, briefly

| Kind | Materials | Does |
|---|---|---|
| static | stone, wood, glass, burning wood | nothing (burning wood burns where it stands) |
| powder | ash | as sand, but light: it floats on water |
| powder | rubble | broken stone: as sand, heavier |
| powder | gunpowder | as sand; fire, burning wood or lava set it off -- a pile goes up as one |
| powder | sand | falls (gravity, up to 24 m/s); landing, keeps a little sideways speed; at rest, rolls off diagonally |
| liquid | water, oil, lava | falls; landing, turns its fall sideways (a splash); at rest, flows a cell a tick toward a drop, and wanders the surface until it has found its level |
| gas | steam, fire, oxygen | rises and spreads under a ceiling; gone after its life |
| gas | fuel gas, exhaust | heavier than air: sinks and pools; gone after its life |

A cell moves into air, or into a lighter cell, swapping with it: lava under sand under water under oil.

**Compression.** A gas cell carries an amount of gas (16 is one atmosphere). Compressed gas spreads into the air
round it and pushes toward lower pressure -- a tank let out through a hole jets -- and holds up water: gas under a
column pushes it up its pipe. Burning fuel gas or oil makes four times the gas, so a sealed chamber burning fuel
holds the pressure until it is opened; what it leaves is **exhaust**, which sinks, pools and puts out a fire it
covers.

**Blasts.** A blast breaks what is not tough enough -- stone to rubble, wood to ash, glass to sand -- and flings
what is loose out of the grid; it flies, and lands where it meets something, its velocity and all. Its core is hot
gas at four atmospheres, so it blows the smoke and flames out with it.

**Structure falls.** Stone, wood, glass and burning wood are the structure, held up by the floor. When a cell of it
goes -- burnt to ash, blasted, erased -- whatever then stands on nothing falls as a rigid body (the engine's
physics), lands, and once still is written back into the cells where it lies, burning cells still burning: a tree
burnt through at its foot topples into the next and lights it. The **grove** map is a stand of leaning trees for it
(`SAND_IGNITE=127,4,127` lights the middle one). A falling body passes through sand and water, and pushes them aside
where it lands.

**Pressure.** Resting liquid that is connected is one body, and finds one level: water poured into one side of a
U-tube rises in the other, and a pipe that leaves a reservoir below its level runs (or jets) until the two are level.
Every fourth tick, the highest free cell of a body goes to its lowest opening. Falling or splashing water joins
nothing.
Every random choice is a hash of the cell and the tick, so a run repeats exactly.

## Reactions

A rule table (`demoReactions`): a cell next to a material becomes something, and so may that neighbour, a few ticks
in 256 by hash -- so reactions repeat exactly too.

| Cell | Meets | Becomes |
|---|---|---|
| fire, burning wood, lava | oxygen, fuel gas | the same, the gas hot fire: a flare, and so fire spreads far faster |
| fire, oil | oil, fire | fire (oil burns) |
| fire, lava | wood | burning wood: it stays put, glows for 10-20 s, lights the wood beside it and sends up flames, then crumbles to ash; water, or no air, puts it out |
| fire | water | air, the water steam (put out) |
| lava | water | stone, the water steam |
| lava | oil | lava, the oil fire |
| lava | sand | lava, the sand glass (slowly) |

Steam whose life runs out condenses to water one time in four: rain.

**Heat.** Fire and burning wood have a temperature, drawn as brightness. A fire starts cool -- it crawls, and water
puts it out easily -- then heats as it burns and as more burns round it, until it races and water hardly touches it.
Oxygen and fuel gas make it hotter. Burning wood with no air beside it (inside a log, under water) goes out.
A fire feeds on the fire beside it: a lone spark cools and goes out, so lighting wood takes a real flame -- fire
poured on it, or a hot fire -- and a small fire can still die by itself.

# Framework reframe: ProjectV as a voxel framework, with an engine layer above it

Status: **in progress**, R1 built (2026-12-08). Agreed when R1 was started; the engine layer's name
(open question 1) is still open.

Asked for: should ProjectV call itself a voxel *framework* rather than a voxel *engine*, so that a later
**ProjectV Engine** can carry the policies, presets and opinionated capabilities, built on the framework,
for whoever wants them.

## Why

The code already behaves as a framework. Only the README and docs call it an engine.

| Evidence | Where |
|---|---|
| Policy is asked for, not assumed: bounce, breaking on impact, cheap debris and tile collision are all off by default | `runtime/physics.h` (`restitution = 0.0f // bounce is asked for`, `breaksOnImpact = false`), `PhysicsConfig::debris`, `CollisionParams::representation` = `Boxes` |
| A program puts its systems together from parts, one `install*` call each, and configures every one | `installPhysics`, `installImpactFracture`, `installSceneBridge`, `installServer`/`installClient`, `installUi`, `installXr`, `installBasicRenderer` |
| The project already tests for mechanism over policy | [engine-promotion-candidates](engine-promotion-candidates.md): "a mechanical, generic component" vs "this application's design" |
| The showcase look is not in the library | restir-pt, film and the voxel renderer live in `examples/shared/` and `30-renderers`; the library carries the basic renderer and data-driven renderer folders |
| The tools are not in the library | The scene editor is `60-scene-editor`, an example |
| Inversion of control | `Application::run` owns the loop and stages and calls the program's systems |

What is missing is the layer above. A program that wants what the demos show today copies
`examples/shared/` and lifts settings out of the demos:

| Lives today in | What it is | Kind |
|---|---|---|
| `examples/shared/` (`voxelRenderer`, `film*.h`, `restir_pt.h`, `ui/`) | The full renderers, their uniforms, a menu and crosshair | Tested defaults |
| `97-island-demo` (`--graphics`), `85-explosion-demo` (`--graphics` 1, 2 or 3) | Quality tiers | Presets |
| `80-voxel-mayhem-demo` | Tiles collision, 64-voxel debris, fracture tuning | Presets |
| `97-island-demo`, `90-party-demo` | Player, camera, gathering, building, saved worlds | Game rules |
| `60-scene-editor` | The editor | Tool |

That layer is ProjectV Engine. Naming the split states what is already true and gives that layer a home.

## Decisions

**D1. ProjectV is a voxel framework.** The README, `docs/README.md`, `docs/concepts/architecture.md`
and the README's Goals say "framework". *Why:* that describes what it does: mechanisms with neutral
defaults, put together by the program. It also tells a newcomer to expect to write their game in code.

**D2. The boundary rule.** The framework provides mechanisms, and a default only where any choice
would serve every program equally. Anything that picks a look, a feel, a tuning or a game rule belongs
above it. The test from [engine-promotion-candidates](engine-promotion-candidates.md) becomes the
written rule, in `architecture.md` and `CONTRIBUTING.md`. *Why:* an unwritten line moves with each
feature that crosses it.

**D3. The engine layer starts in this repo, as a second target.** `engine/` builds `projv_engine`, which
depends only on the framework's public headers. A `layering` check enforces that, and that the
framework never includes `engine/`. *Why:* the workflow is one commit per milestone, with its tests,
on `main`, and the golden recording is replayed on every build. Across two repos, a framework change
an engine feature needs becomes two commits and a version bump. Nobody outside uses the API yet, and
the README warns that it changes often.

**D4. It gets its own repo only when something needs it:** a user other than this repo's demos, or a
framework API stable enough to version. *Why:* a separate repo costs versioning, CI and compatibility
work, and it pays off only when the two move at different speeds.

**D5. The framework keeps shipping good results quickly.** "Framework" does not mean "no defaults".
The engine layer is where a program gets the showcase in a few lines, and `00-hello-voxel` still draws
with no configuration. *Why:* that the beautiful look comes cheaply is a stated goal (README, Goals) and
much of the project's appeal. The risk in this reframe is that it turns into a reason never to ship
defaults.

**D6. The demos move onto the engine layer; the feature examples stay on the framework.** Feature
examples (`00`-`73`) teach one part of the framework with the basic renderer, as now
([example vs demo](../../examples/README.md)). Demos (`80`+) are built on `projv_engine`, so they show
it in use and test it.

**D7. This fits [direction](direction.md).** D2 there (one flagship game drives what gets built) and D3
(destruction is the identity) are product decisions. Under this plan the flagship game decides *what*
is built, mechanisms go into the framework, and policies go into the engine layer or the game.
*Why:* stated, the two plans support each other. Left unstated, every feature for the game raises the
question again.

## What moves where

| Piece | Goes to | Notes |
|---|---|---|
| Voxel storage, editing, loading, physics, fracture mechanics, networking, ECS, UI and XR hosts, basic renderer, renderer folders | Framework (stays) | Including the optional modules (`ui/`, `xr/`) |
| `examples/shared/` renderers (voxel, film, restir-pt) and their uniforms | Engine, first | The biggest gap today: the showcase look cannot be had without copying |
| Quality tiers (`--graphics`) | Engine | One preset set instead of one per demo |
| Physics presets (Mayhem's tiles + debris + fracture tuning) | Engine | As named presets on top of `PhysicsConfig` |
| Player, camera, menu, crosshair | Engine | From the island and party demos; only what two demos share |
| Scene editor | Engine, later | Large (`main.cpp` ~25k lines). Promotion candidates still being ruled on go to the framework first |
| Game rules (gathering, building, rounds) | The game | Unless two games share them |

## Milestones

| | What | Done when |
|---|---|---|
| R0 | This plan agreed; the engine layer's name chosen (open question 1) | This page's status is approved |
| R1 | **Built.** Wording: README, `docs/README.md`, `architecture.md`, Goals, `AGENTS.md`. The boundary rule (D2) written into `architecture.md` and `CONTRIBUTING.md` | `ctest --preset dev -R docs` passes |
| R2 | `engine/` and `projv_engine` exist, with the layering check; the `examples/shared/` renderers move in; demos link it | Every demo builds and draws as before; `MAYHEM_SELFTEST=1`, `ISLAND_SELFTEST=1` pass |
| R3 | Quality and physics presets in the engine; demos use them in place of their own | No demo carries its own copy of a tier table |
| R4 | Player and camera shared by two demos, in the engine | Island and party demos use them |
| R5 | (when D4 holds) The engine gets its own repo | -- |

The other ~800 uses of "engine" in the docs and comments mostly mean "this library". They change
when the page or file is next touched, not in one sweep.

## As built

**R1.** The rule (D2) is the section *Framework, and what sits above it* in
[architecture](../concepts/architecture.md#framework-and-what-sits-above-it), a short form in `CONTRIBUTING.md`
(with a checklist line) and the first convention in `AGENTS.md`. Beyond the files listed, the site
description (`mkdocs.yml`) and the Doxygen brief say "framework" too. Where "the engine" meant the
library in those files it now says "the framework" or "ProjectV"; "game engine" in the README's Goals
(the complex engines ProjectV is an alternative to) stays. The upper layer is called "the engine layer"
until open question 1 is settled.

## Open questions

1. **The engine layer's name.** "ProjectV Framework" and "ProjectV Engine" are easy to mix up in
   conversation and search. Options: keep the pair; or a distinct name for the upper layer (e.g.
   "ProjectV Studio", or a codename).
2. **Does `ui/`'s user layer (RmlUi) stay in the framework?** It is a host for UI documents (a
   mechanism), but it ships a look through `examples/shared/ui/`. The host stays; the documents move.
3. **Where the flagship game lives.** In `examples/` as a demo on the engine layer, or as its own
   project from the start ([direction](direction.md), open question 2).
4. **The CMake package and namespace.** `projectV`/`projv` stay for the framework. Is the engine
   `projv::engine`, or its own top-level namespace?

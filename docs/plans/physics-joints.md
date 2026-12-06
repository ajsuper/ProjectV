# Physics joints: locks, coupled joints, ball friction, joints held by voxels

Status: **proposal**, 2026-12-06. Not agreed, nothing built. It is physics-jolt's R11
([physics-jolt.md](physics-jolt.md), "Roadmap"), whose scope the user agreed on 2026-11-06 with "a plan
comes before code". It also takes in [teardown-physics.md](teardown-physics.md)'s Part C (C1, C2), which
that plan says goes in as R11 items.

## Where it stands

Built (physics-jolt "Joints", 2026-10-13), in `runtime::PhysicsWorld`
([`physics_world.h`](../../include/runtime/physics/physics_world.h)) and the ECS `Joint`
([`physics.h`](../../include/runtime/physics.h), `physics.joint`):

| | Today |
|---|---|
| Types | `JointType`: Fixed, Point, Hinge (limits, friction, motor), Slider (limits, friction, motor), Distance (range, spring) |
| Motors | Hinge and Slider: Velocity or Position (a servo: `motorTarget`, `motorFrequency`), `motorLimit` |
| Breaking | `breakForce` / `breakTorque` from the constraint's impulse after each step (`checkJoints`, slot order); the impulse it could not hold is given back; `takeBrokenJoints`, `JointBroke {entity, bodyGone, force, torque}` |
| Lifetime | Joints go with their bodies (`removeJointsOf`). A split leaves an unbound joint on the original body, whichever piece its anchor went to |
| Collisions | `collideConnected` (default off), through `CollisionRules` by body index |
| Solver | Own iteration counts (`jointVelocitySteps` 30, `jointPositionSteps` 6) |
| Determinism | Recorded (`Op::CreateJoint`, `DestroyJoint`, `JointMotor`; log version 15), snapshotted (version 9: the live set must match), hashed |
| Checked input | `createJoint` refuses dead bodies, `a == b`, non-finite placement, a zero axis, hinge limits not around 0, slider limits out of order; Hinge limits clamped to [-pi, pi] |
| ECS | A `Joint` on its own entity names its bodies by `NetId`; made once both exist; `connectBodies`, `setJointMotor` (a stamped command), `jointState` |
| Demos | `17-physics` 6 (bridge, windmill, door, wrecking ball on a breakable chain), 7 (a car), 8 (a peg-gear winch), 9 (a trebuchet whose latch is a stiff servo) |

What the demos showed (physics-jolt "What the demos showed", 6): no true lock -- the trebuchet's latch is a
servo and sags 0.07 rad under 36 t; no mass-ratio warning; voxel gears jam on their stair-steps (5), and "a
ratio GearConstraint between two hinges is the reliable fallback".

## Scope

| | In | Out |
|---|---|---|
| Agreed 2026-11-06 | A true lock; joints coupled at a ratio (gears, rack and pinion, one joint driving several); a mass-ratio warning | Ropes |
| Added here | Ball joints with friction, a spring and swing/twist limits (teardown C2; what a ragdoll's limbs need); joints held by voxels (teardown C1; how a joint ties into breaking and support) | An engine ragdoll, a vehicle, pulleys, paths, a six-degree-of-freedom joint, swing-twist motors |

## Decisions

| # | Decision | Why |
|---|---|---|
| J-D1 | **A lock is a state of a joint, not a new type.** `PhysicsWorld::setJointLocked(id, bool)` on a Hinge, Slider or Point holds its bodies rigidly where they are when it is locked: a Jolt `FixedConstraint` made beside the joint at the bodies' current pose, removed on unlock. Same `JointId`, same entity, motor and limits left as they were | A latch is the joint it latches (the trebuchet's axle). A fixed joint destroyed and remade already works, but then a game keeps two entities in step and the hinge's servo still fights the weld. Jolt's own hinge limits cannot do it: they must hold 0 between them (`mLimitsMin <= 0 <= mLimitsMax`), so a hinge cannot be limited to an angle it is not made at |
| J-D2 | **A lock has its own break thresholds** (`lockBreakForce`, `lockBreakTorque`, 0: never). Past them only the lock goes; the joint stays and turns again. Reported in `takeBrokenJoints` with `part = Lock` and as `JointUnlocked {entity, broke}` | A latch that gives way is not an axle that snaps: the trebuchet fires when its latch fails, it does not drop its arm. One threshold for both could not say that |
| J-D3 | **Coupled joints are joints of two new types, `Gear` and `RackAndPinion`, naming two joints rather than two bodies** (`JointDesc::driver`, `driven`, `ratio`). Built as Jolt's `GearConstraint` (hinge to hinge) and `RackAndPinionConstraint` (hinge to slider) between the two joints' moving bodies, with `SetConstraints` given both joints for drift correction. One joint driving several is several couplings naming the same driver | They live in the joint slot table, so recording, snapshot, hash, breaking and `JointBroke` are the ones joints have. Jolt has both constraints in v5.6 (the pinned tag), so nothing is patched |
| J-D4 | **The two coupled joints must share their `b`** (the frame, or the world); a coupling that closes a loop of couplings is refused | Jolt's gear compares rotation about axes fixed in each body: right when both hinges hang from one frame, a drift the correction fights when not. A loop is over-constrained and jitters; checked at creation by walking the couplings, in slot order |
| J-D5 | **A coupling goes when either joint goes** (broken, destroyed, a body gone), reported as `JointBroke` with `bodyGone` false and a new `jointGone` true. It breaks by `breakTorque` like any joint: stripped teeth | A gear between a hinge that is no longer there and one that is would drive nothing, or fight a free body |
| J-D6 | **A ball joint with friction, a spring, or limits is Jolt's `SwingTwistConstraint`**; with none of them it stays a `PointConstraint`. New fields: `swingMax` (a cone's half angle, radians), `twistMin` / `twistMax`; `friction` (N m) and `springFrequency` / `springDamping` (toward the pose it was made in) now read for Point too | Teardown's ball joints have friction and a spring (C2), and a ragdoll's shoulder is a cone with a twist range. A frictionless, unlimited Point is today's, bit for bit |
| J-D7 | **No ragdoll in the engine** (D8). A ragdoll is entities with bodies and ball and hinge joints, one collision `family` (R4) so its limbs pass through each other; the demo builds one from public calls. Jolt's `Ragdoll` is not used | Jolt's `Ragdoll` owns its bodies; ours are voxel bodies made, rebuilt and split by PhysicsWorld. What a game wants from a ragdoll (when to go limp, how to pose) is policy |
| J-D8 | **A joint can be held by voxels** (teardown C1): `bindRadius` (m, 0: unbound, as today). Made, it records the solid voxel cells of `a` and of `b` within the radius of the anchor, in each body's component voxel space. When a body's voxels change (an edit, a fracture, an island cut), each bound joint on it counts its cells still solid; none left on either side breaks it (`JointBroke`, new cause `voxelsGone`). When a split moves its cells to a piece, the joint moves with them (the piece holding the most; ties to the lower NetId) | "The hinge goes when the wall it is screwed to goes" is a voxel game's first wish of a joint. It is also how a joint meets fracture and support: the load breaks the wall by impact-loads' rules, and the joint follows its voxels. An unbound joint keeps today's behaviour, so nothing changes unasked (D8) |
| J-D9 | **Joints are not support.** A static collider's support (anchors, `localSupport`) stays voxel connectivity; a chain from a ceiling does not hold up a balcony's voxels. What a joint holds up is the dynamic body it joins | Support is a voxel-local pass with no forces in it (impact-loads); a joint's strength is a force. Mixing them puts a constraint's state into the island pass. A game that wants a hanging balcony makes the balcony a body |
| J-D10 | **Breaking by load stays the constraint's own impulse**, as built. A bound joint that breaks by force reports the cells it was bound to (`BrokenJoint::cellsA/B`); whether those voxels break too is a system's (an optional `installJointTearOut` beside `installImpactFracture`, built on `runtime::fracture`) | The joint measures its load exactly, unlike a contact (no load share needed). Tearing the screws out of the wall is a choice a game makes (D8); the engine reports where |
| J-D11 | **The mass-ratio warning is a report, never a refusal.** At creation and whenever either body's mass changes (rebuild, break, material), the ratio of the heavier body's mass to the lighter's over `PhysicsSettings::jointMassRatioWarn` (default from J2's measurement, near 100) logs once per joint and shows in `JointState::massRatio` and `PhysicsStats::worstJointMassRatio`. A joint to the world or a static body has none | Reliability (priority 1) says report, then recover: a 36 t counterweight on a 2 t arm is a design the game may want; refusing would break demos that work. A number per joint lets a debug view (R13) colour it |
| J-D12 | **Everything new goes through `PhysicsWorld` and is checked there** (below) | AGENTS.md: Jolt asserts on what it cannot take; PhysicsWorld refuses, clamps or logs first |

### Checked input (J-D12)

| Input | Rule |
|---|---|
| `setJointLocked` | Hinge, Slider, Point only; any other type, or a dead id, logged and ignored. Locking a locked joint does nothing |
| Lock thresholds | Non-finite or negative: 0 (never) |
| `Gear`, `RackAndPinion` | Both joints alive and of the right types (Hinge + Hinge; Hinge + Slider), sharing `b`, not the same joint; `ratio` finite and its magnitude in [1e-3, 1e3]; no loop of couplings. Else refused, as a bad joint is (invalid id, logged, recorded) |
| `swingMax` | Clamped to (0, pi]; 0 or unset: no cone |
| `twistMin` / `twistMax` | Clamped to [-pi, pi], swapped if out of order |
| `springFrequency` | Clamped to [0, a quarter of the step rate] (15 Hz at 60 Hz): a stiffer spring is unstable in Jolt's integrator |
| `friction`, `springDamping` | `max(0, x)`; damping clamped to [0, 1], as Distance's already is |
| `bindRadius` | Clamped to [0, 4 m]; a bound joint with no solid cell in reach of either body is made unbound and logged |

Angles go to Jolt as they are: no `std::sin` / `std::cos` in our code on the way (libm differs in the last
bit between glibc and the Windows runtime; Jolt's own `Sin` / `Cos` are deterministic under
`CROSS_PLATFORM_DETERMINISTIC`).

## How it is saved (entities.json)

New fields on `physics.joint`, written only when set, so every file written today reads and writes the same:

```json
"physics.joint": { "type": "hinge", "a": 12, "b": 3, "anchor": [0, 7, 0], "axis": [0, 0, 1],
                   "locked": true, "lock": { "breakTorque": 4.0e6 }, "bind": 0.3 }
"physics.joint": { "type": "point", "a": 20, "b": 21, "anchor": [0, 1.4, 0],
                   "swing": 1.2, "twist": [-0.3, 0.3], "friction": 5, "spring": [2, 0.5] }
"physics.joint": { "type": "gear", "driver": 40, "driven": 41, "ratio": -2.0 }
"physics.joint": { "type": "rackAndPinion", "driver": 42, "driven": 43, "ratio": 0.15 }
```

- **Couplings name joint entities by `NetId`**, as joints name bodies. `connectJoints(world, driver, driven,
  ratio)` gives both joint entities a NetId if they lack one, as `connectBodies` does for bodies. A coupling
  is made at the first fixed step at which both its joints exist (joints wait for bodies the same way).
- **`locked` is the joint's state, written back** by the runtime when a lock is set or breaks, so a save and
  a late joiner both get it through the component, with no new message.
- **A broken joint stays broken across a save**: `Joint::broken` (saved when true) replaces the runtime-only
  `PhysicsJoint::broken`, so a reload does not remake a joint that snapped.
- `bind` saves the radius only; the cells are found again on load (files stay small, and a file's voxels may
  have been edited since).
- `docs/reference/formats/entities-json.md` and `docs/guides/add-physics.md` gain the fields.

## Determinism and replay

| What | Where |
|---|---|
| New `JointDesc` fields (`locked` and its thresholds, `driver` / `driven` / `ratio`, swing, twist, `bindRadius`) | `writeJointDesc`: log version 16 (J1), more as fields arrive, one bump a milestone |
| Locking at run time | `Op::JointLock` (id, on), applied between steps as a stamped command, in (tick, issuer, sequence) order like `JointMotor` |
| A lock's constraint, a coupling, a swing-twist's state | Jolt's own bytes in the snapshot, as joints' are; the snapshot lists each live joint's lock (version 10) |
| Bound cells, and which body holds them after a split | The snapshot (version 11, J5) and `physicsStateHash`; cells in voxel order, re-homing in NetId order |
| The order things break | `checkJoints` in slot order, as now, in two passes: joints and locks first, then couplings whose joint went in the first pass, so slot order cannot change what a coupling sees |
| Mass ratios | Computed from masses already in the state; reported, never fed back |
| Nothing used: nothing added | Hash and snapshot add nothing for a world with no locks, couplings, cones or bindings, so the golden recording's step hashes stay the same through J1-J5 |

**The golden recording.** Each milestone that bumps the log version replays the committed
`physics_golden.rec` and `physics_golden_tiles.rec` first (all 231 step hashes the same), then regenerates
them (`PROJV_WRITE_GOLDEN=1 build/bin/projv_unit_tests -tc="golden*"`) and commits them with the change, as
R4-R8 did. J6 then **extends the session**: a lock set and broken mid-swing, a gear pair under a motor, a
ball joint with a cone, and a bound hinge whose wall a strike breaks -- regenerated on purpose, the reason in
the commit.

## Networking

- **Nothing new on the wire.** A joint or coupling is a component on an entity, replicated as component JSON
  by NetId like every other ([networking.md](networking.md), "Entities"); its bodies and joints are named by NetId,
  never a `JointId` or an entity. Locks and breaks reach clients as the component changing (`locked`,
  `broken`), late joiners included.
- **The server decides.** Locks, breaks and voxel-bound breaks happen in the server's step (N2); clients
  never predict them (D9). On a client every jointed body but its own character is a held proxy
  (`driveBody`), so a client's joints are inert: J1 checks that a joint between two held proxies is harmless
  in Jolt (both infinite mass) and, if it is not, does not make joints on clients.
- A voxel-bound joint re-homing after a split follows the split's result (N4: which voxels went to which new
  body), which the server sends anyway.

## Milestones

One commit each, with its tests, docs rows and demo change, on `main`; `ctest --preset dev`, `ctest --preset
soak` and `DEMOS_SELFTEST=1 ./physics` before each (physics changes).

| # | What | Size | Done when |
|---|---|---|---|
| J1 | **The lock** (J-D1, J-D2): `setJointLocked`, its thresholds, `Op::JointLock`, `JointUnlocked`, `Joint::locked` and `broken` saved; the client check (Networking) | S | Tests: a locked hinge under a load moves < 1 mm / 0.001 rad where its servo sagged; unlock turns again; the lock breaks at its threshold and the joint stays; rewind and replay across a lock and an unlock; entities.json round trip. Demo 9's latch is a lock: the self-test checks the cocked arm sags < 0.005 rad (0.07 today) and still fires |
| J2 | **The mass-ratio warning** (J-D11): measured first -- the ratio at which a hinge chain and the trebuchet's arm stretch or jitter past 1% -- and the default set from it | S | Tests: logged once over the threshold, again after a rebuild crosses it, never for a world joint; `JointState::massRatio`; the default's measurement written here |
| J3 | **Ball joints with friction, a spring, limits** (J-D6; teardown C2) | S-M | Tests: a pendulum with friction decays and stops at an angle; one with a spring returns to its pose; a cone holds a swing within `swingMax`; twist within its range; frictionless, unlimited Point unchanged bit for bit |
| J4 | **Coupled joints** (J-D3 to J-D5): `Gear`, `RackAndPinion`, `connectJoints`, `physics.joint` with `driver` / `driven` | M | Tests: two gears turn at their ratio over 10 s within 0.5% with no drift; a rack moves `ratio` m per rad; one driver turns three followers; a loop and a mismatched frame are refused; a coupling goes when a joint breaks; stripped teeth at `breakTorque`; replay. Demo 8 gains a coupled gear train beside the peg gears (the self-test compares the two) |
| J5 | **Joints held by voxels** (J-D8 to J-D10; teardown C1) | M-L | Tests: a hinge bound to a plank breaks when its voxels are cleared and not before; a bar jointed at one end and cut in the middle keeps the joint on the jointed half; a bound joint breaking by force reports its cells; an unbound joint's behaviour and hash unchanged; replay; entities.json round trip with `bind` |
| J6 | **The demo, the golden session, the docs** | S-M | Demo 12 (key `=`), *Mechanisms*: a gear train driving a rack-and-pinion gate; a ragdoll of voxel limbs (ball joints with cones, hinged knees and elbows, one family) thrown down steps; a door hinged and bound into a brick wall that a click breaks. Self-test: the gate travels its ratio, the ragdoll's joints stay within their limits, the door falls only when its wall's voxels go. Golden session extended (above). `docs/concepts/physics.md`, `docs/reference/runtime.md`, `add-physics.md`, `entities-json.md` updated; physics-jolt R11 marked done |

J1 and J2 are small and independent; J3 before J6 (the ragdoll); J4 and J5 in either order. teardown-physics'
M3 and M4 then need only their converter halves.

## Open questions

1. **Distance joints and collisions.** "What the demos showed" 6 suggested Distance joints should collide by
   default. This plan leaves every default alone; change it here or not at all?
2. **Mass ratios on contacts.** The titans (demo 5) are ~10^5 times a crate. Should the warning also cover
   contact pairs, or only joints, as R11 says?
3. **Joints as support** (J-D9). Decided no; does any game in view (the island, Voxel Mayhem) want a chain
   that holds static voxels up?
4. **Swing-twist motors** (a ragdoll posed or driven toward a pose: an active ragdoll). Out of scope here; a
   follow-up if a game asks?
5. **A lock on Distance joints** (a winch brake). J-D1 limits locks to Hinge, Slider and Point; Distance has no
   rigid form in Jolt short of a Fixed beside it, which would also stop it swinging.

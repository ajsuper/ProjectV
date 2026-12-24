# Audio: miniaudio, Steam Audio and voxel rays

Status: **in progress**: approved 2026-12-23; S0 (judged by ear on headphones), S1 to S5 built (S5 an experiment, not yet judged by ear). S0 to S3 are the first
delivery. [direction.md](direction.md)'s G1.

## The first example: `74-audio`
A voxel room with inner walls and a speaker playing a song, walked in first person. The song comes from the speaker's direction (HRTF) and fades with distance (S2). Behind a wall it is muffled by the wall's material and thickness, and breaking a hole lets it through (S3). Keys switch HRTF and occlusion on and off to compare; `--headless-check` tests it with no window or sound device. Later, S5 gives the room its echo.

## Decisions
- **D1. miniaudio 0.11.26 is the base:** device, mixing, decoding, streaming. Its node graph lets us put our own processing on any sound, which ray-traced audio needs. Vendored and linked statically.
- **D2. Steam Audio 4.8.1 is the spatializer:** HRTF, occlusion filters and reverb from an impulse response. Optional (`PROJV_STEAM_AUDIO`, on in `dev`); without it, plain stereo panning. Apache 2.0. Valve's prebuilt shared library, fetched by checksum: its source build wants FlatBuffers, PFFFT, MySOFA and an exact, old ISPC.
- **D3. The rays are ours.** Steam Audio accepts custom ray callbacks, so sound is traced through the tile tables with `utils::tileTableRaycast`. There is no second copy of the world as triangles, and a broken wall lets sound through at once.
- **D4. Two layers.** `audio/` follows the `net/` rule (no EnTT, no runtime); `runtime/audio.h` adds components and `installAudio`/`uninstallAudio`. Only `src/audio/` includes either library, enforced by the `layering` test.
- **D5. Rays never run on the audio thread.** A worker traces a snapshot that is safe against edits; results are smoothed into the mix.
- **D6. Audio only reads the simulation.** Nothing feeds a step, so replays are unaffected.
- **D7. Mechanism, not policy.** No sounds or acoustic values are shipped as defaults; a program maps physics materials to clips and to absorption, scattering and transmission (low, middle, high).

## Milestones (one commit each, with tests and docs)
- **S0. Build and spike:** both libraries on Linux and MSVC, then the song through HRTF, circling the listener. You listen on headphones before we go on.
- **S1. Core:** clips, a fixed voice pool with priorities, buses, listener, streaming, no-device fallback. Tests render without a device.
- **S2. Runtime:** `AudioSource` (saved in `entities.json`), `AudioListener`, one-shots, Doppler. `74-audio` begins: the room, the speaker and the song, with HRTF on and off.
- **S3. Ray occlusion:** several rays per source for soft edges, with muffling by material and by thickness of wall. In `74-audio` the walls block the song and can be broken, and the rays can be drawn.
- **S4. Impact sounds:** from `impacts()` and `BodyBroken`: material, energy, piece size; merged and capped so a collapse is not noise.
- **S5. Ray-traced reflections (experiment):** rays bounced from the listener build the reverb, so a cave, a room and a field differ. Measured for CPU cost and judged by ear before it is kept.
- **S6. Later experiments:** sound bending round corners and through doorways; tracing on the GPU with the new compute and ray-query work.

## Risks
- The fetch is 181 MB, for every platform at once: once a checkout, and in every CI job.
- The snapshot in D5 is the hard part: tile tables are edited in place. S3 starts by settling it.

## As built

- **S0** (2026-12-23). [`audio/mixer.h`](../../include/audio/mixer.h): clips, voices at points, a listener, HRTF or
  panning, and `render()` for a mixer with no device. `tests/manual/audio_circle` plays the song round the listener;
  the song is in `examples/74-audio/assets/`.
  - **The mixer owns the device, not miniaudio's engine.** An engine given a device takes the device's block size
    over the one it was asked for, and Steam Audio needs one that never changes.
  - **The HRTF is warmed up before it is heard.** Its filter starts with no past, so turned on in the middle of a
    sound it heard an onset there: jumps of 0.18 in a tone whose own steepest step is 0.007. It runs unheard for 1024 frames first, then is
    faded to over a block.
  - **Steam Audio is loaded at run time, not linked.** Linked, every program needed its 53 MB library, silent ones too,
    and Windows copied it beside each. Only a program that stages it carries it (`projv_stage_steam_audio`); without it,
    voices are panned.
  - Clips are mixed to one channel at load: a voice is a point.
  - **Judged by the user** (WH-1000XM5): the circle works; as measured it was not spatial enough on headphones with a
    narrow soundstage. So `setWidth`: what differs between the ears, scaled. At 2 it was right, and `74-audio` starts
    there; the mixer's default is the measured head. The listening tool's room echoes are the tool's only.
- **S1** (2026-12-23). Priorities and a voice limit, buses with a volume and a pause, streaming, `update()`, and a device
  that goes. The two graph nodes are in `src/audio/nodes.h`.
  - **miniaudio's null device is not a device.** Asked for the machine's, it tries that last and says it succeeded.
  - **A PulseAudio stream can go without a word**, and closing one that has gone waited for ever. A device that has asked
    for nothing for a second is taken as gone, and is stopped (which wakes its thread) before it is closed. Checked by
    removing the program's own stream from PipeWire while it played: silent for a second, then back.
- **S2** (2026-12-23). `runtime/audio.h`: `AudioSource`, `AudioListener` (with none, the `CameraView` hears), `playSound`,
  clips by file, buses by name, Doppler from how fast the distance changes. A looped source that loses its voice takes it
  back when there is room, from its start. `74-audio` is walked by the `audio_check` ctest.
  - **Steam Audio's own HRTF has the bass the wrong way round:** below about 150 Hz the far ear is 3 to 4 dB louder,
    measured on the library alone (a tone from the side), and `setWidth` widens that too. Direction is still right: the
    near ear hears first and has the treble. Not corrected; to try, if a sound is ever heard on the wrong side: leave what is below
    200 Hz the same in both ears.
- **S3** (2026-12-23). `runtime::OcclusionConfig`, over `utils::tileRaySpans` and `Mixer::setBands`. In `74-audio` half
  the wall is wood and half brick, a click breaks it, and F1 draws the rays (R pins them, to look at from the side).
  Measured there: 12.5 cm of wood lets through 56% of the song and 16% of its treble, 37.5 cm of brick 10% and 1%.
  - **The snapshot was already there** (`utils::shareBlobTiles`, made for physics shapes): an edit copies a table that
    is shared. The worker gives the tables back rather than dropping them, since the edit asks `use_count`, which orders
    nothing between threads.
  - **Sixteen rays, 16 sources in a house of 64 rooms:** 0.3 ms gathering on the main thread, 1 ms tracing on the worker.
  - A sound that starts is traced at once, on the main thread, so it never starts clear behind a wall.
  - A ray running exactly along the seam of two chunks was charged by both; a table's low faces are its own, its high ones not.
  - **What is missing is heard:** beside a doorway, out of sight of the speaker, the song is as muffled as behind solid wall. That is S6
    (sound bending round corners), and S5 (reflections) fills some of it.
- **S4** (2026-12-23). `runtime/impact_sounds.h`, a module over physics and audio as `installImpactFracture` is over physics.
  Loudness from energy, pitch from mass, hits merged by material and place, the loudest few of a frame played. What a
  material sounds like is beside what it weighs: a `"sound"` in the physics material library, which sets its occlusion too.
  - **A break's material is read from a piece's voxel**, not its palette: a piece carries the whole palette of what it came
    from. With only dust left, from the edge of the hole.
  - **Strikes by reach have no energy**, so a break is as loud as what breaking that much of its material takes.
  - `74-audio` breaks its wall with `runtime::fracture` now. Shards that fit exactly stay wedged in their hole, whatever the
    push: small ones go as dust (`dustVoxels`), which lets the rest fall.
  - **Footsteps** are in it too (asked for by the user): a component on a character, one step a stride, of the ground under
    it. Measured from where the feet got to: a character's velocity is what it was asked for, even against a wall.
  - **First judged horrible by the user**, and it was: clicks with nothing under 150 Hz (-55 to -67 dB), played up to an
    octave down for what weighed more, each impact muffled by the very things that made it (a crate landing: -39 dB, now
    -24), and one stone step repeated. Now: a hit is a contact, a body and a low thump, from real recordings, five to
    eight of each, matched by loudness as heard rather than by peak; pitch within a few semitones; soft hits duller; three
    sounds a frame at most in `74-audio`. The clips are made by its `tools/make_sounds.py`.
  - **The mix has a limiter** (`MixerConfig::limiter`): over full scale it is turned down, not clipped.
  - Judged by the user: "sounded good!" Rolling and sliding make no sound, nor does cheap debris landing.
- **S5** (2026-12-23), the experiment. `runtime::ReflectionConfig`, off until asked for. Rays from the listener bounce off the
  voxels, and each place they land is asked how much of each source reaches it, as a path tracer does with light. One
  reverb for all voices (`Mixer::setRoom`, `setSend`) rings as long and as loud as that says.
  - **Checked against room acoustics:** in three closed rooms the decay is between Eyring's and Sabine's (within 15%) and the
    loudness is the diffuse field's, 16 pi / R (within 35%).
  - **In `74-audio`:** the house rings 0.6 s, the open yard 0.1 s, the cave 2.4 s, from the same rules and materials.
  - **What was missing beside a doorway is there:** out of sight of the speaker the song is 24 dB louder than with walls alone,
    come round by the door. From which way it comes is still not heard: that is S6.
  - **Cost** there, 96 rays, up to 16 bounces: 0.02 ms gathering on the main thread and 2 to 2.6 ms on a worker, 20 times a
    second; the reverb 0.3% of a core. Not measured with many sources: each asks every place, so it grows with them.
  - A one-shot (a step, a knock) asks the last trace as it starts: its echo is of its beginning, and a trace would be too late.
  - What is sent goes through the buses as a third channel, so a paused bus sends nothing and a volume is a volume.
  - `teleport` does nothing to a character: [known issue 54](known-latent-issues.md).
  - **To judge by ear before it is kept:** whether each place sounds right, and how loud the echo is (`gain`).

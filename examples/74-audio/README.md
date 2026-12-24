# Audio

A house, a wall across it, and a speaker playing a song. Walk around and hear where it is. **Use headphones.**

```bash
cd build/examples/audio && ./audio
```

| Key | |
|---|---|
| W A S D, Space, mouse | Walk, jump, look |
| Left click, B | Break the wall across the house, build it again |
| Right click | Throw a crate |
| O | Occlusion on or off |
| F1, R | Show the rays (the dev layer); leave them there, to look at from the side |
| E | Pick the speaker up, set it down |
| P | Speaker on or off |
| L | The other song: phonk, and back |
| V | Echo on or off |
| T | To the yard, to the cave, and back to the house |
| H | HRTF or plain panning |
| [ ] | Ears closer together or wider apart |
| Esc | Release the cursor (click takes it back) |

What to read in `main.cpp`:

- `build`: the speaker is an entity with voxels and an `AudioSource`. The song follows its `Transform`.
- `startup`: `runtime::installAudio` and `runtime::installImpactSounds`. With no `AudioListener`, the camera hears.
- `assets/materials.json`: what each material weighs, breaks at, takes from a sound and sounds like when hit, broken or walked on.
- `audio.reflections`: the echo of each place. Nothing in the program says how a cave sounds.
- `Footsteps` on the walker: a step each stride, of the floor it is on.
- `headlessCheck`: the mix pulled by hand and measured, with no sound device.

The song is ["Chill lofi inspired"](https://opengameart.org/content/chill-lofi-inspired) by omfgdude; the other is "Phonk Type Beat" by Koolgs.
The steps, hits and breaks are cut and layered from Freesound recordings by `tools/make_sounds.py`. All are CC0, credited in
[SOURCES.md](../../SOURCES.md).

Reference: [`runtime/audio.h`](../../docs/reference/runtime.md#runtimeaudioh), [`runtime/impact_sounds.h`](../../docs/reference/runtime.md#runtimeimpact_soundsh), [audio](../../docs/reference/audio.md).

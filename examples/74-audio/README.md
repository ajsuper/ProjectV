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
| H | HRTF or plain panning |
| [ ] | Ears closer together or wider apart |
| Esc | Release the cursor (click takes it back) |

What to read in `main.cpp`:

- `build`: the speaker is an entity with voxels and an `AudioSource`. The song follows its `Transform`.
- `startup`: `runtime::installAudio` and `runtime::installImpactSounds`. With no `AudioListener`, the camera hears.
- `assets/materials.json`: what each material weighs, breaks at, takes from a sound and sounds like when hit, broken or walked on.
- `Footsteps` on the walker: a step each stride, of the floor it is on.
- `headlessCheck`: the mix pulled by hand and measured, with no sound device.

The song is ["Chill lofi inspired"](https://opengameart.org/content/chill-lofi-inspired) by omfgdude (CC0); the knocks and breaks are from
["75 CC0 breaking / falling / hit sfx"](https://opengameart.org/content/75-cc0-breaking-falling-hit-sfx) by rubberduck and the footsteps from
["Different steps on wood, stone, leaves, gravel and mud"](https://opengameart.org/content/different-steps-on-wood-stone-leaves-gravel-and-mud) by TinyWorlds (both CC0).

Reference: [`runtime/audio.h`](../../docs/reference/runtime.md#runtimeaudioh), [`runtime/impact_sounds.h`](../../docs/reference/runtime.md#runtimeimpact_soundsh), [audio](../../docs/reference/audio.md).

# Audio

A house, a wall across it, and a speaker playing a song. Walk around and hear where it is. **Use headphones.**

```bash
cd build/examples/audio && ./audio
```

| Key | |
|---|---|
| W A S D, Space, mouse | Walk, jump, look |
| Left click, B | Break the wall across the house, build it again |
| O | Occlusion on or off |
| F1, R | Show the rays (the dev layer); leave them there, to look at from the side |
| E | Pick the speaker up, set it down |
| P | Speaker on or off |
| H | HRTF or plain panning |
| [ ] | Ears closer together or wider apart |
| Esc | Release the cursor (click takes it back) |

What to read in `main.cpp`:

- `build`: the speaker is an entity with voxels and an `AudioSource`. The song follows its `Transform`.
- `startup`: `runtime::installAudio`, and what wood and brick take from a sound. With no `AudioListener`, the camera hears.
- `headlessCheck`: the mix pulled by hand and measured, with no sound device.

The song is ["Chill lofi inspired"](https://opengameart.org/content/chill-lofi-inspired) by omfgdude (CC0).

Reference: [`runtime/audio.h`](../../docs/reference/runtime.md#runtimeaudioh), [audio](../../docs/reference/audio.md).

# audio

Sound in space: clips played at points in the world, heard by one listener. Namespace `projv::audio`. **No EnTT and
nothing from the runtime**, and only `src/audio/` includes miniaudio or Steam Audio (the `layering` ctest). Built with
`PROJV_BUILD_AUDIO` (on by default), which defines `PROJV_AUDIO` for consumers. Plan: [audio](../plans/audio.md).

## `audio/mixer.h`

[`include/audio/mixer.h`](../../include/audio/mixer.h)

| Name | What |
|---|---|
| `Mixer::create(MixerConfig)` | The mixer, playing through the default device; with none, silent (`hasDevice()`) |
| `loadClip(path)`, `addClip(samples)` | WAV, FLAC, MP3 or Ogg Vorbis, decoded whole; or samples. One channel: stereo is mixed down |
| `play(clip, PlayParams)` | A voice at `position`: `gain`, `loop`, `delay`, `referenceDistance` (full volume within it, then 1/distance) |
| `setPosition`, `stop`, `playing` | A voice's; nothing for one that has ended |
| `setListener(position, forward, up)` | Where it is heard from |
| `setHrtf(on)`, `hasHrtf()` | HRTF or panning, for every voice |
| `setWidth(width)` | Through the HRTF, how far apart the ears are: 1 as measured, more exaggerated, for narrow headphones |
| `render(interleaved)` | The next frames of the mix, for a mixer made with `device = false`: tests, or an output of your own |

```cpp
auto mixer = audio::Mixer::create();
audio::ClipHandle song = mixer->loadClip("song.ogg");
audio::VoiceHandle voice = mixer->play(song, {.position = speaker, .loop = true});
mixer->setListener(camera.position, camera.forward);   // each frame
```

## HRTF

`PROJV_STEAM_AUDIO` (on in `dev`) builds in Steam Audio: a voice is filtered for each ear by where it comes from, so over
headphones it is above, below or behind. Without it voices are panned.

It is a shared library (`libphonon.so`, `phonon.dll`), loaded at run time from beside the program:

```cmake
projv_stage_steam_audio(my_game)   # copies it there, about 50 MB; nothing without PROJV_STEAM_AUDIO
```

A program without it still runs, panned, and says so in the log. Ship its notices with it: `THIRDPARTY.md` in the
release, `share/licenses/ProjectV/` in an install.

Configuring fetches it once a checkout (181 MB) into `external/steamaudio/`; `PROJV_STEAM_AUDIO_DIR` names an unpacked
release instead.

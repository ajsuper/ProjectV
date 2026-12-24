# audio

Sound in space: clips played at points in the world, heard by one listener. Namespace `projv::audio`. **No EnTT and
nothing from the runtime**, and only `src/audio/` includes miniaudio or Steam Audio (the `layering` ctest). Built with
`PROJV_BUILD_AUDIO` (on by default), which defines `PROJV_AUDIO` for consumers. Plan: [audio](../plans/audio.md).
Entities that make sound: [`runtime/audio.h`](runtime.md#runtimeaudioh). Example: [74-audio](../../examples/74-audio/).

## `audio/mixer.h`

[`include/audio/mixer.h`](../../include/audio/mixer.h)

| Name | What |
|---|---|
| `Mixer::create(MixerConfig)` | The mixer, playing through the default device; with none, silent (`hasDevice()`). `limiter`: a mix over full scale is turned down, not clipped |
| `update()` | Once a frame: frees voices that have ended; finds another device when the one playing has gone |
| `loadClip(path, ClipParams)`, `addClip(samples)`, `removeClip` | WAV, FLAC, MP3 or Ogg Vorbis, decoded whole or `stream`ed as it plays; or samples. One channel: stereo is mixed down |
| `play(clip, PlayParams)` | A voice at `position`: `gain`, `loop`, `delay`, `referenceDistance` (full volume within it, then 1/distance) |
| `setPosition`, `setGain`, `stop`, `playing` | A voice's; nothing for one that has ended |
| `setBands` | How much of a voice's low (below 500 Hz), middle and high (above 4 kHz) is heard: what a wall lets through |
| `setRoom(RoomParams)`, `setSend(voice, bands)` | One echo for all: its decay by band and the delay before it; how much of a voice goes into it |
| `setPitch` | How fast, and so how high, a voice started with `pitched` plays |
| `addBus(parent)`, `setBusGain`, `setBusPaused` | A volume and a pause voices share (`PlayParams::bus`); the default bus is the master |
| `setListener(position, forward, up)` | Where it is heard from |
| `setHrtf(on)`, `hasHrtf()` | HRTF or panning, for every voice |
| `setWidth(width)` | Through the HRTF, how far apart the ears are: 1 as measured, more exaggerated, for narrow headphones |
| `render(interleaved)` | The next frames of the mix, for a mixer made with `device = false`: tests, or an output of your own |

```cpp
auto mixer = audio::Mixer::create();
audio::ClipHandle song = mixer->loadClip("song.ogg");
audio::VoiceHandle voice = mixer->play(song, {.position = speaker, .loop = true});
mixer->setListener(camera.position, camera.forward);   // each frame
mixer->update();
```

## Too many voices

`MixerConfig::voices` (64) are heard at once. One more takes the place of the voice least worth hearing: the lowest
`PlayParams::priority`, then the quietest where the listener is. When that is the new one, `play` returns none.

Every change is faded over a block (5 ms), a stopped or replaced voice's too, so none clicks.

## No device

With no sound device, or when the one playing goes, a silent one keeps time: clips still end, `hasDevice()` is false, and
`update()` looks for another every few seconds. Looking and closing happen off the main thread.

## HRTF

`PROJV_STEAM_AUDIO` (on in `dev`) builds in Steam Audio: a voice is filtered for each ear by where it comes from, so over
headphones it is above, below or behind. Without it voices are panned.

64 voices through it take about a tenth of one core's time (Ryzen, 48 kHz, 256-frame blocks); panned, about a hundredth.

It is a shared library (`libphonon.so`, `phonon.dll`), loaded at run time from beside the program:

```cmake
projv_stage_steam_audio(my_game)   # copies it there, about 50 MB; nothing without PROJV_STEAM_AUDIO
```

A program without it still runs, panned, and says so in the log. Ship its notices with it: `THIRDPARTY.md` in the
release, `share/licenses/ProjectV/` in an install.

Configuring fetches it once a checkout (181 MB) into `external/steamaudio/`; `PROJV_STEAM_AUDIO_DIR` names an unpacked
release instead.

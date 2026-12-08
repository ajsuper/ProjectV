# How the showcase was captured

The commands behind [the showcase](../../showcase.md), each run from its example's build folder
(`build/examples/<name>/`) on the `dev` preset, alone on the GPU. Each one writes TGA frames (or one
TGA) and exits. The files here are cut down for the repo: stills are 1920x1080 JPEG, clips are 1080p
H.264 (CRF 23), and the three GIFs are 640 px wide at 12 fps. The full-resolution originals are not
in the repo.

## Clips

| File | Example | Command |
|---|---|---|
| `01-city-blast` | `explosion_demo` | `EXPLOSION_RECORD=30 EXPLOSION_RECORD_FROM=2.9 EXPLOSION_EXPOSURE=1.15 EXPLOSION_LOOK=-28,32,-175,0,28,0 EXPLOSION_DETONATE=3 EXPLOSION_CAPTURE=out/f EXPLOSION_EXIT=7.2 ./explosion_demo --map city --graphics 3` |
| `02-mayhem-wall-blowout` | `voxel_mayhem_demo` | `MAYHEM_RECORD=30 MAYHEM_RECORD_FROM=0.9 MAYHEM_RECORD_TO=3.4 MAYHEM_LOOK=34,1.8,72,28,3.8,60 MAYHEM_FIRE="$F" MAYHEM_FIRE_EVERY=0.04 MAYHEM_FIRE_TOOL=blast MAYHEM_FIRE_ENERGY=20000000 MAYHEM_FIREBALL_SCALE=0.4 MAYHEM_CAPTURE=out/f ./voxel_mayhem_demo`, with `F="28,4,50,28,4,60;24.5,1.5,50,24.5,1.5,60;31,2,50,31,2,60;25,6.5,50,25,6.5,60;31,6.5,50,31,6.5,60;26.5,4,50,26.5,4,60;30,4.5,50,30,4.5,60"` |

Frames to MP4: `ffmpeg -framerate 30 -i out/f_%05d.tga -c:v libx264 -crf 18 -pix_fmt yuv420p -movflags +faststart clip.mp4`.

## The island

`ISLAND_BENCH=1` gives a fixed 2560x1440 window; the capture is frame 240 of play, with the HUD.

| File | Command |
|---|---|
| `03-island-clearing` | `ISLAND_BENCH=1 ISLAND_LOOK=103.77,12.49,53.78,94.43,11.38,57.18 ISLAND_CAPTURE=out/a ./island_demo --seed 42 --renderer film` |
| `04-island-pickaxe` | `ISLAND_BENCH=1 ISLAND_LOOK=106.25,17.85,93.14,100.80,15.60,85.07 ISLAND_CAPTURE=out/b ./island_demo --seed 42 --renderer film` |

The island's C key prints the current pose as an `ISLAND_LOOK`.

## Santa Fe

`SANTA_FE_MODE=reference SANTA_FE_WINDOW=2560x1440 SANTA_FE_MOON=110.0,35.0 MOUNTAINS_CAMERA=<camera> MOUNTAINS_SUN=<sun> SANTA_FE_SKY=<sky> MOUNTAINS_CAPTURE=out/<name> ./santa_fe`,
256 samples. The panel's "print camera" prints all four for the current view.

| File | `MOUNTAINS_CAMERA` | `MOUNTAINS_SUN` | `SANTA_FE_SKY` |
|---|---|---|---|
| `05-santa-fe-sunset` | `6008.8,1761.0,5.0,1.7335,-0.0125` | `345.1,0.6` | `-0.12,4300,9800,0.06,0.5,0,1,2.5e-05,450,0,2300,800,0.2,1,1,1,0.47` |
| `06-santa-fe-foothills` | `4296.1,-3648.1,15.0,-5.5679,0.0449` | `240.6,77.9` | `0.55,3300,5600,0.04,0.15,0.25,1,6e-05,600,1.5e-05,2300,800,0.05,1,1,1,2.044` |
| `07-santa-fe-snow-slope` | `11672.9,1817.5,10.7,-5.1292,-0.1667` | `240.6,77.9` | `-0.6,4300,9800,0.06,0.5,0,1,1.5e-05,450,0,2300,800,0.2,1,1,1,2.044` |
| `08-santa-fe-overlook` | `11414.4,5202.5,0.7,4.0375,-0.0825` | `240.6,77.9` | `-0.12,4300,9800,0.06,0.5,0,1,2.5e-05,450,0,2300,800,0.2,1,1,1,2.044` |
| `09-santa-fe-snowfields` | `11411.3,5204.3,1.0,4.3392,-0.1191` | `300.3,13.1` | `-0.143,4350.69,12000,0.06,1,0,1,2.5e-05,450,0,2300,800,0.2,1,1,1,2.044` |

## The logo

In `docs/images/logo/`, from `logo_demo` ([its README](../../../examples/96-logo-demo/README.md) has the commands):
`projectv-logo.png` is `LOGO_CAPTURE=out LOGO_SIZE=3840x1600 LOGO_SETTLE=600`; the loop is `LOGO_CAPTURE=loop LOGO_LOOP=8`
at 2560x1080, as an MP4 (H.264, CRF 20) and a GIF (640 px, 10 fps).

## The ultra-res diorama

`ULTRA_RECORD=30 ULTRA_GLIDE=0.04 ULTRA_RECORD_SECONDS=3.5 ULTRA_LOOK=<look> ULTRA_CAPTURE=out/f ./ultra_res_demo --renderer film --sun <sun>`:
a 3.5 s glide forward at 4 cm/s. The still is the first frame.

| File | `ULTRA_LOOK` | `--sun` |
|---|---|---|
| `10-ultra-lichen-twilight` | `0.77,1.00,0.10,-7.78,0.28,-5.04` | `58.3,-6.0` |
| `11-ultra-lichen-afternoon` | `0.77,1.00,0.10,-7.78,0.28,-5.04` | `51.0,29.2` |
| `12-ultra-crystal-meadow` | `-0.77,0.43,-1.86,-6.14,0.30,6.58` | `51,-10` |
| `13-ultra-crystal-water` | `0.22,0.15,-2.10,-7.58,0.29,4.15` | `51,-10` |
| `14-ultra-cliff` | `4.96,-0.58,1.97,-1.95,-1.48,-5.20` | `348.7,38.3` |
| `15-ultra-meadow` | `-1.98,0.58,0.48,7.28,-0.25,-3.20` | `235.6,46.7` |
| `16-ultra-butterfly-macro` | `-0.86,0.39,1.09,-10.21,-0.17,4.59` | `257.5,24.6` |

## Figures

[figures/](figures/README.md): six SVG diagrams with 2x PNGs, and the script that draws them.

## 17, the VR sculptor

`17-vr-sculptor.mp4` / `.gif` / `.jpg`: three 6 s moments from a 2.5 minute session of `examples/73-vr` (`./vr`,
default arguments: film-fast, 0.6 of the headset's resolution, foveation 1) on a Meta Quest 3 through WiVRn 26.11,
recorded from the window with OBS (PipeWire screen capture) on 2026-12-07. The window shows the left eye's whole image
(1858x1946) stretched to the screen, so the clips are scaled back to the eye's shape (1032x1080). From the recording:
0:40-0:46 (writing in the air), 1:43.5-1:49.5 (the cat's speech bubble), 2:05-2:11 (the crater).

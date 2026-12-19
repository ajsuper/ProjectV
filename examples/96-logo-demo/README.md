# 96 — Logo (demo)

The project's logo, rendered by the engine: the word "ProjectV" in voxel letters a few centimetres off a
grey plaster wall, each letter its own pastel and its own light. Every letter lights the wall around it in
its colour, and the plaster's grain shows in that light. Drawn with the renderer gallery's film, whose ReSTIR
DI turns every emissive voxel into a light.

![The ProjectV logo, rendered by the logo demo](../../docs/images/logo/projectv-logo-1280.png)

```bash
cd build/examples/logo_demo && ./logo_demo
./logo_demo --headless-check      # or LOGO_SELFTEST=1: builds the scene without a window and checks it (ctest: logo_demo_check)
LOGO_CAPTURE=out ./logo_demo      # the framed view as out/projectv-logo.png, once film has settled; then exits
LOGO_CAPTURE=out LOGO_SIZE=3840x1600 LOGO_LOOP=8 ./logo_demo   # the still at 4K, then one drift period as out/loop_0000.png ...
```

## Controls

| | |
|---|---|
| **Space** | stop the drift, start it again (from the framed view) |
| **W/A/S/D**, **R/F** | fly, up/down (flying stops the drift); **Shift** fast, **Ctrl** slow |
| **mouse** | look (a click captures it, Esc frees it) |
| **Home** | back to the framed view, drifting |
| **C** | print the camera as `LOGO_LOOK` |
| **1/2**, **3/4**, **5/6**, **7/8** | the back layer's glow, the face's glow, the light's saturation, the rim's glow: down/up (each printed) |
| **F1** | the dev layer's stats |

## The scene

```
        camera (+z), 30 degree lens, ~4.5 m out
          |
          v
   front layer   4 voxels   the glyph, in three shades of its pastel, glowing a little: the face you read
   back layer    4 voxels   the glyph grown by 2 voxels, glowing strongly: the light
                45 voxels   air (29 cm)
   plaster       0-5 voxels lumps and sand over the slab, eight greys
   slab         16 voxels
```

- **Voxels** are 6.5 mm: a capital is 100 voxels tall, about 4 pixels a voxel at 2560x1080, so the voxels
  show on the letters' curves, in the faces' shades and in the plaster.
- **The glyphs** are `assets/glyphs.png`: the word in Inter Display Black, rasterized by
  `tools/make_glyphs.py` (each letter alone at 4x, box-filtered, a voxel set where it is more than half
  covered; tracked a little wider than the font so each letter stands apart in its own light). Each pixel's
  value is its letter, 1-8. The program reads only that file, so the scene is the same on every platform;
  the font's licence (SIL OFL 1.1) is `assets/OFL.txt`.
- **Two layers a letter.** One glowing layer read as a blur of light, its edges lost in its own glow. So the
  light is a back layer facing the wall -- it lights the wall behind and around the letter, as a halo-lit
  sign does -- and the face is a separate front layer, the same glyph in the same pastel, barely emissive
  (strength 2.5 against the light's 55), so it keeps its colour and its edges. The back layer is 2 voxels
  larger each way: its rim shows round the face as a thin outline, and its sides throw light along the wall.
  The rim is its own material, at 16: at the light's strength it burned white round every letter.
- **The light's colour** is the pastel deepened (each sRGB channel raised to 1.6), so the pools on the grey
  wall read as the letter's hue rather than a whitish wash; the face stays the pastel itself.
- **The gap** sets the pools' size: at 10 cm they hugged each letter, at 29 cm they spread about a letter's
  height and run into their neighbours, a rainbow along the word.
- **The plaster.** Film lights the wall with the emitters at a quarter of the screen's resolution and filters
  it, so the relief shows as soft shading; tall relief (8+ voxels) read as smoke, not plaster. So the relief
  is low (lumps 2.5 voxels, sand 1.2) and the grain is in the colour, drawn per pixel: eight greys from
  lumps, flecks and the hollows darker.
- **The ambient.** The sun is behind the wall, 25 degrees up, under an overcast sky: the wall's face never
  sees it, and the sky gives a dim grey fill, so the plaster shows past the letters' light.
- **Film's settings** (`main.cpp`): no fog, shafts or haze; a fixed exposure (the auto-exposure lifts a dark
  frame to grey); no lens distortion, depth of field or motion blur; little grain and aberration; a print
  contrast of 1.0; a vignette of 0.45; the reconstruction pixel 1 (film's 1.6 softened the voxels' edges).

A chunk is at most 256 voxels a side (`addComponent` clamps), so the wall is 5 x 3 chunks and the word 3, each
a component built from a tile table (`TileTableBuilder`, `replaceChunkTiles`), with the same palette.

## Capture

`LOGO_CAPTURE=dir` opens a fixed window (`LOGO_SIZE=WxH`, default 2560x1080), holds the framed view for
`LOGO_SETTLE` frames (300) and saves `dir/projectv-logo.png`. With `LOGO_LOOP=seconds` it then plays one drift
period of that length (the drift's period becomes it, so the loop is seamless), `LOGO_LOOP_FPS` (30) poses a
second, each held `LOGO_LOOP_HOLD` frames (12) so film's histories settle; it plays the period twice and saves
the second (`dir/loop_0000.png` ...), so the first frame matches the rest. Film's clock runs by the frame.

`LOGO_LOOK="x,y,z,tx,ty,tz"` fixes the camera. The Look and film's settings can be set without rebuilding:
`LOGO_BACK_GLOW`, `LOGO_FRONT_GLOW`, `LOGO_RIM_GLOW`, `LOGO_SATURATION`, `LOGO_CONTRAST`, `LOGO_VIGNETTE`, `LOGO_BLOOM`,
`LOGO_HALATION`, `LOGO_GRAIN`, `LOGO_SOFTNESS`, `LOGO_SUN` (degrees), `LOGO_OVERCAST`, `LOGO_VIEW` (film's
debug views).

The captures in [docs/images/logo](../../docs/images/logo/) were made with:

```bash
LOGO_CAPTURE=out LOGO_SIZE=3840x1600 LOGO_SETTLE=600 ./logo_demo   # projectv-logo.png
LOGO_CAPTURE=loop LOGO_LOOP=8 ./logo_demo                        # loop/loop_*.png, 2560x1080
ffmpeg -framerate 30 -i loop/loop_%04d.png -c:v libx264 -crf 20 -preset slow -pix_fmt yuv420p -movflags +faststart projectv-logo-loop.mp4
ffmpeg -framerate 30 -i loop/loop_%04d.png -vf "fps=10,scale=640:-1:flags=lanczos,split[a][b];[a]palettegen=stats_mode=full[p];[b][p]paletteuse=dither=sierra2_4a" -loop 0 projectv-logo-loop.gif
```

The program writes PNGs unfiltered (stb_image_write); the committed still was re-saved optimised (5.5 MB rather than 25).

## Cost

Measured on the development machine (an 8 GB NVIDIA card), the framed view, film at its defaults here: a
frame takes 9.2 ms at 2560x1080 and 17.8 ms at 3840x1600. Building the scene (15 M wall voxels) takes about 0.1 s;
film finds about 9800 lights (a 4^3 brick of emissive voxels each).

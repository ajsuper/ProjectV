# Sources

Below are the sources used in this project:

### Tree64 Data Structure
- [Nvidia's Sparse Voxel Octrees](https://research.nvidia.com/publication/2010-02_efficient-sparse-voxel-octrees-analysis-extensions-and-implementation) - Accesed on 13/6/2024 — Note: this paper describes a sparse voxel octree, which uses a branching factor of 2 per axis (2x2x2 = 8 children per node). Our tree64 uses a branching factor of 4 per axis (4x4x4 = 64 children per node), but the core structure and ideas are exactly the same, just with a different branching factor.

### Tree64 rendering
- [Nvidia's Sparse Voxel Octrees](https://research.nvidia.com/publication/2010-02_efficient-sparse-voxel-octrees-analysis-extensions-and-implementation) - Accesed on 13/6/2024 — Note: same as above; the traversal logic is identical in concept, differing only in branching factor (2 per axis giving 8 children per node for an octree, 4 per axis giving 64 children per node for our tree64).

### A-Trous Wavelet Transform denoiser
- [Holger Dammertz, Daniel Sewtz, Johannes Hanika, Hendrik P.A. Lensch](https://jo.dreggn.org/home/2010_atrous.pdf) - Accesed on 8/1/2024 

### Teardown levels (testing only)
- [Teardown](https://teardowngame.com) by Tuxedo Labs. Its levels, converted from a local install by the mesh voxelizer's Teardown path (`examples/20-mesh-voxelizer/teardown/`), were the large real-world scenes the renderers, the tile tables and the physics (fracture, debris, impact loads) were measured and tuned on -- West Point Marina, Lee Chemicals, Hollowrock Island, Villa Gordon and others. None of their content is in this repository, and it may not be redistributed; the converter reads only what the person running it has installed.
- [TTFH's Teardown-Converter](https://github.com/TTFH/Teardown-Converter) - Accessed in October 2026 — Note: the reference for the level format's joints and transforms (`QuatToEuler`, `WriteJoint`, `Joint`); see `docs/plans/teardown-physics.md`.

### Leaf scans (the ultra-res demo)
- [ambientCG](https://ambientcg.com) leaf atlases LeafSet010, LeafSet013, LeafSet023 and LeafSet024, CC0 1.0 (public domain) - Accessed on 4/12/2026 — Note: the outlines and veins of the diorama's tree leaves, cut out and packed by `examples/98-ultra-res-demo/tools/make_leaf_sprites.py` into `leaf_sprites.h`.

### Scanned surfaces and models (the ultra-res demo)
- [ambientCG](https://ambientcg.com) materials Rock030, Rock058, Ground037, Moss002 and Bark014, CC0 1.0 (public domain) - Accessed on 4/12/2026 — Note: their height and colour maps, packed by `examples/98-ultra-res-demo/tools/make_scans.py` into `assets/scan_*.png`, are the rock, soil, moss and bark relief.
- [Poly Haven](https://polyhaven.com) models boulder_01 and namaqualand_boulder_02, CC0 1.0 (public domain) - Accessed on 5/12/2026 — Note: their glTF, mesh and colour texture (1K) are in `examples/98-ultra-res-demo/assets/models/`; the demo makes a distance field of each at startup (`models.h`).
- [cgltf](https://github.com/jkuhlmann/cgltf) v1.15 by Johannes Kuhlmann, MIT — Note: reads the models' glTF; the demo's own submodule (`examples/98-ultra-res-demo/external/cgltf`).

### Font (the logo demo)
- [Inter](https://github.com/rsms/inter) by Rasmus Andersson and the Inter Project Authors, SIL Open Font License 1.1 - Accessed on 7/12/2026 — Note: the logo demo's letters are Inter Display Black, rasterized once by `examples/96-logo-demo/tools/make_glyphs.py` into `assets/glyphs.png`; the font itself is not in the repository, its licence is `examples/96-logo-demo/assets/OFL.txt`.

### Audio
- [miniaudio](https://github.com/mackron/miniaudio) 0.11.26 by David Reid, public domain or MIT-0 — Note: `external/miniaudio`; with its copy of [stb_vorbis](https://github.com/nothings/stb) by Sean Barrett.
- [Steam Audio](https://github.com/ValveSoftware/steam-audio) 4.8.1 by Valve, Apache 2.0 — Note: the HRTF; a prebuilt library fetched at configure time, not in the repository.
- ["Chill lofi inspired"](https://opengameart.org/content/chill-lofi-inspired) by omfgdude, CC0 1.0 (public domain) - Accessed on 23/12/2026 — Note: the audio example's song, mixed to one channel with the silence at its ends cut, `examples/74-audio/assets/chill_lofi.ogg`.
- "Phonk Type Beat", Freesound [785479](https://freesound.org/people/Koolgs/sounds/785479/) by Koolgs, CC0 1.0 (public domain) - Accessed on 23/12/2026 — Note: the audio example's other song, mixed to one channel, `examples/74-audio/assets/phonk.ogg`.
- Freesound recordings, all CC0 1.0 (public domain) - Accessed on 23/12/2026: [565716](https://freesound.org/people/ralph.whitehead/sounds/565716/) by ralph.whitehead, [813622](https://freesound.org/people/SecureSubset/sounds/813622/) by SecureSubset, [465299](https://freesound.org/people/SoftDistortionFX/sounds/465299/) by SoftDistortionFX, [179365](https://freesound.org/people/lolamadeus/sounds/179365/) by lolamadeus, [265580](https://freesound.org/people/aglinder/sounds/265580/) by aglinder, [418861](https://freesound.org/people/LittleRainySeasons/sounds/418861/) by LittleRainySeasons, [522099](https://freesound.org/people/magnuswaker/sounds/522099/) by magnuswaker, [567249](https://freesound.org/people/iwanPlays/sounds/567249/) by iwanPlays, [336023](https://freesound.org/people/adamgryu/sounds/336023/) by adamgryu, [66780](https://freesound.org/people/kevinkace/sounds/66780/) by kevinkace, [66772](https://freesound.org/people/kevinkace/sounds/66772/) by kevinkace, [443293](https://freesound.org/people/Deathscyp/sounds/443293/) by Deathscyp, [803551](https://freesound.org/people/agaisgsbs/sounds/803551/) by agaisgsbs, [723568](https://freesound.org/people/CosmoX45/sounds/723568/) by CosmoX45, [577455](https://freesound.org/people/Manim8/sounds/577455/) by Manim8, [343164](https://freesound.org/people/benjaminpotter/sounds/343164/) by benjaminpotter — Note: the audio example's steps, hits and breaks, cut and layered by `examples/74-audio/tools/make_sounds.py`.

### More

For more information on this project, visit our [README.md](/README.md)

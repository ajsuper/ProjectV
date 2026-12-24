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
- ["75 CC0 breaking / falling / hit sfx"](https://opengameart.org/content/75-cc0-breaking-falling-hit-sfx) by rubberduck, CC0 1.0 (public domain) - Accessed on 23/12/2026 — Note: the audio example's knocks and breaks, thirteen of them renamed, `examples/74-audio/assets/{wood,brick}_{hit,break}_*.ogg`.
- ["Different steps on wood, stone, leaves, gravel and mud"](https://opengameart.org/content/different-steps-on-wood-stone-leaves-gravel-and-mud) by TinyWorlds, CC0 1.0 (public domain) - Accessed on 23/12/2026 — Note: the audio example's footsteps, mixed to one channel and brought to one level, `examples/74-audio/assets/{wood,stone}_step_*.ogg`.

### More

For more information on this project, visit our [README.md](/README.md)

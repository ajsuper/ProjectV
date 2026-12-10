// The automaton's picture and its record (docs/plans/falling-sand.md, D8, D17): its cells as one grid component of
// 128^3 chunks whose tile tables are rewritten, a 16^3 block at a time, where the cells changed. The scene draws
// them, and a block asleep lives only there: the automaton reads it back from these tables when it wakes.
#pragma once

#include <array>
#include <cstdint>
#include <vector>

#include "data_structures/scene.h"
#include "utils/blob_voxels.h"
#include "utils/material.h"
#include "utils/scene_query.h"
#include "utils/tile_table.h"
#include "utils/voxel_management.h"

#include "automaton.h"

namespace falling_sand {

    constexpr int kChunk = 128;                // a chunk's cells a side
    constexpr int kBlocksPerChunk = kChunk / kBlock;
    constexpr float kVoxel = 0.05f;            // 5 cm

    struct SandScene {
        projv::ComponentHandle component = projv::INVALID_COMPONENT_HANDLE;
        int32_t grid = -1;
        core::ivec3 chunks{0};
        std::vector<projv::ChunkHandle> chunkOf;          // per chunk cell, x fastest
        std::array<uint8_t, 256> slotOf{};               // automaton material -> palette slot
        std::array<uint8_t, 256> rushOf{};               // ... while rushing (white water; 0: as slotOf)
        std::array<uint8_t, 256 * kMaxShades> shadeOf{};  // ... its shades (fire, burning wood: by age)
        std::array<uint8_t, 256> materialOfSlot{};       // palette slot -> material (shades, white water: theirs)
    };

    // What each material looks like (D2): albedo, and film's surface (water: see-through, polished; lava and fire:
    // emitters).
    struct Look {
        float r, g, b;
        float glossiness = 0.0f, transparency = 0.0f, ior = 1.0f, glow = 0.0f;
        float er = 0.0f, eg = 0.0f, eb = 0.0f;   // emission colour
    };
    inline Look lookOf(uint8_t m) {
        switch (m) {
        case mat::Stone: return {0.34f, 0.33f, 0.31f};
        case mat::Sand + 0: return {0.80f, 0.66f, 0.42f};
        case mat::Sand + 1: return {0.74f, 0.60f, 0.38f};
        case mat::Sand + 2: return {0.85f, 0.71f, 0.47f};
        case mat::Sand + 3: return {0.69f, 0.55f, 0.34f};
        case mat::Water: return {0.10f, 0.24f, 0.28f, 0.95f, 0.6f, 1.33f};
        case mat::Oil: return {0.07f, 0.05f, 0.02f, 0.9f, 0.0f, 1.47f};
        case mat::Lava: return {0.30f, 0.06f, 0.01f, 0.2f, 0.0f, 1.0f, 6.0f, 1.0f, 0.32f, 0.05f};
        case mat::Steam: return {0.85f, 0.87f, 0.90f, 0.0f, 0.7f, 1.0f};
        case mat::Fire: return {1.00f, 0.55f, 0.15f, 0.0f, 0.3f, 1.0f, 10.0f, 1.0f, 0.55f, 0.12f};
        case mat::Wood: return {0.36f, 0.22f, 0.11f};
        case mat::Burning: return {0.22f, 0.07f, 0.02f, 0.0f, 0.0f, 1.0f, 5.0f, 1.0f, 0.38f, 0.08f};
        case mat::Ash: return {0.52f, 0.51f, 0.49f};
        case mat::Oxygen: return {0.60f, 0.78f, 0.98f, 0.0f, 0.7f, 1.0f};
        case mat::FuelGas: return {0.72f, 0.86f, 0.40f, 0.0f, 0.7f, 1.0f};
        case mat::Exhaust: return {0.20f, 0.19f, 0.18f, 0.0f, 0.6f, 1.0f};   // dark, thin smoke
        case mat::Rubble: return {0.42f, 0.40f, 0.37f};
        case mat::Gunpowder: return {0.12f, 0.11f, 0.11f};
        case mat::Spawner: return {0.16f, 0.17f, 0.20f, 0.6f, 0.0f, 1.0f, 2.0f, 0.30f, 0.75f, 1.00f};   // a cyan glow
        // Glass: pale and polished, but opaque until film draws it through the peel (film-water W4); glossiness under
        // 0.85, so film does not take it for water.
        case mat::Glass: return {0.70f, 0.84f, 0.86f, 0.8f};
        default: return {1.0f, 0.0f, 1.0f};
        }
    }
    // Fire and burning wood in shades, by age (Automaton::shade): fire new from the fuel yellow-white, then orange,
    // its tips deep red; burning wood bright orange, dulling to embers before the ash.
    inline Look shadeLook(uint8_t m, int k) {
        if (m == mat::Fire) {
            static const Look fire[5] = {
                {1.00f, 0.86f, 0.50f, 0.0f, 0.3f, 1.0f, 13.0f, 1.00f, 0.82f, 0.40f},
                {1.00f, 0.68f, 0.22f, 0.0f, 0.3f, 1.0f, 11.0f, 1.00f, 0.62f, 0.16f},
                {1.00f, 0.52f, 0.12f, 0.0f, 0.3f, 1.0f, 9.0f, 1.00f, 0.46f, 0.08f},
                {0.95f, 0.36f, 0.06f, 0.0f, 0.3f, 1.0f, 7.0f, 1.00f, 0.30f, 0.04f},
                {0.80f, 0.20f, 0.04f, 0.0f, 0.3f, 1.0f, 4.5f, 0.90f, 0.15f, 0.02f}};
            return fire[std::clamp(k, 0, 4)];
        }
        static const Look burning[4] = {
            {0.24f, 0.08f, 0.02f, 0.0f, 0.0f, 1.0f, 6.0f, 1.00f, 0.50f, 0.12f},
            {0.22f, 0.07f, 0.02f, 0.0f, 0.0f, 1.0f, 4.5f, 1.00f, 0.36f, 0.07f},
            {0.18f, 0.06f, 0.02f, 0.0f, 0.0f, 1.0f, 3.0f, 0.95f, 0.26f, 0.04f},
            {0.14f, 0.05f, 0.02f, 0.0f, 0.0f, 1.0f, 1.8f, 0.80f, 0.16f, 0.02f}};
        return burning[std::clamp(k, 0, 3)];
    }

    // Rushing water -- a stream, a splash (Automaton::rushing): white water, film-water D7. Still water to film
    // (transparency over 0.3, polished), but cloudy: film fades water of transparency 0.35 about 36 times as fast as
    // the still water's 0.6, to this whiter colour.
    inline Look whiteWater() { return {0.62f, 0.72f, 0.74f, 0.9f, 0.35f, 1.33f}; }

    // The component, its palette, and one chunk per 128^3 of the automaton, made from its cells.
    inline SandScene buildScene(projv::Scene& scene, const Automaton& world) {
        SandScene s;
        s.chunks = world.size() / kChunk;
        // The grid component.
        projv::SceneGrid grid;
        grid.origin = core::vec3(0.0f);
        grid.cellSize = float(kChunk) * kVoxel;
        grid.nativeCellSize = grid.cellSize;
        grid.dims = s.chunks;
        grid.rotation = projv::core::quat(1, 0, 0, 0);
        grid.cellToChunk.assign(size_t(s.chunks.x) * size_t(s.chunks.y) * size_t(s.chunks.z), -1);
        s.grid = int32_t(scene.grids.size());
        scene.grids.push_back(std::move(grid));
        projv::ComponentRecord rec;
        rec.kind = projv::ComponentKind::Grid;
        rec.gridIndex = s.grid;
        rec.name = "falling sand";
        rec.sourcePath = "internal/falling-sand";
        s.component = projv::utils::reserveComponentSlot(scene);
        projv::utils::placeComponent(scene, s.component, std::move(rec));
        scene.grids[size_t(s.grid)].componentHandle = s.component;

        // The palette.
        const auto& materials = world.materials();
        for (size_t m = 1; m < materials.size(); ++m) {
            const Look l = lookOf(uint8_t(m));
            const uint8_t slot = projv::utils::internMaterial(scene, scene.components[s.component],
                                                              materials[m].name + std::to_string(m),
                                                              projv::packRGB10(l.r, l.g, l.b), "");
            s.slotOf[m] = slot;
            s.materialOfSlot[slot] = uint8_t(m);
            if (m == mat::Water) {
                const Look w = whiteWater();
                const uint8_t white = projv::utils::internMaterial(scene, scene.components[s.component], "white water",
                                                                   projv::packRGB10(w.r, w.g, w.b), "");
                projv::utils::setMaterialProperties(scene, s.component, white, 0u,
                                                    projv::packSurfaceWord(w.glossiness, 0.0f, w.transparency, w.ior),
                                                    projv::packExtraWord(0.0f, 0.0f, 0u));
                s.rushOf[m] = white;
                s.materialOfSlot[white] = uint8_t(m);
            }
            projv::utils::setMaterialProperties(scene, s.component, slot, projv::packRGB10(l.er, l.eg, l.eb),
                                                projv::packSurfaceWord(l.glossiness, 0.0f, l.transparency, l.ior),
                                                projv::packExtraWord(l.glow, 0.0f, 0u));
            for (int k = 0; k < std::min<int>(materials[m].shades, kMaxShades) && materials[m].shades > 1; ++k) {
                const Look h = shadeLook(uint8_t(m), k);
                const uint8_t shade = projv::utils::internMaterial(scene, scene.components[s.component],
                                                                   materials[m].name + std::to_string(m) + " shade " + std::to_string(k),
                                                                   projv::packRGB10(h.r, h.g, h.b), "");
                projv::utils::setMaterialProperties(scene, s.component, shade, projv::packRGB10(h.er, h.eg, h.eb),
                                                    projv::packSurfaceWord(h.glossiness, 0.0f, h.transparency, h.ior),
                                                    projv::packExtraWord(h.glow, 0.0f, 0u));
                s.shadeOf[m * kMaxShades + size_t(k)] = shade;
                s.materialOfSlot[shade] = uint8_t(m);
            }
        }

        // The chunks, each from its 8^3 blocks.
        projv::utils::TileBlockCells cells;
        for (int cz = 0; cz < s.chunks.z; ++cz)
            for (int cy = 0; cy < s.chunks.y; ++cy)
                for (int cx = 0; cx < s.chunks.x; ++cx) {
                    projv::utils::TileTableBuilder builder(kChunk);
                    for (int bz = 0; bz < kBlocksPerChunk; ++bz)
                        for (int by = 0; by < kBlocksPerChunk; ++by)
                            for (int bx = 0; bx < kBlocksPerChunk; ++bx) {
                                const core::ivec3 b = core::ivec3(cx, cy, cz) * kBlocksPerChunk + core::ivec3(bx, by, bz);
                                const core::ivec3 n = world.blocks();
                                world.blockMaterials(uint32_t(b.x + n.x * (b.y + n.y * b.z)), s.slotOf.data(), s.rushOf.data(), s.shadeOf.data(), cells.data());
                                builder.add(core::ivec3(bx, by, bz), cells);
                            }
                    projv::ChunkHeader hdr;
                    hdr.chunkID = 0;
                    hdr.position = core::vec3(float(cx), float(cy), float(cz)) * scene.grids[size_t(s.grid)].cellSize;
                    hdr.scale = scene.grids[size_t(s.grid)].cellSize;
                    hdr.voxelScale = kVoxel;
                    hdr.resolution = kChunk;
                    hdr.rotation = projv::core::quat(1, 0, 0, 0);
                    projv::Chunk chunk = projv::utils::createChunk(hdr);
                    const size_t lin = size_t(cx) + size_t(s.chunks.x) * (size_t(cy) + size_t(s.chunks.y) * size_t(cz));
                    chunk.gridIndex = s.grid;
                    chunk.cellIndex = int32_t(lin);
                    chunk.componentHandle = s.component;
                    chunk.alive = true;
                    projv::internChunkGeometry(scene, chunk);
                    if (chunk.geometryPoolIndex >= 0) {
                        projv::GeometryBlob& blob = scene.geometryPool[size_t(chunk.geometryPoolIndex)];
                        projv::utils::setBlobTiles(blob, builder.finish());
                        blob.dirty = true;
                    }
                    const projv::ChunkHandle h = projv::utils::allocateChunkSlot(scene, std::move(chunk));
                    scene.grids[size_t(s.grid)].cellToChunk[lin] = int32_t(h);
                    s.chunkOf.push_back(h);
                }
        return s;
    }

    // D17: the scene's chunks as the automaton's record -- a block read from its chunk's tile table (only once it
    // has been written back there). Read from the workers during a tick, when nothing writes the tables.
    inline void attachRecord(const projv::Scene& scene, const SandScene& s, Automaton& world) {
        world.setRecord(
            [&scene, chunks = s.chunks, chunkOf = s.chunkOf](core::ivec3 block, projv::utils::TileBlockCells& cells) {
                const core::ivec3 c = block / kBlocksPerChunk;
                const size_t lin = size_t(c.x) + size_t(chunks.x) * (size_t(c.y) + size_t(chunks.y) * size_t(c.z));
                const projv::Chunk& chunk = scene.chunks[chunkOf[lin]];
                if (chunk.geometryPoolIndex < 0) return cells.fill(0);
                const projv::GeometryBlob& blob = scene.geometryPool[size_t(chunk.geometryPoolIndex)];
                projv::utils::readTileBlock(projv::utils::blobTiles(blob), block - c * kBlocksPerChunk, cells);
            },
            s.materialOfSlot);
    }

    // D8: up to `budget` blocks whose cells changed, written into their chunks' tile tables (one rebuild a chunk)
    // and marked for upload. Returns how many were written.
    inline size_t writeBack(projv::Scene& scene, const SandScene& s, Automaton& world, size_t budget) {
        const std::vector<uint32_t> blocks = world.takeChanged(budget);
        if (blocks.empty()) return 0;
        // By chunk.
        std::vector<std::vector<core::ivec3>> byChunk(s.chunkOf.size());
        std::vector<std::vector<uint32_t>> indices(s.chunkOf.size());
        for (uint32_t b : blocks) {
            const core::ivec3 bc = world.blockCoord(b), c = bc / kBlocksPerChunk;
            const size_t lin = size_t(c.x) + size_t(s.chunks.x) * (size_t(c.y) + size_t(s.chunks.y) * size_t(c.z));
            byChunk[lin].push_back(bc - c * kBlocksPerChunk);
            indices[lin].push_back(b);
        }
        for (size_t lin = 0; lin < byChunk.size(); ++lin) {
            if (byChunk[lin].empty()) continue;
            projv::Chunk& chunk = scene.chunks[s.chunkOf[lin]];
            if (chunk.geometryPoolIndex < 0) continue;
            projv::GeometryBlob& blob = scene.geometryPool[size_t(chunk.geometryPoolIndex)];
            projv::utils::TileTable& table = projv::utils::editBlobTiles(blob, kChunk);
            const core::ivec3 base = (world.blockCoord(indices[lin][0]) / kBlocksPerChunk) * kBlocksPerChunk;
            const core::ivec3 n = world.blocks();
            projv::utils::editTileBlocks(table, byChunk[lin], [&](core::ivec3 local, projv::utils::TileBlockCells& cells) {
                const core::ivec3 b = base + local;
                world.blockMaterials(uint32_t(b.x + n.x * (b.y + n.y * b.z)), s.slotOf.data(), s.rushOf.data(), s.shadeOf.data(), cells.data());
            });
            blob.dirty = true;
            chunk.headerDirty = true;
        }
        return blocks.size();
    }

} // namespace falling_sand

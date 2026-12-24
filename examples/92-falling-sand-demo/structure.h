// The structure (docs/plans/falling-sand.md, D20): the automaton's static cells -- stone, wood, glass, burning wood --
// stand or fall through the engine's physics. They are copied into a hidden grid component, a StaticCollider that
// splits, its base (y = 0) holding it up. Where the automaton's structure changes the copy is rewritten, and where a
// cell of it went its support is looked at again (recheckSupportIn): what stands on nothing comes away as a body
// (BodyBroken), its cells taken out of the automaton and kept beside the body, heat and all. A body at rest is baked
// back: each voxel's cell put where the voxel lies now, a loose cell there pushed aside. No body breaks on impact.
//
// The drawn record (sand_scene.h) stays one component: the copy is the collider only, so the automaton's record and
// its reads are as they were. A body is drawn as the piece physics made (the structure's palette, which is the
// drawn one's).
#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <functional>
#include <map>
#include <unordered_map>
#include <vector>

#include "core/application.h"
#include "core/events.h"
#include "data_structures/scene.h"
#include "runtime/physics.h"
#include "runtime/scene_bridge.h"
#include "utils/blob_voxels.h"
#include "utils/editing.h"
#include "utils/scene_query.h"
#include "utils/tile_table.h"
#include "utils/voxel_management.h"

#include "automaton.h"
#include "sand_scene.h"

namespace falling_sand {

    constexpr int kStillFrames = 30;          // a body still this long (0.5 s) is baked back
    constexpr int kLongestFall = 60 * 20;     // ... and any body after 20 s, still or not
    constexpr uint32_t kCrumble = 8;          // an island this small crumbles where it was (dust): no body

    // The physics world for a scene of `cells` (D20): Tiles collision, no debris, no breaking on impact.
    inline projv::runtime::PhysicsConfig structurePhysics(core::ivec3 cells) {
        projv::runtime::PhysicsConfig c;
        const core::vec3 size = core::vec3(cells) * kVoxel;
        c.settings.worldMin = core::vec3(-4.0f, -4.0f, -4.0f);
        c.settings.worldMax = size + core::vec3(4.0f, 8.0f, 4.0f);
        c.collision.representation = projv::utils::CollisionRepresentation::Tiles;
        c.maxPieces = 256;
        c.dustVoxels = kCrumble;
        // From each change outward: a whole pass over 8M cells was 140 ms, after every cell that burnt away.
        c.fracture.wholeIslandCells = 0;
        return c;
    }

    struct StructureStats {
        size_t synced = 0;        // blocks of the copy rewritten
        size_t rechecked = 0;     // ... whose support was looked at again
        size_t falls = 0, fallen = 0, crumbled = 0;   // bodies made, their cells, cells crumbled
        size_t baked = 0, bakedCells = 0, lost = 0;   // bodies baked back, their cells, cells with nowhere to go
        double syncMs = 0.0, bakeMs = 0.0;
    };

    class Structure {
    public:
        // Before the first frame: the bridge and physics, with the structure's world.
        static void install(projv::Application& app, core::ivec3 cells) {
            projv::runtime::installSceneBridge(app);
            projv::runtime::installPhysics(app, structurePhysics(cells));
        }

        Structure(projv::Application& app, projv::Scene& scene, const SandScene& drawn, Automaton& world)
            : app_(app), world_(&world) {
            app_.events().on<projv::BodyBroken>([this](const projv::BodyBroken& e) { broken(e); });
            app_.events().on<projv::PiecesCleared>([this](const projv::PiecesCleared& e) {
                for (projv::Entity p : e.entities)   // the budget's oldest are baked at once, not dropped
                    if (app_.world.valid(p)) { app_.world.remove<projv::Piece>(p); early_.push_back(p); }
            });
            build(scene, drawn);
        }

        // A new automaton in the old one's place (the window's maps): every body dropped, the copy made again from it.
        void reset(projv::Scene& scene, Automaton& world) {
            for (auto& [e, piece] : pieces_)
                if (app_.world.valid(e)) app_.world.destroy(e);
            pieces_.clear();
            early_.clear();
            world_ = &world;
            world.takeStructureChanged();
            fill(scene);
        }

        // Called before the physics step changes the automaton's cells (a piece coming away): what must be done first
        // (D10: the tick beside the frame waited for).
        void beforeBreaking(std::function<void()> fn) { beforeBreaking_ = std::move(fn); }

        const StructureStats& stats() const { return stats_; }
        size_t falling() const { return pieces_.size(); }
        projv::Entity entity() const { return entity_; }
        projv::ComponentHandle component() const { return component_; }

        // After the automaton's ticks: the copy rewritten where the structure changed, and the support looked at
        // again round each block where a cell of it went.
        void sync(projv::Scene& scene) {
            const std::vector<uint32_t> blocks = world_->takeStructureChanged();
            if (blocks.empty()) return;
            const auto t0 = std::chrono::steady_clock::now();
            std::map<size_t, std::vector<std::pair<core::ivec3, projv::utils::TileBlockCells>>> byChunk;
            projv::utils::TileBlockCells was, now;
            for (uint32_t b : blocks) {
                const core::ivec3 bc = world_->blockCoord(b), c = bc / kBlocksPerChunk, local = bc - c * kBlocksPerChunk;
                const size_t lin = size_t(c.x) + size_t(chunks_.x) * (size_t(c.y) + size_t(chunks_.y) * size_t(c.z));
                const projv::Chunk& chunk = scene.chunks[chunkOf_[lin]];
                if (chunk.geometryPoolIndex < 0) continue;
                projv::utils::readTileBlock(projv::utils::blobTiles(scene.geometryPool[size_t(chunk.geometryPoolIndex)]), local, was);
                cellsOf(bc, now);
                if (was == now) continue;
                bool went = false;
                for (size_t i = 0; i < now.size() && !went; ++i) went = was[i] != 0 && now[i] == 0;
                if (went) {
                    projv::runtime::recheckSupportIn(app_.world, entity_, bc * kBlock - 1, bc * kBlock + kBlock);
                    stats_.rechecked++;
                }
                byChunk[lin].push_back({local, now});
            }
            for (auto& [lin, list] : byChunk) {
                projv::Chunk& chunk = scene.chunks[chunkOf_[lin]];
                projv::GeometryBlob& blob = scene.geometryPool[size_t(chunk.geometryPoolIndex)];
                std::vector<core::ivec3> ops;
                for (const auto& [local, cells] : list) ops.push_back(local);
                projv::utils::editTileBlocks(projv::utils::editBlobTiles(blob, kChunk), ops,
                                             [&](core::ivec3 local, projv::utils::TileBlockCells& cells) {
                                                 for (const auto& [l, c] : list)
                                                     if (l == local) { cells = c; return; }
                                             });
                blob.dirty = true;
                stats_.synced += list.size();
            }
            stats_.syncMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        }

        // After physics has stepped: bodies at rest (or the budget's oldest, or any after kLongestFall) baked back.
        // `all`: every body, now.
        void bake(projv::Scene& scene, bool all = false) {
            std::vector<projv::Entity> ready;
            for (projv::Entity e : early_) if (pieces_.count(e)) ready.push_back(e);
            early_.clear();
            std::vector<projv::Entity> gone;
            for (auto& [e, piece] : pieces_) {
                if (!app_.world.valid(e)) { gone.push_back(e); continue; }   // left the world: its cells are lost
                piece.age++;
                if (all || piece.age > kLongestFall) { ready.push_back(e); continue; }
                if (!projv::runtime::hasBody(app_.world, e)) continue;
                const projv::runtime::BodyState st = projv::runtime::bodyPose(app_.world, e);
                const bool still = !st.awake || (glm::length(st.linearVelocity) < 0.05f && glm::length(st.angularVelocity) < 0.2f);
                piece.still = still ? piece.still + 1 : 0;
                if (piece.still >= kStillFrames) ready.push_back(e);
            }
            for (projv::Entity e : gone) {
                stats_.lost += pieces_[e].cells.size();
                pieces_.erase(e);
            }
            if (ready.empty()) return;
            const auto t0 = std::chrono::steady_clock::now();
            std::sort(ready.begin(), ready.end());
            ready.erase(std::unique(ready.begin(), ready.end()), ready.end());
            for (projv::Entity e : ready) {
                auto it = pieces_.find(e);
                if (it == pieces_.end()) continue;
                bakeOne(scene, e, it->second);
                pieces_.erase(it);
                app_.world.destroy(e);
                stats_.baked++;
            }
            stats_.bakeMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        }

    private:
        // A body's cells, kept while it falls: by voxel of the structure (where it was), and where its chunks' voxels
        // were then (a chunk's voxel v was at v + offset).
        struct Fallen {
            std::unordered_map<uint64_t, Cell> cells;
            std::vector<std::pair<projv::ChunkHandle, core::ivec3>> chunks;
            int age = 0, still = 0;
        };
        static uint64_t key(core::ivec3 p) {
            return (uint64_t(uint32_t(p.x) & 0x1fffff) << 42) | (uint64_t(uint32_t(p.y) & 0x1fffff) << 21) | uint64_t(uint32_t(p.z) & 0x1fffff);
        }

        // The structure's cells of block `bc`, as the copy holds them: the drawn palette's slot of each static cell's
        // material, + 1 -- burning wood as wood, and no shade (a flame's age does not rewrite the collider; a body in
        // flight is drawn as the copy has it, its cells' own state kept beside it).
        void cellsOf(core::ivec3 bc, projv::utils::TileBlockCells& out) const {
            const core::ivec3 o = bc * kBlock;
            const auto& materials = world_->materials();
            for (int z = 0; z < kBlock; ++z)
                for (int y = 0; y < kBlock; ++y)
                    for (int x = 0; x < kBlock; ++x) {
                        uint8_t m = world_->cell(o + core::ivec3(x, y, z)).material;
                        if (m == mat::Burning) m = mat::Wood;   // lit or not, it collides the same: no rebuild as fire spreads
                        out[size_t(x + kBlock * (y + kBlock * z))] =
                            materials[m].kind == Kind::Static ? uint16_t(slotOf_[m] + 1) : uint16_t(0);
                    }
        }

        void build(projv::Scene& scene, const SandScene& drawn) {
            chunks_ = drawn.chunks;
            slotOf_ = drawn.slotOf;
            projv::SceneGrid grid = scene.grids[size_t(drawn.grid)];
            grid.cellToChunk.assign(grid.cellToChunk.size(), -1);
            const int32_t gi = int32_t(scene.grids.size());
            scene.grids.push_back(std::move(grid));
            projv::ComponentRecord rec;
            rec.kind = projv::ComponentKind::Grid;
            rec.gridIndex = gi;
            rec.name = "falling sand structure";
            rec.sourcePath = "internal/falling-sand-structure";
            rec.materialPalette = scene.components[drawn.component].materialPalette;   // the drawn look: pieces draw as it
            component_ = projv::utils::reserveComponentSlot(scene);
            projv::utils::placeComponent(scene, component_, std::move(rec));
            scene.grids[size_t(gi)].componentHandle = component_;
            for (size_t lin = 0; lin < drawn.chunkOf.size(); ++lin) {
                projv::Chunk chunk = projv::utils::createChunk(scene.chunks[drawn.chunkOf[lin]].header);
                chunk.gridIndex = gi;
                chunk.cellIndex = int32_t(lin);
                chunk.componentHandle = component_;
                chunk.alive = true;
                projv::internChunkGeometry(scene, chunk);
                const projv::ChunkHandle h = projv::utils::allocateChunkSlot(scene, std::move(chunk));
                scene.grids[size_t(gi)].cellToChunk[lin] = int32_t(h);
                chunkOf_.push_back(h);
            }
            fill(scene);
            projv::utils::setComponentRendered(scene, component_, false);
            entity_ = projv::runtime::spawnComponent(app_.world, component_);
            projv::StaticCollider collider;
            collider.splits = true;
            collider.anchorBase = true;   // the floor's y = 0
            app_.world.emplace_or_replace<projv::StaticCollider>(entity_, collider);
        }

        // Every chunk of the copy made from the automaton's cells.
        void fill(projv::Scene& scene) {
            projv::utils::TileBlockCells cells;
            for (int cz = 0; cz < chunks_.z; ++cz)
                for (int cy = 0; cy < chunks_.y; ++cy)
                    for (int cx = 0; cx < chunks_.x; ++cx) {
                        projv::utils::TileTableBuilder builder(kChunk);
                        for (int bz = 0; bz < kBlocksPerChunk; ++bz)
                            for (int by = 0; by < kBlocksPerChunk; ++by)
                                for (int bx = 0; bx < kBlocksPerChunk; ++bx) {
                                    cellsOf(core::ivec3(cx, cy, cz) * kBlocksPerChunk + core::ivec3(bx, by, bz), cells);
                                    builder.add(core::ivec3(bx, by, bz), cells);
                                }
                        const size_t lin = size_t(cx) + size_t(chunks_.x) * (size_t(cy) + size_t(chunks_.y) * size_t(cz));
                        const projv::Chunk& chunk = scene.chunks[chunkOf_[lin]];
                        if (chunk.geometryPoolIndex >= 0) {
                            projv::GeometryBlob& blob = scene.geometryPool[size_t(chunk.geometryPoolIndex)];
                            projv::utils::setBlobTiles(blob, builder.finish());
                            blob.dirty = true;
                        }
                    }
        }

        // Inside the physics step: what came away from the structure. Its cells leave the automaton, kept beside the
        // body; what crumbled (dust) is loose where it was -- stone rubble, wood ash, glass sand.
        void broken(const projv::BodyBroken& e) {
            if (e.entity != entity_) return;
            if (beforeBreaking_) beforeBreaking_();
            projv::Scene& scene = app_.world.ctx().get<projv::Scene>();
            for (core::ivec3 v : e.dust) {
                const MaterialProps& m = world_->materials()[world_->cell(v).material];
                if (m.kind != Kind::Static) continue;
                const uint8_t to = m.breaksTo ? m.breaksTo : uint8_t(mat::Ash);
                world_->set(v, to == mat::Sand ? sandAt(v) : to);
                stats_.crumbled++;
            }
            for (size_t i = 0; i < e.pieces.size(); ++i) {
                Fallen f;
                auto take = [&](core::ivec3 v) { f.cells.emplace(key(v), world_->takeCell(v)); };
                if (i < e.pieceVoxels.size())
                    for (core::ivec3 v : e.pieceVoxels[i]) take(v);
                if (i < e.pieceBlocks.size())
                    for (const projv::utils::VoxelBlock& b : e.pieceBlocks[i]) projv::utils::forEachBlockVoxel(b, [&](core::ivec3 v, uint8_t) { take(v); });
                // Where its chunks' voxels were: the piece's chunks lie in the structure's frame (no turn), offset.
                const projv::VoxelComponent* link = app_.world.try_get<projv::VoxelComponent>(e.pieces[i]);
                if (link) {
                    const projv::ComponentRecord& rec = scene.components[link->handle];
                    std::vector<projv::ChunkHandle> handles;
                    if (rec.kind == projv::ComponentKind::Chunk) handles.push_back(rec.chunkHandle);
                    else if (rec.kind == projv::ComponentKind::Grid && rec.gridIndex >= 0)
                        for (int32_t c : scene.grids[size_t(rec.gridIndex)].cellToChunk) if (c >= 0) handles.push_back(projv::ChunkHandle(c));
                    for (projv::ChunkHandle h : handles) {
                        const core::vec3 at = scene.chunks[h].header.position / kVoxel;
                        f.chunks.push_back({h, core::ivec3(int(std::lround(at.x)), int(std::lround(at.y)), int(std::lround(at.z)))});
                    }
                }
                stats_.falls++;
                stats_.fallen += f.cells.size();
                pieces_[e.pieces[i]] = std::move(f);
            }
        }

        // A body's cells put back where its voxels lie now (each voxel's centre, rounded down), in its voxels' order.
        void bakeOne(projv::Scene& scene, projv::Entity, Fallen& f) {
            for (const auto& [h, offset] : f.chunks) {
                const projv::Chunk& chunk = scene.chunks[h];
                if (!chunk.alive || chunk.geometryPoolIndex < 0) continue;
                const auto tiles = projv::utils::shareBlobTiles(scene.geometryPool[size_t(chunk.geometryPoolIndex)]);
                if (!tiles) continue;
                const int res = int(tiles->resolution);
                const float vs = chunk.header.scale / float(std::max(chunk.header.resolution, 1u));
                const core::vec3 origin = chunk.header.position / kVoxel;
                const glm::mat3 axes = glm::mat3_cast(chunk.header.rotation) * (vs / kVoxel);
                projv::utils::forEachTileVoxelIn(*tiles, core::ivec3(0), core::ivec3(res - 1), [&](core::ivec3 v, uint8_t slot) {
                    const core::vec3 w = origin + axes * (core::vec3(v) + core::vec3(0.5f));
                    const core::ivec3 to(int(std::floor(w.x)), int(std::floor(w.y)), int(std::floor(w.z)));
                    auto it = f.cells.find(key(v + offset));
                    Cell c;
                    if (it != f.cells.end()) c = it->second;
                    else c.material = world_->materials().size() > 0 ? materialOfSlot(slot) : uint8_t(mat::Stone);
                    for (int a = 0; a < 3; ++a) c.velocity[a] = 0;
                    if (world_->putCell(to, c)) stats_.bakedCells++;
                    else stats_.lost++;
                });
            }
        }
        uint8_t materialOfSlot(uint8_t slot) const {
            for (size_t m = 0; m < slotOf_.size(); ++m)
                if (slotOf_[m] == slot && m > 0) return uint8_t(m);
            return mat::Stone;
        }

        projv::Application& app_;
        Automaton* world_;
        std::function<void()> beforeBreaking_;
        projv::ComponentHandle component_ = projv::INVALID_COMPONENT_HANDLE;
        projv::Entity entity_ = projv::NullEntity;
        core::ivec3 chunks_{0};
        std::vector<projv::ChunkHandle> chunkOf_;
        std::array<uint8_t, 256> slotOf_{};
        std::map<projv::Entity, Fallen> pieces_;
        std::vector<projv::Entity> early_;
        StructureStats stats_;
    };

} // namespace falling_sand

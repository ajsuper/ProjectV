// The Terraformer's physics (docs/plans/terraformer.md, D13, D14, D34-D36): the ground as one StaticCollider that
// splits, what an edit undercuts falling as bodies that break where they land, and pieces at rest baked back into
// the ground. Off by default: P (or TERRA_PHYSICS=1) turns it on, and off costs nothing -- no collider, no body.
#pragma once

#include <algorithm>
#include <chrono>
#include <cmath>
#include <map>
#include <optional>
#include <shared_mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include "core/application.h"
#include "core/events.h"
#include "runtime/physics.h"
#include "runtime/physics/physics_world.h"
#include "runtime/scene_bridge.h"
#include "utils/blob_voxels.h"
#include "utils/loose_bvh.h"
#include "utils/tile_table.h"

#include "sculpt.h"
#include "world.h"

namespace terra {
    // The physics world: Tiles collision (the ground's tile tables read in place, nothing built per voxel), pieces
    // of 32^3 voxels or fewer cheap debris, 300 pieces at most (D13).
    inline projv::runtime::PhysicsConfig physicsConfig(float size) {
        projv::runtime::PhysicsConfig c;
        c.settings.worldMin = vec3(-40.0f, -40.0f, -40.0f);
        c.settings.worldMax = vec3(size + 40.0f, float(HEIGHT) * VOXEL + 60.0f, size + 40.0f);
        c.collision.representation = projv::utils::CollisionRepresentation::Tiles;
        // The island's 512 voxels are 8 m^3 at its 25 cm; at 5 cm the same count is a fist. A piece up to 1.6 m across
        // (32^3 voxels) is debris here: a cap's landing made 228 bodies of 512+ voxels whose solver steps took 60 ms.
        c.debris.maxVoxels = 32768;
        c.debris.seconds = 600.0f;   // baked back once at rest, long before (D13): never dropped with its voxels
        c.maxPieces = 300;
        c.fracture.minImpactBreak = 2.0f;
        return c;
    }

    // The ground's collider: what an edit leaves standing on nothing falls; the lowest row of cells (6.4 m, granite
    // placeholders under every column, which Lower never reaches) holds it up (anchorBase). The ground itself does not
    // break where something lands on it (a cap's landing struck it into 200k-voxel passes); what falls does
    // (GroundPhysics gives the pieces breaksOnImpact).
    inline projv::StaticCollider groundCollider() {
        projv::StaticCollider c;
        c.splits = true;
        c.anchorBase = true;
        c.breaksOnImpact = false;
        return c;
    }

    // Where a carved ball may have cut something loose (D35): the voxel over the ball's top in each column whose
    // ground stood higher than that before the carve -- the underside of what was over the hole -- every other
    // column. A bowl carved from the open surface has none. Ground voxel coordinates (the ground grid's origin is 0).
    inline std::vector<ivec3> ceilingSeeds(const Terrain& t, float cx, float cy, float cz, float radius) {
        std::vector<ivec3> out;
        const float r = radius / VOXEL, x0 = cx / VOXEL, y0 = cy / VOXEL, z0 = cz / VOXEL;
        const int ax = std::max(0, int(std::floor(x0 - r))), bx = std::min(t.nx - 1, int(std::ceil(x0 + r)));
        const int az = std::max(0, int(std::floor(z0 - r))), bz = std::min(t.nz - 1, int(std::ceil(z0 + r)));
        for (int z = az & ~1; z <= bz; z += 2)
            for (int x = ax & ~1; x <= bx; x += 2) {
                const float dx = float(x) + 0.5f - x0, dz = float(z) + 0.5f - z0, d2 = r * r - dx * dx - dz * dz;
                if (d2 <= 0.0f) continue;
                const float half = std::sqrt(d2);
                const int top = int(std::floor(y0 + half - 0.5f)) + 1;   // the first voxel over the ball in this column
                const int bottom = int(std::ceil(y0 - half - 0.5f));
                const int h = t.height[t.column(x, z)];
                if (top < h && bottom < h && top >= 0) out.push_back(ivec3(x, top, z));
            }
        return out;
    }

    struct PhysicsNumbers {
        double warmMs = 0.0;            // the blobs' bounds, on the workers
        double shapesMs = 0.0;          // the chunks' shapes, a few milliseconds a frame
        int    shapeFrames = 0;
        double bodyMs = 0.0;            // the step that made the ground's body
        double lastStepMs = 0.0;        // the last frame's fixed steps (physics and all)
        double changedStepMs = 0.0, changedStepWorst = 0.0;   // steps after the ground changed: rebuild and support
        int    changedSteps = 0;
        size_t falls = 0, fallenVoxels = 0, baked = 0, bakedVoxels = 0, recut = 0, dustVoxels = 0;
        double bakeMs = 0.0, cutMs = 0.0;
    };

    // The ground's physics, one per world. Main thread only.
    class GroundPhysics {
    public:
        enum class State { Off, Warming, On };

        GroundPhysics(projv::Application& app, Terrain& t, WorldScene& ws, Sculptor& s, Workers& w)
            : app_(app), t_(t), ws_(ws), sculptor_(s), workers_(w) {
            app_.events().on<projv::BodyBroken>([this](const projv::BodyBroken& e) { broken(e); });
            app_.events().on<projv::PiecesCleared>([this](const projv::PiecesCleared& e) {
                // The budget's oldest bake early (D13): kept from the budget, baked at the next chance.
                for (projv::Entity p : e.entities)
                    if (app_.world.valid(p)) { app_.world.remove<projv::Piece>(p); early_.push_back(p); }
            });
        }

        // The physics world, the materials; before the first frame (the systems are added once).
        static void install(projv::Application& app, float size, const std::string& materials) {
            projv::runtime::installSceneBridge(app);
            projv::runtime::installPhysics(app, physicsConfig(size));
            projv::runtime::installImpactFracture(app);
            if (!projv::runtime::loadPhysicsMaterials(app.world, materials))
                projv::core::error("terraformer: {} did not load; nothing will break", materials);
        }

        State state() const { return state_; }
        float progress() const { return chunks_.empty() ? 0.0f : float(next_) / float(chunks_.size()); }
        bool  on() const { return state_ == State::On; }
        const PhysicsNumbers& numbers() const { return numbers_; }
        projv::Entity ground() const { return ground_; }

        // Pieces and debris alive now.
        size_t livePieces() const {
            size_t n = 0;
            for (auto e : app_.world.view<projv::Piece>()) { (void)e; n++; }
            return n;
        }
        size_t liveDebris() const {
            size_t n = 0;
            for (auto e : app_.world.view<projv::Debris>()) { (void)e; n++; }
            return n;
        }

        // P: on starts warming the collider (bounds on the workers, then shapes a few milliseconds a frame); off drops
        // it, after baking every piece where it is.
        void setEnabled(bool on) {
            if (on && state_ == State::Off) {
                state_ = State::Warming;
                warmed_ = false;
                chunks_.clear();
                next_ = 0;
                numbers_.shapesMs = 0.0;
                numbers_.shapeFrames = 0;
            } else if (!on && state_ != State::Off) {
                wantOff_ = true;
            }
        }

        // Each frame, before the sculptor may start a tick. `busy`: a tick's job is running (the ground may not be
        // written: its install would undo it). `sculpting`: a brush is held or the ground is settling -- the ground
        // is rewritten every tick, and its body is rebuilt once a second rather than after every tick (D37).
        void update(double dt, bool busy, bool sculpting = false) {
            projv::Scene& scene = app_.world.ctx().get<projv::Scene>();
            pace(dt, sculpting);
            if (state_ == State::Warming && !busy) warm(scene);
            if (busy) return;
            settleCuts(scene);
            if (state_ != State::Off) bake(scene, dt, wantOff_);
            if (wantOff_ && livePieces() == 0 && liveDebris() == 0) {
                if (app_.world.valid(ground_)) {
                    projv::runtime::holdVoxelChanges(app_.world, ground_, false);
                    app_.world.remove<projv::StaticCollider>(ground_);
                }
                holding_ = false;
                state_ = State::Off;
                wantOff_ = false;
                seeds_.clear();
            }
        }

        // A tick's install is in (main thread, right after poll): what physics cut from the cells it wrote is cut
        // again, and the support under what the tick carved is looked at (D35).
        void installed() {
            projv::Scene& scene = app_.world.ctx().get<projv::Scene>();
            settleCuts(scene);
            touched_ = true;
            if (state_ == State::On && !seeds_.empty() && app_.world.valid(ground_))
                projv::runtime::recheckSupport(app_.world, ground_, seeds_);
            seeds_.clear();
        }

        // A carving tick is starting: where to look after it is installed.
        void carving(float x, float y, float z, float radius) {
            if (state_ != State::On) return;
            std::shared_lock lock(sculptor_.heightLock());
            std::vector<ivec3> s = ceilingSeeds(t_, x, y, z, radius);
            seeds_.insert(seeds_.end(), s.begin(), s.end());
        }

        // The time the last frame's fixed steps took (the caller times them); counted as a changed step when the ground
        // was written since the last.
        void stepped(double ms) {
            if (ms <= 0.0) return;   // no fixed step this frame
            const bool groundChanged = touched_;
            touched_ = false;
            numbers_.lastStepMs = ms;
            // The first step that finds the ground's body made it.
            if (state_ == State::On && !bodyTimed_ && projv::runtime::hasBody(app_.world, ground_)) { numbers_.bodyMs = ms; bodyTimed_ = true; }
            else if (groundChanged && state_ == State::On) {
                numbers_.changedStepMs += ms;
                numbers_.changedStepWorst = std::max(numbers_.changedStepWorst, ms);
                numbers_.changedSteps++;
            }
        }

    private:
        // D37: a tick's install rebuilt the ground's body (24-60 ms) every tick -- doubling a held brush's latency.
        // While the ground is being sculpted its changes are held, and let through once a second and when it ends.
        void pace(double dt, bool sculpting) {
            if (state_ != State::On || !app_.world.valid(ground_)) return;
            const uint64_t step = app_.time().fixedStep;
            if (holding_) {
                heldFor_ += dt;
                if (!sculpting || heldFor_ >= 1.0) {
                    projv::runtime::holdVoxelChanges(app_.world, ground_, false);
                    holding_ = false;
                    releasedAt_ = step;
                }
            } else if (sculpting && step > releasedAt_) {
                projv::runtime::holdVoxelChanges(app_.world, ground_, true);
                holding_ = true;
                heldFor_ = 0.0;
            }
        }

        // ---- Turning on ----

        void warm(projv::Scene& scene) {
            const auto t0 = std::chrono::steady_clock::now();
            if (!warmed_) {
                // Every ground blob's content bounds, which the body's first build asks for chunk by chunk (110 ms
                // on one thread at 512 m): on the workers, each blob by one of them.
                std::vector<size_t> blobs;
                std::vector<char> seen(scene.geometryPool.size(), 0);
                const projv::SceneGrid& g = scene.grids[size_t(ws_.groundGrid)];
                for (int32_t h : g.cellToChunk) {
                    if (h < 0) continue;
                    const int32_t p = scene.chunks[size_t(h)].geometryPoolIndex;
                    if (p < 0 || seen[size_t(p)]) continue;
                    seen[size_t(p)] = 1;
                    blobs.push_back(size_t(p));
                    chunks_.push_back(projv::ChunkHandle(h));
                }
                workers_.forEach(blobs.size(), [&](size_t i) {
                    ivec3 lo, hi;
                    projv::utils::blobContentBounds(scene.geometryPool[blobs[i]], lo, hi);
                });
                // The shape cache's key, as the body's build will ask it (runtime's voxelParts).
                slots_.fill(0);
                const auto& palette = scene.components[ws_.ground].materialPalette;
                for (size_t i = 0; i < palette.size() && i < slots_.size(); i++)
                    slots_[i] = projv::runtime::physicsMaterialIndex(app_.world, palette[i].physics);
                size_t parts = 0;
                for (int32_t h : g.cellToChunk) parts += h >= 0;
                idBits_ = 32;
                for (size_t n = 1; n < parts; n <<= 1) idBits_--;
                warmed_ = true;
                numbers_.warmMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
                return;
            }
            // The shapes, 4 ms a frame: the same ones the body's build would make in one frame (80 ms at 512 m).
            projv::runtime::PhysicsWorld& sim = projv::runtime::physicsWorld(app_.world);
            const projv::utils::CollisionParams params = physicsConfig(1.0f).collision;
            const float density = projv::runtime::BodyDesc{}.density;
            while (next_ < chunks_.size()) {
                const projv::Chunk& c = scene.chunks[chunks_[next_]];
                if (c.alive && c.geometryPoolIndex >= 0)
                    sim.voxelShape(scene.geometryPool[size_t(c.geometryPoolIndex)], c.header.resolution, params, &slots_, density, idBits_, false);
                next_++;
                if (std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() > 4.0) break;
            }
            numbers_.shapesMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            numbers_.shapeFrames++;
            if (next_ < chunks_.size()) return;
            // Warm: the collider. The body is made at the next fixed step.
            if (!app_.world.valid(ground_)) ground_ = projv::runtime::spawnComponent(app_.world, ws_.ground);
            app_.world.emplace_or_replace<projv::StaticCollider>(ground_, groundCollider());
            state_ = State::On;
            bodyTimed_ = false;
        }

        // ---- What fell away ----

        void broken(const projv::BodyBroken& e) {
            if (e.entity != ground_) {   // a piece broke where it landed: what it cut as dust is gone
                numbers_.dustVoxels += e.dust.size();
                return;
            }
            for (projv::Entity p : e.pieces)
                if (projv::RigidBody* rb = app_.world.try_get<projv::RigidBody>(p)) rb->breaksOnImpact = true;
            numbers_.falls++;
            auto take = [&](const std::vector<ivec3>& voxels) {
                numbers_.fallenVoxels += voxels.size();
                cut_.insert(cut_.end(), voxels.begin(), voxels.end());
            };
            for (const auto& v : e.pieceVoxels) take(v);
            for (const auto& v : e.debrisVoxels) take(v);
            take(e.dust);
        }

        // The ground cut by physics: still empty where a tick's install wrote the cell back (cut again), and the
        // heightmap's tops come down to the voxels (D9). The settle looks at the columns round them.
        void settleCuts(projv::Scene& scene) {
            if (cut_.empty()) return;
            const auto t0 = std::chrono::steady_clock::now();
            std::map<size_t, std::vector<projv::utils::TileEdit>> byCell;
            std::set<uint32_t> columns;
            for (ivec3 v : cut_) {
                if (v.x < 0 || v.z < 0 || v.y < 0 || v.x >= t_.nx || v.z >= t_.nz || v.y >= HEIGHT) continue;
                columns.insert(uint32_t(t_.column(v.x, v.z)));
                const size_t cell = ws_.cellIndex(v.x / CELL, v.y / CELL, v.z / CELL);
                const auto tiles = cellTiles(scene, ws_.groundGrid, cell);
                if (tiles && projv::utils::tileTableVoxel(*tiles, ivec3(v.x % CELL, v.y % CELL, v.z % CELL)))
                    byCell[cell].push_back({ivec3(v.x % CELL, v.y % CELL, v.z % CELL), false, 0});
            }
            cut_.clear();
            for (auto& [cell, edits] : byCell) {
                const int32_t h = scene.grids[size_t(ws_.groundGrid)].cellToChunk[cell];
                if (h < 0) continue;
                const int32_t pool = scene.chunks[size_t(h)].geometryPoolIndex;
                if (pool < 0 || pool == ws_.placeholderBlob) continue;
                projv::utils::applyTileEdits(projv::utils::editBlobTiles(scene.geometryPool[size_t(pool)], CELL), edits);
                scene.geometryPool[size_t(pool)].dirty = true;
                numbers_.recut += edits.size();
            }
            lowerTops(scene, columns);
            touched_ = true;
            numbers_.cutMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        }

        bool solidAt(const projv::Scene& scene, int x, int y, int z) const {
            const auto tiles = cellTiles(scene, ws_.groundGrid, ws_.cellIndex(x / CELL, y / CELL, z / CELL));
            return tiles && projv::utils::tileTableVoxel(*tiles, ivec3(x % CELL, y % CELL, z % CELL));
        }

        void lowerTops(const projv::Scene& scene, const std::set<uint32_t>& columns) {
            std::unique_lock lock(sculptor_.heightLock());
            for (uint32_t c : columns) {
                const int x = int(c % uint32_t(t_.nx)), z = int(c / uint32_t(t_.nx));
                int h = t_.height[c];
                while (h > 0 && !solidAt(scene, x, h - 1, z)) h--;
                if (h != t_.height[c]) { t_.height[c] = uint16_t(h); sculptor_.activate(c); }
            }
        }

        // ---- Baking back (D13) ----

        // A piece still for 3 s (debris at rest), one the budget let go, or every one when physics is turning off: its
        // voxels written into the ground at their rounded places, the entity gone.
        void bake(projv::Scene& scene, double dt, bool all) {
            std::vector<projv::Entity> ready;
            for (projv::Entity e : early_) if (app_.world.valid(e)) ready.push_back(e);
            early_.clear();
            for (auto [e, piece] : app_.world.view<projv::Piece>().each()) {
                (void)piece;
                if (all) { ready.push_back(e); continue; }
                if (app_.world.all_of<projv::Debris>(e)) continue;   // below
                if (!projv::runtime::hasBody(app_.world, e)) continue;
                float& asleep = asleep_[e];
                // Asleep, or as good as: a pile's pieces keep each other awake at a few cm/s, and every bake changes the
                // ground under them, which wakes what it touches -- asleep alone, a pile never baked.
                const projv::runtime::BodyState st = projv::runtime::bodyPose(app_.world, e);
                const bool still = !st.awake || (glm::length(st.linearVelocity) < 0.05f && glm::length(st.angularVelocity) < 0.2f);
                asleep = still ? asleep + float(dt) : 0.0f;
                if (asleep > 3.0f) ready.push_back(e);
            }
            // Debris at rest, or rolling still after 10 s (down a long slope, a few voxels at a few dm/s): baked where it is.
            const uint64_t tick = projv::runtime::physicsWorld(app_.world).tick();
            for (auto [e, d] : app_.world.view<projv::Debris>().each())
                if (all || d.resting || tick > d.madeAt + 600) ready.push_back(e);
            if (ready.empty()) return;
            std::sort(ready.begin(), ready.end());
            ready.erase(std::unique(ready.begin(), ready.end()), ready.end());
            const auto t0 = std::chrono::steady_clock::now();
            // The ground's slot for each material name.
            std::unordered_map<std::string, uint8_t> groundSlot;
            const auto& palette = scene.components[ws_.ground].materialPalette;
            for (size_t i = 0; i < palette.size(); i++) groundSlot.emplace(palette[i].name, uint8_t(i));
            std::map<size_t, std::vector<projv::utils::TileEdit>> byCell;
            std::set<uint32_t> columns;
            std::vector<std::pair<uint32_t, int>> tops;
            for (projv::Entity e : ready) {
                const projv::VoxelComponent* link = app_.world.try_get<projv::VoxelComponent>(e);
                if (link && projv::utils::isComponentAlive(scene, link->ref())) {
                    // A piece is a chunk, or a grid of them when it is big (a fallen cap).
                    std::vector<projv::ChunkHandle> pieceChunks;
                    const projv::ComponentRecord& rec = scene.components[link->handle];
                    if (rec.kind == projv::ComponentKind::Chunk && rec.chunkHandle < scene.chunks.size()) pieceChunks.push_back(rec.chunkHandle);
                    else if (rec.kind == projv::ComponentKind::Grid && rec.gridIndex >= 0)
                        for (int32_t c : scene.grids[size_t(rec.gridIndex)].cellToChunk) if (c >= 0) pieceChunks.push_back(projv::ChunkHandle(c));
                    for (projv::ChunkHandle ch : pieceChunks) {
                        const projv::Chunk& chunk = scene.chunks[ch];
                        if (chunk.alive && chunk.geometryPoolIndex >= 0) {
                            const float vs = chunk.header.scale / float(std::max(chunk.header.resolution, 1u));
                            const auto& own = scene.components[link->handle].materialPalette;
                            const projv::utils::TileTable& tiles = projv::utils::blobTiles(scene.geometryPool[size_t(chunk.geometryPoolIndex)]);
                            const int res = int(tiles.resolution);
                            projv::utils::forEachTileVoxelIn(tiles, ivec3(0), ivec3(res - 1), [&](ivec3 v, uint8_t s) {
                                const vec3 w = chunk.header.position + chunk.header.rotation * ((vec3(v) + vec3(0.5f)) * vs);
                                const ivec3 g(int(std::floor(w.x / VOXEL)), int(std::floor(w.y / VOXEL)), int(std::floor(w.z / VOXEL)));
                                if (g.x < 0 || g.z < 0 || g.y < 0 || g.x >= t_.nx || g.z >= t_.nz || g.y >= HEIGHT) return;
                                uint8_t slot = ws_.slot[size_t(Soil)];
                                if (s < own.size())
                                    if (auto it = groundSlot.find(own[s].name); it != groundSlot.end()) slot = it->second;
                                byCell[ws_.cellIndex(g.x / CELL, g.y / CELL, g.z / CELL)].push_back({ivec3(g.x % CELL, g.y % CELL, g.z % CELL), true, slot});
                                tops.push_back({uint32_t(t_.column(g.x, g.z)), g.y + 1});
                                numbers_.bakedVoxels++;
                            });
                        }
                    }
                }
                numbers_.baked++;
                asleep_.erase(e);
                app_.world.destroy(e);
            }
            for (auto& [cell, edits] : byCell) {
                const int cx = int(cell % size_t(ws_.cellsX)), cy = int((cell / size_t(ws_.cellsX)) % CELLS_Y),
                          cz = int(cell / (size_t(ws_.cellsX) * CELLS_Y));
                int32_t h = scene.grids[size_t(ws_.groundGrid)].cellToChunk[cell];
                if (h >= 0 && scene.chunks[size_t(h)].geometryPoolIndex == ws_.placeholderBlob) continue;   // solid already
                if (h < 0) {
                    projv::utils::TileTable empty;
                    empty.resolution = CELL;
                    h = int32_t(installCell(scene, ws_.groundGrid, cx, cy, cz, std::move(empty)));
                }
                const int32_t pool = scene.chunks[size_t(h)].geometryPoolIndex;
                if (pool < 0) continue;
                projv::utils::applyTileEdits(projv::utils::editBlobTiles(scene.geometryPool[size_t(pool)], CELL), edits);
                scene.geometryPool[size_t(pool)].dirty = true;
            }
            {
                std::unique_lock lock(sculptor_.heightLock());
                for (auto [c, top] : tops)
                    if (top > t_.height[c]) t_.height[c] = uint16_t(top);
            }
            for (auto [c, top] : tops) columns.insert(c);
            for (uint32_t c : columns) sculptor_.activate(c);
            touched_ = true;
            numbers_.bakeMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        }

        projv::Application& app_;
        Terrain& t_;
        WorldScene& ws_;
        Sculptor& sculptor_;
        Workers& workers_;
        State state_ = State::Off;
        bool wantOff_ = false, warmed_ = false, bodyTimed_ = false, touched_ = false, holding_ = false;
        double heldFor_ = 0.0;
        uint64_t releasedAt_ = 0;
        projv::Entity ground_ = projv::NullEntity;
        std::vector<projv::ChunkHandle> chunks_;   // one a blob, for the shapes
        size_t next_ = 0;
        projv::utils::SlotMaterials slots_{};
        uint32_t idBits_ = 32;
        std::vector<ivec3> seeds_;                 // the next install's support seeds
        std::vector<ivec3> cut_;                   // ground voxels physics cut since they were last settled
        std::vector<projv::Entity> early_;
        std::map<projv::Entity, float> asleep_;
        PhysicsNumbers numbers_;
    };
}

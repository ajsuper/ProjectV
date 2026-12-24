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
        // What may fall whole (support-detection.md S4): 64M voxels, a ball of ~12 m at 5 cm. TERRA_FALL_MAX=n: n voxels.
        c.fracture.localSupportVoxels = 1u << 26;
        c.fracture.localSupportNodes = 1u << 24;   // a 10 m cap's surface is 1.2M voxel steps
        c.fracture.blocksInEvents = true;   // a fallen cap's 16^3 blocks are cut back as blocks (settleCuts)
        if (const char* most = std::getenv("TERRA_FALL_MAX")) c.fracture.localSupportVoxels = uint32_t(std::strtoul(most, nullptr, 10));
        return c;
    }

    // The ground's collider: what an edit leaves standing on nothing falls; the lowest row of cells (6.4 m, granite
    // placeholders under every column, which Lower never reaches) holds it up (anchorBase). The ground itself does not
    // break where something lands on it (a cap's landing struck it into 200k-voxel passes); what falls does, up to a
    // size (GroundPhysics gives the pieces breaksOnImpact).
    inline projv::StaticCollider groundCollider() {
        projv::StaticCollider c;
        c.splits = true;
        c.anchorBase = true;
        c.breaksOnImpact = false;
        return c;
    }

    // Where a carved ball may have cut something loose (D35, support-detection.md S2): its box, grown by a voxel, in
    // ground voxel coordinates (the ground grid's origin is 0). The engine seeds each piece of each 16^3 block in it
    // (recheckSupportIn), so what hung over the hole and what was held only at its side are both found.
    struct CarveBox { ivec3 low, high; };
    inline std::optional<CarveBox> carveBox(const Terrain& t, float cx, float cy, float cz, float radius) {
        const float r = radius / VOXEL, x0 = cx / VOXEL, y0 = cy / VOXEL, z0 = cz / VOXEL;
        CarveBox b{ivec3(int(std::floor(x0 - r)) - 1, int(std::floor(y0 - r)) - 1, int(std::floor(z0 - r)) - 1),
                   ivec3(int(std::ceil(x0 + r)) + 1, int(std::ceil(y0 + r)) + 1, int(std::ceil(z0 + r)) + 1)};
        b.low = glm::max(b.low, ivec3(0));
        b.high = glm::min(b.high, ivec3(t.nx - 1, b.high.y, t.nz - 1));
        if (glm::any(glm::greaterThan(b.low, b.high))) return std::nullopt;
        return b;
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
            if (state_ == State::On && app_.world.valid(ground_))
                for (const CarveBox& b : seeds_) projv::runtime::recheckSupportIn(app_.world, ground_, b.low, b.high);
            seeds_.clear();
        }

        // A carving tick is starting: where to look after it is installed.
        void carving(float x, float y, float z, float radius) {
            if (state_ != State::On) return;
            std::shared_lock lock(sculptor_.heightLock());
            if (std::optional<CarveBox> b = carveBox(t_, x, y, z, radius)) seeds_.push_back(*b);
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
            // A piece breaks where it lands -- up to TERRA_BREAK_MAX voxels (1M: the 3 m cap's 605k shatter); a bigger
            // one lands whole (support-detection.md S4: its island pass on every hit was seconds), and moves discretely.
            static const size_t breakMax = std::getenv("TERRA_BREAK_MAX") ? size_t(std::strtoull(std::getenv("TERRA_BREAK_MAX"), nullptr, 10))
                                                                          : size_t(1) << 20;
            for (size_t i = 0; i < e.pieces.size(); i++) {
                size_t voxels = i < e.pieceVoxels.size() ? e.pieceVoxels[i].size() : 0;
                if (i < e.pieceBlocks.size())
                    for (const projv::utils::VoxelBlock& b : e.pieceBlocks[i]) voxels += b.cells ? b.count : 4096;
                if (projv::RigidBody* rb = app_.world.try_get<projv::RigidBody>(e.pieces[i])) {
                    rb->breaksOnImpact = voxels <= breakMax;
                    // Metres thick, it cannot pass through the ground in a step: no sweep, which for a cap of
                    // thousands of cells was most of a step (every cell cast against the ground).
                    if (voxels > breakMax) rb->quality = projv::RigidBody::Quality::Discrete;
                }
            }
            numbers_.falls++;
            auto take = [&](const std::vector<ivec3>& voxels) {
                numbers_.fallenVoxels += voxels.size();
                cut_.insert(cut_.end(), voxels.begin(), voxels.end());
            };
            for (const auto& v : e.pieceVoxels) take(v);
            for (const auto& blocks : e.pieceBlocks)
                for (const projv::utils::VoxelBlock& b : blocks) {
                    numbers_.fallenVoxels += b.cells ? b.count : 4096;
                    cutBlocks_.push_back(b);
                }
            for (const auto& v : e.debrisVoxels) take(v);
            take(e.dust);
        }

        // The ground cut by physics: still empty where a tick's install wrote the cell back (cut again), and the
        // heightmap's tops come down to the voxels (D9). The settle looks at the columns round them.
        void settleCuts(projv::Scene& scene) {
            if (cut_.empty() && cutBlocks_.empty()) return;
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
            // By block: a whole one cleared without being decoded, the cells a piece took of another.
            std::map<size_t, std::vector<projv::utils::TileBlockOp>> blocksByCell;
            std::map<std::pair<size_t, int>, const std::array<uint16_t, 4096>*> partOf;   // (cell, block index): its cells
            for (const projv::utils::VoxelBlock& vb : cutBlocks_) {
                const ivec3 b = vb.corner;
                if (b.x < 0 || b.z < 0 || b.y < 0 || b.x >= t_.nx || b.z >= t_.nz || b.y >= HEIGHT) continue;
                for (int z = 0; z < 16; z++)
                    for (int x = 0; x < 16; x++)
                        if (b.x + x < t_.nx && b.z + z < t_.nz) columns.insert(uint32_t(t_.column(b.x + x, b.z + z)));
                projv::utils::TileBlockOp op;
                op.block = ivec3(b.x % CELL, b.y % CELL, b.z % CELL) / 16;
                op.kind = vb.cells ? projv::utils::TileBlockOp::Cells : projv::utils::TileBlockOp::Clear;
                const size_t cell = ws_.cellIndex(b.x / CELL, b.y / CELL, b.z / CELL);
                blocksByCell[cell].push_back(op);
                if (vb.cells) partOf[{cell, op.block.x + 8 * (op.block.y + 8 * op.block.z)}] = vb.cells.get();
                byCell[ws_.cellIndex(b.x / CELL, b.y / CELL, b.z / CELL)];   // visited below
            }
            for (auto& [cell, edits] : byCell) {
                const int32_t h = scene.grids[size_t(ws_.groundGrid)].cellToChunk[cell];
                if (h < 0) continue;
                const int32_t pool = scene.chunks[size_t(h)].geometryPoolIndex;
                if (pool < 0 || pool == ws_.placeholderBlob) continue;
                projv::utils::TileTable& tiles = projv::utils::editBlobTiles(scene.geometryPool[size_t(pool)], CELL);
                if (!edits.empty()) projv::utils::applyTileEdits(tiles, edits);
                if (auto it = blocksByCell.find(cell); it != blocksByCell.end())
                    numbers_.recut += projv::utils::editTileBlocks(tiles, it->second, [&, c = cell](ivec3 blk, projv::utils::TileBlockCells& cells) {
                        auto named = partOf.find({c, blk.x + 8 * (blk.y + 8 * blk.z)});
                        if (named == partOf.end()) return;
                        for (size_t i = 0; i < 4096; i++)
                            if ((*named->second)[i]) cells[i] = 0;
                    });
                scene.geometryPool[size_t(pool)].dirty = true;
                numbers_.recut += edits.size();
            }
            cutBlocks_.clear();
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
            // Each column's highest solid voxel at or under its top, a cell at a time, its empty 16^3 blocks skipped (a
            // fallen cap's 53k columns, walked voxel by voxel, were 450 ms).
            std::unordered_map<size_t, std::shared_ptr<const projv::utils::TileTable>> tilesOf;
            auto tilesAt = [&](size_t cell) -> const projv::utils::TileTable* {
                auto [it, made] = tilesOf.try_emplace(cell);
                if (made) it->second = cellTiles(scene, ws_.groundGrid, cell);
                return it->second.get();
            };
            for (uint32_t c : columns) {
                const int x = int(c % uint32_t(t_.nx)), z = int(c / uint32_t(t_.nx));
                int h = 0;
                for (int below = int(t_.height[c]) - 1; below >= 0 && h == 0;) {
                    const int cy = below / CELL;
                    if (const projv::utils::TileTable* tiles = tilesAt(ws_.cellIndex(x / CELL, cy, z / CELL)))
                        projv::utils::forEachTileVoxelIn(*tiles, ivec3(x % CELL, 0, z % CELL), ivec3(x % CELL, below - cy * CELL, z % CELL),
                                                         [&](ivec3 v, uint8_t) { h = std::max(h, cy * CELL + v.y + 1); });
                    below = cy * CELL - 1;
                }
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
            // What lands where, by the ground's 16^3 block (slot + 1 a voxel), and each column's new top: dense, so
            // a 6.5M-voxel cap bakes without a list of its voxels (support-detection.md S4).
            std::unordered_map<uint64_t, std::unique_ptr<std::array<uint16_t, 4096>>> byBlock;
            auto blockKey = [](ivec3 b) { return (uint64_t(uint32_t(b.y)) << 42) | (uint64_t(uint32_t(b.z)) << 21) | uint64_t(uint32_t(b.x)); };
            std::unordered_map<uint32_t, int> top;
            // A chunk of a piece to bake: its voxels, where they go, and what it gathered (on a worker).
            struct Job {
                std::shared_ptr<const projv::utils::TileTable> tiles;
                vec3 origin{0.0f};
                glm::mat3 axes{1.0f};
                std::array<uint8_t, 256> slotOf{};
                std::vector<std::pair<uint64_t, std::unique_ptr<std::array<uint16_t, 4096>>>> blocks;
                std::vector<std::pair<uint32_t, int>> tops;
                uint64_t voxels = 0;
            };
            std::vector<Job> jobs;
            for (projv::Entity e : ready) {
                const projv::VoxelComponent* link = app_.world.try_get<projv::VoxelComponent>(e);
                if (link && projv::utils::isComponentAlive(scene, link->ref())) {
                    // A piece is a chunk, or a grid of them when it is big (a fallen cap).
                    std::vector<projv::ChunkHandle> pieceChunks;
                    const projv::ComponentRecord& rec = scene.components[link->handle];
                    if (rec.kind == projv::ComponentKind::Chunk && rec.chunkHandle < scene.chunks.size()) pieceChunks.push_back(rec.chunkHandle);
                    else if (rec.kind == projv::ComponentKind::Grid && rec.gridIndex >= 0)
                        for (int32_t c : scene.grids[size_t(rec.gridIndex)].cellToChunk) if (c >= 0) pieceChunks.push_back(projv::ChunkHandle(c));
                    // The piece's slots as the ground's, once.
                    std::array<uint8_t, 256> slotOf;
                    slotOf.fill(ws_.slot[size_t(Soil)]);
                    const auto& own = scene.components[link->handle].materialPalette;
                    for (size_t i = 0; i < own.size() && i < 256; i++)
                        if (auto it = groundSlot.find(own[i].name); it != groundSlot.end()) slotOf[i] = it->second;
                    for (projv::ChunkHandle ch : pieceChunks) {
                        const projv::Chunk& chunk = scene.chunks[ch];
                        if (!chunk.alive || chunk.geometryPoolIndex < 0) continue;
                        Job& job = jobs.emplace_back();
                        job.tiles = projv::utils::shareBlobTiles(scene.geometryPool[size_t(chunk.geometryPoolIndex)]);   // here: it may derive
                        const float vs = chunk.header.scale / float(std::max(chunk.header.resolution, 1u));
                        job.origin = chunk.header.position / VOXEL;   // in ground voxels
                        job.axes = glm::mat3_cast(chunk.header.rotation) * (vs / VOXEL);
                        job.slotOf = slotOf;
                    }
                }
                numbers_.baked++;
                asleep_.erase(e);
                app_.world.destroy(e);
            }
            // Each chunk's voxels into the ground's blocks and columns its corners can reach (dense), on the workers.
            workers_.forEach(jobs.size(), [&](size_t j) {
                Job& job = jobs[j];
                if (!job.tiles) return;
                const int res = int(job.tiles->resolution);
                ivec3 gLo(std::numeric_limits<int>::max()), gHi(std::numeric_limits<int>::min());
                for (int i = 0; i < 8; i++) {
                    const vec3 w = job.origin + job.axes * vec3(float(i & 1), float((i >> 1) & 1), float(i >> 2)) * float(res);
                    gLo = glm::min(gLo, ivec3(glm::floor(w)) - 1);
                    gHi = glm::max(gHi, ivec3(glm::floor(w)) + 1);
                }
                gLo = glm::max(gLo, ivec3(0));
                gHi = glm::min(gHi, ivec3(t_.nx - 1, HEIGHT - 1, t_.nz - 1));
                if (glm::any(glm::greaterThan(gLo, gHi))) return;
                const ivec3 bLo = gLo / 16, bDims = gHi / 16 - bLo + 1;
                std::vector<std::unique_ptr<std::array<uint16_t, 4096>>> nearBlocks(size_t(bDims.x) * size_t(bDims.y) * size_t(bDims.z));
                const int colsX = gHi.x - gLo.x + 1;
                std::vector<int> colTop(size_t(colsX) * size_t(gHi.z - gLo.z + 1), 0);
                projv::utils::forEachTileVoxelIn(*job.tiles, ivec3(0), ivec3(res - 1), [&](ivec3 v, uint8_t s) {
                    const vec3 w = job.origin + job.axes * (vec3(v) + vec3(0.5f));
                    const ivec3 g(int(std::floor(w.x)), int(std::floor(w.y)), int(std::floor(w.z)));
                    if (glm::any(glm::lessThan(g, gLo)) || glm::any(glm::greaterThan(g, gHi))) return;
                    const ivec3 b = g / 16 - bLo;
                    auto& cells = nearBlocks[size_t(b.x + bDims.x * (b.y + bDims.y * b.z))];
                    if (!cells) cells = std::make_unique<std::array<uint16_t, 4096>>();
                    const ivec3 l = g % 16;
                    (*cells)[size_t(l.x + 16 * (l.y + 16 * l.z))] = uint16_t(job.slotOf[s] + 1);
                    int& t = colTop[size_t((g.x - gLo.x) + colsX * (g.z - gLo.z))];
                    t = std::max(t, g.y + 1);
                    job.voxels++;
                });
                for (int z = 0; z < bDims.z; z++)
                    for (int y = 0; y < bDims.y; y++)
                        for (int x = 0; x < bDims.x; x++)
                            if (auto& cells = nearBlocks[size_t(x + bDims.x * (y + bDims.y * z))])
                                job.blocks.push_back({blockKey(bLo + ivec3(x, y, z)), std::move(cells)});
                for (int z = gLo.z; z <= gHi.z; z++)
                    for (int x = gLo.x; x <= gHi.x; x++)
                        if (const int t = colTop[size_t((x - gLo.x) + colsX * (z - gLo.z))]) job.tops.push_back({uint32_t(t_.column(x, z)), t});
            });
            // Merged in order: where two chunks name one ground voxel, the later's, as one at a time had it.
            for (Job& job : jobs) {
                numbers_.bakedVoxels += job.voxels;
                for (auto& [k, cells] : job.blocks) {
                    auto& into = byBlock[k];
                    if (!into) { into = std::move(cells); continue; }
                    for (size_t i = 0; i < 4096; i++)
                        if ((*cells)[i]) (*into)[i] = (*cells)[i];
                }
                for (auto [c, t] : job.tops) {
                    int& was = top.try_emplace(c, 0).first->second;
                    was = std::max(was, t);
                }
            }
            // By ground cell: its blocks, each written where the bake names a voxel.
            std::map<size_t, std::vector<std::pair<ivec3, const std::array<uint16_t, 4096>*>>> byCell;
            for (const auto& [k, cells] : byBlock) {
                const ivec3 b(int(k & 0x1FFFFF), int(k >> 42), int((k >> 21) & 0x1FFFFF));
                byCell[ws_.cellIndex(b.x * 16 / CELL, b.y * 16 / CELL, b.z * 16 / CELL)].push_back({b % (CELL / 16), cells.get()});
            }
            for (auto& [cell, blocks] : byCell) {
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
                std::sort(blocks.begin(), blocks.end(), [](const auto& a, const auto& b) {
                    return std::make_tuple(a.first.z, a.first.y, a.first.x) < std::make_tuple(b.first.z, b.first.y, b.first.x);
                });
                std::vector<projv::utils::TileBlockOp> ops;
                for (const auto& [b, cells] : blocks) {
                    projv::utils::TileBlockOp op;
                    op.block = b;
                    ops.push_back(op);
                }
                projv::utils::editTileBlocks(projv::utils::editBlobTiles(scene.geometryPool[size_t(pool)], CELL), ops,
                                             [&](ivec3 b, projv::utils::TileBlockCells& cells) {
                                                 auto it = std::lower_bound(blocks.begin(), blocks.end(), b, [](const auto& e, ivec3 q) {
                                                     return std::make_tuple(e.first.z, e.first.y, e.first.x) < std::make_tuple(q.z, q.y, q.x);
                                                 });
                                                 if (it == blocks.end() || it->first != b) return;
                                                 for (size_t i = 0; i < 4096; i++)
                                                     if (const uint16_t c = (*it->second)[i]) cells[i] = c;
                                             });
                scene.geometryPool[size_t(pool)].dirty = true;
            }
            {
                std::unique_lock lock(sculptor_.heightLock());
                for (auto [c, h] : top)
                    if (h > t_.height[c]) t_.height[c] = uint16_t(h);
            }
            std::vector<uint32_t> columns;
            for (auto [c, h] : top) columns.push_back(c);
            std::sort(columns.begin(), columns.end());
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
        std::vector<CarveBox> seeds_;              // where the next install looks at support again
        std::vector<ivec3> cut_;                   // ground voxels physics cut since they were last settled
        std::vector<projv::utils::VoxelBlock> cutBlocks_;   // ... and by 16^3 block
        std::vector<projv::Entity> early_;
        std::map<projv::Entity, float> asleep_;
        PhysicsNumbers numbers_;
    };
}

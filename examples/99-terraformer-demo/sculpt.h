// The Terraformer's strokes (docs/plans/terraformer.md, D6, D7, D10, D19): a tick of a brush and of the settle
// pass, built on worker threads as new tile tables for the cells it touches, installed on the main thread.
//
//   main thread                      the tick's job (a thread of its own, or the caller's)
//   ───────────                      ──────────────────────────────────────────────────────
//   snapshot the cells near the  ──▶ A  brush: new heights for the disc's columns, committed to the heightmap
//   brush and the settle's columns   B  brush: Deep cells near it made real; the voxels gained or lost, as tile
//   (shared, copy-on-write)             edits on copies of the touched cells
//                                    C  settle: from the heights now, which loose tops slide where (Jacobi)
//                                    D  settle: committed, and its moves as tile edits on the same copies
//   install the copies           ◀── the copies, and the counts
//
// Everything a tick does is a function of the heightmap, the voxels and its request -- not of thread timing --
// so a stroke played twice gives the same voxels (the headless check's hashes).
#pragma once

#include <algorithm>
#include <atomic>
#include <bit>
#include <type_traits>
#include <chrono>
#include <cmath>
#include <future>
#include <memory>
#include <shared_mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "world.h"

namespace terra {
    // The tools (D6, D22-D25): 2.5D ones change each column's height; the spheres are 3D.
    enum class BrushKind : uint8_t { Raise, Lower, Flatten, Mountain, SphereAdd, SphereRemove };
    constexpr int BRUSH_COUNT = 6;
    inline const char* brushName(BrushKind k) {
        static const char* names[BRUSH_COUNT] = {"Raise", "Lower", "Flatten", "Mountain", "Sphere add", "Sphere remove"};
        return names[int(k)];
    }
    inline bool isSphere(BrushKind k) { return k == BrushKind::SphereAdd || k == BrushKind::SphereRemove; }
    constexpr float SPHERE_MAX = 20.0f;  // the spheres' largest radius, metres (D27: a big one spreads over ticks)
    constexpr float MOUNTAIN_RATE = 2.0f;  // Mountain grows at this times the brush's rate at its peak (D27)
    // The most a tick does (D27), so a big brush spreads its work over ticks rather than stalling one: voxels a
    // 2.5D brush moves (its step is cut to fit), and voxels a sphere reads (its cells are done nearest first, over
    // as many ticks as they take; a held press finishes the ball).
    constexpr double BRUSH_TICK_VOXELS = 16e6;
    constexpr double SPHERE_TICK_VOXELS = 16e6;

    // A brush where it is now (D6): its centre in the scene's metres (x, z; y for the spheres), radius, rate
    // (metres a second at the centre) and falloff hardness (0: smoothstep from the centre; 0.9: flat to 90% of the
    // radius).
    struct Stroke {
        BrushKind kind = BrushKind::Raise;
        bool  inverse = false;   // the right button: Raise lowers, Lower raises, a sphere adds or carves the other way
        float x = 0.0f, y = 0.0f, z = 0.0f;
        float radius = 20.0f;
        float rate = 1.0f;
        float hardness = 0.0f;
        float target = 0.0f;       // Flatten: the height it pulls toward, metres (D23)
        uint32_t seed = 0;         // Mountain: its ridges' noise, one per press (D24)
        Mat   material = Granite;  // Sphere add's material (D25)
        float reach() const { return isSphere(kind) ? std::min(radius, SPHERE_MAX) : radius; }
    };

    struct TickRequest {
        bool   brush = false;
        Stroke stroke;
        float  seconds = 0.05f;   // the brush's time this tick (D10: a slow tick makes a bigger step)
        bool   settle = true;
    };

    struct TickStats {
        uint64_t added = 0, removed = 0;   // voxels the brush gained and lost (water included)
        uint64_t slid = 0;                 // voxels the settle moved
        size_t   brushColumns = 0, settleColumns = 0, activeLeft = 0;
        size_t   cells = 0, materialized = 0, skipped = 0;   // skipped: should stay 0
        size_t   sphereCellsLeft = 0;      // a big sphere's cells still to do at this stamp (D27)
        float    seconds = 0.0f;           // the brush time this tick did (cut to BRUSH_TICK_VOXELS)
        float    taper = 1.0f;             // the mountain's growth factor from its flanks' slope (D29)
        double   ms[5] = {};               // A, B, C, D, and the main thread's install
        double   jobMs = 0;
        uint64_t voxels() const { return added + removed + 2 * slid; }
    };

    // One cell a tick changes: its new table, built from a copy of the snapshot (or made real, for a Deep cell).
    struct CellWork {
        int  grid = 0;   // 0 the ground, 1 the water
        int  cx = 0, cy = 0, cz = 0;
        bool materialized = false;   // was Deep
        bool skip = false;           // not in the tick's snapshots: never installed (a bug if it happens)
        projv::utils::TileTable tiles;
        std::vector<projv::utils::TileEdit> edits;
    };

    struct TickResult {
        std::vector<std::unique_ptr<CellWork>> cells;
        TickStats stats;
    };

    class Sculptor {
    public:
        static constexpr size_t SETTLE_CAP = 1000000;   // columns a settle tick looks at (D19)
        static constexpr size_t SETTLE_CAP_BRUSHING = 250000;   // ... while a brush is held: the brush goes first (D28)
        static constexpr int    SETTLE_PASSES = 8;     // settle passes a tick at most, with no brush held (D28)
        static constexpr int    MIN_HEIGHT = 20;       // the bedrock, 1 m: Lower stops there

        Sculptor(Terrain& t, WorldScene& ws, Workers& w) : t_(t), ws_(ws), workers_(w) {
            residual_.assign(t.height.size(), 0);
            bits_.assign((t.height.size() + 63) / 64, 0);
        }

        // Main thread. The tick, start to install, on this thread (the headless check, recording).
        TickStats tick(projv::Scene& scene, const TickRequest& r) {
            prepare(scene, r);
            TickResult result = run(r);
            install(scene, result);
            return result.stats;
        }

        // Main thread. Starts the tick's job on a thread of its own; false if one is still running.
        bool start(const projv::Scene& scene, const TickRequest& r) {
            if (job_.valid()) return false;
            prepare(scene, r);
            job_ = std::async(std::launch::async, [this, r] { return run(r); });
            return true;
        }
        bool busy() const { return job_.valid(); }
        // Main thread. Installs the job's result when it is done; false while it runs (or none).
        bool poll(projv::Scene& scene, TickStats& out) {
            if (!job_.valid() || job_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return false;
            TickResult result = job_.get();
            install(scene, result);
            out = result.stats;
            return true;
        }
        void wait(projv::Scene& scene) {
            TickStats ignored;
            if (job_.valid()) { job_.wait(); poll(scene, ignored); }
        }

        // The cells a request would touch, for back-pressure (D10): every cell column the brush's disc and the
        // settle's next columns reach, with a margin.
        std::vector<size_t> cellColumns(const TickRequest& r) const {
            std::vector<char> mark(size_t(t_.cellsX) * size_t(t_.cellsZ), 0);
            auto markColumns = [&](int x0, int z0, int x1, int z1) {
                const int a0 = std::max(0, x0 / CELL - 1), a1 = std::min(t_.cellsX - 1, x1 / CELL + 1);
                const int b0 = std::max(0, z0 / CELL - 1), b1 = std::min(t_.cellsZ - 1, z1 / CELL + 1);
                for (int b = b0; b <= b1; b++)
                    for (int a = a0; a <= a1; a++) mark[size_t(a) + size_t(t_.cellsX) * size_t(b)] = 1;
            };
            if (spherePending() || r.brush) {
                int x0, z0, x1, z1;
                discRect(spherePending() ? sphereStamp_ : r.stroke, x0, z0, x1, z1);
                if (x0 <= x1 && z0 <= z1) markColumns(x0, z0, x1, z1);
            }
            if (r.settle)
                visitActive(settleCap(r), false, [&](uint32_t c) {
                    const int x = int(c % uint32_t(t_.nx)), z = int(c / uint32_t(t_.nx));
                    markColumns(x - 3, z - 3, x + 3, z + 3);
                });
            std::vector<size_t> out;
            for (size_t i = 0; i < mark.size(); i++) if (mark[i]) out.push_back(i);
            return out;
        }

        size_t activeColumns() const { return activeCount_.load(std::memory_order_relaxed); }
        // A sphere's stamp with cells still to do: the next ticks finish it, held or not, before any other brush
        // (D27). Main thread, between jobs.
        bool spherePending() const { return sphereLeft_ > 0; }
        // The heightmap's lock: the job holds it exclusively while it commits heights; readers on other threads
        // (the camera, the brush ring) take it shared.
        std::shared_mutex& heightLock() { return heightLock_; }

    private:
        struct Snap {
            std::shared_ptr<const projv::utils::TileTable> tiles;
        };

        // The disc's column rectangle, clamped to the world (empty when x0 > x1).
        void discRect(const Stroke& s, int& x0, int& z0, int& x1, int& z1) const {
            const float r = s.reach();
            x0 = std::max(0, int(std::floor((s.x - r) / VOXEL)));
            z0 = std::max(0, int(std::floor((s.z - r) / VOXEL)));
            x1 = std::min(t_.nx - 1, int(std::ceil((s.x + r) / VOXEL)));
            z1 = std::min(t_.nz - 1, int(std::ceil((s.z + r) / VOXEL)));
        }

        // The top solid voxel at or under `from` in column (x, z), plus one: the column's height (D9) when what was
        // over it went. 0 if nothing is solid under it.
        int topFrom(int x, int z, int from, const std::unordered_map<uint64_t, std::unique_ptr<CellWork>>& work) const {
            uint8_t slot = 0;
            for (int y = std::min(from, HEIGHT - 1); y >= 0; y--)
                if (groundSlot(x, y, z, work, slot)) return y + 1;
            return 0;
        }

        static uint64_t key(int grid, size_t cell) { return uint64_t(cell) * 2u + uint64_t(grid); }

        // Main thread: shared snapshots of every cell the request may read or touch.
        void prepare(const projv::Scene& scene, const TickRequest& r) {
            snaps_.clear();
            for (size_t col : cellColumns(r)) {
                const int cx = int(col % size_t(t_.cellsX)), cz = int(col / size_t(t_.cellsX));
                for (int cy = 0; cy < CELLS_Y; cy++) {
                    const size_t cell = ws_.cellIndex(cx, cy, cz);
                    snaps_[key(0, cell)] = Snap{cellTiles(scene, ws_.groundGrid, cell)};
                    snaps_[key(1, cell)] = Snap{cellTiles(scene, ws_.waterGrid, cell)};
                }
            }
        }

        const projv::utils::TileTable* readable(int grid, size_t cell, const std::unordered_map<uint64_t, std::unique_ptr<CellWork>>& work) const {
            auto w = work.find(key(grid, cell));
            if (w != work.end()) return &w->second->tiles;
            auto s = snaps_.find(key(grid, cell));
            return s != snaps_.end() && s->second.tiles ? s->second.tiles.get() : nullptr;
        }

        // The ground's palette slot at voxel (x, y, z), from this tick's copy or the snapshot; false if empty.
        bool groundSlot(int x, int y, int z, const std::unordered_map<uint64_t, std::unique_ptr<CellWork>>& work, uint8_t& slot) const {
            const size_t cell = ws_.cellIndex(x / CELL, y / CELL, z / CELL);
            const projv::utils::TileTable* tiles = readable(0, cell, work);
            return tiles && projv::utils::tileTableVoxel(*tiles, ivec3(x % CELL, y % CELL, z % CELL), &slot);
        }

        // Makes sure each cell in `cells` (and, for the ground, every Deep cell beside one) has a copy in `work`:
        // Deep cells are made real first, in parallel. Serial bookkeeping, parallel making.
        void ensureCopies(const std::vector<uint64_t>& cells, std::unordered_map<uint64_t, std::unique_ptr<CellWork>>& work, TickStats& st) {
            std::vector<uint64_t> want;
            for (uint64_t k : cells) {
                want.push_back(k);
                if ((k & 1u) != 0) continue;
                const size_t cell = size_t(k / 2u);
                const int cx = int(cell % size_t(t_.cellsX)), cy = int((cell / size_t(t_.cellsX)) % CELLS_Y), cz = int(cell / (size_t(t_.cellsX) * CELLS_Y));
                for (int dz = -1; dz <= 1; dz++)
                    for (int dy = -1; dy <= 1; dy++)
                        for (int dx = -1; dx <= 1; dx++) {
                            const int ax = cx + dx, ay = cy + dy, az = cz + dz;
                            if (ax < 0 || ay < 0 || az < 0 || ax >= t_.cellsX || ay >= CELLS_Y || az >= t_.cellsZ) continue;
                            const size_t n = ws_.cellIndex(ax, ay, az);
                            if (ws_.kinds[n] == CellKind::Deep) want.push_back(key(0, n));
                        }
            }
            std::sort(want.begin(), want.end());
            want.erase(std::unique(want.begin(), want.end()), want.end());
            std::vector<CellWork*> fresh;
            for (uint64_t k : want) {
                if (work.count(k)) continue;
                auto w = std::make_unique<CellWork>();
                const size_t cell = size_t(k / 2u);
                w->grid = int(k & 1u);
                w->cx = int(cell % size_t(t_.cellsX));
                w->cy = int((cell / size_t(t_.cellsX)) % CELLS_Y);
                w->cz = int(cell / (size_t(t_.cellsX) * CELLS_Y));
                w->materialized = w->grid == 0 && ws_.kinds[cell] == CellKind::Deep;
                fresh.push_back(w.get());
                work.emplace(k, std::move(w));
            }
            workers_.forEach(fresh.size(), [&](size_t i) {
                CellWork& w = *fresh[i];
                if (w.materialized) {
                    makeCell(t_, w.cx, w.cy, w.cz, ws_.slot.data(), true, w.tiles);
                    return;
                }
                auto s = snaps_.find(key(w.grid, ws_.cellIndex(w.cx, w.cy, w.cz)));
                if (s == snaps_.end()) { w.skip = true; return; }
                if (s->second.tiles) w.tiles = *s->second.tiles;
                if (w.tiles.resolution == 0) w.tiles.resolution = CELL;
            });
            for (CellWork* w : fresh)
                if (w->materialized) {
                    ws_.kinds[ws_.cellIndex(w->cx, w->cy, w->cz)] = CellKind::Surface;
                    st.materialized++;
                }
        }

        // Applies every copy's pending edits, in parallel, and clears them.
        void applyEdits(std::unordered_map<uint64_t, std::unique_ptr<CellWork>>& work) {
            std::vector<CellWork*> list;
            for (auto& [k, w] : work) if (!w->edits.empty()) list.push_back(w.get());
            workers_.forEach(list.size(), [&](size_t i) {
                projv::utils::applyTileEdits(list[i]->tiles, list[i]->edits);
                list[i]->edits.clear();
                list[i]->edits.shrink_to_fit();
            });
        }

        TickResult run(const TickRequest& r) {
            using Clock = std::chrono::steady_clock;
            auto ms = [](Clock::time_point a, Clock::time_point b) { return std::chrono::duration<double, std::milli>(b - a).count(); };
            TickResult result;
            TickStats& st = result.stats;
            std::unordered_map<uint64_t, std::unique_ptr<CellWork>> work;
            const auto t0 = Clock::now();

            // ---- A: the brush's new heights (D7) ----
            int x0 = 0, z0 = 0, x1 = -1, z1 = -1;
            std::vector<uint16_t> before, after;   // over the disc's rectangle
            const bool pending = spherePending();
            const bool heights = r.brush && !isSphere(r.stroke.kind) && !pending;
            if (heights) {
                discRect(r.stroke, x0, z0, x1, z1);
                if (x0 <= x1 && z0 <= z1) {
                    const int w = x1 - x0 + 1, h = z1 - z0 + 1;
                    before.resize(size_t(w) * size_t(h));
                    after.resize(before.size());
                    const Stroke& s = r.stroke;
                    // The step, cut so the tick moves at most BRUSH_TICK_VOXELS: about half the disc's columns' worth
                    // of the step at the centre (D27).
                    const double discColumns = 3.14159 * double(s.radius / VOXEL) * double(s.radius / VOXEL);
                    const double rateNow = double(s.rate) * (s.kind == BrushKind::Mountain ? MOUNTAIN_RATE : 1.0);
                    const double estimate = discColumns * 0.5 * rateNow * double(r.seconds) / double(VOXEL);
                    const float seconds = estimate > BRUSH_TICK_VOXELS ? float(double(r.seconds) * BRUSH_TICK_VOXELS / estimate) : r.seconds;
                    st.seconds = seconds;
                    const bool raising = s.kind == BrushKind::Raise || s.kind == BrushKind::Mountain;
                    const float up = s.kind == BrushKind::Mountain || s.kind == BrushKind::Flatten ? 1.0f
                                                                                                   : (raising != s.inverse ? 1.0f : -1.0f);
                    const float peak = up * float(rateNow) * seconds / VOXEL * 256.0f;   // 1/256 voxels at the centre
                    const float hard = std::clamp(s.hardness, 0.0f, 0.95f);
                    const int target = std::clamp(int(std::lround(s.target / VOXEL)), MIN_HEIGHT, HEIGHT - 1);
                    const float wave = std::max(s.radius / 3.0f, 1.0f);   // the mountain's ridges' wavelength (D24)
                    // The mountain's taper (D29): its growth, all of it alike (so its shape holds), slows as its flanks
                    // steepen -- the mean slope down and away from the centre over the ring 0.3r..0.8r (a tilted
                    // hillside averages to nothing), full below 0.9, none past 1.3 (about 52 deg).
                    float taper = 1.0f;
                    if (s.kind == BrushKind::Mountain) {
                        const int step = std::max(1, int(s.radius / VOXEL / 48.0f));
                        std::atomic<int64_t> sum{0}, count{0};
                        workers_.rows((h + step - 1) / step, [&](int a, int b) {
                            double local = 0.0;
                            int64_t n = 0;
                            for (int j = a * step; j < std::min(h, b * step); j += step)
                                for (int i = 0; i < w; i += step) {
                                    const int x = x0 + i, z = z0 + j;
                                    const float dx = (float(x) + 0.5f) * VOXEL - s.x, dz = (float(z) + 0.5f) * VOXEL - s.z;
                                    const float dist = std::sqrt(dx * dx + dz * dz), d = dist / s.radius;
                                    if (d < 0.3f || d > 0.8f) continue;
                                    auto at = [&](int ax, int az) { return float(t_.height[t_.column(std::clamp(ax, 0, t_.nx - 1), std::clamp(az, 0, t_.nz - 1))]); };
                                    const float gx = (at(x + 4, z) - at(x - 4, z)) / 8.0f, gz = (at(x, z + 4) - at(x, z - 4)) / 8.0f;
                                    local += double(-(gx * dx + gz * dz) / dist);
                                    n++;
                                }
                            sum += int64_t(local * 1024.0);
                            count += n;
                        }, 8);
                        const float mean = count ? float(double(sum) / 1024.0 / double(count)) : 0.0f;
                        taper = std::clamp((1.3f - mean) / 0.4f, 0.0f, 1.0f);
                        st.taper = taper;
                    }
                    workers_.rows(h, [&](int a, int b) {
                        for (int j = a; j < b; j++)
                            for (int i = 0; i < w; i++) {
                                const int x = x0 + i, z = z0 + j;
                                const size_t col = t_.column(x, z);
                                const size_t o = size_t(i) + size_t(w) * size_t(j);
                                const uint16_t old = t_.height[col];
                                before[o] = after[o] = old;
                                const float dx = (float(x) + 0.5f) * VOXEL - s.x, dz = (float(z) + 0.5f) * VOXEL - s.z;
                                const float d = std::sqrt(dx * dx + dz * dz) / s.radius;
                                if (d >= 1.0f) continue;
                                if (s.kind == BrushKind::Mountain) {
                                    // A round crown, (1 - d^2)^2, flat at the summit; ridges only away from it (D29).
                                    const float px = (float(x) + 0.5f) * VOXEL / wave, pz = (float(z) + 0.5f) * VOXEL / wave;
                                    const float bell = (1.0f - d * d) * (1.0f - d * d);
                                    const float ridge = 0.45f + 0.85f * ridged(px, pz, s.seed, 3);
                                    const float fall = taper * bell * (1.0f + (ridge - 1.0f) * smoothstep(0.15f, 0.6f, d));
                                    const int total = int(residual_[col]) + int(std::lround(peak * fall));
                                    residual_[col] = uint8_t(total % 256);
                                    after[o] = uint16_t(std::min(int(old) + total / 256, HEIGHT - 1));
                                    continue;
                                }
                                const float fall = 1.0f - smoothstep(hard, 1.0f, d);
                                int amount = int(std::lround(peak * fall));
                                if (s.kind == BrushKind::Flatten) {   // toward the press's height, never past it (D23)
                                    if (int(old) == target) { residual_[col] = 0; continue; }
                                    if (int(old) > target) amount = -amount;
                                }
                                const int total = int(residual_[col]) + amount;
                                const int steps = total >= 0 ? total / 256 : -((-total + 255) / 256);
                                residual_[col] = uint8_t(total - steps * 256);
                                int nh = std::clamp(int(old) + steps, std::min<int>(old, MIN_HEIGHT), HEIGHT - 1);
                                if (s.kind == BrushKind::Flatten && (int(old) - target) * (nh - target) < 0) { nh = target; residual_[col] = 0; }
                                after[o] = uint16_t(nh);
                            }
                    }, 32);
                    std::unique_lock lock(heightLock_);
                    for (int j = 0; j < h; j++)
                        for (int i = 0; i < w; i++) {
                            const size_t o = size_t(i) + size_t(w) * size_t(j);
                            if (after[o] != before[o]) {
                                t_.height[t_.column(x0 + i, z0 + j)] = after[o];
                                st.brushColumns++;
                            }
                        }
                }
            }
            const auto t1 = Clock::now();
            st.ms[0] = ms(t0, t1);

            // ---- B: the brush's voxels ----
            if (st.brushColumns && heights) {
                const int w = x1 - x0 + 1;
                // The cells it touches: per cell column, the y range of the columns that moved.
                std::vector<uint64_t> cells;
                {
                    std::vector<std::pair<int, int>> range(size_t(t_.cellsX) * size_t(t_.cellsZ), {HEIGHT, -1});
                    for (int z = z0; z <= z1; z++)
                        for (int x = x0; x <= x1; x++) {
                            const size_t o = size_t(x - x0) + size_t(w) * size_t(z - z0);
                            if (before[o] == after[o]) continue;
                            auto& rg = range[size_t(x / CELL) + size_t(t_.cellsX) * size_t(z / CELL)];
                            const int lo = std::min(before[o], after[o]), hi = std::max(before[o], after[o]) - 1;
                            rg.first = std::min(rg.first, lo);
                            rg.second = std::max(rg.second, hi);
                        }
                    for (size_t c = 0; c < range.size(); c++) {
                        if (range[c].second < 0) continue;
                        const int cx = int(c % size_t(t_.cellsX)), cz = int(c / size_t(t_.cellsX));
                        for (int cy = range[c].first / CELL; cy <= range[c].second / CELL; cy++) {
                            cells.push_back(key(0, ws_.cellIndex(cx, cy, cz)));
                            cells.push_back(key(1, ws_.cellIndex(cx, cy, cz)));
                        }
                    }
                }
                ensureCopies(cells, work, st);
                // Each touched ground cell's edits from its columns, on the workers.
                std::vector<CellWork*> grounds;
                for (uint64_t k : cells) if ((k & 1u) == 0) grounds.push_back(work.at(k).get());
                std::atomic<uint64_t> added{0}, removed{0};
                workers_.forEach(grounds.size(), [&](size_t gi) {
                    CellWork& g = *grounds[gi];
                    CellWork& wet = *work.at(key(1, ws_.cellIndex(g.cx, g.cy, g.cz)));
                    const int ya = g.cy * CELL, yb = ya + CELL;
                    const int cx0 = std::max(x0, g.cx * CELL), cx1 = std::min(x1, g.cx * CELL + CELL - 1);
                    const int cz0 = std::max(z0, g.cz * CELL), cz1 = std::min(z1, g.cz * CELL + CELL - 1);
                    std::unordered_map<uint32_t, Skin> skins;
                    uint64_t add = 0, rem = 0;
                    for (int z = cz0; z <= cz1; z++)
                        for (int x = cx0; x <= cx1; x++) {
                            const size_t o = size_t(x - x0) + size_t(w) * size_t(z - z0);
                            const int hb = before[o], ha = after[o];
                            if (hb == ha) continue;
                            const int level = t_.brick(x, z).water;
                            const ivec3 local(x - g.cx * CELL, 0, z - g.cz * CELL);
                            if (ha > hb) {   // gained: the skin and strata by the rule, under the new heights
                                const uint32_t bk = uint32_t(x >> 2) + uint32_t(t_.bx()) * uint32_t(z >> 2);
                                auto it = skins.find(bk);
                                if (it == skins.end()) it = skins.emplace(bk, skinAt(t_, x >> 2, z >> 2)).first;
                                for (int y = std::max(hb, ya); y < std::min(ha, yb); y++) {
                                    const Mat m = brickMaterial(t_, it->second, x >> 2, y >> 2, z >> 2);
                                    g.edits.push_back({ivec3(local.x, y - ya, local.z), true, ws_.slot[m]});
                                    add++;
                                    if (y < level) { wet.edits.push_back({ivec3(local.x, y - ya, local.z), false, 0}); rem++; }
                                }
                            } else {         // lost; water over it fills the deepened bed to its level
                                for (int y = std::max(ha, ya); y < std::min(hb, yb); y++) {
                                    g.edits.push_back({ivec3(local.x, y - ya, local.z), false, 0});
                                    rem++;
                                    if (y < level) { wet.edits.push_back({ivec3(local.x, y - ya, local.z), true, ws_.waterSlot}); add++; }
                                }
                            }
                        }
                    added += add;
                    removed += rem;
                });
                st.added = added;
                st.removed = removed;
                applyEdits(work);
                // A column lowered over a cave or a carve: its top is the next solid voxel down (D26).
                std::vector<int> fixed(before.size(), -1);
                workers_.rows(z1 - z0 + 1, [&](int a, int b) {
                    for (int j = a; j < b; j++)
                        for (int i = 0; i < w; i++) {
                            const size_t o = size_t(i) + size_t(w) * size_t(j);
                            if (after[o] >= before[o] || after[o] == 0) continue;
                            uint8_t slot = 0;
                            if (!groundSlot(x0 + i, after[o] - 1, z0 + j, work, slot)) fixed[o] = topFrom(x0 + i, z0 + j, after[o] - 2, work);
                        }
                }, 32);
                std::unique_lock lock(heightLock_);
                for (size_t o = 0; o < fixed.size(); o++)
                    if (fixed[o] >= 0) {
                        after[o] = uint16_t(fixed[o]);
                        t_.height[t_.column(x0 + int(o % size_t(w)), z0 + int(o / size_t(w)))] = after[o];
                    }
            }

            // ---- B': a sphere (D25): every voxel inside it, read and changed; the heights read back ----
            if (pending) sphere(sphereStamp_, work, st, x0, z0, x1, z1, before, after);
            else if (r.brush && isSphere(r.stroke.kind)) sphere(r.stroke, work, st, x0, z0, x1, z1, before, after);
            const auto t2 = Clock::now();
            st.ms[1] = ms(t1, t2);

            // ---- C: the settle's slides (D19) ----
            // The columns the brush moved, and the ones within three of them, become the settle's (row by row, a
            // run at a time).
            if (r.settle && st.brushColumns) {
                const int w = x1 - x0 + 1;
                for (int z = z0; z <= z1; z++)
                    for (int x = x0; x <= x1;) {
                        const size_t o = size_t(x - x0) + size_t(w) * size_t(z - z0);
                        if (before[o] == after[o]) { x++; continue; }
                        int e = x;
                        while (e + 1 <= x1 && before[size_t(e + 1 - x0) + size_t(w) * size_t(z - z0)] != after[size_t(e + 1 - x0) + size_t(w) * size_t(z - z0)]) e++;
                        activateRun(z, x, e);
                        x = e + 1;
                    }
            }
            // Several passes when no brush is held and every active column is in the snapshots: each pass reaches
            // at most six columns past the last, well inside the snapshots' cell of margin (D28).
            const bool repeat = !r.brush && activeCount_ <= settleCap(r);
            size_t looked = 0;
            auto t3 = t2;
            for (int pass = 0; pass < (repeat ? SETTLE_PASSES : 1); pass++) {
                // Not while a sphere is part done: what slid into its unfinished cells would be left hanging when
                // they are done (D27).
                if (!r.settle || activeCount_ == 0 || spherePending() || looked >= settleCap(r)) break;
                const auto lap = Clock::now();
                std::vector<uint32_t> processed;
                // A slide: `count` voxels off the top of `from` onto `to`, their slots at `offset` (bottom first).
                struct Move { uint32_t from, to, offset; uint16_t count; int floor; };   // floor: the giver's top if all of it goes, or -1
                std::vector<Move> moves;
                std::vector<uint8_t> movedSlots;
                {
                    // This tick's givers are the columns of one parity, by turns (D28); the others wait, still active.
                    const uint32_t parity = settleTick_++ & 1u;
                    std::vector<uint32_t> waiting;
                    visitActive(settleCap(r), true, [&](uint32_t c) {
                        const uint32_t x = c % uint32_t(t_.nx), z = c / uint32_t(t_.nx);
                        ((x + z) & 1u) == parity ? processed.push_back(c) : waiting.push_back(c);
                    });
                    for (uint32_t c : waiting) setBit(c);
                    const size_t n = processed.size();
                    st.settleColumns += n;
                    looked += n;
                    const size_t grain = 4096;
                    struct Part { std::vector<Move> moves; std::vector<uint8_t> slots; };
                    std::vector<Part> parts((n + grain - 1) / grain);
                    workers_.forEach(parts.size(), [&](size_t p) {
                        for (size_t i = p * grain; i < std::min(n, (p + 1) * grain); i++) {
                            const uint32_t c = processed[i];
                            const int x = int(c % uint32_t(t_.nx)), z = int(c / uint32_t(t_.nx));
                            const int h = t_.height[c];
                            if (h <= MIN_HEIGHT) continue;
                            // The steepest way down: a cliff to the next column (a drop of 2+), else over three
                            // columns steeper than 2 in 3 (~34 deg) -- the voxel lands three columns on.
                            static const int DX[4] = {1, -1, 0, 0}, DZ[4] = {0, 0, 1, -1};
                            int best = 0, bestTo = -1, cliff = 0;
                            for (int d = 0; d < 4; d++) {
                                const int x1n = x + DX[d], z1n = z + DZ[d];
                                if (x1n < 0 || z1n < 0 || x1n >= t_.nx || z1n >= t_.nz) continue;
                                const int drop1 = h - t_.height[t_.column(x1n, z1n)];
                                if (drop1 >= 2) {
                                    if (drop1 - 1 > best) { best = drop1 - 1; bestTo = int(t_.column(x1n, z1n)); cliff = drop1; }
                                    continue;
                                }
                                const int x3 = x + 3 * DX[d], z3 = z + 3 * DZ[d];
                                if (x3 < 0 || z3 < 0 || x3 >= t_.nx || z3 >= t_.nz) continue;
                                const int drop3 = h - t_.height[t_.column(x3, z3)];
                                if (drop3 >= 3 && drop3 - 2 > best) { best = drop3 - 2; bestTo = int(t_.column(x3, z3)); cliff = 0; }
                            }
                            if (bestTo < 0) continue;
                            // Only loose ground slides (looked up only where it could: most columns are at rest).
                            uint8_t slot = 0;
                            if (!groundSlot(x, h - 1, z, work, slot)) continue;
                            const int8_t m = ws_.matOf[slot];
                            if (m < 0 || !info(Mat(m)).loose) continue;
                            // Off a cliff, up to half its drop goes at once (D's rule takes only what keeps the receiver
                            // under the giver), as deep as the loose layer goes: rock never moves.
                            const int want = cliff ? std::clamp(cliff / 2, 1, 64) : 1;
                            uint8_t taken[64];
                            int got = 0;
                            for (; got < want; got++) {
                                const int y = h - 1 - got;
                                uint8_t sl = 0;
                                if (y < MIN_HEIGHT || !groundSlot(x, y, z, work, sl)) break;
                                const int8_t mm = ws_.matOf[sl];
                                if (mm < 0 || !info(Mat(mm)).loose) break;
                                taken[got] = sl;
                            }
                            if (got == 0) continue;
                            // A loose lip over a carve, all of it going: the column's top is then what is under the hollow
                            // (D26, D28).
                            int floor = -1;
                            {
                                uint8_t under = 0;
                                const int yb = h - 1 - got;
                                if (yb >= 0 && !groundSlot(x, yb, z, work, under)) floor = topFrom(x, z, yb, work);
                            }
                            Part& part = parts[p];
                            part.moves.push_back({c, uint32_t(bestTo), uint32_t(part.slots.size()), uint16_t(got), floor});
                            for (int k = got - 1; k >= 0; k--) part.slots.push_back(taken[k]);
                        }
                    });
                    for (Part& part : parts) {
                        const uint32_t base = uint32_t(movedSlots.size());
                        for (Move mv : part.moves) { mv.offset += base; moves.push_back(mv); }
                        movedSlots.insert(movedSlots.end(), part.slots.begin(), part.slots.end());
                    }
                }
                t3 = Clock::now();
                st.ms[2] += ms(lap, t3);

                // ---- D: the slides committed ----
                if (!moves.empty()) {
                    // Givers have this tick's parity, receivers the other (a move goes 1 or 3 columns along an axis), so
                    // no column both gives and receives (D28). Per receiver, its givers in column order; each giver's
                    // voxels are taken top first and land only while the receiver stays two under the giver: every
                    // voxel that moves lowers the sum of squared heights by 2 at least, so the settle ends.
                    std::sort(moves.begin(), moves.end(), [](const Move& a, const Move& b) { return a.to != b.to ? a.to < b.to : a.from < b.from; });
                    std::vector<int> accepted(moves.size(), 0);
                    for (size_t i = 0; i < moves.size();) {
                        size_t j = i;
                        int y = t_.height[moves[i].to];
                        for (; j < moves.size() && moves[j].to == moves[i].to; j++) {
                            const int hg = t_.height[moves[j].from];
                            accepted[j] = hg - y >= 2 ? std::min<int>(moves[j].count, (hg - y - 2) / 2 + 1) : 0;
                            y += accepted[j];
                        }
                        i = j;
                    }
                    struct Change { uint32_t column; int oldH, newH; std::vector<std::pair<int, int>> writes; };   // (y, slot or -1)
                    std::vector<Change> changes;
                    std::unordered_map<uint32_t, size_t> at;
                    auto changeOf = [&](uint32_t c) -> size_t {
                        auto it = at.find(c);
                        if (it != at.end()) return it->second;
                        at.emplace(c, changes.size());
                        changes.push_back({c, t_.height[c], t_.height[c], {}});
                        return changes.size() - 1;
                    };
                    for (size_t k = 0; k < moves.size(); k++) {
                        if (accepted[k] == 0) continue;
                        Change& g = changes[changeOf(moves[k].from)];
                        g.newH = accepted[k] == moves[k].count && moves[k].floor >= 0 ? moves[k].floor : g.newH - accepted[k];
                    }
                    for (size_t i = 0; i < moves.size();) {
                        size_t j = i;
                        int got = 0;
                        while (j < moves.size() && moves[j].to == moves[i].to) got += accepted[j++];
                        if (got == 0) { i = j; continue; }
                        Change& ch = changes[changeOf(moves[i].to)];
                        // A grass top buried under what lands becomes soil.
                        {
                            uint8_t topSlot = 0;
                            const int x = int(moves[i].to % uint32_t(t_.nx)), z = int(moves[i].to / uint32_t(t_.nx));
                            if (groundSlot(x, ch.oldH - 1, z, work, topSlot) && topSlot == ws_.slot[Grass]) ch.writes.push_back({ch.oldH - 1, ws_.slot[Soil]});
                        }
                        int y = ch.newH;
                        const size_t first = ch.writes.size();
                        for (size_t k = i; k < j; k++)   // the giver's top `accepted` voxels, bottom first
                            for (int v = moves[k].count - accepted[k]; v < moves[k].count; v++)
                                ch.writes.push_back({y++, movedSlots[moves[k].offset + uint32_t(v)]});
                        for (size_t w = first; w + 1 < ch.writes.size(); w++)
                            if (ch.writes[w].second == ws_.slot[Grass]) ch.writes[w].second = ws_.slot[Soil];
                        st.slid += uint64_t(y - ch.newH);
                        ch.newH = y;
                        i = j;
                    }
                    // The vacated tops: cleared down to the new height (anything landed there overwrote the rest).
                    for (Change& ch : changes)
                        for (int y = ch.newH; y < ch.oldH; y++) ch.writes.push_back({y, -1});
                    // Committed, in column order.
                    std::sort(changes.begin(), changes.end(), [](const Change& a, const Change& b) { return a.column < b.column; });
                    {
                        std::unique_lock lock(heightLock_);
                        for (const Change& ch : changes) t_.height[ch.column] = uint16_t(ch.newH);
                    }
                    std::vector<uint64_t> cells;
                    for (const Change& ch : changes) {
                        const int x = int(ch.column % uint32_t(t_.nx)), z = int(ch.column / uint32_t(t_.nx));
                        for (const auto& [y, s] : ch.writes) cells.push_back(key(0, ws_.cellIndex(x / CELL, y / CELL, z / CELL)));
                    }
                    std::sort(cells.begin(), cells.end());
                    cells.erase(std::unique(cells.begin(), cells.end()), cells.end());
                    ensureCopies(cells, work, st);
                    for (const Change& ch : changes) {
                        const int x = int(ch.column % uint32_t(t_.nx)), z = int(ch.column / uint32_t(t_.nx));
                        for (const auto& [y, s] : ch.writes) {
                            CellWork& g = *work.at(key(0, ws_.cellIndex(x / CELL, y / CELL, z / CELL)));
                            g.edits.push_back({ivec3(x % CELL, y % CELL, z % CELL), s >= 0, uint8_t(std::max(s, 0))});
                        }
                        addActive(ch.column);
                    }
                    applyEdits(work);
                }
                const auto t4p = Clock::now();
                st.ms[3] += ms(t3, t4p);
            }
            st.activeLeft = activeCount_;
            const auto t4 = Clock::now();
            st.jobMs = ms(t0, t4);

            // The changed copies, in key order (the install order, so the scene's chunk rows are the same each run).
            std::vector<uint64_t> keys;
            for (auto& [k, w] : work) keys.push_back(k);
            std::sort(keys.begin(), keys.end());
            for (uint64_t k : keys) result.cells.push_back(std::move(work[k]));
            st.cells = result.cells.size();
            return result;
        }

        // A sphere stamped (D25): `x0..z1` and `before`/`after` are set to its columns and their heights, so the
        // settle wakes where the tops moved.
        void sphere(const Stroke& s, std::unordered_map<uint64_t, std::unique_ptr<CellWork>>& work, TickStats& st, int& x0, int& z0,
                    int& x1, int& z1, std::vector<uint16_t>& before, std::vector<uint16_t>& after) {
            discRect(s, x0, z0, x1, z1);
            if (x0 > x1 || z0 > z1) return;
            const bool adding = (s.kind == BrushKind::SphereAdd) != s.inverse;
            const float rv = s.reach() / VOXEL;
            const float cx = s.x / VOXEL, cy = s.y / VOXEL, cz = s.z / VOXEL;
            const int ylo = std::max(adding ? 0 : MIN_HEIGHT, int(std::floor(cy - rv))), yhi = std::min(HEIGHT - 1, int(std::ceil(cy + rv)));
            if (ylo > yhi) return;
            const int w = x1 - x0 + 1, h = z1 - z0 + 1;
            before.resize(size_t(w) * size_t(h));
            for (int j = 0; j < h; j++)
                for (int i = 0; i < w; i++) before[size_t(i) + size_t(w) * size_t(j)] = t_.height[t_.column(x0 + i, z0 + j)];
            after = before;
            // A column's chord through the ball: the voxels whose centres are inside it. False if it misses.
            auto chord = [&](int x, int z, int& lo, int& hi) {
                const float dx = float(x) + 0.5f - cx, dz = float(z) + 0.5f - cz;
                const float rr = rv * rv - dx * dx - dz * dz;
                if (rr < 0.0f) return false;
                const float half = std::sqrt(rr);
                lo = std::max(ylo, int(std::ceil(cy - half - 0.5f)));
                hi = std::min(yhi, int(std::floor(cy + half - 0.5f)));
                return lo <= hi;
            };
            // The ball's cells, with the voxels each would read, nearest its centre first; a stamp already part done
            // (the same ball as last tick) skips the cells it did. As many as SPHERE_TICK_VOXELS allow (one at
            // least) are done this tick (D27).
            const bool sameStamp = sphereStamp_.kind == s.kind && sphereStamp_.inverse == s.inverse && sphereStamp_.x == s.x &&
                                   sphereStamp_.y == s.y && sphereStamp_.z == s.z && sphereStamp_.reach() == s.reach() &&
                                   sphereStamp_.material == s.material;
            if (!sameStamp) { sphereDone_.clear(); sphereStamp_ = s; }
            struct Candidate { double distance; uint64_t cellKey; double voxels; };
            std::vector<Candidate> candidates;
            for (int bz = z0 / CELL; bz <= z1 / CELL; bz++)
                for (int bx = x0 / CELL; bx <= x1 / CELL; bx++) {
                    std::vector<double> perY(size_t(CELLS_Y), 0.0);
                    for (int z = std::max(z0, bz * CELL); z <= std::min(z1, bz * CELL + CELL - 1); z++)
                        for (int x = std::max(x0, bx * CELL); x <= std::min(x1, bx * CELL + CELL - 1); x++) {
                            int lo, hi;
                            if (!chord(x, z, lo, hi)) continue;
                            for (int by = lo / CELL; by <= hi / CELL; by++)
                                perY[size_t(by)] += double(std::min(hi, by * CELL + CELL - 1) - std::max(lo, by * CELL) + 1);
                        }
                    for (int by = ylo / CELL; by <= yhi / CELL; by++) {
                        if (perY[size_t(by)] <= 0.0) continue;
                        const uint64_t k = key(0, ws_.cellIndex(bx, by, bz));
                        if (sphereDone_.count(k)) continue;
                        const double dx = (bx + 0.5) * CELL - cx, dy = (by + 0.5) * CELL - cy, dz = (bz + 0.5) * CELL - cz;
                        candidates.push_back({dx * dx + dy * dy + dz * dz, k, perY[size_t(by)]});
                    }
                }
            std::sort(candidates.begin(), candidates.end(), [](const Candidate& a, const Candidate& b) {
                return a.distance != b.distance ? a.distance < b.distance : a.cellKey < b.cellKey;
            });
            std::vector<uint64_t> cells;
            double budget = 0.0;
            size_t taken = 0;
            for (; taken < candidates.size(); taken++) {
                if (taken > 0 && budget + candidates[taken].voxels > SPHERE_TICK_VOXELS) break;
                budget += candidates[taken].voxels;
                cells.push_back(candidates[taken].cellKey);
                cells.push_back(candidates[taken].cellKey + 1u);   // its water
                sphereDone_.insert(candidates[taken].cellKey);
            }
            st.sphereCellsLeft = sphereLeft_ = candidates.size() - taken;
            ensureCopies(cells, work, st);
            std::vector<CellWork*> grounds;
            for (uint64_t k : cells) if ((k & 1u) == 0) grounds.push_back(work.at(k).get());
            std::vector<std::atomic<int>> topAdded(before.size());
            for (auto& a : topAdded) a.store(-1, std::memory_order_relaxed);
            std::atomic<uint64_t> added{0}, removed{0};
            const uint8_t slot = ws_.slot[s.material];
            workers_.forEach(grounds.size(), [&](size_t gi) {
                CellWork& g = *grounds[gi];
                CellWork& wet = *work.at(key(1, ws_.cellIndex(g.cx, g.cy, g.cz)));
                const int ya = g.cy * CELL, yb = ya + CELL - 1;
                const int ax = std::max(x0, g.cx * CELL), bx = std::min(x1, g.cx * CELL + CELL - 1);
                const int az = std::max(z0, g.cz * CELL), bz = std::min(z1, g.cz * CELL + CELL - 1);
                uint64_t add = 0, rem = 0;
                for (int z = az; z <= bz; z++)
                    for (int x = ax; x <= bx; x++) {
                        int lo, hi;
                        if (!chord(x, z, lo, hi)) continue;
                        lo = std::max(lo, ya);
                        hi = std::min(hi, yb);
                        if (lo > hi) continue;
                        const size_t o = size_t(x - x0) + size_t(w) * size_t(z - z0);
                        const int level = t_.brick(x, z).water, oldTop = before[o];
                        int top = -1;
                        for (int y = lo; y <= hi; y++) {
                            const ivec3 local(x - g.cx * CELL, y - ya, z - g.cz * CELL);
                            const bool solid = projv::utils::tileTableVoxel(g.tiles, local);
                            if (adding && !solid) {
                                g.edits.push_back({local, true, slot});
                                add++;
                                top = y;
                                if (y >= oldTop && y < level) { wet.edits.push_back({local, false, 0}); rem++; }
                            } else if (!adding && solid) {
                                g.edits.push_back({local, false, 0});
                                rem++;
                            }
                        }
                        if (top >= 0) {
                            int seen = topAdded[o].load(std::memory_order_relaxed);
                            while (top > seen && !topAdded[o].compare_exchange_weak(seen, top, std::memory_order_relaxed)) {}
                        }
                    }
                added += add;
                removed += rem;
            });
            applyEdits(work);
            // The new tops: over what was added, or read down through what was carved.
            workers_.rows(h, [&](int a, int b) {
                for (int j = a; j < b; j++)
                    for (int i = 0; i < w; i++) {
                        const size_t o = size_t(i) + size_t(w) * size_t(j);
                        if (adding) {
                            after[o] = uint16_t(std::max<int>(before[o], topAdded[o].load(std::memory_order_relaxed) + 1));
                            continue;
                        }
                        int lo, hi;
                        if (before[o] == 0 || !chord(x0 + i, z0 + j, lo, hi) || before[o] - 1 < lo || before[o] - 1 > hi) continue;
                        // Read down from the old top: the chord's cells may not all be done this tick.
                        after[o] = uint16_t(topFrom(x0 + i, z0 + j, before[o] - 1, work));
                    }
            }, 32);
            // A carve under the water's level, open to the sky, fills to the level (as Lower).
            if (!adding) {
                for (int j = 0; j < h; j++)
                    for (int i = 0; i < w; i++) {
                        const size_t o = size_t(i) + size_t(w) * size_t(j);
                        if (after[o] >= before[o]) continue;
                        const int x = x0 + i, z = z0 + j, level = t_.brick(x, z).water;
                        for (int y = std::max<int>(after[o], ylo); y < std::min<int>(level, before[o]); y++) {
                            auto it = work.find(key(1, ws_.cellIndex(x / CELL, y / CELL, z / CELL)));
                            if (it == work.end()) continue;
                            it->second->edits.push_back({ivec3(x % CELL, y % CELL, z % CELL), true, ws_.waterSlot});
                            added++;
                        }
                    }
                applyEdits(work);
            }
            std::unique_lock lock(heightLock_);
            for (int j = 0; j < h; j++)
                for (int i = 0; i < w; i++) {
                    const size_t o = size_t(i) + size_t(w) * size_t(j);
                    if (after[o] == before[o]) continue;
                    t_.height[t_.column(x0 + i, z0 + j)] = after[o];
                    st.brushColumns++;
                }
            st.added = added;
            st.removed = removed;
        }

        // The settle's columns: a bit each. A column and the ones within three along each axis become active.
        void setRange(int z, int a, int b) {
            if (z < 0 || z >= t_.nz) return;
            a = std::max(a, 0);
            b = std::min(b, t_.nx - 1);
            if (a > b) return;
            const size_t first = t_.column(a, z), last = t_.column(b, z);
            for (size_t wi = first / 64; wi <= last / 64; wi++) {
                const size_t lo = std::max(first, wi * 64) - wi * 64, hi = std::min(last, wi * 64 + 63) - wi * 64;
                const uint64_t mask = (hi - lo == 63 ? ~0ull : ((1ull << (hi - lo + 1)) - 1ull)) << lo;
                activeCount_ += size_t(std::popcount(mask & ~bits_[wi]));
                bits_[wi] |= mask;
            }
        }
        void activateRun(int z, int a, int b) {
            setRange(z, a - 3, b + 3);
            for (int k = 1; k <= 3; k++) { setRange(z - k, a, b); setRange(z + k, a, b); }
        }
        void setBit(uint32_t c) {
            const uint64_t m = 1ull << (c % 64u);
            if (!(bits_[c / 64u] & m)) { bits_[c / 64u] |= m; activeCount_++; }
        }
        static size_t settleCap(const TickRequest& r) { return r.brush ? SETTLE_CAP_BRUSHING : SETTLE_CAP; }
        void addActive(uint32_t c) {
            const int x = int(c % uint32_t(t_.nx)), z = int(c / uint32_t(t_.nx));
            activateRun(z, x, x);
        }
        // The next `cap` active columns from the cursor, in index order, wrapping round (so no part of the world
        // waits on another forever); `take`: cleared, and the cursor moved past them.
        template <typename Visit>
        void visitActive(size_t cap, bool take, Visit&& visit) { visitActiveOf(*this, cap, take, visit); }
        template <typename Visit>
        void visitActive(size_t cap, bool, Visit&& visit) const { visitActiveOf(*this, cap, false, visit); }
        template <typename Self, typename Visit>
        static void visitActiveOf(Self& self, size_t cap, bool take, Visit& visit) {
            if (self.activeCount_ == 0) return;
            size_t seen = 0, wi = self.cursor_;
            const size_t words = self.bits_.size();
            for (size_t step = 0; step < words && seen < cap; step++, wi = (wi + 1 == words ? 0 : wi + 1)) {
                uint64_t word = self.bits_[wi];
                while (word && seen < cap) {
                    const int bit = std::countr_zero(word);
                    word &= word - 1;
                    visit(uint32_t(wi * 64 + size_t(bit)));
                    seen++;
                    if constexpr (!std::is_const_v<Self>)
                        if (take) { self.bits_[wi] &= ~(1ull << bit); self.activeCount_--; }
                }
                if constexpr (!std::is_const_v<Self>)
                    if (take) self.cursor_ = word ? wi : (wi + 1 == words ? 0 : wi + 1);
            }
        }

        // Main thread: the copies into the scene.
        void install(projv::Scene& scene, TickResult& result) {
            const auto t0 = std::chrono::steady_clock::now();
            for (auto& w : result.cells) {
                if (w->skip) {
                    result.stats.skipped++;
                    continue;
                }
                if (w->grid == 1 && w->tiles.texels.empty() && scene.grids[size_t(ws_.waterGrid)].cellToChunk[ws_.cellIndex(w->cx, w->cy, w->cz)] < 0)
                    continue;   // no water before or after
                if (w->grid == 0 && w->tiles.texels.empty() && !w->materialized &&
                    scene.grids[size_t(ws_.groundGrid)].cellToChunk[ws_.cellIndex(w->cx, w->cy, w->cz)] < 0)
                    continue;
                const projv::ChunkHandle h = installCell(scene, w->grid == 0 ? ws_.groundGrid : ws_.waterGrid, w->cx, w->cy, w->cz, std::move(w->tiles));
                if (onInstalled) onInstalled(scene, h);
            }
            result.stats.ms[4] = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        }

    public:
        // Called for each chunk a tick installs (the program puts back its GPU level, D2).
        std::function<void(projv::Scene&, projv::ChunkHandle)> onInstalled;

    private:
        Terrain& t_;
        WorldScene& ws_;
        Workers& workers_;
        std::vector<uint8_t> residual_;          // per column, the fraction of a voxel a brush has not yet moved, 1/256ths
        std::vector<uint64_t> bits_;               // the settle's active columns, a bit each
        std::atomic<size_t> activeCount_{0};       // read by the main thread while a job runs (the HUD)
        size_t cursor_ = 0;
        uint32_t settleTick_ = 0;                  // the givers' parity, by turns (D28)
        std::unordered_map<uint64_t, Snap> snaps_;
        Stroke sphereStamp_;                       // the ball the done cells belong to (D27)
        std::unordered_set<uint64_t> sphereDone_;
        size_t sphereLeft_ = 0;                    // its cells still to do
        std::future<TickResult> job_;
        std::shared_mutex heightLock_;
    };
}

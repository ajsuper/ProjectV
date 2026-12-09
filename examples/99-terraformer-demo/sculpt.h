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
#include <array>
#include <atomic>
#include <bit>
#include <type_traits>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <future>
#include <memory>
#include <shared_mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "world.h"

namespace terra {
    // The tools (D6, D22-D25): 2.5D ones change each column's height; the spheres are 3D.
    enum class BrushKind : uint8_t { Raise, Lower, Flatten, Mountain, SphereAdd, SphereRemove, Excavate };
    constexpr int BRUSH_COUNT = 7;
    inline const char* brushName(BrushKind k) {
        static const char* names[BRUSH_COUNT] = {"Raise", "Lower", "Flatten", "Mountain", "Sphere add", "Sphere remove", "Excavate"};
        return names[int(k)];
    }
    // Excavate is Sphere remove stamped where the cursor meets a voxel face, not the heightmap (D36).
    inline bool isSphere(BrushKind k) { return k == BrushKind::SphereAdd || k == BrushKind::SphereRemove || k == BrushKind::Excavate; }
    constexpr float SPHERE_MAX = 20.0f;  // the spheres' largest radius, metres (D27: a big one spreads over ticks)
    constexpr float MOUNTAIN_RATE = 2.0f;  // Mountain grows at this times the brush's rate at its peak (D27)
    // The most a tick does (D27), so a big brush spreads its work over ticks rather than stalling one: voxels a
    // 2.5D brush moves (its step is cut to fit), and voxels a sphere reads (its cells are done nearest first, over
    // as many ticks as they take; a held press finishes the ball).
    constexpr double BRUSH_TICK_VOXELS = 16e6;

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
        float    seconds = 0.0f;           // the brush time this tick did (cut to BRUSH_TICK_VOXELS)
        float    taper = 1.0f;             // the mountain's growth factor from its flanks' slope (D29)
        double   ms[5] = {};               // A, B, C, D, and the main thread's install
        double   jobMs = 0;
        double   part[4] = {};             // the edit's parts (B and the sphere): copies, voxels, tops, water (D31)
        double   settlePart[3] = {};       // the settle's D: copies, edits applied, the walks
        int      passes = 0;               // settle passes run
        std::chrono::steady_clock::time_point finished;   // when the job ended (the latency breakdown, D31)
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

    // The settle's heights as a pass changes them (D), over the heightmap: an open-addressed table keyed by column.
    // `top`: the write that is the column's top now (-1 the column's own, not read yet; -2 read, not grass).
    class LiveHeights {
    public:
        struct Entry { uint32_t column = UINT32_MAX; int h = 0; int32_t top = -1; bool giver = false; };
        explicit LiveHeights(size_t expected) {
            size_t n = 64;
            while (n < expected * 2) n <<= 1;
            table_.resize(n);
        }
        Entry& at(uint32_t column, int base) {
            size_t i = slotOf(column);
            for (;; i = (i + 1) & (table_.size() - 1)) {
                if (table_[i].column == column) return table_[i];
                if (table_[i].column == UINT32_MAX) {
                    if (++used_ * 2 > table_.size()) { grow(); return at(column, base); }
                    table_[i].column = column;
                    table_[i].h = base;
                    return table_[i];
                }
            }
        }
        int height(uint32_t column, int base) const {
            for (size_t i = slotOf(column);; i = (i + 1) & (table_.size() - 1)) {
                if (table_[i].column == column) return table_[i].h;
                if (table_[i].column == UINT32_MAX) return base;
            }
        }
        bool isGiver(uint32_t column) const {
            for (size_t i = slotOf(column);; i = (i + 1) & (table_.size() - 1)) {
                if (table_[i].column == column) return table_[i].giver;
                if (table_[i].column == UINT32_MAX) return false;
            }
        }
        template <typename F> void each(F&& f) const { for (const Entry& e : table_) if (e.column != UINT32_MAX) f(e.column, e.h); }
    private:
        size_t slotOf(uint32_t c) const { return size_t((uint64_t(c) * 0x9E3779B97F4A7C15ull) >> 40) & (table_.size() - 1); }
        void grow() {
            std::vector<Entry> old;
            old.swap(table_);
            table_.assign(old.size() * 2, Entry{});
            used_ = 0;
            for (const Entry& e : old)
                if (e.column != UINT32_MAX) { Entry& n = at(e.column, e.h); n.top = e.top; n.giver = e.giver; }
        }
        std::vector<Entry> table_;
        size_t used_ = 0;
    };

    class Sculptor {
    public:
        static constexpr size_t SETTLE_CAP = 1000000;   // columns a settle tick looks at (D19)
        static constexpr size_t SETTLE_CAP_BRUSHING = 250000;   // ... while a brush is held: the brush goes first (D28)
        static constexpr int    SETTLE_PASSES = 8;     // settle passes a tick at most, with no brush held (D28)
        static constexpr int    MIN_HEIGHT = 20;       // the bedrock, 1 m: Lower stops there
        static constexpr int    AVALANCHE_REACH = 120; // columns a slide may run down in one move (under a cell's margin)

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
        // `interruptible`: a settle tick that may stop after any pass once yieldSoon() is called -- the brush goes
        // first (D28) -- for ticks the program starts by hand, not for a recording's (which must not depend on timing).
        bool start(const projv::Scene& scene, const TickRequest& r, bool interruptible = false) {
            if (job_.valid()) return false;
            prepare(scene, r);
            yield_ = false;
            interruptible_ = interruptible;
            job_ = std::async(std::launch::async, [this, r] { return run(r); });
            return true;
        }
        bool busy() const { return job_.valid(); }
        // Main thread: a brush is waiting; an interruptible settle tick ends after the pass it is in.
        void yieldSoon() { yield_ = true; }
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
            if (r.brush) {
                int x0, z0, x1, z1;
                discRect(r.stroke, x0, z0, x1, z1);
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
        // Main thread, no job running: column `c` and its neighbours are looked at by the settle (something else
        // changed the ground there -- a piece fell away, or one was baked back).
        void activate(uint32_t c) { addActive(c); }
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

        // The ridge tiles over columns [x0, x1] x [z0, z1] for `seed` and `wave` (metres), made on the workers where
        // missing (only those the disc of `s` reaches; the rest are null): row-major from tile (tx0, tz0), `tw` a row.
        std::vector<const float*> ridgeTiles(uint32_t seed, float wave, int x0, int z0, int x1, int z1, const Stroke& s, int& tx0, int& tz0, int& tw) {
            if (seed != ridgeSeed_ || wave != ridgeWave_ || ridgeTiles_.size() > 4096) {   // a new press, or 64 MB of them
                ridgeTiles_.clear();
                ridgeSeed_ = seed;
                ridgeWave_ = wave;
            }
            tx0 = x0 >> 6; tz0 = z0 >> 6;
            tw = (x1 >> 6) - tx0 + 1;
            const int th = (z1 >> 6) - tz0 + 1;
            std::vector<const float*> out(size_t(tw) * size_t(th), nullptr);
            std::vector<std::pair<uint64_t, std::array<float, 4096>*>> fresh;
            for (int tz = tz0; tz < tz0 + th; tz++)
                for (int tx = tx0; tx < tx0 + tw; tx++) {
                    // Only tiles the disc reaches.
                    const float lx = float(tx * 64) * VOXEL, hx = float(tx * 64 + 64) * VOXEL, lz = float(tz * 64) * VOXEL, hz = float(tz * 64 + 64) * VOXEL;
                    const float gx = std::max({lx - s.x, 0.0f, s.x - hx}), gz = std::max({lz - s.z, 0.0f, s.z - hz});
                    if (gx * gx + gz * gz >= s.radius * s.radius) continue;
                    const uint64_t k = uint64_t(uint32_t(tx)) | (uint64_t(uint32_t(tz)) << 32);
                    auto it = ridgeTiles_.find(k);
                    if (it == ridgeTiles_.end()) {
                        it = ridgeTiles_.emplace(k, std::make_unique<std::array<float, 4096>>()).first;
                        fresh.push_back({k, it->second.get()});
                    }
                    out[size_t(tx - tx0) + size_t(tw) * size_t(tz - tz0)] = it->second->data();
                }
            workers_.forEach(fresh.size(), [&](size_t i) {
                const int tx = int(uint32_t(fresh[i].first)), tz = int(uint32_t(fresh[i].first >> 32));
                float* v = fresh[i].second->data();
                for (int z = 0; z < 64; z++)
                    for (int x = 0; x < 64; x++) {
                        const float px = (float(tx * 64 + x) + 0.5f) * VOXEL / wave, pz = (float(tz * 64 + z) + 0.5f) * VOXEL / wave;
                        v[x + 64 * z] = 0.45f + 0.85f * ridged(px, pz, seed, 3);
                    }
            });
            return out;
        }

        // The settle's next step down from column (x, z) for a voxel at the top of a stack `stack` high there (the
        // column's height, or one more for a voxel sitting on it): the steepest of a cliff to the next column (2+
        // under the stack) or a slope over 2 in 3 to the column three on (3+ under it), first of equals in DX
        // order; -1 when it rests, or when the step would go past AVALANCHE_REACH columns (`travelled` so far) or
        // out of the tick's snapshots. `heightOf(column)`.
        template <typename Height>
        int downhill(int x, int z, int stack, int travelled, Height&& heightOf) const {
            static const int DX[4] = {1, -1, 0, 0}, DZ[4] = {0, 0, 1, -1};
            int best = 0, next = -1, nx = 0, nz = 0;
            for (int d = 0; d < 4; d++) {
                const int ax = x + DX[d], az = z + DZ[d];
                if (ax < 0 || az < 0 || ax >= t_.nx || az >= t_.nz) continue;
                const int d1 = stack - heightOf(uint32_t(t_.column(ax, az)));
                if (d1 >= 2) {
                    if (d1 - 1 > best) { best = d1 - 1; next = int(t_.column(ax, az)); nx = ax; nz = az; }
                    continue;
                }
                const int bx = x + 3 * DX[d], bz = z + 3 * DZ[d];
                if (bx < 0 || bz < 0 || bx >= t_.nx || bz >= t_.nz) continue;
                const int d3 = stack - heightOf(uint32_t(t_.column(bx, bz)));
                if (d3 >= 3 && d3 - 2 > best) { best = d3 - 2; next = int(t_.column(bx, bz)); nx = bx; nz = bz; }
            }
            if (next < 0) return -1;
            if (travelled + std::abs(nx - x) + std::abs(nz - z) > AVALANCHE_REACH || !inSnapshot(nx, nz)) return -1;
            return next;
        }

        // Whether column (x, z)'s cells are in this tick's snapshots.
        bool inSnapshot(int x, int z) const { return snapColumns_[size_t(x / CELL) + size_t(t_.cellsX) * size_t(z / CELL)] != 0; }

        // Main thread: shared snapshots of every cell the request may read or touch.
        void prepare(const projv::Scene& scene, const TickRequest& r) {
            snaps_.clear();
            if (reads_.size() != ws_.kinds.size()) reads_.assign(ws_.kinds.size(), nullptr);
            for (size_t c : readSet_) reads_[c] = nullptr;
            readSet_.clear();
            snapColumns_.assign(size_t(t_.cellsX) * size_t(t_.cellsZ), 0);
            for (size_t col : cellColumns(r)) {
                snapColumns_[col] = 1;
                const int cx = int(col % size_t(t_.cellsX)), cz = int(col / size_t(t_.cellsX));
                for (int cy = 0; cy < CELLS_Y; cy++) {
                    const size_t cell = ws_.cellIndex(cx, cy, cz);
                    snaps_[key(0, cell)] = Snap{cellTiles(scene, ws_.groundGrid, cell)};
                    reads_[cell] = snaps_[key(0, cell)].tiles.get();
                    readSet_.push_back(cell);
                    snaps_[key(1, cell)] = Snap{cellTiles(scene, ws_.waterGrid, cell)};
                }
            }
        }

        // The ground's palette slot at voxel (x, y, z), from this tick's copy or the snapshot; false if empty.
        bool groundSlot(int x, int y, int z, const std::unordered_map<uint64_t, std::unique_ptr<CellWork>>& work, uint8_t& slot) const {
            (void)work;   // its copies are in reads_ as they are made
            const projv::utils::TileTable* tiles = reads_[ws_.cellIndex(x / CELL, y / CELL, z / CELL)];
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
                if (w->grid == 0) { reads_[cell] = &w->tiles; readSet_.push_back(cell); }   // read from the copy from now on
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
            const bool heights = r.brush && !isSphere(r.stroke.kind);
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
                    // The mountain's ridges: three octaves of noise per column, a function of the column, the press's
                    // seed and the wavelength only -- so kept per column, in 64^2 tiles, for the press: a peak held still
                    // or dragged computes the noise only where the disc reaches new ground (D31, revised: a cache keyed by
                    // the centre missed on every move of a drag, 40-49 ms of a tick).
                    const bool mountain = s.kind == BrushKind::Mountain;
                    std::vector<const float*> ridgeRows;   // the tiles over the disc's rectangle, row by row
                    int tx0 = 0, tz0 = 0, tw = 0;
                    if (mountain && cacheRidges) ridgeRows = ridgeTiles(s.seed, wave, x0, z0, x1, z1, s, tx0, tz0, tw);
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
                                    const float bell = (1.0f - d * d) * (1.0f - d * d);
                                    float ridge;
                                    if (!ridgeRows.empty()) ridge = ridgeRows[size_t((x >> 6) - tx0) + size_t(tw) * size_t((z >> 6) - tz0)][(x & 63) + 64 * (z & 63)];
                                    else ridge = 0.45f + 0.85f * ridged((float(x) + 0.5f) * VOXEL / wave, (float(z) + 0.5f) * VOXEL / wave, s.seed, 3);
                                    const float factor = 1.0f + (ridge - 1.0f) * smoothstep(0.15f, 0.6f, d);
                                    const float fall = taper * bell * factor;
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
                    // Committed on the workers (rows apart): a 75 m disc is 9 M columns, too many for one thread.
                    std::unique_lock lock(heightLock_);
                    std::atomic<size_t> moved{0};
                    workers_.rows(h, [&](int a, int b) {
                        size_t n = 0;
                        for (int j = a; j < b; j++)
                            for (int i = 0; i < w; i++) {
                                const size_t o = size_t(i) + size_t(w) * size_t(j);
                                if (after[o] != before[o]) {
                                    t_.height[t_.column(x0 + i, z0 + j)] = after[o];
                                    n++;
                                }
                            }
                        moved += n;
                    }, 32);
                    st.brushColumns += moved;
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
                    // A row of cells to a worker: each writes only its own cells' ranges.
                    const int cz0 = z0 / CELL, cz1 = z1 / CELL;
                    workers_.forEach(size_t(cz1 - cz0 + 1), [&](size_t ci) {
                        const int cz = cz0 + int(ci);
                        for (int z = std::max(z0, cz * CELL); z <= std::min(z1, cz * CELL + CELL - 1); z++)
                            for (int x = x0; x <= x1; x++) {
                                const size_t o = size_t(x - x0) + size_t(w) * size_t(z - z0);
                                if (before[o] == after[o]) continue;
                                auto& rg = range[size_t(x / CELL) + size_t(t_.cellsX) * size_t(cz)];
                                const int lo = std::min(before[o], after[o]), hi = std::max(before[o], after[o]) - 1;
                                rg.first = std::min(rg.first, lo);
                                rg.second = std::max(rg.second, hi);
                            }
                    });
                    for (size_t c = 0; c < range.size(); c++) {
                        if (range[c].second < 0) continue;
                        const int cx = int(c % size_t(t_.cellsX)), cz = int(c / size_t(t_.cellsX));
                        for (int cy = range[c].first / CELL; cy <= range[c].second / CELL; cy++) {
                            cells.push_back(key(0, ws_.cellIndex(cx, cy, cz)));
                            cells.push_back(key(1, ws_.cellIndex(cx, cy, cz)));
                        }
                    }
                }
                auto pt = std::chrono::steady_clock::now();
                auto lapPart = [&](int i) { const auto n = std::chrono::steady_clock::now(); st.part[i] += std::chrono::duration<double, std::milli>(n - pt).count(); pt = n; };
                ensureCopies(cells, work, st);
                lapPart(0);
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
                    uint64_t add = 0, rem = 0;
                    // The ground's voxels a block at a time, as dense grids (D31: one TileEdit a voxel cost a mountain
                    // tick 20 ms); the water's, fewer, as edits. Per 16x16 block column, the y range that moved.
                    constexpr int BPC = CELL / 16;
                    int lowY[BPC * BPC], highY[BPC * BPC];
                    std::fill(std::begin(lowY), std::end(lowY), CELL);
                    std::fill(std::begin(highY), std::end(highY), -1);
                    for (int z = cz0; z <= cz1; z++)
                        for (int x = cx0; x <= cx1; x++) {
                            const size_t o = size_t(x - x0) + size_t(w) * size_t(z - z0);
                            const int hb = before[o], ha = after[o];
                            if (hb == ha) continue;
                            const int lo = std::max(std::min(hb, ha), ya) - ya, hi = std::min(std::max(hb, ha), yb) - 1 - ya;
                            if (lo > hi) continue;
                            const int bc = ((x - g.cx * CELL) >> 4) + BPC * ((z - g.cz * CELL) >> 4);
                            lowY[bc] = std::min(lowY[bc], lo);
                            highY[bc] = std::max(highY[bc], hi);
                            const int level = t_.brick(x, z).water;   // the water's side: cleared under what rose, filled over what fell
                            const ivec3 local(x - g.cx * CELL, 0, z - g.cz * CELL);
                            for (int y = lo + ya; y <= hi + ya && y < level; y++) {
                                if (ha > hb) { wet.edits.push_back({ivec3(local.x, y - ya, local.z), false, 0}); rem++; }
                                else { wet.edits.push_back({ivec3(local.x, y - ya, local.z), true, ws_.waterSlot}); add++; }
                            }
                        }
                    std::vector<ivec3> blocks;
                    for (int bz = 0; bz < BPC; bz++)
                        for (int bx = 0; bx < BPC; bx++) {
                            const int bc = bx + BPC * bz;
                            for (int by = lowY[bc] >= 0 && highY[bc] >= lowY[bc] ? lowY[bc] / 16 : 1; by <= highY[bc] / 16 && highY[bc] >= 0; by++)
                                blocks.push_back(ivec3(bx, by, bz));
                        }
                    projv::utils::editTileBlocks(g.tiles, blocks, [&](ivec3 b, projv::utils::TileBlockCells& c) {
                        const int wx = g.cx * CELL + b.x * 16, wy = ya + b.y * 16, wz = g.cz * CELL + b.z * 16;
                        Skin skins[16];
                        bool have[16] = {};
                        for (int z = 0; z < 16; z++)
                            for (int x = 0; x < 16; x++) {
                                const int X = wx + x, Z = wz + z;
                                if (X < x0 || X > x1 || Z < z0 || Z > z1) continue;
                                const size_t o = size_t(X - x0) + size_t(w) * size_t(Z - z0);
                                const int hb = before[o], ha = after[o];
                                if (hb == ha) continue;
                                const int y0 = std::max(std::min(hb, ha), wy), y1 = std::min(std::max(hb, ha), wy + 16);
                                if (y0 >= y1) continue;
                                uint16_t* column = &c[size_t(x) + 16 * 16 * size_t(z)];
                                if (ha > hb) {   // gained: the skin and strata by the rule, under the new heights
                                    const int k = (x >> 2) + 4 * (z >> 2);
                                    if (!have[k]) { skins[k] = skinAt(t_, X >> 2, Z >> 2); have[k] = true; }
                                    for (int y = y0; y < y1; y++) column[16 * (y - wy)] = uint16_t(ws_.slot[brickMaterial(t_, skins[k], X >> 2, y >> 2, Z >> 2)] + 1);
                                    add += uint64_t(y1 - y0);
                                } else {         // lost
                                    for (int y = y0; y < y1; y++) column[16 * (y - wy)] = 0;
                                    rem += uint64_t(y1 - y0);
                                }
                            }
                    });
                    added += add;
                    removed += rem;
                });
                st.added = added;
                st.removed = removed;
                applyEdits(work);
                lapPart(1);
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
                workers_.rows(z1 - z0 + 1, [&](int a, int b) {
                    for (size_t o = size_t(a) * size_t(w); o < size_t(b) * size_t(w); o++)
                        if (fixed[o] >= 0) {
                            after[o] = uint16_t(fixed[o]);
                            t_.height[t_.column(x0 + int(o % size_t(w)), z0 + int(o / size_t(w)))] = after[o];
                        }
                }, 32);
                lapPart(2);
            }

            // ---- B': a sphere (D25): every voxel inside it, read and changed; the heights read back ----
            if (r.brush && isSphere(r.stroke.kind)) sphere(r.stroke, work, st, x0, z0, x1, z1, before, after);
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
                if (!r.settle || activeCount_ == 0 || looked >= settleCap(r)) break;
                if (pass > 0 && interruptible_ && yield_) break;   // a brush is waiting: it goes first
                const auto lap = Clock::now();
                st.passes++;
                std::vector<uint32_t> processed;
                // A slide: up to `count` voxels off the top of `from` (their slots at `offset`, top first), down its
                // path (`steps` landing steps at `path`: each the column and the one before it on the path).
                // floor: the giver's top if all of it goes, or -1.
                struct Move { uint32_t from, path, steps, offset; uint16_t count; int floor; };
                std::vector<Move> moves;
                std::vector<uint8_t> movedSlots;
                std::vector<uint32_t> paths;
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
                    const size_t grain = 512;   // givers cluster (round an edit): small parts keep the workers even
                    struct Part { std::vector<Move> moves; std::vector<uint8_t> slots; std::vector<uint32_t> path; };
                    std::vector<Part> parts((n + grain - 1) / grain);
                    std::vector<std::vector<uint32_t>> part0Deferred(parts.size());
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
                            // A giver whose cells are not in this tick's snapshots (woken by an earlier pass at the
                            // snapshots' edge) waits for the next tick, still active.
                            if (!inSnapshot(x, z) || !inSnapshot(bestTo % t_.nx, bestTo / t_.nx)) { part0Deferred[p].push_back(c); continue; }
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
                            // An avalanche: what slides runs on down the steepest way, a column (a cliff) or three (the
                            // 2-in-3 slope) at a time, while a voxel sitting on the next column would still be over the
                            // angle: it comes to rest in one move, not a column a pass. The path is walked here on the
                            // heights as the pass found them (D walks its end again on the heights as it leaves them),
                            // inside the tick's snapshots and AVALANCHE_REACH columns at most (under a cell's margin).
                            Part& part = parts[p];
                            const uint32_t pathAt = uint32_t(part.path.size());
                            {
                                int px = bestTo % t_.nx, pz = bestTo / t_.nx, travelled = std::abs(px - x) + std::abs(pz - z);
                                part.path.push_back(uint32_t(bestTo));
                                for (;;) {
                                    const int next = downhill(px, pz, t_.height[t_.column(px, pz)] + 1, travelled,
                                                              [&](uint32_t col) { return int(t_.height[col]); });
                                    if (next < 0) break;
                                    px = next % t_.nx; pz = next / t_.nx;
                                    part.path.push_back(uint32_t(next));
                                }
                            }
                            part.moves.push_back({c, pathAt, uint32_t(part.path.size() - pathAt), uint32_t(part.slots.size()), uint16_t(got), floor});
                            for (int k = 0; k < got; k++) part.slots.push_back(taken[k]);   // top first
                        }
                    });
                    for (const auto& list : part0Deferred) for (uint32_t c : list) setBit(c);
                    for (Part& part : parts) {
                        const uint32_t base = uint32_t(movedSlots.size()), pathBase = uint32_t(paths.size());
                        for (Move mv : part.moves) { mv.offset += base; mv.path += pathBase; moves.push_back(mv); }
                        movedSlots.insert(movedSlots.end(), part.slots.begin(), part.slots.end());
                        paths.insert(paths.end(), part.path.begin(), part.path.end());
                    }
                }
                t3 = Clock::now();
                st.ms[2] += ms(lap, t3);

                // ---- D: the slides committed ----
                if (!moves.empty()) {
                    // Givers in column order, each voxel top first, against the heights as this pass leaves them: a voxel
                    // runs down its path (C's, its last steps walked again on the heights now, and on while a voxel
                    // there would still be over the angle) and lands on the last column of it that gives nothing this
                    // pass -- where it rests. Every voxel that moves lands two or more under where it left, so it lowers
                    // the sum of squared heights by 2 at least, and the settle ends (D28); no column gives and receives
                    // in one pass.
                    std::sort(moves.begin(), moves.end(), [](const Move& a, const Move& b) { return a.from < b.from; });
                    // The heights this pass has changed, over the heightmap (which stays as it was until the commit,
                    // so the camera's reads never wait on the pass).
                    LiveHeights live(moves.size() * 4 + 64);
                    // A bit per column the table holds, so most reads (columns the pass has not touched) go straight to
                    // the heightmap; cleared again after the pass.
                    if (liveBits_.size() != (t_.height.size() + 63) / 64) liveBits_.assign((t_.height.size() + 63) / 64, 0);
                    auto mark = [&](uint32_t col) { liveBits_[col >> 6] |= 1ull << (col & 63u); };
                    for (const Move& mv : moves) { live.at(mv.from, t_.height[mv.from]).giver = true; mark(mv.from); }
                    auto liveHeight = [&](uint32_t col) {
                        return (liveBits_[col >> 6] >> (col & 63u)) & 1u ? live.height(col, t_.height[col]) : int(t_.height[col]);
                    };
                    struct Write { uint32_t column; int y; int slot; };   // slot -1: cleared
                    std::vector<Write> writes;
                    const uint8_t grass = ws_.slot[Grass], soil = ws_.slot[Soil];
                    std::vector<uint32_t> walk;
                    std::vector<int> walked;   // the columns travelled to each step of the walk
                    const auto w0 = Clock::now();
                    for (const Move& mv : moves) {
                        int gh = liveHeight(mv.from);
                        const int oldH = gh;
                        const int gx = int(mv.from % uint32_t(t_.nx)), gz = int(mv.from / uint32_t(t_.nx));
                        walk.assign(1, mv.from);
                        walked.assign(1, 0);
                        for (uint32_t k = 0; k < mv.steps; k++) {
                            const uint32_t col = paths[mv.path + k], prev = walk.back();
                            walk.push_back(col);
                            walked.push_back(walked.back() + std::abs(int(col % uint32_t(t_.nx)) - int(prev % uint32_t(t_.nx))) +
                                             std::abs(int(col / uint32_t(t_.nx)) - int(prev / uint32_t(t_.nx))));
                        }
                        size_t restart = walk.size() > 3 ? walk.size() - 3 : 0;
                        int k = 0;
                        for (; k < mv.count; k++) {
                            walk.resize(restart + 1);
                            walked.resize(restart + 1);
                            for (;;) {   // on down, from the restart, on the heights now
                                const uint32_t cur = walk.back();
                                const int cx = int(cur % uint32_t(t_.nx)), cz = int(cur / uint32_t(t_.nx));
                                const int next = downhill(cx, cz, cur == mv.from ? gh : liveHeight(cur) + 1, walked.back(), liveHeight);
                                if (next < 0) break;
                                walked.push_back(walked.back() + std::abs(next % t_.nx - cx) + std::abs(next / t_.nx - cz));
                                walk.push_back(uint32_t(next));
                            }
                            size_t i = walk.size() - 1;
                            while (i > 0 && live.isGiver(walk[i])) i--;
                            if (i == 0) break;
                            const uint32_t to = walk[i];
                            LiveHeights::Entry& r = live.at(to, t_.height[to]);
                            mark(to);
                            if (r.h + 2 > gh) break;   // (a walk taken up from the middle of its path may not go so low)
                            // A grass top buried under what lands becomes soil.
                            if (r.top >= 0) { if (writes[size_t(r.top)].slot == grass) writes[size_t(r.top)].slot = soil; }
                            else {
                                uint8_t topSlot = 0;
                                if (groundSlot(int(to % uint32_t(t_.nx)), r.h - 1, int(to / uint32_t(t_.nx)), work, topSlot) && topSlot == grass)
                                    writes.push_back({to, r.h - 1, soil});
                            }
                            r.top = int32_t(writes.size());
                            writes.push_back({to, r.h, movedSlots[mv.offset + uint32_t(k)]});
                            r.h++;
                            gh--;
                            restart = i > 3 ? i - 3 : 0;
                        }
                        (void)gx; (void)gz;
                        st.slid += uint64_t(k);
                        if (k == 0) continue;
                        if (k == mv.count && mv.floor >= 0) gh = mv.floor;   // a lip gone whole: its column opens (D26)
                        live.at(mv.from, t_.height[mv.from]).h = gh;
                        for (int y = gh; y < oldH; y++) writes.push_back({mv.from, y, -1});
                    }
                    st.settlePart[2] += ms(w0, Clock::now());
                    if (std::getenv("TERRA_SETTLE_DEBUG")) {
                        size_t givers = 0, full = 0, steps = 0, stuck = 0;
                        (void)walk;
                        for (const Move& mv : moves) { givers++; steps += mv.steps; }
                        (void)full; (void)stuck;
                        size_t landed = 0;
                        for (const Write& w : writes) landed += w.slot >= 0;
                        std::printf("SETTLEDEBUG: pass: %zu looked, %zu givers (mean %.1f landing steps), %zu writes, %zu landed\n", processed.size(), givers,
                                    givers ? double(steps) / double(givers) : 0.0, writes.size(), landed);
                    }
                    // Committed, in column order.
                    std::vector<std::pair<uint32_t, uint16_t>> committed;
                    live.each([&](uint32_t c, int h) {
                        liveBits_[c >> 6] = 0;
                        if (h != t_.height[c]) committed.push_back({c, uint16_t(h)});
                    });
                    std::sort(committed.begin(), committed.end());
                    {
                        std::unique_lock lock(heightLock_);
                        for (auto [c, h] : committed) t_.height[c] = h;
                    }
                    for (auto [c, h] : committed) addActive(c);
                    // The writes as tile edits, a cell's together (in write order within a cell): bucketed by cell, a
                    // pass touching tens of cells with a hundred thousand writes.
                    std::unordered_map<uint64_t, std::vector<projv::utils::TileEdit>> byCell;
                    for (const Write& wr : writes) {
                        const int x = int(wr.column % uint32_t(t_.nx)), z = int(wr.column / uint32_t(t_.nx));
                        byCell[key(0, ws_.cellIndex(x / CELL, wr.y / CELL, z / CELL))].push_back(
                            {ivec3(x % CELL, wr.y % CELL, z % CELL), wr.slot >= 0, uint8_t(std::max(wr.slot, 0))});
                    }
                    std::vector<uint64_t> cells;
                    for (const auto& [k, e] : byCell) cells.push_back(k);
                    std::sort(cells.begin(), cells.end());
                    const auto c0 = Clock::now();
                    ensureCopies(cells, work, st);
                    st.settlePart[0] += ms(c0, Clock::now());
                    for (uint64_t k : cells) {
                        std::vector<projv::utils::TileEdit>& to = work.at(k)->edits;
                        std::vector<projv::utils::TileEdit>& from = byCell[k];
                        if (to.empty()) to.swap(from);
                        else to.insert(to.end(), from.begin(), from.end());
                    }
                    const auto a0 = Clock::now();
                    applyEdits(work);
                    st.settlePart[1] += ms(a0, Clock::now());
                }
                const auto t4p = Clock::now();
                st.ms[3] += ms(t3, t4p);
            }
            st.activeLeft = activeCount_;
            const auto t4 = Clock::now();
            st.jobMs = ms(t0, t4);
            st.finished = t4;

            // The changed copies, in key order (the install order, so the scene's chunk rows are the same each run).
            std::vector<uint64_t> keys;
            for (auto& [k, w] : work) keys.push_back(k);
            std::sort(keys.begin(), keys.end());
            for (uint64_t k : keys) result.cells.push_back(std::move(work[k]));
            st.cells = result.cells.size();
            return result;
        }

        // A sphere stamped (D25, D27): the whole ball in one tick, a cell to a worker, each cell's 16^3 blocks the ball
        // reaches edited as dense grids (utils::editTileBlocks) -- never one TileEdit a voxel, so a 20 m ball is
        // tens of milliseconds, not seconds. `x0..z1` and `before`/`after` are set to its columns and their
        // heights, so the settle wakes where the tops moved. The same ball as the last one does nothing.
        void sphere(const Stroke& s, std::unordered_map<uint64_t, std::unique_ptr<CellWork>>& work, TickStats& st, int& x0, int& z0,
                    int& x1, int& z1, std::vector<uint16_t>& before, std::vector<uint16_t>& after) {
            const bool sameStamp = sphereStamped_ && sphereStamp_.kind == s.kind && sphereStamp_.inverse == s.inverse &&
                                   sphereStamp_.x == s.x && sphereStamp_.y == s.y && sphereStamp_.z == s.z &&
                                   sphereStamp_.reach() == s.reach() && sphereStamp_.material == s.material;
            if (sameStamp) { x0 = z0 = 0; x1 = z1 = -1; return; }
            sphereStamp_ = s;
            sphereStamped_ = true;
            discRect(s, x0, z0, x1, z1);
            if (x0 > x1 || z0 > z1) return;
            const bool adding = (s.kind == BrushKind::SphereAdd) != s.inverse;
            const float rv = s.reach() / VOXEL;
            const float cx = s.x / VOXEL, cy = s.y / VOXEL, cz = s.z / VOXEL;
            const int ylo = std::max(adding ? 0 : MIN_HEIGHT, int(std::floor(cy - rv))), yhi = std::min(HEIGHT - 1, int(std::ceil(cy + rv)));
            if (ylo > yhi) { x1 = x0 - 1; return; }
            const int w = x1 - x0 + 1, h = z1 - z0 + 1;
            before.resize(size_t(w) * size_t(h));
            for (int j = 0; j < h; j++)
                for (int i = 0; i < w; i++) before[size_t(i) + size_t(w) * size_t(j)] = t_.height[t_.column(x0 + i, z0 + j)];
            after = before;
            // A column's chord through the ball: the voxels whose centres are inside it. False if it misses.
            std::vector<int16_t> chordLo(before.size(), 1), chordHi(before.size(), 0);
            workers_.rows(h, [&](int a, int b) {
                for (int j = a; j < b; j++)
                    for (int i = 0; i < w; i++) {
                        const float dx = float(x0 + i) + 0.5f - cx, dz = float(z0 + j) + 0.5f - cz;
                        const float rr = rv * rv - dx * dx - dz * dz;
                        if (rr < 0.0f) continue;
                        const float half = std::sqrt(rr);
                        const size_t o = size_t(i) + size_t(w) * size_t(j);
                        chordLo[o] = int16_t(std::max(ylo, int(std::ceil(cy - half - 0.5f))));
                        chordHi[o] = int16_t(std::min(yhi, int(std::floor(cy + half - 0.5f))));
                    }
            }, 32);
            auto chord = [&](int x, int z, int& lo, int& hi) {
                if (x < x0 || x > x1 || z < z0 || z > z1) return false;
                const size_t o = size_t(x - x0) + size_t(w) * size_t(z - z0);
                lo = chordLo[o];
                hi = chordHi[o];
                return lo <= hi;
            };
            // A 16^3 block (world block coordinates) reaches into the ball.
            auto blockMeets = [&](int bx, int by, int bz) {
                auto gap = [](float c, int b) { const float lo = float(b * 16), hi = float(b * 16 + 16); return c < lo ? lo - c : (c > hi ? c - hi : 0.0f); };
                const float gx = gap(cx, bx), gy = gap(cy, by), gz = gap(cz, bz);
                return gx * gx + gy * gy + gz * gz < (rv + 1.0f) * (rv + 1.0f);
            };
            // The cells it reaches, ground and water.
            std::vector<uint64_t> cells;
            for (int bz = z0 / CELL; bz <= z1 / CELL; bz++)
                for (int bx = x0 / CELL; bx <= x1 / CELL; bx++)
                    for (int by = ylo / CELL; by <= yhi / CELL; by++) {
                        bool meets = false;
                        for (int k = 0; k < CELL / 16 && !meets; k++)
                            for (int j = 0; j < CELL / 16 && !meets; j++)
                                for (int i = 0; i < CELL / 16 && !meets; i++) meets = blockMeets(bx * 8 + i, by * 8 + j, bz * 8 + k);
                        if (!meets) continue;
                        cells.push_back(key(0, ws_.cellIndex(bx, by, bz)));
                        cells.push_back(key(1, ws_.cellIndex(bx, by, bz)));
                    }
            auto pt = std::chrono::steady_clock::now();
            auto lapPart = [&](int i) { const auto n = std::chrono::steady_clock::now(); st.part[i] += std::chrono::duration<double, std::milli>(n - pt).count(); pt = n; };
            ensureCopies(cells, work, st);
            lapPart(0);
            std::vector<CellWork*> grounds;
            for (uint64_t k : cells) if ((k & 1u) == 0) grounds.push_back(work.at(k).get());
            // A 16^3 block wholly inside: every voxel centre at least half a voxel inside the sphere (the ball is
            // convex, so its eight corner voxels decide), and inside the chords' height limits.
            const int floorY = adding ? 0 : MIN_HEIGHT;
            auto blockInside = [&](int bx, int by, int bz) {
                if (by * 16 < floorY || by * 16 + 15 > yhi || by * 16 < ylo) return false;
                const float limit = (rv - 0.5f) * (rv - 0.5f);
                for (int c = 0; c < 8; c++) {
                    const float px = float(bx * 16 + ((c & 1) ? 15 : 0)) + 0.5f - cx, py = float(by * 16 + ((c & 2) ? 15 : 0)) + 0.5f - cy,
                                pz = float(bz * 16 + ((c & 4) ? 15 : 0)) + 0.5f - cz;
                    if (px * px + py * py + pz * pz > limit) return false;
                }
                return true;
            };
            // A cell's blocks the ball reaches -- those wholly inside as one op (`whole`, or edited cell by cell when
            // `whole` is Cells), the rest by a block edit that runs `f(cell, x, z, lo, hi)` over each column's voxels
            // inside it (cell coordinates). Returns the voxels the whole-block ops changed.
            auto editBall = [&](CellWork& g, projv::utils::TileBlockOp::Kind whole, uint8_t slot, auto&& f) {
                std::vector<projv::utils::TileBlockOp> blocks;
                for (int k = 0; k < CELL / 16; k++)
                    for (int j = 0; j < CELL / 16; j++)
                        for (int i = 0; i < CELL / 16; i++) {
                            const int bx = g.cx * 8 + i, by = g.cy * 8 + j, bz = g.cz * 8 + k;
                            if (!blockMeets(bx, by, bz)) continue;
                            blocks.push_back({ivec3(i, j, k), blockInside(bx, by, bz) ? whole : projv::utils::TileBlockOp::Cells, slot});
                        }
                return projv::utils::editTileBlocks(g.tiles, blocks, [&](ivec3 b, projv::utils::TileBlockCells& c) {
                    const int wx = g.cx * CELL + b.x * 16, wy = g.cy * CELL + b.y * 16, wz = g.cz * CELL + b.z * 16;
                    for (int z = 0; z < 16; z++)
                        for (int x = 0; x < 16; x++) {
                            int lo, hi;
                            if (!chord(wx + x, wz + z, lo, hi)) continue;
                            lo = std::max(lo, wy);
                            hi = std::min(hi, wy + 15);
                            if (lo > hi) continue;
                            f(c, x, z, lo - wy, hi - wy, wx + x, wz + z, wy);
                        }
                });
            };
            std::atomic<uint64_t> added{0}, removed{0};
            const uint16_t fill = uint16_t(ws_.slot[s.material] + 1);
            workers_.forEach(grounds.size(), [&](size_t gi) {
                uint64_t add = 0, rem = 0;
                using Op = projv::utils::TileBlockOp;
                const uint64_t whole = editBall(*grounds[gi], adding ? Op::FillEmpty : Op::Clear, uint8_t(fill - 1),
                                                [&](projv::utils::TileBlockCells& c, int x, int z, int lo, int hi, int, int, int) {
                    for (int y = lo; y <= hi; y++) {
                        uint16_t& v = c[size_t(x) + 16 * (size_t(y) + 16 * size_t(z))];
                        if (adding && !v) { v = fill; add++; }
                        else if (!adding && v) { v = 0; rem++; }
                    }
                });
                (adding ? add : rem) += whole;
                added += add;
                removed += rem;
            });
            lapPart(1);
            // The new tops: over what was added (the chord is all solid now), or read down through what was carved.
            workers_.rows(h, [&](int a, int b) {
                for (int j = a; j < b; j++)
                    for (int i = 0; i < w; i++) {
                        const size_t o = size_t(i) + size_t(w) * size_t(j);
                        int lo, hi;
                        if (!chord(x0 + i, z0 + j, lo, hi)) continue;
                        if (adding) after[o] = uint16_t(std::max<int>(before[o], hi + 1));
                        else if (before[o] > 0 && before[o] - 1 >= lo && before[o] - 1 <= hi) after[o] = uint16_t(topFrom(x0 + i, z0 + j, lo - 1, work));
                    }
            }, 32);
            lapPart(2);
            // The water: a ball added clears what it fills; a carve under the water's level, open to the sky, fills
            // to the level (as Lower), inside the ball's cells.
            int topLevel = 0;   // the highest water level over the disc: a carve fills no cell above it
            for (int z = z0; z <= z1; z += 4)
                for (int x = x0; x <= x1; x += 4) topLevel = std::max<int>(topLevel, t_.brick(x, z).water);
            std::vector<CellWork*> wets;
            for (uint64_t k : cells)
                if ((k & 1u) == 1) {
                    CellWork& wet = *work.at(k);
                    if (adding ? !wet.tiles.texels.empty() : wet.cy * CELL < topLevel) wets.push_back(&wet);
                }
            workers_.forEach(wets.size(), [&](size_t wi) {
                uint64_t add = 0, rem = 0;
                using Op = projv::utils::TileBlockOp;
                // A ball added clears the water inside it, whole blocks at once; a carve's fill reads each column.
                const uint64_t whole = editBall(*wets[wi], adding ? Op::Clear : Op::Cells, 0, [&](projv::utils::TileBlockCells& c, int x, int z, int lo, int hi, int wx, int wz, int wy) {
                    const size_t o = size_t(wx - x0) + size_t(w) * size_t(wz - z0);
                    const int level = t_.brick(wx, wz).water;
                    for (int y = lo; y <= hi; y++) {
                        uint16_t& v = c[size_t(x) + 16 * (size_t(y) + 16 * size_t(z))];
                        if (adding) { if (v) { v = 0; rem++; } continue; }
                        const int wyv = wy + y;
                        if (!v && wyv >= after[o] && wyv < level && wyv < before[o]) { v = uint16_t(ws_.waterSlot + 1); add++; }
                    }
                });
                rem += whole;
                added += add;
                removed += rem;
            });
            lapPart(3);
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
        // Whether the mountain's ridges are kept per column for a press (the headless check turns it off on one copy:
        // the voxels must be the same either way).
        bool cacheRidges = true;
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
        std::vector<char> snapColumns_;            // per cell column: in this tick's snapshots
        std::vector<const projv::utils::TileTable*> reads_;   // per ground cell: what the tick reads (its copy, else its snapshot)
        std::vector<size_t> readSet_;              // the cells reads_ holds
        std::vector<uint64_t> liveBits_;           // the settle's D: a bit per column its pass has changed (all clear between)
        // The mountain's ridges (0.45 + 0.85 x ridged noise) per column, in 64^2 tiles keyed by tile, for one press's
        // seed and wavelength.
        std::unordered_map<uint64_t, std::unique_ptr<std::array<float, 4096>>> ridgeTiles_;
        uint32_t ridgeSeed_ = 0;
        float ridgeWave_ = -1.0f;
        Stroke sphereStamp_;                       // the last ball stamped: the same one again does nothing (D27)
        bool sphereStamped_ = false;
        std::future<TickResult> job_;
        std::atomic<bool> yield_{false};
        bool interruptible_ = false;
        std::shared_mutex heightLock_;
    };
}

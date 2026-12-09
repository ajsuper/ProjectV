#ifndef PROJECTV_VOXEL_WINDOW_H
#define PROJECTV_VOXEL_WINDOW_H

#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

#include "core/math.h"
#include "data_structures/scene.h"

// A dense window onto a component's voxels: a box of its voxel space (utils/component_space.h) copied
// into flat arrays, worked on there, and written back as the difference.
//
// For any pass that reads a neighbourhood. Neighbouring cells' neighbourhoods overlap almost entirely --
// a 3x3x3 count re-reads 18 of the 27 cells its neighbour just read -- and asked of the voxel tables one
// cell at a time that is a descent per read. The window reads each block once, the box at a time, and
// every later read is an index. Erosion, cellular automata, filters, growth, meshing: the caller decides
// what happens between read and write.
//
// The write side stays a difference against what was read, through the edit queue (queueVoxelAdd /
// queueVoxelRemove), so the edit still lands as one queue and one GPU flush, and a voxel the caller did
// not change is not touched.
namespace projv::utils {
    struct VoxelWindow {
        ComponentHandle component = INVALID_COMPONENT_HANDLE;
        // The box asked for, inclusive, and the context read around it: the window covers
        // [core.low - margin, core.high + margin]. A pass that reads `margin` cells past a cell it
        // decides can decide every cell of the core box without reading outside the window.
        core::ivec3 coreLow{0}, coreHigh{-1};
        int         margin = 0;
        core::ivec3 low{0}, high{-1};      // the whole window, inclusive
        core::ivec3 size{0};
        std::vector<uint8_t> solid;        // 1 per cell, x fastest
        std::vector<uint8_t> slot;         // palette slot where solid
        std::vector<uint8_t> readSolid;    // as read, for the write-back
        std::vector<uint8_t> readSlot;

        bool contains(core::ivec3 coord) const {
            return coord.x >= low.x && coord.y >= low.y && coord.z >= low.z && coord.x <= high.x &&
                   coord.y <= high.y && coord.z <= high.z;
        }
        bool inCore(core::ivec3 coord) const {
            return coord.x >= coreLow.x && coord.y >= coreLow.y && coord.z >= coreLow.z && coord.x <= coreHigh.x &&
                   coord.y <= coreHigh.y && coord.z <= coreHigh.z;
        }
        // Index of a cell inside the window; call contains() first.
        size_t index(core::ivec3 coord) const {
            const core::ivec3 l = coord - low;
            return (size_t(l.z) * size_t(size.y) + size_t(l.y)) * size_t(size.x) + size_t(l.x);
        }
        // Outside the window reads as `outside`: the caller says which way is safe (empty for growing,
        // solid for a distance from the surface, which an empty boundary would invent).
        bool solidAt(core::ivec3 coord, bool outside = false) const {
            return contains(coord) ? solid[index(coord)] != 0 : outside;
        }
        uint8_t slotAt(core::ivec3 coord) const { return contains(coord) ? slot[index(coord)] : 0; }
        void set(core::ivec3 coord, bool isSolid, uint8_t paletteSlot = 0) {
            if (!contains(coord)) return;
            const size_t i = index(coord);
            solid[i] = isSolid ? 1 : 0;
            slot[i] = isSolid ? paletteSlot : 0;
        }
        size_t cells() const { return solid.size(); }
    };

    enum class WindowStatus : uint8_t {
        Ok,
        Invalid,    // not a data component, no block in memory, or an inverted box
        TooLarge    // the window would pass maxCells: nothing was read
    };

    // Reads [low - margin, high + margin] of a component into `window`. Cells no block holds (outside a
    // loose chunk's cube, grid cells with no block or not loaded) read as empty. `window`'s buffers are
    // reused, so a caller running this every tick keeps one window and allocates once.
    WindowStatus readVoxelWindow(const Scene& scene, ComponentHandle component, core::ivec3 low, core::ivec3 high,
                                 int margin, VoxelWindow& window, size_t maxCells = size_t(1) << 26);

    // Queues every cell that differs from what was read: removes for cells now empty, adds naming the
    // palette slot for cells now solid or of another slot. `coreOnly` leaves the margin unwritten (a pass
    // that decides only the core box). The window's slots must be the component's palette's. Returns the
    // ops queued; the caller applies them (updateScene), as after any edit, and must re-read to write the
    // same window again.
    size_t writeVoxelWindow(Scene& scene, const VoxelWindow& window, bool coreOnly = false);

    // --- Morphology: one neighbourhood pass, decided against the pass's start -------------------
    //
    // **Every cell is decided against the window as it was when the pass began**; the changes are
    // gathered and applied after. Deciding against a half-updated window would make the result depend
    // on loop order -- a pass sweeping +x would smooth differently from one sweeping -x, and a dilate
    // would run across the whole region in one pass instead of growing one layer. That rule is what
    // makes an operator well defined, and it is why the pass, not each operator, owns the loop.

    // What a pass decided for one cell.
    struct CellChange {
        bool    solid = false;
        uint8_t slot = 0;
    };
    // Which cells of the box a pass may change (a brush's sphere, say). Empty means all of them.
    using CellFilter = std::function<bool(core::ivec3)>;

    // Runs `decide(before, coord, change) -> bool` for every cell of [low, high] (clamped to the window)
    // that `within` admits, `before` being the window at the pass's start; applies every true answer
    // afterwards. Returns the cells changed. Novel operators are a lambda: smooth, dilate and erode below
    // are three callers of this.
    template <typename Decide>
    size_t applyKernelPass(VoxelWindow& window, core::ivec3 low, core::ivec3 high, const CellFilter& within,
                           Decide&& decide) {
        low = core::max(low, window.low);
        high = core::min(high, window.high);
        if (low.x > high.x || low.y > high.y || low.z > high.z) return 0;
        std::vector<std::pair<size_t, CellChange>> changes;
        const VoxelWindow& before = window;
        for (int z = low.z; z <= high.z; z++)
            for (int y = low.y; y <= high.y; y++)
                for (int x = low.x; x <= high.x; x++) {
                    const core::ivec3 coord(x, y, z);
                    if (within && !within(coord)) continue;
                    CellChange change;
                    if (decide(before, coord, change)) changes.push_back({window.index(coord), change});
                }
        for (const auto& [i, change] : changes) {
            window.solid[i] = change.solid ? 1 : 0;
            window.slot[i] = change.solid ? change.slot : 0;
        }
        return changes.size();
    }

    // One layer grown: an empty cell with a solid face neighbour becomes solid, in that neighbour's slot
    // (the first of +x, -x, +y, -y, +z, -z). Face neighbours only, so growth keeps the surface's shape
    // rather than rounding it into a ball. Neighbours outside the window are not counted.
    size_t dilateVoxels(VoxelWindow& window, core::ivec3 low, core::ivec3 high, const CellFilter& within = {});
    // One layer peeled: a solid cell with an empty face neighbour (inside the window) becomes empty.
    size_t erodeVoxels(VoxelWindow& window, core::ivec3 low, core::ivec3 high, const CellFilter& within = {});

    struct SmoothSettings {
        int kernelRadius = 1;      // the cube counted: 1 is 3x3x3
        int threshold = -1;        // solid when more than this many kernel cells are; -1: half the kernel
        int minDisagreement = 1;   // how far past the threshold a cell must be to flip (1: any)
    };
    // Majority smoothing: a cell becomes solid when more than `threshold` cells of its kernel (itself
    // included, inside the window) are, empty otherwise -- if it is at least `minDisagreement` past the
    // line, so a surface with nothing out of place is left alone. A filled cell takes the slot most
    // common among the solid cells of its 3x3x3 (the cells it touches, whatever the kernel), the first
    // seen on a tie.
    size_t smoothVoxels(VoxelWindow& window, core::ivec3 low, core::ivec3 high, SmoothSettings settings = {},
                        const CellFilter& within = {});

    // Every solid cell of the window, `visit(coord, slot)`, z then y then x.
    template <typename Visit>
    void forEachWindowVoxel(const VoxelWindow& window, Visit&& visit) {
        size_t i = 0;
        for (int z = window.low.z; z <= window.high.z; z++)
            for (int y = window.low.y; y <= window.high.y; y++)
                for (int x = window.low.x; x <= window.high.x; x++, i++)
                    if (window.solid[i]) visit(core::ivec3(x, y, z), window.slot[i]);
    }
}

#endif

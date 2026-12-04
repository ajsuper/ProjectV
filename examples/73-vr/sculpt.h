// The VR sculptor's model, apart from the headset and the GPU: the sculpture's voxels as the program
// knows them, strokes stamped into them, undo, and the menu's layout. Pure CPU and deterministic, so
// the unit suite tests it on its own (tests/unit/test_vr_sculpt.cpp).
//
// Coordinates are the sculpture component's voxel space: voxel (x, y, z) fills [x, x + 1) along each
// axis, its centre at x + 0.5. A colour is packed R10G10B10 (packColor); 0 is empty, and no colour in
// the palette packs to 0.
#ifndef PROJV_EXAMPLES_VR_SCULPT_H
#define PROJV_EXAMPLES_VR_SCULPT_H

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <deque>
#include <tuple>
#include <unordered_map>
#include <vector>

#include "core/math.h"
#include "data_structures/scene.h"   // PendingVoxelOp
#include "data_structures/voxel.h"   // packColor

namespace sculpt {

using projv::core::ivec2;
using projv::core::ivec3;
using projv::core::vec2;
using projv::core::vec3;

struct VoxelHash {
    size_t operator()(const ivec3& v) const {
        return size_t(uint32_t(v.x) * 73856093u ^ uint32_t(v.y) * 19349663u ^ uint32_t(v.z) * 83492791u);
    }
};

/** One voxel changed: what it was and what it became (0: empty). */
struct Change {
    ivec3 voxel;
    uint32_t before = 0;
    uint32_t after = 0;
};

/** The engine's edit-queue ops for a list of changes, in order: adds with their colour, removes. */
inline std::vector<projv::PendingVoxelOp> toOps(const std::vector<Change>& changes, std::vector<projv::PendingVoxelOp>* removes) {
    std::vector<projv::PendingVoxelOp> adds;
    for (const Change& c : changes) {
        if (c.after) adds.push_back({true, c.voxel, c.after});
        else if (removes) removes->push_back({false, c.voxel, 0});
    }
    return adds;
}

constexpr float MIN_RADIUS = 1.0f;    // voxels (the example's are 1 cm)
constexpr float MAX_RADIUS = 40.0f;   // a sphere of 268,000 voxels: what one frame's first stamp can fill
constexpr size_t UNDO_DEPTH = 32;
constexpr int EXTENT = 1024;          // voxels either way of the origin a stroke may reach (10 m at 1 cm)

/**
 * The sculpture: every voxel it holds, the stroke being drawn and the strokes that can be undone.
 * Every call that changes voxels returns the changes, for the caller to queue (toOps).
 */
class Sculpture {
public:
    /** The voxel's colour, 0 when empty. */
    uint32_t at(const ivec3& v) const {
        auto it = voxels_.find(v);
        return it == voxels_.end() ? 0u : it->second;
    }
    size_t size() const { return voxels_.size(); }
    const std::unordered_map<ivec3, uint32_t, VoxelHash>& voxels() const { return voxels_; }

    /**
     * Sets every voxel whose centre is within `radius` of `centre` to `colour` (0 erases). Only the
     * voxels whose state changes are returned; they join the stroke in progress, if one is.
     */
    std::vector<Change> stamp(vec3 centre, float radius, uint32_t colour) {
        std::vector<Change> out;
        stampInto(centre, radius, colour, out);
        return out;
    }

    /**
     * A stroke's movement from `from` to `to`: spheres stamped along the segment, a third of the radius
     * apart, so a fast hand leaves a line rather than dots. `to` is always stamped; `from` is not (the
     * last call stamped it), and each sphere visits only the voxels the one before it did not cover: a
     * moving brush costs its leading edge, not its volume.
     */
    std::vector<Change> segment(vec3 from, vec3 to, float radius, uint32_t colour) {
        std::vector<Change> out;
        const float spacing = std::max(radius / 3.0f, 0.5f);
        const float length = glm::length(to - from);
        const int steps = std::min(std::max(int(std::ceil(length / spacing)), 1), 256);
        vec3 previous = from;
        for (int i = 1; i <= steps; ++i) {
            const vec3 centre = glm::mix(from, to, float(i) / float(steps));
            stampInto(centre, radius, colour, out, &previous);
            previous = centre;
        }
        return out;
    }

    /** Starts a stroke: the changes until endStroke are one undo step. */
    void beginStroke() {
        stroke_.clear();
        inStroke_ = true;
    }
    /** Ends it; a stroke that changed nothing is not kept. */
    void endStroke() {
        if (inStroke_ && !stroke_.empty()) pushUndo(std::move(stroke_));
        stroke_.clear();
        inStroke_ = false;
    }
    bool inStroke() const { return inStroke_; }

    /** Takes back the last stroke (ending one in progress first). The changes that do it. */
    std::vector<Change> undo() {
        endStroke();
        std::vector<Change> out;
        if (undo_.empty()) return out;
        const std::vector<Change> last = std::move(undo_.back());
        undo_.pop_back();
        // Backwards, so a voxel changed twice in one stroke ends as it was before the first.
        for (auto it = last.rbegin(); it != last.rend(); ++it) {
            const uint32_t now = at(it->voxel);
            if (now == it->before) continue;
            set(it->voxel, it->before);
            out.push_back({it->voxel, now, it->before});
        }
        return out;
    }
    size_t undoSteps() const { return undo_.size(); }

    /** Empties the sculpture, as one undo step. */
    std::vector<Change> clear() {
        endStroke();
        std::vector<Change> out;
        out.reserve(voxels_.size());
        for (const auto& [v, colour] : voxels_) out.push_back({v, colour, 0u});
        // A fixed order, so the same sculpture clears the same way (the unordered map's is not).
        std::sort(out.begin(), out.end(), [](const Change& a, const Change& b) {
            return std::tie(a.voxel.x, a.voxel.y, a.voxel.z) < std::tie(b.voxel.x, b.voxel.y, b.voxel.z);
        });
        voxels_.clear();
        if (!out.empty()) pushUndo(out);
        return out;
    }

    /**
     * Sets these voxels as a starting piece (0 erases): not part of any stroke and not an undo step -- undo cannot
     * take the piece away, though Clear can (and its undo puts it back). In a fixed order, as clear's.
     */
    std::vector<Change> load(const std::unordered_map<ivec3, uint32_t, VoxelHash>& piece) {
        endStroke();
        std::vector<Change> out;
        out.reserve(piece.size());
        for (const auto& [v, colour] : piece) {
            const uint32_t before = at(v);
            if (before != colour) out.push_back({v, before, colour});
        }
        std::sort(out.begin(), out.end(), [](const Change& a, const Change& b) {
            return std::tie(a.voxel.x, a.voxel.y, a.voxel.z) < std::tie(b.voxel.x, b.voxel.y, b.voxel.z);
        });
        for (const Change& c : out) set(c.voxel, c.after);
        return out;
    }

private:
    void set(const ivec3& v, uint32_t colour) {
        if (colour) voxels_[v] = colour;
        else voxels_.erase(v);
    }
    void pushUndo(std::vector<Change> step) {
        undo_.push_back(std::move(step));
        while (undo_.size() > UNDO_DEPTH) undo_.pop_front();
    }
    // `skip`: the centre of a sphere of the same radius already stamped, whose voxels are not visited again.
    void stampInto(vec3 centre, float radius, uint32_t colour, std::vector<Change>& out, const vec3* skip = nullptr) {
        radius = std::clamp(radius, MIN_RADIUS * 0.5f, MAX_RADIUS);
        const ivec3 lo = glm::max(ivec3(glm::floor(centre - radius)), ivec3(-EXTENT));
        const ivec3 hi = glm::min(ivec3(glm::floor(centre + radius)), ivec3(EXTENT - 1));
        const float r2 = radius * radius;
        for (int z = lo.z; z <= hi.z; ++z)
            for (int y = lo.y; y <= hi.y; ++y) {
                // Only the row's run inside the sphere.
                const float dy = float(y) + 0.5f - centre.y, dz = float(z) + 0.5f - centre.z;
                const float across = r2 - dy * dy - dz * dz;
                if (across < 0.0f) continue;
                const float half = std::sqrt(across);
                const int x0 = std::max(lo.x, int(std::ceil(centre.x - half - 0.5f)));
                const int x1 = std::min(hi.x, int(std::floor(centre.x + half - 0.5f)));
                for (int x = x0; x <= x1; ++x) {
                    const vec3 d = vec3(x, y, z) + 0.5f - centre;
                    if (glm::dot(d, d) > r2) continue;
                    if (skip) {
                        const vec3 e = vec3(x, y, z) + 0.5f - *skip;
                        if (glm::dot(e, e) <= r2) continue;
                    }
                    const ivec3 v(x, y, z);
                    const uint32_t before = at(v);
                    if (before == colour) continue;
                    set(v, colour);
                    const Change change{v, before, colour};
                    out.push_back(change);
                    if (inStroke_) stroke_.push_back(change);
                }
            }
    }

    std::unordered_map<ivec3, uint32_t, VoxelHash> voxels_;
    std::vector<Change> stroke_;
    bool inStroke_ = false;
    std::deque<std::vector<Change>> undo_;
};

// ---- The menu -----------------------------------------------------------------------------------
//
// A panel of voxels over the left hand, PANEL voxels across: the plate one voxel deep (z = 0), the
// buttons one more toward the viewer (z = 1), and their marks and frames a third (z = 2). Panel
// coordinates: x right, y up, (0, 0) the plate's lower-left corner.
//
//     colours (4 x 4)        brush  eraser
//     [] [] [] []             .      .        sizes, smallest at the top
//     [] [] [] []             o      o
//     [] [] [] []             O      O
//     [] [] [] []             @      @
//     [ Undo  ] [ Clear ]

constexpr int PANEL = 64;
constexpr int BUTTON = 7;
constexpr int PLATE_BOTTOM = 9;   // the plate's lowest row; below it the panel is empty

/** The brush's sixteen colours, sRGB bytes. None black: 0 packs to "empty". */
inline const std::array<projv::Color, 16>& palette() {
    static const std::array<projv::Color, 16> colours = {{
        {235, 235, 230}, {150, 150, 150}, {70, 70, 74},   {28, 28, 32},
        {220, 50, 50},   {240, 130, 40},  {245, 210, 60}, {120, 200, 70},
        {40, 140, 70},   {60, 190, 200},  {50, 100, 220}, {120, 70, 200},
        {220, 100, 180}, {140, 90, 50},   {210, 170, 120}, {250, 200, 190},
    }};
    return colours;
}
inline uint32_t paletteColour(int i) { return projv::packColor(palette()[size_t(std::clamp(i, 0, 15))]); }

/** The sizes the menu offers, as radii in voxels (1 cm), for the brush's column and the eraser's: 3.75 to 30 cm. */
constexpr std::array<float, 4> SIZES = {3.75f, 7.5f, 15.0f, 30.0f};

enum class ButtonKind { Colour, BrushSize, EraserSize, Undo, Clear };

struct Button {
    ButtonKind kind;
    int index = 0;     // the colour or the size
    ivec2 lo, hi;      // panel voxels, inclusive
};

/** The menu's buttons, in a fixed order (colours 0..15, brush sizes, eraser sizes, Undo, Clear). */
inline const std::vector<Button>& menuButtons() {
    static const std::vector<Button> buttons = [] {
        std::vector<Button> b;
        auto row = [](int r) { return PANEL - 3 - BUTTON - r * 9; };   // r = 0 at the top
        for (int i = 0; i < 16; ++i) {
            const ivec2 lo(3 + (i % 4) * 9, row(i / 4));
            b.push_back({ButtonKind::Colour, i, lo, lo + ivec2(BUTTON - 1)});
        }
        for (int i = 0; i < 4; ++i) {
            const ivec2 lo(42, row(i));
            b.push_back({ButtonKind::BrushSize, i, lo, lo + ivec2(BUTTON - 1)});
        }
        for (int i = 0; i < 4; ++i) {
            const ivec2 lo(53, row(i));
            b.push_back({ButtonKind::EraserSize, i, lo, lo + ivec2(BUTTON - 1)});
        }
        b.push_back({ButtonKind::Undo, 0, ivec2(3, PLATE_BOTTOM + 3), ivec2(28, PLATE_BOTTOM + 11)});
        b.push_back({ButtonKind::Clear, 0, ivec2(33, PLATE_BOTTOM + 3), ivec2(59, PLATE_BOTTOM + 11)});
        return b;
    }();
    return buttons;
}

/** The button under a point on the panel's face (panel voxels, continuous), or -1. */
inline int menuHit(vec2 p) {
    const std::vector<Button>& buttons = menuButtons();
    for (size_t i = 0; i < buttons.size(); ++i) {
        const Button& b = buttons[i];
        if (p.x >= float(b.lo.x) && p.y >= float(b.lo.y) && p.x < float(b.hi.x + 1) && p.y < float(b.hi.y + 1)) return int(i);
    }
    return -1;
}

/** What the menu shows: the choices made, and what the pointer is on. */
struct MenuState {
    int colour = 0;
    int brushSize = -1;    // the SIZES entry the brush is at, -1 when the stick has set another
    int eraserSize = -1;
    int hovered = -1;      // menuButtons() index
    bool operator==(const MenuState&) const = default;
};

/** The panel's voxels for a state, each with its colour. */
inline std::unordered_map<ivec3, uint32_t, VoxelHash> menuVoxels(const MenuState& state) {
    std::unordered_map<ivec3, uint32_t, VoxelHash> out;
    const uint32_t plate = projv::packColor({40, 42, 48}), face = projv::packColor({90, 92, 100});
    const uint32_t white = projv::packColor({240, 240, 240}), hover = projv::packColor({255, 220, 60});
    const uint32_t eraser = projv::packColor({240, 110, 140}), clear = projv::packColor({170, 50, 50});
    for (int y = PLATE_BOTTOM; y < PANEL; ++y)
        for (int x = 0; x < PANEL; ++x) out[ivec3(x, y, 0)] = plate;

    const std::vector<Button>& buttons = menuButtons();
    for (size_t i = 0; i < buttons.size(); ++i) {
        const Button& b = buttons[i];
        uint32_t fill = face;
        if (b.kind == ButtonKind::Colour) fill = paletteColour(b.index);
        if (b.kind == ButtonKind::Clear) fill = clear;
        for (int y = b.lo.y; y <= b.hi.y; ++y)
            for (int x = b.lo.x; x <= b.hi.x; ++x) out[ivec3(x, y, 1)] = fill;

        // The mark: a size's dot, Undo's arrow, Clear's cross.
        const vec2 centre = (vec2(b.lo) + vec2(b.hi) + 1.0f) * 0.5f;
        if (b.kind == ButtonKind::BrushSize || b.kind == ButtonKind::EraserSize) {
            const float r = 0.8f + 0.7f * float(b.index);
            const uint32_t dot = b.kind == ButtonKind::BrushSize ? paletteColour(state.colour) : eraser;
            for (int y = b.lo.y; y <= b.hi.y; ++y)
                for (int x = b.lo.x; x <= b.hi.x; ++x)
                    if (glm::length(vec2(x, y) + 0.5f - centre) <= r) out[ivec3(x, y, 2)] = dot;
        } else if (b.kind == ButtonKind::Undo) {
            // A left-pointing arrow: a shaft and a head.
            const int cy = (b.lo.y + b.hi.y) / 2;
            for (int x = b.lo.x + 6; x <= b.hi.x - 6; ++x) out[ivec3(x, cy, 2)] = white;
            for (int d = 1; d <= 3; ++d) {
                out[ivec3(b.lo.x + 6 + d, cy + d, 2)] = white;
                out[ivec3(b.lo.x + 6 + d, cy - d, 2)] = white;
            }
        } else if (b.kind == ButtonKind::Clear) {
            const int cx = (b.lo.x + b.hi.x) / 2, cy = (b.lo.y + b.hi.y) / 2;
            for (int d = -3; d <= 3; ++d) {
                out[ivec3(cx + d, cy + d, 2)] = white;
                out[ivec3(cx + d, cy - d, 2)] = white;
            }
        }

        // A frame round the chosen ones (white) and the one pointed at (yellow), in the gap round the button.
        const bool chosen = (b.kind == ButtonKind::Colour && b.index == state.colour) ||
                            (b.kind == ButtonKind::BrushSize && b.index == state.brushSize) ||
                            (b.kind == ButtonKind::EraserSize && b.index == state.eraserSize);
        const bool pointed = int(i) == state.hovered;
        if (chosen || pointed) {
            const uint32_t frame = pointed ? hover : white;
            for (int y = b.lo.y - 1; y <= b.hi.y + 1; ++y)
                for (int x = b.lo.x - 1; x <= b.hi.x + 1; ++x)
                    if (x < b.lo.x || x > b.hi.x || y < b.lo.y || y > b.hi.y) out[ivec3(x, y, 1)] = frame;
        }
    }
    return out;
}

/** The changes that turn one set of voxels into another: what a model's rebuild queues. Sorted. */
inline std::vector<Change> diff(const std::unordered_map<ivec3, uint32_t, VoxelHash>& from,
                                const std::unordered_map<ivec3, uint32_t, VoxelHash>& to) {
    std::vector<Change> out;
    for (const auto& [v, colour] : from) {
        auto it = to.find(v);
        if (it == to.end()) out.push_back({v, colour, 0u});
        else if (it->second != colour) out.push_back({v, colour, it->second});
    }
    for (const auto& [v, colour] : to)
        if (!from.count(v)) out.push_back({v, 0u, colour});
    std::sort(out.begin(), out.end(), [](const Change& a, const Change& b) {
        return std::tie(a.voxel.x, a.voxel.y, a.voxel.z) < std::tie(b.voxel.x, b.voxel.y, b.voxel.z);
    });
    return out;
}

// ---- The hands ----------------------------------------------------------------------------------
//
// Each tool's model, in a TOOL-voxel cube centred on the tool's tip: three rings of radius TOOL_SHELL voxels
// round its centre (scaled each frame so they are the tool's own radius) -- they show its reach without hiding
// what is inside it -- and a small solid core at the tip. The handle is a model of its own (handleVoxels).

constexpr int TOOL = 64;
constexpr float TOOL_SHELL = 30.0f;

/** A tool's rings and core. */
inline std::unordered_map<ivec3, uint32_t, VoxelHash> toolVoxels(uint32_t rings, uint32_t core) {
    std::unordered_map<ivec3, uint32_t, VoxelHash> out;
    const vec3 centre(TOOL * 0.5f);
    for (int z = 0; z < TOOL; ++z)
        for (int y = 0; y < TOOL; ++y)
            for (int x = 0; x < TOOL; ++x) {
                const vec3 d = vec3(x, y, z) + 0.5f - centre;
                const float r = glm::length(d);
                if (r <= 2.0f) out[ivec3(x, y, z)] = core;
                // On the shell and in one of the three planes through the centre: a ring a voxel thick.
                else if (std::abs(r - TOOL_SHELL) <= 0.5f &&
                         (std::abs(d.x) <= 0.5f || std::abs(d.y) <= 0.5f || std::abs(d.z) <= 0.5f))
                    out[ivec3(x, y, z)] = rings;
            }
    return out;
}

constexpr int HANDLE = 16;

/** A controller's handle: a stick HANDLE voxels long along +z (toward the hand), two across, round x = y = 8. */
inline std::unordered_map<ivec3, uint32_t, VoxelHash> handleVoxels(uint32_t colour, uint32_t band) {
    std::unordered_map<ivec3, uint32_t, VoxelHash> out;
    for (int z = 0; z < HANDLE; ++z)
        for (int y = 7; y <= 8; ++y)
            for (int x = 7; x <= 8; ++x) out[ivec3(x, y, z)] = z < 3 ? band : colour;
    return out;
}

} // namespace sculpt

#endif

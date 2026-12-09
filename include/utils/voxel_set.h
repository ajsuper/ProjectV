#ifndef PROJECTV_VOXEL_SET_H
#define PROJECTV_VOXEL_SET_H

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "core/math.h"
#include "data_structures/scene.h"
#include "utils/component_space.h"

// Voxels lifted out of components onto one lattice, combined, and written back: what merging two
// components, carving one with another's shape, assembling a form from parts, and flattening a subtree
// for LOD or export are made of.
//
//   resampleIntoLattice   a component (and its subtree) onto a lattice, by pulling each lattice cell from
//                         the source, so a turned shape's surface stays closed
//   combineVoxelSets      union, subtract, intersect of two sets on one lattice
//   writeVoxelSet         a set into a component: palettes merged, overflow reported, one edit queued
//   createComponentFromVoxelSet   a set as a new component of its own
//   mergeComponentInto    the first and third together
//
// A set carries each voxel's whole palette entry (look and physics material), not a slot: slots are
// per component, and a set gathers voxels from several.
namespace projv::utils {
    // Whether two palette entries are the same material: the four GPU words and the physics material.
    // The name is how an editor labels an entry, not what it is, and is not compared.
    bool sameMaterial(const Material& a, const Material& b);

    // A set of cells, each with a material from the set's own palette.
    //
    // One flat open-addressed table: a 16-byte slot per cell (the coordinate is recovered from the key,
    // not stored), so a set of N cells is one allocation of about 23 to 46 bytes a cell, and inserting
    // allocates nothing until the table doubles. A node per cell (`unordered_map`) measured at 58 bytes
    // and 80 ns a cell in the scene editor's fold, which is what this replaced there. Erasing leaves a
    // tombstone a later `set` of the same cell revives, and a rehash drops.
    //
    // Iteration order is the table's: deterministic for the same sequence of edits, but not sorted.
    struct VoxelSet {
        std::vector<Material> palette;   // distinct entries (sameMaterial)

        size_t size() const { return live; }
        bool   empty() const { return live == 0; }
        void   clear();
        void   reserve(size_t cells);
        // The palette index for an entry, added if new.
        uint16_t internMaterial(const Material& material);
        // Sets a cell: replaces its material if the cell is already in the set.
        void set(core::ivec3 coord, uint16_t material);
        void erase(core::ivec3 coord);
        bool contains(core::ivec3 coord) const { return find(coord) >= 0; }
        // The cell's material index, or -1.
        int  find(core::ivec3 coord) const;
        // The box the cells occupy, inclusive. False when empty.
        bool bounds(core::ivec3& low, core::ivec3& high) const;
        // Every cell, as fn(ivec3 coord, uint16_t material). Do not change the set inside.
        template <class Fn> void forEach(Fn&& fn) const {
            for (const Slot& slot : slots)
                if (slot.state == Live) fn(unpack(slot.key), slot.material);
        }
        // Erases every cell pred(coord, material) is true of, in place.
        template <class Pred> void eraseIf(Pred&& pred) {
            for (Slot& slot : slots)
                if (slot.state == Live && pred(unpack(slot.key), slot.material)) {
                    slot.state = Tombstone;
                    live--;
                }
        }
        // The cells and their materials as two arrays, appended.
        void cells(std::vector<core::ivec3>& coords, std::vector<uint16_t>& materials) const;

        // A cell as one integer: 21 bits per axis, signed, exact within +/-1,048,575; and back.
        static uint64_t key(core::ivec3 coord);
        static core::ivec3 unpack(uint64_t key);

    private:
        enum State : uint8_t { Empty = 0, Live = 1, Tombstone = 2 };
        struct Slot {
            uint64_t key = 0;
            uint16_t material = 0;
            uint8_t  state = Empty;
        };
        size_t probe(uint64_t key) const;
        void   grow(size_t capacity);
        std::vector<Slot> slots;   // a power of two, or empty
        size_t live = 0;
        size_t occupied = 0;       // live and tombstones: what the load factor counts
    };

    struct ResampleReport {
        bool   ok = true;
        size_t walked = 0;                  // lattice cells looked at, summed over every block
        bool   overBudget = false;          // `walked` would pass maxWalk: the set is incomplete
        ComponentHandle overBudgetComponent = INVALID_COMPONENT_HANDLE;   // the one that passed it
    };

    // Adds every voxel of `root` and the Chunks and Grids under it, in subtree order (a later voxel
    // replaces an earlier one in the same cell), to `out`, on `lattice`.
    //
    // **A pull, not a push.** Each lattice cell inside a source block's turned box asks which source
    // voxel its centre falls in. Pushing each source voxel to the cell it lands in leaves holes -- a
    // rotation is not area preserving on a lattice, so two voxels can land in one cell and none in its
    // neighbour, and a one-voxel wall comes out perforated. Pulling gives every cell one answer, so a
    // surface stays closed. When the two lattices agree up to quarter turns, it is the exact remap.
    //
    // Cost is the volume of each block's content box turned onto the lattice, so `maxWalk` caps that
    // (report.walked), not the voxel count; past it, the report names the component and `out` holds
    // what was pulled before it.
    ResampleReport resampleIntoLattice(const Scene& scene, ComponentHandle root, const ComponentSpace& lattice,
                                       VoxelSet& out, size_t maxWalk = size_t(1) << 28);

    enum class SetOp : uint8_t {
        Union,       // add the cells; where both hold one, the added set's material wins
        Subtract,    // remove the cells
        Intersect    // keep only cells in both, with their own material
    };

    // `into` op= `other`, both on the same lattice.
    void combineVoxelSets(VoxelSet& into, const VoxelSet& other, SetOp op);

    struct WriteReport {
        enum class Status : uint8_t {
            Ok,
            Invalid,       // not a data component, or a lattice with no voxel size
            PaletteFull,   // the union would take the palette past MAX_PALETTE_ENTRIES: nothing changed
            TooLarge       // an intersect would walk more than maxCells of the target: nothing changed
        } status = Status::Invalid;
        ComponentHandle component = INVALID_COMPONENT_HANDLE;
        uint64_t added = 0;            // cells queued solid (newly filled or re-materialed)
        uint64_t removed = 0;          // cells queued empty
        uint32_t paletteAdded = 0;     // entries appended to the component's palette
        uint32_t paletteOver = 0;      // PaletteFull: how many entries past the limit
        std::string message;           // what went wrong, naming the component, for a person

        // With WriteSettings::recordPrevious: what the written cells held before, in the target's
        // voxel space, so the write can be undone exactly -- cells that were empty (remove them) and
        // cells that held a voxel (write back its slot; existing slots keep their numbers).
        std::vector<core::ivec3> wereEmpty;
        std::vector<core::ivec3> wereSolid;
        std::vector<uint8_t>     wereSlots;
    };

    struct WriteSettings {
        size_t maxCells = size_t(1) << 26;   // an intersect walks the target's content: this caps it
        bool   recordPrevious = false;
    };

    // Writes a set on `setLattice` into a component, as `op` against what the component holds: a union
    // fills the set's cells in their materials, a subtract empties them, an intersect empties every cell
    // of the component the set does not hold. Cells are carried to the component's lattice through the
    // world (exact when the lattices agree; resample into componentSpace(target) first when they do not).
    // The palette is merged first -- an entry the component already has (sameMaterial) is reused, others
    // appended -- and a union that would overflow it is refused whole, naming the component and the count
    // over, because the caller's options (dedupe, quantise, split) depend on both. Queues the edit; the
    // caller applies it (updateScene).
    WriteReport writeVoxelSet(Scene& scene, const VoxelSet& set, const ComponentSpace& setLattice,
                              ComponentHandle target, SetOp op, const WriteSettings& settings = {});

    // A set as a new Chunk component under `parent`, placed so its voxels stay where the lattice puts
    // them: the chunk sized to the set (a Grid when it is wider than one chunk), its palette the set's
    // entries. Status PaletteFull when the set has more entries than a palette holds (nothing is made).
    WriteReport createComponentFromVoxelSet(Scene& scene, const VoxelSet& set, const ComponentSpace& lattice,
                                            ComponentHandle parent, const std::string& name);

    // Resamples `source`'s subtree onto `target`'s lattice and writes it, as `op`: merging one
    // component's voxels, palette and all, into another (Union), or carving with its shape (Subtract).
    WriteReport mergeComponentInto(Scene& scene, ComponentHandle source, ComponentHandle target,
                                   SetOp op = SetOp::Union, const WriteSettings& settings = {},
                                   size_t maxWalk = size_t(1) << 28);
}

#endif

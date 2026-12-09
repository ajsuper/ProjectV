#include "utils/voxel_set.h"

#include <algorithm>
#include <cmath>
#include <mutex>

#include <glm/gtc/quaternion.hpp>

#include "utils/blob_voxels.h"
#include "utils/editing.h"
#include "utils/scene_query.h"
#include "utils/tile_table.h"
#include "utils/voxel_window.h"

namespace projv::utils {
    bool sameMaterial(const Material& a, const Material& b) {
        return a.packedColor == b.packedColor && a.packedEmission == b.packedEmission &&
               a.packedSurface == b.packedSurface && a.packedExtra == b.packedExtra && a.physics == b.physics;
    }

    // ---- VoxelSet ------------------------------------------------------------------------------

    uint64_t VoxelSet::key(core::ivec3 c) {
        return (uint64_t(uint32_t(c.x) & 0x1FFFFFu) << 42) | (uint64_t(uint32_t(c.y) & 0x1FFFFFu) << 21) |
               uint64_t(uint32_t(c.z) & 0x1FFFFFu);
    }

    core::ivec3 VoxelSet::unpack(uint64_t k) {
        auto field = [](uint64_t bits) {
            const int32_t value = int32_t(uint32_t(bits) & 0x1FFFFFu);
            return value >= 0x100000 ? value - 0x200000 : value;
        };
        return {field(k >> 42), field(k >> 21), field(k)};
    }

    namespace {
        // splitmix64's finalizer: a raw key's low bits are one axis, so neighbours would share a chain.
        uint64_t mix(uint64_t k) {
            k ^= k >> 30;
            k *= 0xBF58476D1CE4E5B9ull;
            k ^= k >> 27;
            k *= 0x94D049BB133111EBull;
            return k ^ (k >> 31);
        }
        size_t capacityFor(size_t cells) {
            size_t wanted = 16;
            while (wanted * 7 < (cells + 1) * 10) wanted *= 2;   // load factor under 0.7
            return wanted;
        }
    }

    void VoxelSet::clear() {
        palette.clear();
        slots.clear();
        live = occupied = 0;
    }

    void VoxelSet::reserve(size_t cells) { grow(capacityFor(cells)); }

    uint16_t VoxelSet::internMaterial(const Material& material) {
        for (size_t i = 0; i < palette.size(); i++)
            if (sameMaterial(palette[i], material)) return uint16_t(i);
        palette.push_back(material);
        return uint16_t(palette.size() - 1);
    }

    // The slot holding `k`, or where an insert of it belongs (the first tombstone passed, else the
    // empty slot that ended the chain). Linear probing.
    size_t VoxelSet::probe(uint64_t k) const {
        const size_t mask = slots.size() - 1, none = slots.size();
        size_t i = size_t(mix(k)) & mask, firstDead = none;
        while (slots[i].state != Empty) {
            if (slots[i].key == k) {
                if (slots[i].state == Live) return i;
                if (firstDead == none) firstDead = i;
            } else if (slots[i].state == Tombstone && firstDead == none) {
                firstDead = i;
            }
            i = (i + 1) & mask;
        }
        return firstDead == none ? i : firstDead;
    }

    void VoxelSet::grow(size_t capacity) {
        if (capacity <= slots.size()) return;
        std::vector<Slot> previous = std::move(slots);
        slots.assign(capacity, Slot());
        live = occupied = 0;
        for (const Slot& slot : previous)
            if (slot.state == Live) set(unpack(slot.key), slot.material);
    }

    void VoxelSet::set(core::ivec3 coord, uint16_t material) {
        if ((occupied + 1) * 10 >= slots.size() * 7) grow(capacityFor(live + 1));
        const uint64_t k = key(coord);
        Slot& slot = slots[probe(k)];
        if (slot.state == Live) {
            slot.material = material;
            return;
        }
        if (slot.state == Empty) occupied++;
        slot.key = k;
        slot.material = material;
        slot.state = Live;
        live++;
    }

    void VoxelSet::erase(core::ivec3 coord) {
        if (slots.empty()) return;
        Slot& slot = slots[probe(key(coord))];
        if (slot.state != Live) return;
        slot.state = Tombstone;
        live--;
    }

    int VoxelSet::find(core::ivec3 coord) const {
        if (slots.empty()) return -1;
        const Slot& slot = slots[probe(key(coord))];
        return slot.state == Live ? int(slot.material) : -1;
    }

    void VoxelSet::cells(std::vector<core::ivec3>& coords, std::vector<uint16_t>& materials) const {
        coords.reserve(coords.size() + live);
        materials.reserve(materials.size() + live);
        forEach([&](core::ivec3 c, uint16_t m) {
            coords.push_back(c);
            materials.push_back(m);
        });
    }

    bool VoxelSet::bounds(core::ivec3& low, core::ivec3& high) const {
        if (live == 0) return false;
        bool first = true;
        forEach([&](core::ivec3 c, uint16_t) {
            low = first ? c : core::min(low, c);
            high = first ? c : core::max(high, c);
            first = false;
        });
        return true;
    }

    // ---- Resampling ----------------------------------------------------------------------------

    namespace {
        // One block's voxels pulled onto the lattice. False when it would pass the walk budget.
        bool pullBlock(const Scene& scene, const ComponentSpace& source, const ComponentBlock& block,
                       const ComponentSpace& lattice, const std::vector<int>& slotToSet, VoxelSet& out,
                       size_t maxWalk, size_t& walked) {
            core::ivec3 low, high;
            if (!chunkContentBounds(scene, block.chunk, low, high)) return true;
            low += block.origin;
            high += block.origin;
            VoxelWindow window;
            if (readVoxelWindow(scene, source.component, low, high, 0, window) != WindowStatus::Ok) return true;

            // The content box's corners (not voxel centres, so a turned box is wholly covered), in the
            // lattice's continuous coordinates.
            const core::mat3 sourceRotation = glm::mat3_cast(source.rotation);
            const core::mat3 latticeInverse = glm::transpose(glm::mat3_cast(lattice.rotation));
            const core::vec3 boxLow(low), boxHigh = core::vec3(high) + core::vec3(1.0f);
            core::vec3 cellLow(0.0f), cellHigh(0.0f);
            for (int corner = 0; corner < 8; corner++) {
                const core::vec3 p(corner & 1 ? boxHigh.x : boxLow.x, corner & 2 ? boxHigh.y : boxLow.y,
                                   corner & 4 ? boxHigh.z : boxLow.z);
                const core::vec3 world =
                    source.latticeOrigin + sourceRotation * ((p - core::vec3(source.coordOrigin)) * source.voxelSize);
                const core::vec3 local =
                    latticeInverse * (world - lattice.latticeOrigin) / lattice.voxelSize + core::vec3(lattice.coordOrigin);
                cellLow = corner == 0 ? local : core::min(cellLow, local);
                cellHigh = corner == 0 ? local : core::max(cellHigh, local);
            }
            // A cell of margin: a face exactly on a cell boundary is the usual case under quarter turns.
            const core::ivec3 cellMin(int(std::floor(cellLow.x)) - 1, int(std::floor(cellLow.y)) - 1,
                                      int(std::floor(cellLow.z)) - 1);
            const core::ivec3 cellMax(int(std::ceil(cellHigh.x)) + 1, int(std::ceil(cellHigh.y)) + 1,
                                      int(std::ceil(cellHigh.z)) + 1);
            const core::ivec3 walk = cellMax - cellMin + core::ivec3(1);
            walked += size_t(walk.x) * size_t(walk.y) * size_t(walk.z);
            if (walked > maxWalk) return false;

            // Lattice cell -> source voxel is one affine map, built once: a matrix per cell from
            // quaternions dominated the cost when it was composed per cell.
            const core::mat3 sourceInverse = glm::transpose(sourceRotation);
            const core::mat3 toSource =
                sourceInverse * glm::mat3_cast(lattice.rotation) * (lattice.voxelSize / source.voxelSize);
            const core::vec3 offset = sourceInverse * (lattice.latticeOrigin - source.latticeOrigin) / source.voxelSize;
            for (int z = cellMin.z; z <= cellMax.z; z++)
                for (int y = cellMin.y; y <= cellMax.y; y++) {
                    // Recomputed per row rather than accumulated across rows, so a long walk cannot drift.
                    core::vec3 p = offset + toSource * (core::vec3(float(cellMin.x), float(y), float(z)) -
                                                        core::vec3(lattice.coordOrigin) + core::vec3(0.5f));
                    for (int x = cellMin.x; x <= cellMax.x; x++, p += toSource[0]) {
                        const core::ivec3 voxel =
                            core::ivec3(int(std::floor(p.x)), int(std::floor(p.y)), int(std::floor(p.z))) +
                            source.coordOrigin;
                        if (!window.contains(voxel)) continue;
                        const size_t i = window.index(voxel);
                        if (!window.solid[i]) continue;
                        const int material = slotToSet[window.slot[i]];
                        if (material >= 0) out.set(core::ivec3(x, y, z), uint16_t(material));
                    }
                }
            return true;
        }
    }

    ResampleReport resampleIntoLattice(const Scene& scene, ComponentHandle root, const ComponentSpace& lattice,
                                       VoxelSet& out, size_t maxWalk) {
        ResampleReport report;
        if (root >= scene.components.size() || !lattice.valid || !(lattice.voxelSize > 0.0f)) {
            report.ok = false;
            return report;
        }
        std::vector<ComponentHandle> order{root};
        for (size_t i = 0; i < order.size(); i++) {
            const ComponentRecord& record = scene.components[order[i]];
            for (ComponentHandle child : record.children)
                if (child < scene.components.size() && isComponentAlive(scene, child)) order.push_back(child);
        }
        for (ComponentHandle handle : order) {
            const ComponentRecord& record = scene.components[handle];
            if (record.kind != ComponentKind::Chunk && record.kind != ComponentKind::Grid) continue;
            const ComponentSpace source = componentSpace(scene, handle);
            if (!source.valid || !(source.voxelSize > 0.0f)) continue;
            std::vector<int> slotToSet(256, -1);
            for (size_t slot = 0; slot < record.materialPalette.size() && slot < 256; slot++)
                slotToSet[slot] = out.internMaterial(record.materialPalette[slot]);
            for (const ComponentBlock& block : componentBlocks(scene, handle)) {
                if (!pullBlock(scene, source, block, lattice, slotToSet, out, maxWalk, report.walked)) {
                    report.ok = false;
                    report.overBudget = true;
                    report.overBudgetComponent = handle;
                    return report;
                }
            }
        }
        return report;
    }

    // ---- Booleans ------------------------------------------------------------------------------

    void combineVoxelSets(VoxelSet& into, const VoxelSet& other, SetOp op) {
        if (op == SetOp::Union) {
            std::vector<uint16_t> remap(other.palette.size());
            for (size_t i = 0; i < other.palette.size(); i++) remap[i] = into.internMaterial(other.palette[i]);
            into.reserve(into.size() + other.size());
            other.forEach([&](core::ivec3 c, uint16_t m) { into.set(c, remap[m]); });
        } else if (op == SetOp::Subtract) {
            other.forEach([&](core::ivec3 c, uint16_t) { into.erase(c); });
        } else if (other.size() < into.size()) {
            // Scan the smaller side: the other set's cells that `into` holds, in `into`'s materials.
            VoxelSet kept;
            kept.palette = into.palette;
            kept.reserve(other.size());
            other.forEach([&](core::ivec3 c, uint16_t) {
                const int m = into.find(c);
                if (m >= 0) kept.set(c, uint16_t(m));
            });
            into = std::move(kept);
        } else {
            into.eraseIf([&](core::ivec3 c, uint16_t) { return !other.contains(c); });
        }
    }

    // ---- Writing -------------------------------------------------------------------------------

    namespace {
        bool sameLattice(const ComponentSpace& a, const ComponentSpace& b) {
            const float tolerance = 1e-5f * std::max(a.voxelSize, b.voxelSize);
            return std::abs(a.voxelSize - b.voxelSize) <= tolerance && a.coordOrigin == b.coordOrigin &&
                   glm::all(glm::lessThanEqual(glm::abs(a.latticeOrigin - b.latticeOrigin), core::vec3(tolerance))) &&
                   std::abs(glm::dot(a.rotation, b.rotation)) > 1.0f - 1e-6f;
        }

        std::string componentName(const Scene& scene, ComponentHandle h) {
            return h < scene.components.size() ? "\"" + scene.components[h].name + "\"" : std::string("a component");
        }
    }

    WriteReport writeVoxelSet(Scene& scene, const VoxelSet& set, const ComponentSpace& setLattice,
                              ComponentHandle target, SetOp op, const WriteSettings& settings) {
        WriteReport report;
        report.component = target;
        const ComponentSpace space = componentSpace(scene, target);
        if (!space.valid || !setLattice.valid || !(setLattice.voxelSize > 0.0f)) {
            report.message = componentName(scene, target) + " holds no voxels to write into.";
            return report;
        }

        // The set's cells in the target's voxel space.
        // The set's cells in the target's voxel space: the set itself when the lattices agree.
        VoxelSet carried;
        const bool same = sameLattice(setLattice, space);
        if (!same) {
            carried.reserve(set.size());
            set.forEach([&](core::ivec3 c, uint16_t m) {
                carried.set(worldToComponentVoxel(space, componentVoxelToWorld(setLattice, c)), m);
            });
        }
        const VoxelSet& mapped = same ? set : carried;

        std::vector<PendingVoxelOp> adds, removes;
        auto previous = [&](core::ivec3 coord, bool solid, uint8_t slot) {
            if (!settings.recordPrevious) return;
            if (solid) {
                report.wereSolid.push_back(coord);
                report.wereSlots.push_back(slot);
            } else {
                report.wereEmpty.push_back(coord);
            }
        };

        if (op == SetOp::Union) {
            // The palette first, and all or nothing: a component's slots are data, so a union that
            // could only place some of its materials is refused before anything is written.
            ComponentRecord& record = scene.components[target];
            std::vector<bool> used(set.palette.size(), false);
            mapped.forEach([&](core::ivec3, uint16_t m) { used[m] = true; });
            std::vector<uint8_t> toSlot(set.palette.size(), INVALID_MATERIAL);
            std::vector<size_t> appended;
            for (size_t m = 0; m < set.palette.size(); m++) {
                if (!used[m]) continue;
                for (size_t slot = 0; slot < record.materialPalette.size(); slot++)
                    if (sameMaterial(record.materialPalette[slot], set.palette[m])) { toSlot[m] = uint8_t(slot); break; }
                if (toSlot[m] == INVALID_MATERIAL) appended.push_back(m);
            }
            const size_t total = record.materialPalette.size() + appended.size();
            if (total > MAX_PALETTE_ENTRIES) {
                report.status = WriteReport::Status::PaletteFull;
                report.paletteOver = uint32_t(total - MAX_PALETTE_ENTRIES);
                report.message = componentName(scene, target) + "'s palette would need " + std::to_string(total) +
                                 " entries, " + std::to_string(report.paletteOver) + " past the " +
                                 std::to_string(MAX_PALETTE_ENTRIES) + " a palette holds.";
                return report;
            }
            if (!appended.empty()) {
                std::lock_guard<std::mutex> lock(scene.materialPaletteMutex);
                for (size_t m : appended) {
                    toSlot[m] = uint8_t(record.materialPalette.size());
                    record.materialPalette.push_back(set.palette[m]);
                }
                record.paletteVersion++;
                report.paletteAdded = uint32_t(appended.size());
            }
            adds.reserve(mapped.size());
            mapped.forEach([&](core::ivec3 c, uint16_t m) {
                const uint8_t slot = toSlot[m];
                uint8_t was = 0;
                const bool solid = componentVoxel(scene, space, c, &was);
                if (solid && was == slot) return;
                previous(c, solid, was);
                PendingVoxelOp add{true, c, 0u};
                add.slot = slot;
                adds.push_back(add);
            });
        } else if (op == SetOp::Subtract) {
            mapped.forEach([&](core::ivec3 c, uint16_t) {
                uint8_t was = 0;
                if (!componentVoxel(scene, space, c, &was)) return;
                previous(c, true, was);
                removes.push_back({false, c, 0u});
            });
        } else {
            // Everything the component holds that the set does not: its whole content, block by block.
            uint64_t visited = 0;
            for (const ComponentBlock& block : componentBlocks(scene, target)) {
                const Chunk& chunk = scene.chunks[block.chunk];
                if (chunk.geometryPoolIndex < 0 || size_t(chunk.geometryPoolIndex) >= scene.geometryPool.size()) continue;
                const GeometryBlob& blob = scene.geometryPool[size_t(chunk.geometryPoolIndex)];
                if (blobEmpty(blob)) continue;
                visited += tileTableVoxelCount(blobTiles(blob));
                if (visited > settings.maxCells) {
                    report.status = WriteReport::Status::TooLarge;
                    report.message = "Intersecting into " + componentName(scene, target) + " would walk more than " +
                                     std::to_string(settings.maxCells) + " of its voxels.";
                    report.wereEmpty.clear();
                    report.wereSolid.clear();
                    report.wereSlots.clear();
                    return report;
                }
                forEachTileVoxel(blobTiles(blob), [&](core::ivec3 local, uint8_t slot) {
                    const core::ivec3 c = local + block.origin;
                    if (mapped.contains(c)) return;
                    previous(c, true, slot);
                    removes.push_back({false, c, 0u});
                });
            }
        }

        if (!removes.empty()) queueVoxelRemove(scene, target, removes);
        if (!adds.empty()) queueVoxelAdd(scene, target, adds);
        report.added = adds.size();
        report.removed = removes.size();
        report.status = WriteReport::Status::Ok;
        return report;
    }

    WriteReport createComponentFromVoxelSet(Scene& scene, const VoxelSet& set, const ComponentSpace& lattice,
                                            ComponentHandle parent, const std::string& name) {
        WriteReport report;
        core::ivec3 low, high;
        if (!lattice.valid || !(lattice.voxelSize > 0.0f) || !set.bounds(low, high)) {
            report.message = "Nothing to make a component of.";
            return report;
        }
        // addComponent seeds one white entry; the set's own entries go after it, or onto it if one is white.
        Material white;
        white.packedColor = 0x3FFFFFFFu;
        size_t needed = 1;
        for (const Material& m : set.palette) needed += sameMaterial(m, white) ? 0 : 1;
        if (needed > MAX_PALETTE_ENTRIES) {
            report.status = WriteReport::Status::PaletteFull;
            report.paletteOver = uint32_t(needed - MAX_PALETTE_ENTRIES);
            report.message = "\"" + name + "\" would need " + std::to_string(needed) + " palette entries, " +
                             std::to_string(report.paletteOver) + " past the " + std::to_string(MAX_PALETTE_ENTRIES) +
                             " a palette holds.";
            return report;
        }

        const core::ivec3 extent = high - low + core::ivec3(1);
        const int longest = std::max({extent.x, extent.y, extent.z});
        uint32_t resolution = 4;
        while (resolution < uint32_t(longest) && resolution < 256) resolution *= 4;

        // The parent's world frame: the component's transform is measured in it, and its uniform scale
        // divides the voxel size the lattice gives in world units.
        const core::mat4 parentWorld = parent < scene.components.size() ? getComponentWorldMatrix(scene, parent)
                                                                         : core::mat4(1.0f);
        const float parentScale = glm::length(core::vec3(parentWorld[0]));
        if (!(parentScale > 1e-6f)) return report;
        const ComponentHandle made = addComponent(scene, ComponentKind::Chunk, name, parent, resolution,
                                                  lattice.voxelSize / parentScale);
        if (made == INVALID_COMPONENT_HANDLE) {
            report.message = "Could not create \"" + name + "\".";
            return report;
        }
        // The chunk's corner on the set's lowest cell, so every voxel stays where the lattice put it.
        const core::vec3 corner = lattice.latticeOrigin + glm::mat3_cast(lattice.rotation) *
                                                              (core::vec3(low - lattice.coordOrigin) * lattice.voxelSize);
        const core::mat4 toParent = glm::inverse(parentWorld);
        // The parent's rotation from its basis with the scale taken out: quat_cast of a scaled matrix is
        // not a rotation (as getComponentWorldRotation now does too; known-latent-issues #42).
        const core::quat parentRotation = glm::normalize(glm::quat_cast(core::mat3(parentWorld) / parentScale));
        setComponentTransform(scene, made, core::vec3(toParent * core::vec4(corner, 1.0f)),
                              glm::normalize(glm::inverse(parentRotation) * lattice.rotation), 1.0f);

        VoxelSet shifted;
        shifted.palette = set.palette;
        shifted.reserve(set.size());
        set.forEach([&](core::ivec3 c, uint16_t m) { shifted.set(c - low, m); });
        report = writeVoxelSet(scene, shifted, componentSpace(scene, made), made, SetOp::Union);
        report.component = made;
        return report;
    }

    WriteReport mergeComponentInto(Scene& scene, ComponentHandle source, ComponentHandle target, SetOp op,
                                   const WriteSettings& settings, size_t maxWalk) {
        WriteReport report;
        report.component = target;
        const ComponentSpace space = componentSpace(scene, target);
        if (!space.valid) {
            report.message = componentName(scene, target) + " holds no voxels to merge into.";
            return report;
        }
        VoxelSet set;
        const ResampleReport pulled = resampleIntoLattice(scene, source, space, set, maxWalk);
        if (pulled.overBudget) {
            report.status = WriteReport::Status::TooLarge;
            report.message = componentName(scene, pulled.overBudgetComponent) + " is past the resample budget of " +
                             std::to_string(maxWalk) + " cells turned onto " + componentName(scene, target) + ".";
            return report;
        }
        return writeVoxelSet(scene, set, space, target, op, settings);
    }
}

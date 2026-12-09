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

    size_t VoxelSet::KeyHash::operator()(uint64_t k) const {
        k += 0x9E3779B97F4A7C15ull;
        k = (k ^ (k >> 30)) * 0xBF58476D1CE4E5B9ull;
        k = (k ^ (k >> 27)) * 0x94D049BB133111EBull;
        return size_t(k ^ (k >> 31));
    }

    uint16_t VoxelSet::internMaterial(const Material& material) {
        for (size_t i = 0; i < palette.size(); i++)
            if (sameMaterial(palette[i], material)) return uint16_t(i);
        palette.push_back(material);
        return uint16_t(palette.size() - 1);
    }

    void VoxelSet::set(core::ivec3 coord, uint16_t material) {
        auto [it, inserted] = index.emplace(key(coord), uint32_t(coords.size()));
        if (inserted) {
            coords.push_back(coord);
            materials.push_back(material);
        } else {
            materials[it->second] = material;
        }
    }

    void VoxelSet::erase(core::ivec3 coord) {
        auto it = index.find(key(coord));
        if (it == index.end()) return;
        const uint32_t at = it->second, last = uint32_t(coords.size() - 1);
        index.erase(it);
        if (at != last) {
            coords[at] = coords[last];
            materials[at] = materials[last];
            index[key(coords[at])] = at;
        }
        coords.pop_back();
        materials.pop_back();
    }

    int VoxelSet::find(core::ivec3 coord) const {
        auto it = index.find(key(coord));
        return it == index.end() ? -1 : int(materials[it->second]);
    }

    bool VoxelSet::bounds(core::ivec3& low, core::ivec3& high) const {
        if (coords.empty()) return false;
        low = high = coords[0];
        for (const core::ivec3& c : coords) {
            low = core::min(low, c);
            high = core::max(high, c);
        }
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
            for (size_t i = 0; i < other.coords.size(); i++) into.set(other.coords[i], remap[other.materials[i]]);
            return;
        }
        if (op == SetOp::Subtract) {
            for (const core::ivec3& c : other.coords) into.erase(c);
            return;
        }
        std::vector<core::ivec3> outside;
        for (const core::ivec3& c : into.coords)
            if (!other.contains(c)) outside.push_back(c);
        for (const core::ivec3& c : outside) into.erase(c);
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
        VoxelSet mapped;
        if (sameLattice(setLattice, space)) {
            mapped.coords = set.coords;
            mapped.materials = set.materials;
        } else {
            mapped.coords.reserve(set.size());
            for (size_t i = 0; i < set.size(); i++)
                mapped.set(worldToComponentVoxel(space, componentVoxelToWorld(setLattice, set.coords[i])), set.materials[i]);
        }
        if (mapped.index.empty() && op == SetOp::Intersect)
            for (size_t i = 0; i < mapped.coords.size(); i++) mapped.index.emplace(VoxelSet::key(mapped.coords[i]), uint32_t(i));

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
            for (uint16_t m : mapped.materials) used[m] = true;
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
            for (size_t i = 0; i < mapped.coords.size(); i++) {
                const core::ivec3 c = mapped.coords[i];
                const uint8_t slot = toSlot[mapped.materials[i]];
                uint8_t was = 0;
                const bool solid = componentVoxel(scene, space, c, &was);
                if (solid && was == slot) continue;
                previous(c, solid, was);
                PendingVoxelOp add{true, c, 0u};
                add.slot = slot;
                adds.push_back(add);
            }
        } else if (op == SetOp::Subtract) {
            for (const core::ivec3& c : mapped.coords) {
                uint8_t was = 0;
                if (!componentVoxel(scene, space, c, &was)) continue;
                previous(c, true, was);
                removes.push_back({false, c, 0u});
            }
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
        // not a rotation (getComponentWorldRotation does that; known-latent-issues #42).
        const core::quat parentRotation = glm::normalize(glm::quat_cast(core::mat3(parentWorld) / parentScale));
        setComponentTransform(scene, made, core::vec3(toParent * core::vec4(corner, 1.0f)),
                              glm::normalize(glm::inverse(parentRotation) * lattice.rotation), 1.0f);

        VoxelSet shifted;
        shifted.palette = set.palette;
        shifted.coords.reserve(set.size());
        shifted.materials = set.materials;
        for (const core::ivec3& c : set.coords) shifted.coords.push_back(c - low);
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

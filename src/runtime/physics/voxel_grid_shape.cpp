#include "voxel_grid_shape.h"

#include <limits>

#include <Jolt/Physics/Collision/CastResult.h>
#include <Jolt/Physics/Collision/CollidePointResult.h>
#include <Jolt/Physics/Collision/CollideShape.h>
#include <Jolt/Physics/Collision/CollisionDispatch.h>
#include <Jolt/Physics/Collision/PhysicsMaterial.h>
#include <Jolt/Physics/Collision/RayCast.h>
#include <Jolt/Physics/Collision/ShapeCast.h>
#include <Jolt/Physics/Collision/ShapeFilter.h>
#include <Jolt/Physics/Collision/TransformedShape.h>

namespace projv::runtime {
    namespace {
        // The bits a compound of `n` parts names a part in (Jolt's CompoundShape::GetSubShapeIDBits).
        JPH::uint bitsFor(size_t n) {
            JPH::uint bits = 0;
            while ((size_t(1) << bits) < n) bits++;
            return bits;
        }
        constexpr size_t MAX_LATTICE = size_t(1) << 24;
    }

    JPH::Ref<VoxelGridShape> VoxelGridShape::make(std::vector<Part> parts, float cellEdge) {
        if (parts.size() < 2 || !(cellEdge > 0.0f) || !std::isfinite(cellEdge)) return nullptr;
        JPH::Ref<VoxelGridShape> grid = new VoxelGridShape;
        grid->cellEdge = cellEdge;
        grid->indexBits = bitsFor(parts.size());
        JPH::Vec3 low = JPH::Vec3::sReplicate(std::numeric_limits<float>::max());
        for (const Part& part : parts) low = JPH::Vec3::sMin(low, part.position);
        grid->origin = low;
        // Each part's lattice cell: its position a whole number of cells from the origin.
        std::vector<core::ivec3> coords(parts.size());
        core::ivec3 high(0);
        const float tolerance = 1e-3f * cellEdge;
        for (size_t i = 0; i < parts.size(); i++) {
            const JPH::Vec3 rel = (parts[i].position - low) / cellEdge;
            const core::ivec3 c(int(std::lround(rel.GetX())), int(std::lround(rel.GetY())), int(std::lround(rel.GetZ())));
            const JPH::Vec3 snapped = low + JPH::Vec3(float(c.x), float(c.y), float(c.z)) * cellEdge;
            if (!((snapped - parts[i].position).Abs().ReduceMax() <= tolerance)) return nullptr;   // not on the lattice
            coords[i] = c;
            high = glm::max(high, c);
        }
        grid->dims = high + core::ivec3(1);
        const size_t cells = size_t(grid->dims.x) * size_t(grid->dims.y) * size_t(grid->dims.z);
        if (cells > MAX_LATTICE) return nullptr;
        grid->lattice.assign(cells, -1);
        grid->slots.resize(parts.size());
        for (size_t i = 0; i < parts.size(); i++) {
            const core::ivec3 c = coords[i];
            int32_t& at = grid->lattice[size_t(c.x) + size_t(grid->dims.x) * (size_t(c.y) + size_t(grid->dims.y) * size_t(c.z))];
            if (at >= 0) return nullptr;   // two parts in one cell
            at = int32_t(i);
            Slot& slot = grid->slots[i];
            slot.position = parts[i].position;
            const JPH::Vec3 corner = low + JPH::Vec3(float(c.x), float(c.y), float(c.z)) * cellEdge;
            slot.cell = JPH::AABox(corner, corner + JPH::Vec3::sReplicate(cellEdge));
            bool grew = false;
            if (parts[i].shape && !grid->replace(uint32_t(i), parts[i].shape, grew)) return nullptr;
        }
        if (grid->indexBits + grid->childBits > 32) return nullptr;
        return grid;
    }

    bool VoxelGridShape::replace(uint32_t index, JPH::RefConst<JPH::Shape> shape, bool& grew) {
        grew = false;
        if (index >= slots.size()) return false;
        Slot& slot = slots[index];
        if (shape) {
            const JPH::uint bits = shape->GetSubShapeIDBitsRecursive();
            if (indexBits + bits > 32) return false;
            JPH::AABox placed = shape->GetLocalBounds();
            placed.Translate(slot.position);
            JPH::AABox allowed = slot.cell;
            allowed.ExpandBy(JPH::Vec3::sReplicate(0.01f * cellEdge));
            if (!allowed.Contains(placed)) return false;   // a part reaches out of its cell: queries would miss it
            childBits = std::max(childBits, bits);
            if (!bounds.IsValid()) {
                bounds = placed;
                grew = true;
            } else if (!bounds.Contains(placed)) {
                bounds.Encapsulate(placed);
                grew = true;
            }
        }
        slot.shape = std::move(shape);
        return true;
    }

    uint32_t VoxelGridShape::partOf(const JPH::SubShapeID& id, JPH::SubShapeID& remainder) const {
        const uint32_t index = uint32_t(id.PopID(indexBits, remainder));
        return index < slots.size() && slots[index].shape ? index : uint32_t(slots.size());
    }

    const JPH::Shape* VoxelGridShape::GetLeafShape(const JPH::SubShapeID& id, JPH::SubShapeID& remainder) const {
        const uint32_t index = partOf(id, remainder);
        if (index >= slots.size()) return this;
        JPH::SubShapeID rest = remainder;
        return slots[index].shape->GetLeafShape(rest, remainder);
    }

    const JPH::PhysicsMaterial* VoxelGridShape::GetMaterial(const JPH::SubShapeID& id) const {
        JPH::SubShapeID rest;
        const uint32_t index = partOf(id, rest);
        return index < slots.size() ? slots[index].shape->GetMaterial(rest) : JPH::PhysicsMaterial::sDefault.GetPtr();
    }

    JPH::uint64 VoxelGridShape::GetSubShapeUserData(const JPH::SubShapeID& id) const {
        JPH::SubShapeID rest;
        const uint32_t index = partOf(id, rest);
        return index < slots.size() ? slots[index].shape->GetSubShapeUserData(rest) : GetUserData();
    }

    JPH::TransformedShape VoxelGridShape::GetSubShapeTransformedShape(const JPH::SubShapeID& id, JPH::Vec3Arg positionCOM,
                                                                      JPH::QuatArg rotation, JPH::Vec3Arg scale,
                                                                      JPH::SubShapeID& remainder) const {
        const uint32_t index = partOf(id, remainder);
        if (index >= slots.size()) return Shape::GetSubShapeTransformedShape(id, positionCOM, rotation, scale, remainder);
        JPH::TransformedShape ts(JPH::RVec3(positionCOM + rotation * (scale * slots[index].position)), rotation,
                                 slots[index].shape.GetPtr(), JPH::BodyID());
        ts.SetShapeScale(scale);
        return ts;
    }

    JPH::Vec3 VoxelGridShape::GetSurfaceNormal(const JPH::SubShapeID& id, JPH::Vec3Arg localSurfacePosition) const {
        JPH::SubShapeID rest;
        const uint32_t index = partOf(id, rest);
        if (index >= slots.size()) return JPH::Vec3::sAxisY();
        return slots[index].shape->GetSurfaceNormal(rest, localSurfacePosition - slots[index].position);
    }

    void VoxelGridShape::GetSupportingFace(const JPH::SubShapeID& id, JPH::Vec3Arg direction, JPH::Vec3Arg scale,
                                           JPH::Mat44Arg centerOfMassTransform, SupportingFace& vertices) const {
        JPH::SubShapeID rest;
        const uint32_t index = partOf(id, rest);
        if (index >= slots.size()) return;
        slots[index].shape->GetSupportingFace(rest, direction, scale,
                                              centerOfMassTransform * JPH::Mat44::sTranslation(scale * slots[index].position), vertices);
    }

    float VoxelGridShape::GetVolume() const {
        float total = 0.0f;
        for (const Slot& slot : slots)
            if (slot.shape) total += slot.shape->GetVolume();
        return total;
    }

    // ---- rays: the lattice walked cell by cell along the ray, nearest first ----------------------------

    namespace {
        // Calls `visit(cell index, entering t)` for each lattice cell a segment crosses, in order, while it
        // returns true; t in [0, maxT] of origin + t * direction (lattice units).
        template <class Visit>
        void walkLattice(JPH::Vec3 origin, JPH::Vec3 direction, core::ivec3 dims, float maxT, Visit&& visit) {
            // Clip to the lattice's box first.
            float enter = 0.0f, leave = maxT;
            for (int a = 0; a < 3; a++) {
                const float o = origin[a], d = direction[a], n = float(dims[a]);
                if (std::abs(d) < 1e-20f) {
                    if (o < 0.0f || o >= n) return;
                    continue;
                }
                float t0 = (0.0f - o) / d, t1 = (n - o) / d;
                if (t0 > t1) std::swap(t0, t1);
                enter = std::max(enter, t0);
                leave = std::min(leave, t1);
            }
            if (enter > leave) return;
            const JPH::Vec3 start = origin + direction * enter;
            core::ivec3 cell(int(std::floor(start.GetX())), int(std::floor(start.GetY())), int(std::floor(start.GetZ())));
            cell = glm::clamp(cell, core::ivec3(0), dims - core::ivec3(1));
            core::ivec3 step;
            float next[3], delta[3];
            for (int a = 0; a < 3; a++) {
                const float d = direction[a];
                if (d > 0.0f) {
                    step[a] = 1;
                    delta[a] = 1.0f / d;
                    next[a] = (float(cell[a] + 1) - origin[a]) / d;
                } else if (d < 0.0f) {
                    step[a] = -1;
                    delta[a] = -1.0f / d;
                    next[a] = (float(cell[a]) - origin[a]) / d;
                } else {
                    step[a] = 0;
                    delta[a] = next[a] = std::numeric_limits<float>::infinity();
                }
            }
            float t = enter;
            while (t <= leave) {
                const size_t index = size_t(cell.x) + size_t(dims.x) * (size_t(cell.y) + size_t(dims.y) * size_t(cell.z));
                if (!visit(index, t)) return;
                const int a = next[0] < next[1] ? (next[0] < next[2] ? 0 : 2) : (next[1] < next[2] ? 1 : 2);
                t = next[a];
                next[a] += delta[a];
                cell[a] += step[a];
                if (cell[a] < 0 || cell[a] >= dims[a]) return;
            }
        }
    }

    bool VoxelGridShape::CastRay(const JPH::RayCast& ray, const JPH::SubShapeIDCreator& creator, JPH::RayCastResult& hit) const {
        bool found = false;
        const JPH::Vec3 o = (ray.mOrigin - origin) / cellEdge, d = ray.mDirection / cellEdge;
        // A part's voxels may sit a hair over its cell's faces: a cell is done once a hit is nearer than
        // where the walk leaves the next one.
        walkLattice(o, d, dims, std::min(hit.mFraction, 1.0f), [&](size_t cell, float enterT) {
            if (found && hit.mFraction < enterT) return false;
            const int32_t index = lattice[cell];
            if (index < 0 || !slots[size_t(index)].shape) return true;
            const Slot& slot = slots[size_t(index)];
            JPH::RayCast local{ray.mOrigin - slot.position, ray.mDirection};
            if (slot.shape->CastRay(local, creator.PushID(uint32_t(index), indexBits), hit)) found = true;
            return true;
        });
        return found;
    }

    void VoxelGridShape::CastRay(const JPH::RayCast& ray, const JPH::RayCastSettings& settings, const JPH::SubShapeIDCreator& creator,
                                 JPH::CastRayCollector& collector, const JPH::ShapeFilter& filter) const {
        if (!filter.ShouldCollide(this, creator.GetID())) return;
        const JPH::Vec3 o = (ray.mOrigin - origin) / cellEdge, d = ray.mDirection / cellEdge;
        walkLattice(o, d, dims, std::min(collector.GetEarlyOutFraction(), 1.0f), [&](size_t cell, float enterT) {
            if (collector.ShouldEarlyOut() || collector.GetEarlyOutFraction() < enterT) return false;
            const int32_t index = lattice[cell];
            if (index < 0 || !slots[size_t(index)].shape) return true;
            const Slot& slot = slots[size_t(index)];
            JPH::RayCast local{ray.mOrigin - slot.position, ray.mDirection};
            slot.shape->CastRay(local, settings, creator.PushID(uint32_t(index), indexBits), collector, filter);
            return true;
        });
    }

    void VoxelGridShape::CollidePoint(JPH::Vec3Arg point, const JPH::SubShapeIDCreator& creator, JPH::CollidePointCollector& collector,
                                      const JPH::ShapeFilter& filter) const {
        if (!filter.ShouldCollide(this, creator.GetID())) return;
        forEachPartIn(JPH::AABox(point, point), JPH::Vec3::sOne(), [&](uint32_t index, const JPH::Shape* part, JPH::Vec3Arg position) {
            part->CollidePoint(point - position, creator.PushID(index, indexBits), collector, filter);
            return !collector.ShouldEarlyOut();
        });
    }

    void VoxelGridShape::CollectTransformedShapes(const JPH::AABox& box, JPH::Vec3Arg positionCOM, JPH::QuatArg rotation,
                                                  JPH::Vec3Arg scale, const JPH::SubShapeIDCreator& creator,
                                                  JPH::TransformedShapeCollector& collector, const JPH::ShapeFilter& filter) const {
        if (!filter.ShouldCollide(this, creator.GetID())) return;
        const JPH::Mat44 toLocal = JPH::Mat44::sRotationTranslation(rotation, positionCOM).InversedRotationTranslation();
        const JPH::AABox local = box.Transformed(toLocal);
        forEachPartIn(local, scale, [&](uint32_t index, const JPH::Shape* part, JPH::Vec3Arg position) {
            part->CollectTransformedShapes(box, positionCOM + rotation * (scale * position), rotation, scale,
                                           creator.PushID(index, indexBits), collector, filter);
            return !collector.ShouldEarlyOut();
        });
    }

    // ---- any shape against the grid: its parts under the shape's bounds, as a compound's ------------------

    struct VoxelGridQueries {
        static const VoxelGridShape* grid(const JPH::Shape* s) {
            JPH_ASSERT(s->GetSubType() == VoxelGridShape::SUBTYPE);
            return static_cast<const VoxelGridShape*>(s);
        }

        static void collide(const JPH::Shape* shape1, const JPH::Shape* shape2, JPH::Vec3Arg scale1, JPH::Vec3Arg scale2,
                            JPH::Mat44Arg transform1, JPH::Mat44Arg transform2, const JPH::SubShapeIDCreator& creator1,
                            const JPH::SubShapeIDCreator& creator2, const JPH::CollideShapeSettings& settings,
                            JPH::CollideShapeCollector& collector, const JPH::ShapeFilter& filter) {
            const VoxelGridShape* g = grid(shape2);
            const JPH::Mat44 oneToTwo = transform2.InversedRotationTranslation() * transform1;
            JPH::AABox reach = shape1->GetLocalBounds().Scaled(scale1);
            reach.ExpandBy(JPH::Vec3::sReplicate(settings.mMaxSeparationDistance));
            reach = reach.Transformed(oneToTwo);
            g->forEachPartIn(reach, scale2, [&](uint32_t index, const JPH::Shape* part, JPH::Vec3Arg position) {
                const JPH::SubShapeIDCreator id2 = creator2.PushID(index, g->indexBits);
                if (filter.ShouldCollide(shape1, creator1.GetID(), part, id2.GetID()))
                    JPH::CollisionDispatch::sCollideShapeVsShape(shape1, part, scale1, scale2, transform1,
                                                                 transform2 * JPH::Mat44::sTranslation(scale2 * position), creator1, id2,
                                                                 settings, collector, filter);
                return !collector.ShouldEarlyOut();
            });
        }

        static void cast(const JPH::ShapeCast& sweep, const JPH::ShapeCastSettings& settings, const JPH::Shape* shape,
                         JPH::Vec3Arg scale, const JPH::ShapeFilter& filter, JPH::Mat44Arg transform2,
                         const JPH::SubShapeIDCreator& creator1, const JPH::SubShapeIDCreator& creator2,
                         JPH::CastShapeCollector& collector) {
            const VoxelGridShape* g = grid(shape);
            JPH::AABox swept = sweep.mShapeWorldBounds;
            swept.Encapsulate(JPH::AABox(sweep.mShapeWorldBounds.mMin + sweep.mDirection, sweep.mShapeWorldBounds.mMax + sweep.mDirection));
            g->forEachPartIn(swept, scale, [&](uint32_t index, const JPH::Shape* part, JPH::Vec3Arg position) {
                const JPH::SubShapeIDCreator id2 = creator2.PushID(index, g->indexBits);
                if (filter.ShouldCollide(sweep.mShape, creator1.GetID(), part, id2.GetID())) {
                    const JPH::Mat44 local = JPH::Mat44::sTranslation(scale * position);
                    JPH::CollisionDispatch::sCastShapeVsShapeLocalSpace(sweep.PostTransformed(local.InversedRotationTranslation()), settings,
                                                                        part, scale, filter, transform2 * local, creator1, id2, collector);
                }
                return !collector.ShouldEarlyOut();
            });
        }
    };

    void VoxelGridShape::sRegister() {
        JPH::ShapeFunctions& f = JPH::ShapeFunctions::sGet(SUBTYPE);
        f.mColor = JPH::Color::sDarkOrange;
        for (JPH::EShapeSubType s : JPH::sAllSubShapeTypes) {
            JPH::CollisionDispatch::sRegisterCollideShape(s, SUBTYPE, VoxelGridQueries::collide);
            JPH::CollisionDispatch::sRegisterCastShape(s, SUBTYPE, VoxelGridQueries::cast);
            if (s != SUBTYPE) {
                JPH::CollisionDispatch::sRegisterCollideShape(SUBTYPE, s, JPH::CollisionDispatch::sReversedCollideShape);
                JPH::CollisionDispatch::sRegisterCastShape(SUBTYPE, s, JPH::CollisionDispatch::sReversedCastShape);
            }
        }
    }
}

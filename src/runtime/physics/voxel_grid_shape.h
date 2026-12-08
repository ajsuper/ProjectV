#pragma once

// A static compound whose parts sit on a lattice: a grid component's cells (docs/plans/support-detection.md,
// S0). Private to src/runtime/physics/ -- it names Jolt types.
//
// What a StaticCompoundShape of the same parts would be, with two differences:
//   - its parts are found by coordinate, not through a tree: a query takes the lattice cells under its
//     bounds, so nothing is built over the parts when it is made;
//   - a part can be swapped for another (replace), between steps, so a changed cell costs one pointer
//     rather than a new compound and a new body.
// Parts are placed by translation alone (their own shapes carry any scale: a cell's voxel shape is
// a ScaledShape of the unit one, as in a compound). A part's sub-shape id is its index, in as many
// bits as a compound of as many parts takes, so the ids, and everything that reads them (pathTo,
// hits, materials), are the compound's. Its centre of mass is its origin: it is only ever static.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

#include <Jolt/Jolt.h>
#include <Jolt/Physics/Collision/Shape/Shape.h>

#include "core/math.h"

namespace projv::runtime {
    class VoxelGridShape final : public JPH::Shape {
    public:
        JPH_OVERRIDE_NEW_DELETE

        static constexpr JPH::EShapeSubType SUBTYPE = JPH::EShapeSubType::User3;

        // Once, after JPH::RegisterTypes: how Jolt collides and casts any shape against it.
        static void sRegister();

        struct Part {
            JPH::RefConst<JPH::Shape> shape;      // null: an empty cell
            JPH::Vec3                 position;   // in the grid's space
        };

        // Parts on a lattice of `cellEdge` (each part's position the lattice origin plus a whole number
        // of cells, its bounds inside its cell), or null: the caller makes a compound instead.
        static JPH::Ref<VoxelGridShape> make(std::vector<Part> parts, float cellEdge);

        // Swaps part `index` for `shape` (null: empty), at its position. False, and nothing changed,
        // when the index is out of range or the shape's ids or bounds do not fit its cell. Only
        // between steps: Jolt queries it from its workers during one. `grew`: the bounds grew (the
        // broad phase must be told).
        bool replace(uint32_t index, JPH::RefConst<JPH::Shape> shape, bool& grew);

        uint32_t parts() const { return uint32_t(slots.size()); }
        const JPH::Shape* part(uint32_t index) const { return index < slots.size() ? slots[index].shape.GetPtr() : nullptr; }
        // The part a sub-shape id names (its index; parts() if none), and the rest of the id.
        uint32_t partOf(const JPH::SubShapeID& id, JPH::SubShapeID& remainder) const;

        bool MustBeStatic() const override { return true; }
        JPH::Vec3 GetCenterOfMass() const override { return JPH::Vec3::sZero(); }
        JPH::AABox GetLocalBounds() const override { return bounds; }
        JPH::uint GetSubShapeIDBitsRecursive() const override { return indexBits + childBits; }
        float GetInnerRadius() const override { return 0.0f; }
        JPH::MassProperties GetMassProperties() const override { return {}; }
        const JPH::Shape* GetLeafShape(const JPH::SubShapeID& id, JPH::SubShapeID& remainder) const override;
        const JPH::PhysicsMaterial* GetMaterial(const JPH::SubShapeID& id) const override;
        JPH::uint64 GetSubShapeUserData(const JPH::SubShapeID& id) const override;
        JPH::TransformedShape GetSubShapeTransformedShape(const JPH::SubShapeID& id, JPH::Vec3Arg positionCOM, JPH::QuatArg rotation,
                                                          JPH::Vec3Arg scale, JPH::SubShapeID& remainder) const override;
        JPH::Vec3 GetSurfaceNormal(const JPH::SubShapeID& id, JPH::Vec3Arg localSurfacePosition) const override;
        void GetSupportingFace(const JPH::SubShapeID& id, JPH::Vec3Arg direction, JPH::Vec3Arg scale,
                               JPH::Mat44Arg centerOfMassTransform, SupportingFace& vertices) const override;
        void GetSubmergedVolume(JPH::Mat44Arg, JPH::Vec3Arg, const JPH::Plane&, float& total, float& submerged,
                                JPH::Vec3& centre JPH_IF_DEBUG_RENDERER(, JPH::RVec3Arg)) const override {
            total = submerged = 0.0f;
            centre = JPH::Vec3::sZero();
        }
#ifdef JPH_DEBUG_RENDERER
        void Draw(JPH::DebugRenderer*, JPH::RMat44Arg, JPH::Vec3Arg, JPH::ColorArg, bool, bool) const override {}
#endif
        bool CastRay(const JPH::RayCast& ray, const JPH::SubShapeIDCreator& creator, JPH::RayCastResult& hit) const override;
        void CastRay(const JPH::RayCast& ray, const JPH::RayCastSettings& settings, const JPH::SubShapeIDCreator& creator,
                     JPH::CastRayCollector& collector, const JPH::ShapeFilter& filter = {}) const override;
        void CollidePoint(JPH::Vec3Arg point, const JPH::SubShapeIDCreator& creator, JPH::CollidePointCollector& collector,
                          const JPH::ShapeFilter& filter = {}) const override;
        void CollideSoftBodyVertices(JPH::Mat44Arg, JPH::Vec3Arg, const JPH::CollideSoftBodyVertexIterator&, JPH::uint,
                                     int) const override {}
        void CollectTransformedShapes(const JPH::AABox& box, JPH::Vec3Arg positionCOM, JPH::QuatArg rotation, JPH::Vec3Arg scale,
                                      const JPH::SubShapeIDCreator& creator, JPH::TransformedShapeCollector& collector,
                                      const JPH::ShapeFilter& filter) const override;
        void GetTrianglesStart(GetTrianglesContext&, const JPH::AABox&, JPH::Vec3Arg, JPH::QuatArg, JPH::Vec3Arg) const override {}
        int GetTrianglesNext(GetTrianglesContext&, int, JPH::Float3*, const JPH::PhysicsMaterial** = nullptr) const override {
            return 0;
        }
        Stats GetStats() const override { return Stats(sizeof(*this) + slots.size() * sizeof(Slot) + lattice.size() * 4, 0); }
        float GetVolume() const override;

        // The parts whose lattice cells a box (in the grid's space, scaled by `scale`) reaches, in lattice
        // order (x fastest, then y, then z): what every query walks.
        template <class Visit> void forEachPartIn(const JPH::AABox& box, JPH::Vec3Arg scale, Visit&& visit) const;

    private:
        VoxelGridShape() : JPH::Shape(JPH::EShapeType::User1, SUBTYPE) {}
        friend struct VoxelGridQueries;

        struct Slot {
            JPH::RefConst<JPH::Shape> shape;
            JPH::Vec3                 position;
            JPH::AABox                cell;   // the lattice cell it may fill, in the grid's space
        };
        std::vector<Slot>    slots;
        std::vector<int32_t> lattice;   // the part in each lattice cell (-1: none), x fastest over `dims`
        core::ivec3          dims{0};
        JPH::Vec3            origin = JPH::Vec3::sZero();
        float                cellEdge = 1.0f;
        JPH::AABox           bounds;           // the parts' bounds; only ever grows (replace)
        JPH::uint            indexBits = 0;    // as a compound of parts() parts
        JPH::uint            childBits = 0;    // the most any part takes
    };

    template <class Visit> void VoxelGridShape::forEachPartIn(const JPH::AABox& box, JPH::Vec3Arg scale, Visit&& visit) const {
        if (lattice.empty()) return;
        const JPH::Vec3 inverse = scale.Reciprocal();
        const JPH::Vec3 a = box.mMin * inverse, b = box.mMax * inverse;
        const JPH::Vec3 lo = (JPH::Vec3::sMin(a, b) - origin) / cellEdge, hi = (JPH::Vec3::sMax(a, b) - origin) / cellEdge;
        // A part's bounds may reach a hair past its cell (a convex radius, rounding): one cell more each way.
        auto clampLow = [](float v) { return std::max(int(std::floor(v)) - 1, 0); };
        auto clampHigh = [](float v, int n) { return std::min(int(std::floor(v)) + 1, n - 1); };
        if (!(lo.GetX() <= hi.GetX()) || !(lo.GetY() <= hi.GetY()) || !(lo.GetZ() <= hi.GetZ())) return;
        const int x0 = clampLow(lo.GetX()), y0 = clampLow(lo.GetY()), z0 = clampLow(lo.GetZ());
        const int x1 = clampHigh(hi.GetX(), dims.x), y1 = clampHigh(hi.GetY(), dims.y), z1 = clampHigh(hi.GetZ(), dims.z);
        JPH::AABox reach(JPH::Vec3::sMin(a, b), JPH::Vec3::sMax(a, b));
        for (int z = z0; z <= z1; z++)
            for (int y = y0; y <= y1; y++)
                for (int x = x0; x <= x1; x++) {
                    const int32_t index = lattice[size_t(x) + size_t(dims.x) * (size_t(y) + size_t(dims.y) * size_t(z))];
                    if (index < 0) continue;
                    const Slot& slot = slots[size_t(index)];
                    if (!slot.shape) continue;
                    JPH::AABox partBounds = slot.shape->GetLocalBounds();
                    partBounds.Translate(slot.position);
                    if (!partBounds.Overlaps(reach)) continue;
                    if (!visit(uint32_t(index), slot.shape.GetPtr(), slot.position)) return;
                }
    }
}

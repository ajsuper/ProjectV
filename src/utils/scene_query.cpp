#include "utils/blob_voxels.h"
#include "utils/scene_query.h"
#include "utils/collision_geometry.h"

#include <algorithm>
#include <cassert>
#include <sstream>
#include <unordered_map>

#include "core/log.h"
#include "utils/voxel_management.h"
#include "utils/attachments.h"

#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>

namespace projv::utils {
    namespace {
        std::vector<std::string> split(const std::string& s, char delim) {
            std::vector<std::string> parts;
            std::istringstream ss(s);
            std::string item;
            while (std::getline(ss, item, delim)) {
                if (!item.empty()) parts.push_back(item);
            }
            return parts;
        }

        std::string join(const std::vector<std::string>& parts, const std::string& delim) {
            std::string result;
            for (size_t i = 0; i < parts.size(); ++i) {
                if (i > 0) result += delim;
                result += parts[i];
            }
            return result;
        }

        ComponentHandle findChildByPath(const Scene& scene, ComponentHandle parent,
                                         const std::vector<std::string>& parts, size_t idx) {
            if (idx >= parts.size()) return parent;
            for (ComponentHandle child : scene.components[parent].children) {
                if (scene.components[child].name == parts[idx]) {
                    return findChildByPath(scene, child, parts, idx + 1);
                }
            }
            return INVALID_COMPONENT_HANDLE;
        }

        // Extracts (position, rotation, uniform scale) from a composed T*R*S world matrix. The scale
        // has to come out first: the columns of the upper-left 3x3 are the rotation basis vectors
        // each stretched by the accumulated scale (that is what T*R*S composes to), and quat_cast
        // expects an orthonormal matrix -- feeding it the still-scaled columns produces a wrong
        // quaternion, silently, with no assertion to catch it. Mirrors the exact same extraction
        // loadComposeFromDisk does when a compose.json leaf's baked transform is first decomposed.
        struct WorldDecomposition {
            core::vec3 position;
            core::quat rotation;
            float      scale;
        };
        WorldDecomposition decomposeWorld(const core::mat4& world) {
            core::vec3 col0(world[0]), col1(world[1]), col2(world[2]);
            float scale = glm::length(col0);
            if (scale < 1e-8f) scale = 1e-8f;   // Guard a degenerate transform rather than divide by 0.
            core::mat3 rotationBasis(col0 / scale, col1 / scale, col2 / scale);
            return WorldDecomposition{
                core::vec3(world * core::vec4(0.0f, 0.0f, 0.0f, 1.0f)),
                glm::quat_cast(rotationBasis),
                scale
            };
        }

        void rebakeSubtree(Scene& scene, ComponentHandle h, const core::mat4& world) {
            ComponentRecord& c = scene.components[h];

            if (c.kind == ComponentKind::Chunk) {
                if (c.chunkHandle >= scene.chunks.size()) return;   // not loaded: placed when it is
                WorldDecomposition d = decomposeWorld(world);
                Chunk& chunk = scene.chunks[c.chunkHandle];
                chunk.header.position = d.position;
                chunk.header.rotation = d.rotation;
                chunk.header.scale = chunk.nativeScale * d.scale;
                chunk.headerDirty = true;
            } else if (c.kind == ComponentKind::Grid) {
                WorldDecomposition d = decomposeWorld(world);
                SceneGrid& grid = scene.grids[c.gridIndex];
                grid.rotation = d.rotation;
                grid.cellSize = grid.nativeCellSize * d.scale;
                // **grid.origin is the corner of cell *index* zero, and the transform positions
                // absolute cell zero -- the two are the same point only while originCellCoord is
                // still (0,0,0).** Assigning d.position straight across dropped the offset that a
                // downward expansion had put there (see expandGridToInclude), which teleported every
                // cell of the grid by originCellCoord * cellSize the first time the component was
                // moved: one cell of displacement per cell the grid had ever grown downward, so a
                // component that had been extruded past its low edge jumped hundreds of voxels out
                // of the frame the moment it was dragged. The gizmo and the selection outline are
                // driven from the transform rather than from the grid, so they stayed where the user
                // put them and only the geometry left -- which is what makes it read as the object
                // vanishing rather than as it moving.
                //
                // The invariant, maintained here, by expandGridToInclude, and by the loader (which
                // starts at originCellCoord == 0, where the correction is nothing):
                //     grid.origin == worldPosition + rotation * (originCellCoord * cellSize)
                grid.origin = d.position + glm::mat3_cast(grid.rotation) *
                                           (core::vec3(grid.originCellCoord) * grid.cellSize);
                for (int32_t ci = 0; ci < static_cast<int32_t>(grid.cellToChunk.size()); ++ci) {
                    int32_t chIdx = grid.cellToChunk[ci];
                    if (chIdx < 0) continue;
                    int iz = ci / (grid.dims.x * grid.dims.y);
                    int iy = (ci / grid.dims.x) % grid.dims.y;
                    int ix = ci % grid.dims.x;
                    core::vec3 cellOffset = glm::mat3_cast(grid.rotation) *
                                            (core::vec3(ix, iy, iz) * grid.cellSize);
                    Chunk& chunk = scene.chunks[chIdx];
                    chunk.header.position = grid.origin + cellOffset;
                    chunk.header.rotation = grid.rotation;
                    chunk.header.scale = grid.cellSize;
                    chunk.headerDirty = true;
                }
            }
            // Asset or others: recurse into children.
            for (ComponentHandle child : c.children) {
                const ComponentRecord& childRec = scene.components[child];
                core::mat4 childLocal = glm::translate(core::mat4(1.0f), childRec.localPosition)
                                      * glm::mat4_cast(childRec.localRotation)
                                      * glm::scale(core::mat4(1.0f), core::vec3(childRec.localScale));
                rebakeSubtree(scene, child, world * childLocal);
            }
        }

        void listTree(const Scene& scene, ComponentHandle h, const std::string& parentPath,
                      std::vector<ComponentInfo>& out) {
            const ComponentRecord& c = scene.components[h];
            std::string fullPath = parentPath.empty() ? c.name : parentPath + "/" + c.name;
            ComponentInfo info;
            info.handle      = h;
            info.name        = c.name;
            info.fullPath    = fullPath;
            info.kind        = c.kind;
            info.sourcePath  = c.sourcePath;
            info.worldPosition = getComponentWorldPosition(scene, h);
            info.voxelCount  = getComponentVoxelCount(scene, h);
            out.push_back(info);
            for (ComponentHandle child : c.children) {
                listTree(scene, child, fullPath, out);
            }
        }
    } // anon

    std::string getComponentPath(const Scene& scene, ComponentHandle h) {
        std::vector<std::string> parts;
        while (h != INVALID_COMPONENT_HANDLE && h < scene.components.size()) {
            parts.push_back(scene.components[h].name);
            h = scene.components[h].parent;
        }
        std::reverse(parts.begin(), parts.end());
        return join(parts, "/");
    }

    ComponentHandle findComponentByPath(const Scene& scene, const std::string& path) {
        if (path.empty() || path == "/") return INVALID_COMPONENT_HANDLE;
        auto parts = split(path, '/');
        if (parts.empty()) return INVALID_COMPONENT_HANDLE;

        for (ComponentHandle h : rootComponents(scene)) {
            if (scene.components[h].name == parts[0]) {
                return findChildByPath(scene, h, parts, 1);
            }
        }
        return INVALID_COMPONENT_HANDLE;
    }

    std::vector<ComponentHandle> findComponentsByName(const Scene& scene,
                                                        const std::string& localName) {
        std::vector<ComponentHandle> result;
        for (ComponentHandle h = 0; h < scene.components.size(); ++h) {
            if (scene.components[h].name == localName) {
                result.push_back(h);
            }
        }
        return result;
    }

    std::vector<ComponentInfo> listComponents(const Scene& scene) {
        std::vector<ComponentInfo> result;
        for (ComponentHandle h : rootComponents(scene)) listTree(scene, h, "", result);
        return result;
    }

    namespace {
        uint32_t blobVoxelCount(const Scene& scene, int32_t poolIdx) {
            if (poolIdx < 0 || static_cast<size_t>(poolIdx) >= scene.geometryPool.size()) return 0;
            return uint32_t(tileTableVoxelCount(blobTiles(scene.geometryPool[poolIdx])));
        }
    }

    uint32_t getComponentVoxelCount(const Scene& scene, ComponentHandle h) {
        if (h >= scene.components.size()) return 0;
        const ComponentRecord& c = scene.components[h];
        if (c.kind == ComponentKind::Asset) return 0;
        if (c.kind == ComponentKind::Chunk) {
            if (c.chunkHandle >= scene.chunks.size()) return 0;
            return blobVoxelCount(scene, scene.chunks[c.chunkHandle].geometryPoolIndex);
        }
        // Grid: sum voxels across all populated cells.
        uint32_t total = 0;
        int32_t gridIdx = c.gridIndex;
        if (gridIdx < 0 || static_cast<size_t>(gridIdx) >= scene.grids.size()) return 0;
        for (int32_t ci : scene.grids[gridIdx].cellToChunk) {
            if (ci < 0) continue;
            total += blobVoxelCount(scene, scene.chunks[ci].geometryPoolIndex);
        }
        return total;
    }

    core::mat4 getComponentWorldMatrix(const Scene& scene, ComponentHandle h) {
        core::mat4 m(1.0f);
        while (h != INVALID_COMPONENT_HANDLE && h < scene.components.size()) {
            const ComponentRecord& c = scene.components[h];
            core::mat4 local = glm::translate(core::mat4(1.0f), c.localPosition)
                             * glm::mat4_cast(c.localRotation)
                             * glm::scale(core::mat4(1.0f), core::vec3(c.localScale));
            m = local * m;
            h = c.parent;
        }
        return m;
    }

    core::vec3 getComponentWorldPosition(const Scene& scene, ComponentHandle h) {
        return core::vec3(getComponentWorldMatrix(scene, h) * core::vec4(0.0f, 0.0f, 0.0f, 1.0f));
    }

    core::quat getComponentWorldRotation(const Scene& scene, ComponentHandle h) {
        // The world matrix carries every ancestor's (uniform) scale: divided out, or quat_cast of it is
        // neither unit length nor the rotation (known-latent-issues #42).
        // Untouched at scale 1, so the result is bit for bit what it was: physics reads it, and its golden
        // recording replays on two compilers (no glm length or normalize of a quat: MSVC sums those in
        // another order).
        core::mat3 basis(getComponentWorldMatrix(scene, h));
        // The scale the chain multiplies in, from the components themselves: exactly 1 when every
        // localScale is 1 (a length of the basis could be off in the last bit).
        float scale = 1.0f;
        for (ComponentHandle c = h; c != INVALID_COMPONENT_HANDLE && c < scene.components.size();
             c = scene.components[c].parent)
            scale *= scene.components[c].localScale;
        if (scale > 0.0f && scale != 1.0f) basis /= scale;
        return glm::quat_cast(basis);
    }

    void setComponentPosition(Scene& scene, ComponentHandle h, const core::vec3& localPos) {
        if (h >= scene.components.size()) return;
        const ComponentRecord& c = scene.components[h];
        setComponentTransform(scene, h, localPos, c.localRotation, c.localScale);
    }

    void setComponentRotation(Scene& scene, ComponentHandle h, const core::quat& localRot) {
        if (h >= scene.components.size()) return;
        const ComponentRecord& c = scene.components[h];
        setComponentTransform(scene, h, c.localPosition, localRot, c.localScale);
    }

    void setComponentScale(Scene& scene, ComponentHandle h, float localScale) {
        if (h >= scene.components.size()) return;
        const ComponentRecord& c = scene.components[h];
        setComponentTransform(scene, h, c.localPosition, c.localRotation, localScale);
    }

    void setComponentTransform(Scene& scene, ComponentHandle h, const core::vec3& localPos,
                               const core::quat& localRot, float localScale) {
        if (h >= scene.components.size()) return;
        ComponentRecord& c = scene.components[h];
        c.localPosition = localPos;
        c.localRotation = localRot;
        c.localScale = localScale;

        // Compute world transform for this component by walking parents.
        core::mat4 world = core::mat4(1.0f);
        ComponentHandle parent = c.parent;
        while (parent != INVALID_COMPONENT_HANDLE && parent < scene.components.size()) {
            const ComponentRecord& p = scene.components[parent];
            core::mat4 parentLocal = glm::translate(core::mat4(1.0f), p.localPosition)
                                   * glm::mat4_cast(p.localRotation)
                                   * glm::scale(core::mat4(1.0f), core::vec3(p.localScale));
            world = parentLocal * world;
            parent = p.parent;
        }

        core::mat4 myLocal = glm::translate(core::mat4(1.0f), localPos)
                           * glm::mat4_cast(localRot)
                           * glm::scale(core::mat4(1.0f), core::vec3(localScale));
        rebakeSubtree(scene, h, world * myLocal);
    }

    namespace {
        // Where a freshly created data component's voxels will be written.
        //
        // It needs a path from the moment it exists, and a *unique* one: editing.cpp's
        // ensureDataReference dedupes DataReferences on (sourceDataPath, resolution, voxelScale), so
        // two components created back to back with the same grid settings and an empty path would
        // silently share one DataReference -- and with it, one .data destination. The component
        // handle supplies the uniqueness; handles are never recycled, because deleting a component
        // tombstones its slot rather than erasing it.
        //
        // Relative on purpose. It names a file inside the scene folder, which addComponent knows
        // nothing about. Paths that came from disk are absolute (loadComposeFromDisk resolves them),
        // so generated and loaded paths cannot collide, and a writer resolves this one against
        // whichever directory it is saving into.
        std::string makeDefaultDataPath(const std::string& name, ComponentHandle handle) {
            std::string stem;
            stem.reserve(name.size());
            for (char c : name) {
                bool safe = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                            (c >= '0' && c <= '9') || c == '-' || c == '_';
                stem += safe ? c : '_';
            }
            if (stem.empty()) stem = "data";
            return "data/" + stem + "-" + std::to_string(handle) + ".data";
        }
    }

    bool isValidChunkResolution(uint32_t resolution) {
        // 4 is the floor, not 1: a 1^3 chunk is a single voxel with a zero-depth tree, and it is what
        // this function's caller used to hard-code before the grid became a creation-time choice.
        // Admitting it would keep that degenerate case reachable through the front door.
        if (resolution < 4u) return false;
        if ((resolution & (resolution - 1u)) != 0u) return false;   // Not a power of two.
        // A power of four has its single set bit at an even index; 0x55555555 is exactly those bits,
        // which is what separates 4/16/64/256 from 2/8/32/128.
        return (resolution & 0x55555555u) != 0u;
    }

    ComponentHandle addComponent(Scene& scene, ComponentKind kind, const std::string& name,
                                  ComponentHandle parent, uint32_t resolution, float voxelScale) {
        if (kind == ComponentKind::Chunk) {
            if (!isValidChunkResolution(resolution)) {
                core::error("addComponent: resolution {} is not a power of four; refusing to create "
                            "a chunk whose tree64 depth the renderer would misread.", resolution);
                return INVALID_COMPONENT_HANDLE;
            }
            if (!(voxelScale > 0.0f)) {
                core::error("addComponent: voxelScale must be positive, got {}.", voxelScale);
                return INVALID_COMPONENT_HANDLE;
            }
            // Capped at 256: a single chunk cannot exceed 256 on any axis. Callers whose
            // voxel data would spill outside 256^3 should use a Grid component instead;
            // the editing pipeline's overflow mechanism (applyComponentQueue →
            // convertChunkToGrid) handles this automatically.
            if (resolution > 256) {
                core::warn("addComponent: clamping resolution from {} to 256 (max per-chunk). "
                           "Use a Grid component for larger volumes.", resolution);
                resolution = 256;
            }
        }

        // A freed row when one is waiting (Scene::slots), else a new one at the end.
        ComponentHandle handle = reserveComponentSlot(scene);
        ComponentRecord component;
        component.kind = kind;
        component.name = name;
        component.parent = parent;
        component.localPosition = core::vec3(0.0f);
        component.localRotation = core::quat(1.0f, 0.0f, 0.0f, 0.0f);
        component.localScale = 1.0f;

        if (kind == ComponentKind::Chunk) {
            // Unique from creation, not left blank until a save invents one -- see makeDefaultDataPath.
            component.sourcePath = makeDefaultDataPath(name, handle);

            Chunk chunk;
            chunk.header.position = core::vec3(0.0f);
            chunk.header.voxelScale = voxelScale;
            chunk.header.resolution = resolution;
            chunk.alive = true;
            // Untransformed world size of the volume. header.scale is seeded to match and then
            // recomputed from the ancestor chain by the rebake at the end of this function.
            chunk.nativeScale = voxelScale * float(resolution);
            chunk.header.scale = chunk.nativeScale;
            chunk.componentHandle = handle;
            chunk.geometryPoolIndex = poolInsertBlob(scene, GeometryBlob{});
            scene.geometryPool[chunk.geometryPoolIndex].refCount = 1;
            scene.geometryPool[chunk.geometryPoolIndex].dirty = true;
            // The blob carries the same destination, and owns it: this is a fresh volume, not a
            // copy-on-write fork of someone else's read-only file, so the first persist writes here.
            scene.geometryPool[chunk.geometryPoolIndex].sourceDataPath = component.sourcePath;
            scene.geometryPool[chunk.geometryPoolIndex].ownsSourceFile = true;
            component.chunkHandle = allocateChunkSlot(scene, std::move(chunk));
            scene.looseChunks.push_back(component.chunkHandle);
            scene.looseChunkCount = static_cast<uint32_t>(scene.looseChunks.size());

            Material defaultMat;
            defaultMat.packedColor = 0x3FFFFFFF; // white
            defaultMat.name = "default";
            component.materialPalette.push_back(defaultMat);
            component.paletteVersion = 1;
        }

        // Attach to parent if valid. Parent must be an Asset folder --
        // a Chunk or Grid leaf must never acquire children.
        if (parent != INVALID_COMPONENT_HANDLE) {
            assert(parent < scene.components.size());
            assert(scene.components[parent].kind == ComponentKind::Asset);
            scene.components[parent].children.push_back(handle);
            component.parent = parent;
        } else {
            component.parent = INVALID_COMPONENT_HANDLE;
        }

        placeComponent(scene, handle, std::move(component));
        ensureUniqueLocalId(scene, handle);

        // Re-bake the new component so its world transform is correct. getComponentWorldMatrix
        // includes `handle`'s own local transform, which is the whole point: rebakeSubtree bakes the
        // matrix it is given onto the node itself, so handing it the *parent's* world drops the
        // node's own placement. That is harmless here -- a component is created at identity and
        // setComponentTransform follows -- and it was not harmless in duplicateComponent, which
        // copies the source's transform in.
        rebakeSubtree(scene, handle, getComponentWorldMatrix(scene, handle));

        return handle;
    }

    ComponentHandle duplicateComponent(Scene& scene, ComponentHandle source,
                                        ComponentHandle parent) {
        if (source >= scene.components.size()) return INVALID_COMPONENT_HANDLE;
        // A block that is not loaded would be copied as empty (utils/scene_loading.h).
        for (std::vector<ComponentHandle> pending{source}; !pending.empty();) {
            ComponentHandle h = pending.back();
            pending.pop_back();
            if (hasUnloadedBlocks(scene, h)) {
                core::error("duplicateComponent: '{}' has blocks that are not loaded; load them first",
                            scene.components[h].name);
                return INVALID_COMPONENT_HANDLE;
            }
            if (isComponentAlive(scene, h))
                pending.insert(pending.end(), scene.components[h].children.begin(), scene.components[h].children.end());
        }

        // Reserved before the source is read below: reserving can append a row, which moves the
        // buffer every reference into `components` points at.
        ComponentHandle handle = reserveComponentSlot(scene);

        // **Everything the source is read for is read here, into values, and no reference to it
        // outlives this block.**
        //
        // `scene.components` is a vector and this function appends to it below -- which can move the
        // buffer and invalidate every reference into it. The recursion at the bottom needs the
        // source's kind and child list *after* that append, and it used to reach them through a
        // reference taken up here. That is a use-after-free, and a quiet one: a freed block usually
        // still holds the old bytes, so it read correctly whenever the vector had spare capacity
        // (most of the time) and whenever it did not (the rest of the time, mostly). Duplicating a
        // nested asset -- a temple holding a pillar, which is what the contents list is made of once
        // anything has been moved into anything -- is the case that walks furthest down it.
        //
        // Scoping the reference is what makes the mistake unavailable rather than merely absent: a
        // later `src.` after the append does not compile.
        ComponentKind srcKind;
        ChunkHandle srcChunkHandle;
        int32_t srcGridIndex;
        std::vector<ComponentHandle> srcChildren;
        ComponentRecord component;
        {
            const ComponentRecord& src = scene.components[source];
            srcKind = src.kind;
            component.rendered = src.rendered;
            srcChunkHandle = src.chunkHandle;
            srcGridIndex = src.gridIndex;
            srcChildren = src.children;

            component.kind = src.kind;
            component.name = src.name + " (#" + std::to_string(handle) + ")";
            component.localPosition = src.localPosition;
            component.localRotation = src.localRotation;
            component.localScale = src.localScale;
            component.sourcePath = src.sourcePath;
            component.materialPalette = src.materialPalette;
            component.paletteVersion = src.paletteVersion;
            // Part of what the record *is*, and it was being dropped: without it a duplicated link
            // quietly became a copy, which is the one distinction the two modes exist to make.
            component.externalSource = src.externalSource;
            // Kept, then made unique once attached: a subtree's children keep their ids (they are
            // local to the new copy, so nothing clashes and an entity file inside still resolves),
            // while the top of the copy, beside its original, gets a fresh one.
            component.localId = src.localId;
        }

        if (srcKind == ComponentKind::Chunk) {
            Chunk chunk;
            const Chunk& srcChunk = scene.chunks[srcChunkHandle];
            chunk.header = srcChunk.header;
            chunk.nativeScale = srcChunk.nativeScale;
            chunk.alive = true;
            chunk.componentHandle = handle;

            // Fork the geometry blob (shared until the copy is edited).
            //
            // The increment belongs only to the sharing branch. forkBlob has a sole-owner fast path
            // that returns the source index without copying -- that is a genuine second owner and
            // has to be counted -- but when it does copy, the fresh blob already carries refCount 1
            // for this chunk, and counting it again pinned the blob for the life of the scene.
            int32_t forkedIdx = forkBlob(scene, srcChunk.geometryPoolIndex);
            if (forkedIdx >= 0 && forkedIdx == srcChunk.geometryPoolIndex) {
                scene.geometryPool[forkedIdx].refCount++;
            }
            chunk.geometryPoolIndex = forkedIdx;

            component.chunkHandle = allocateChunkSlot(scene, std::move(chunk));
            if (component.rendered) scene.looseChunks.push_back(component.chunkHandle);
            scene.looseChunkCount = static_cast<uint32_t>(scene.looseChunks.size());
        }

        // **A Grid is geometry too, and this function used to duplicate only two of the three kinds.**
        //
        // The copy came out with `kind == Grid` and `gridIndex` still at its default -1: a full record
        // with a name, a transform, an outliner row and a gizmo, and no geometry anywhere in the scene.
        // Every symptom follows from that -- it reports as duplicated, the gizmo appears where the copy
        // is, and the model never does -- and it only showed up on large components because that is the
        // only place Grids come from: a chunk is capped at 256 on an axis, and anything past it is
        // stored as a grid of cells (the loader's multi-block path, and convertChunkToGrid the first
        // time a sculpt writes outside a chunk's resolution).
        //
        // The copy is cell-for-cell: a fresh SceneGrid carrying the source's lattice, and one duplicated
        // chunk per populated cell. Cells are reached only through cellToChunk and are deliberately NOT
        // pushed onto looseChunks -- that list is loose leaves, and a cell in both would be drawn twice.
        if (srcKind == ComponentKind::Grid &&
            srcGridIndex >= 0 && static_cast<size_t>(srcGridIndex) < scene.grids.size()) {
            const int32_t gridIndex = static_cast<int32_t>(scene.grids.size());

            // Everything read off the source grid is read into values here, for the reason the block
            // above exists: the loop below appends to scene.chunks and the push_back at the end appends
            // to scene.grids, and either can move the buffer a reference points into.
            SceneGrid grid;
            std::vector<int32_t> srcCells;
            {
                const SceneGrid& srcGrid = scene.grids[srcGridIndex];
                grid.origin          = srcGrid.origin;
                grid.cellSize        = srcGrid.cellSize;
                grid.dims            = srcGrid.dims;
                grid.rotation        = srcGrid.rotation;
                grid.originCellCoord = srcGrid.originCellCoord;
                grid.nativeCellSize  = srcGrid.nativeCellSize;
                grid.rendered        = srcGrid.rendered;
                grid.componentHandle = handle;
                srcCells = srcGrid.cellToChunk;
            }
            grid.cellToChunk.assign(srcCells.size(), -1);

            // Two cells of one grid routinely share a blob (a repeated block appears once in the pool),
            // and forking per-cell would give the copy a private deep copy of each -- on the very
            // components that are large enough to be grids in the first place. Forking once per distinct
            // source blob keeps the copy's sharing exactly as dense as the original's.
            std::unordered_map<int32_t, int32_t> forkedBlobs;

            for (size_t cell = 0; cell < srcCells.size(); ++cell) {
                const int32_t srcChunkIndex = srcCells[cell];
                if (srcChunkIndex < 0 || static_cast<size_t>(srcChunkIndex) >= scene.chunks.size()) {
                    continue;
                }

                Chunk chunk;
                int32_t srcBlobIndex = -1;
                {
                    const Chunk& srcChunk = scene.chunks[srcChunkIndex];
                    chunk.header       = srcChunk.header;
                    chunk.nativeScale  = srcChunk.nativeScale;
                    chunk.requestedLOD = srcChunk.requestedLOD;
                    // Mutability is deliberately *not* carried over, which is the Chunk branch's
                    // choice above and for a sharper reason here: Direct means "write edits back to
                    // the .data this came from", and a copy that inherited it would write its own
                    // edits into the original's file. The copy starts Locked, like any component the
                    // document did not load from disk, and persisting it is the save path's decision.
                    // Empty for any chunk that has been interned (which is every chunk the renderer has
                    // ever seen), and the whole geometry for one that has not.
                    chunk.geometryData = srcChunk.geometryData;
                    srcBlobIndex       = srcChunk.geometryPoolIndex;
                }
                chunk.alive           = true;
                chunk.gridIndex       = gridIndex;
                chunk.cellIndex       = static_cast<int32_t>(cell);
                chunk.componentHandle = handle;

                // The refcount rule the Chunk branch above states: a fresh blob out of forkBlob already
                // carries the 1 for whichever chunk asked for it, and every other chunk that ends up
                // bound to that same blob -- including the source's own, when forkBlob took its
                // sole-owner fast path and handed the source index straight back -- is a further owner
                // and has to be counted.
                int32_t blobIndex = -1;
                auto forked = forkedBlobs.find(srcBlobIndex);
                if (forked != forkedBlobs.end()) {
                    blobIndex = forked->second;
                    if (blobIndex >= 0) scene.geometryPool[blobIndex].refCount++;
                } else {
                    blobIndex = forkBlob(scene, srcBlobIndex);
                    forkedBlobs.emplace(srcBlobIndex, blobIndex);
                    if (blobIndex >= 0 && blobIndex == srcBlobIndex) {
                        scene.geometryPool[blobIndex].refCount++;
                    }
                }
                chunk.geometryPoolIndex = blobIndex;

                grid.cellToChunk[cell] = static_cast<int32_t>(allocateChunkSlot(scene, std::move(chunk)));
            }

            scene.grids.push_back(std::move(grid));
            component.gridIndex = gridIndex;
        }

        if (srcKind == ComponentKind::Asset) {
            component.children.reserve(srcChildren.size());
        }

        // Attach to parent, before placing, so the row is indexed as a root only if it is one.
        // Parent must be an Asset folder.
        if (parent != INVALID_COMPONENT_HANDLE) {
            assert(parent < scene.components.size());
            assert(scene.components[parent].kind == ComponentKind::Asset);
            scene.components[parent].children.push_back(handle);
            component.parent = parent;
        } else {
            component.parent = INVALID_COMPONENT_HANDLE;
        }
        placeComponent(scene, handle, std::move(component));

        ensureUniqueLocalId(scene, handle);

        // Attachments are part of what a component is, too, and this is where the same mistake would
        // be made next: the scene editor's boolean op lived on the record as a field, and a copy that
        // dropped it came back as a plain placement -- the copy of a subtracted window filled the
        // hole it was cut from. Each key's own OnDuplicate decides; see utils/attachments.h.
        duplicateAttachments(scene, source, handle);

        // Recursively duplicate children (only for Asset kind). Driven from the copy taken above --
        // both because the reference it used to come from is invalid by now, and because each
        // recursion appends to scene.components again, so a live view of the source's child list
        // would be walked while the container it lives in is repeatedly moved.
        if (srcKind == ComponentKind::Asset) {
            for (ComponentHandle child : srcChildren) {
                duplicateComponent(scene, child, handle);
            }
        }

        // Re-bake, **including the duplicate's own local transform**.
        //
        // This walked the parent chain and stopped there, so the matrix baked onto the copy was its
        // parent's world rather than its own. A duplicate carries the source's localPosition, so the
        // copy's chunk headers were written at the parent's origin instead: its transform fields
        // agreed with the original while its geometry -- and the selection outline and gizmo pivot,
        // which are derived from the chunk headers -- sat somewhere else entirely. Duplicate a
        // component that was any distance from its parent and the copy was simply not where you were
        // looking.
        //
        // The same mistake, at a third site, as the one setComponentParent had. getComponentWorldMatrix
        // is the form that cannot make it: it ends at `handle` inclusive.
        rebakeSubtree(scene, handle, getComponentWorldMatrix(scene, handle));

        return handle;
    }

    namespace {
        // The tombstone. A name rather than a flag because the scene editor and saveComposeToDisk
        // have always read it this way; isComponentAlive is the one engine-side reader, so changing
        // the representation later is a change to it and to the editor.
        constexpr const char* DELETED_NAME = "__deleted__";

        void indexRoot(const Scene& scene, ComponentHandle handle) {
            rootComponents(scene);   // caught up first, so `handle` is behind indexedUpTo
            std::vector<ComponentHandle>& roots = scene.rootIndex.roots;
            if (std::find(roots.begin(), roots.end(), handle) == roots.end()) roots.push_back(handle);
        }

        void unindexRoot(const Scene& scene, ComponentHandle handle) {
            std::vector<ComponentHandle>& roots = scene.rootIndex.roots;
            roots.erase(std::remove(roots.begin(), roots.end(), handle), roots.end());
        }
    }

    const std::vector<ComponentHandle>& rootComponents(const Scene& scene) {
        Scene::RootIndex& index = scene.rootIndex;
        if (index.indexedUpTo > scene.components.size()) {   // the rows were replaced wholesale
            index.roots.clear();
            index.indexedUpTo = 0;
        }
        for (; index.indexedUpTo < scene.components.size(); index.indexedUpTo++) {
            ComponentHandle h = static_cast<ComponentHandle>(index.indexedUpTo);
            if (scene.components[h].parent == INVALID_COMPONENT_HANDLE && isComponentAlive(scene, h)) {
                index.roots.push_back(h);
            }
        }
        // Rows a program filled in after appending them -- a loader pushes a blank record and sets its
        // parent later -- were indexed as roots when they were not. Dropped here; this is a pass over
        // the roots, not over the rows, so it costs what reading them does.
        std::erase_if(index.roots, [&](ComponentHandle h) {
            return h >= scene.components.size() || !isComponentAlive(scene, h) ||
                   scene.components[h].parent != INVALID_COMPONENT_HANDLE;
        });
        return index.roots;
    }

    ComponentHandle reserveComponentSlot(Scene& scene) {
        rootComponents(scene);   // so the placeholder below lands behind indexedUpTo, never indexed
        if (scene.slots.enabled && !scene.slots.components.empty()) {
            ComponentHandle handle = scene.slots.components.back();
            scene.slots.components.pop_back();
            return handle;       // already a dead, emptied row: deleteComponent left it so
        }
        ComponentRecord placeholder;
        placeholder.kind = ComponentKind::Asset;
        placeholder.name = DELETED_NAME;
        placeholder.generation = scene.generationBase;
        scene.components.push_back(std::move(placeholder));
        scene.rootIndex.indexedUpTo = scene.components.size();
        return static_cast<ComponentHandle>(scene.components.size() - 1);
    }

    void placeComponent(Scene& scene, ComponentHandle handle, ComponentRecord&& record) {
        const uint32_t generation = scene.components[handle].generation;
        scene.components[handle] = std::move(record);
        scene.components[handle].generation = generation;
        scene.slots.epoch++;
        if (scene.components[handle].parent == INVALID_COMPONENT_HANDLE && isComponentAlive(scene, handle)) {
            indexRoot(scene, handle);
        }
    }

    ChunkHandle allocateChunkSlot(Scene& scene, Chunk&& chunk) {
        ChunkHandle handle;
        if (scene.slots.enabled && !scene.slots.chunks.empty()) {
            handle = scene.slots.chunks.back();
            scene.slots.chunks.pop_back();
            scene.chunks[handle] = std::move(chunk);
        } else {
            handle = static_cast<ChunkHandle>(scene.chunks.size());
            scene.chunks.push_back(std::move(chunk));
        }
        scene.chunks[handle].header.chunkID = handle;
        // A reused row still holds the old occupant's header on the GPU; a new one holds nothing.
        scene.chunks[handle].headerDirty = true;
        return handle;
    }

    void freeChunkSlot(Scene& scene, ChunkHandle handle) {
        if (handle >= scene.chunks.size() || !scene.chunks[handle].alive) return;
        Chunk& chunk = scene.chunks[handle];
        chunk.alive = false;
        chunk.geometryPoolIndex = -1;
        chunk.geometryData.clear();
        chunk.gridIndex = -1;
        chunk.cellIndex = -1;
        chunk.componentHandle = INVALID_COMPONENT_HANDLE;
        chunk.headerDirty = true;
        if (scene.slots.enabled) scene.slots.chunks.push_back(handle);
    }

    ComponentRef refOf(const Scene& scene, ComponentHandle handle) {
        if (!isComponentAlive(scene, handle)) return {};
        return {handle, scene.components[handle].generation};
    }

    ComponentHandle resolve(const Scene& scene, ComponentRef ref) {
        if (!isComponentAlive(scene, ref.handle)) return INVALID_COMPONENT_HANDLE;
        return scene.components[ref.handle].generation == ref.generation ? ref.handle : INVALID_COMPONENT_HANDLE;
    }

    namespace {
        // The live children of `parent`, or the live roots when it is INVALID_COMPONENT_HANDLE.
        template<typename Visit>
        void forEachSibling(const Scene& scene, ComponentHandle parent, Visit visit) {
            if (parent == INVALID_COMPONENT_HANDLE) {
                for (ComponentHandle h : rootComponents(scene)) visit(h);
            } else if (parent < scene.components.size()) {
                for (ComponentHandle h : scene.components[parent].children) {
                    if (isComponentAlive(scene, h)) visit(h);
                }
            }
        }
    }

    ComponentHandle findComponentByLocalId(const Scene& scene, ComponentHandle document, uint32_t id) {
        ComponentHandle found = INVALID_COMPONENT_HANDLE;
        if (id == 0) return found;
        forEachSibling(scene, document, [&](ComponentHandle h) {
            if (found == INVALID_COMPONENT_HANDLE && scene.components[h].localId == id) found = h;
        });
        return found;
    }

    uint32_t nextLocalId(const Scene& scene, ComponentHandle parent) {
        uint32_t highest = 0;
        forEachSibling(scene, parent, [&](ComponentHandle h) { highest = std::max(highest, scene.components[h].localId); });
        return highest + 1;
    }

    void ensureUniqueLocalId(Scene& scene, ComponentHandle handle) {
        if (handle >= scene.components.size()) return;
        ComponentRecord& record = scene.components[handle];
        bool clash = record.localId == 0;
        if (!clash) {
            forEachSibling(scene, record.parent, [&](ComponentHandle h) {
                if (h != handle && scene.components[h].localId == record.localId) clash = true;
            });
        }
        if (clash) scene.components[handle].localId = nextLocalId(scene, scene.components[handle].parent);
    }

    bool chunkHasGeometry(const Scene& scene, ChunkHandle chunk) {
        if (chunk >= scene.chunks.size()) return false;
        const Chunk& c = scene.chunks[chunk];
        if (!c.alive || c.geometryPoolIndex < 0 || size_t(c.geometryPoolIndex) >= scene.geometryPool.size()) return false;
        return !blobEmpty(scene.geometryPool[size_t(c.geometryPoolIndex)]);
    }

    bool isComponentAlive(const Scene& scene, ComponentHandle handle) {
        return handle < scene.components.size() && scene.components[handle].name != DELETED_NAME;
    }

    std::vector<ComponentVoxel> componentVoxels(const Scene& scene, ComponentHandle handle) {
        std::vector<ComponentVoxel> out;
        if (!isComponentAlive(scene, handle)) return out;
        const ComponentRecord& c = scene.components[handle];
        struct Part { ChunkHandle chunk; core::ivec3 offset; };
        std::vector<Part> parts;
        if (c.kind == ComponentKind::Chunk && c.chunkHandle < scene.chunks.size()) {
            parts.push_back({c.chunkHandle, core::ivec3(0)});
        } else if (c.kind == ComponentKind::Grid && c.gridIndex >= 0 && size_t(c.gridIndex) < scene.grids.size()) {
            const SceneGrid& grid = scene.grids[size_t(c.gridIndex)];
            for (size_t lin = 0; lin < grid.cellToChunk.size(); lin++) {
                if (grid.cellToChunk[lin] < 0) continue;
                const ChunkHandle ch = ChunkHandle(grid.cellToChunk[lin]);
                int x = int(lin % size_t(grid.dims.x)), y = int((lin / size_t(grid.dims.x)) % size_t(grid.dims.y));
                int z = int(lin / (size_t(grid.dims.x) * size_t(grid.dims.y)));
                parts.push_back({ch, (grid.originCellCoord + core::ivec3(x, y, z)) * int(scene.chunks[ch].header.resolution)});
            }
        }
        for (const Part& p : parts) {
            const Chunk& chunk = scene.chunks[p.chunk];
            if (chunk.geometryPoolIndex < 0 || size_t(chunk.geometryPoolIndex) >= scene.geometryPool.size()) continue;
            VoxelOccupancy o;
            std::vector<uint8_t> slots;
            if (decodeVoxelSlots(scene.geometryPool[size_t(chunk.geometryPoolIndex)], chunk.header.resolution, 1ull << 26, o, slots) !=
                DecodeResult::Ok)
                continue;
            for (int z = 0; z < o.dims.z; z++)
                for (int y = 0; y < o.dims.y; y++)
                    for (int x = 0; x < o.dims.x; x++) {
                        size_t i = o.index({x, y, z});
                        if (o.cells[i]) out.push_back({p.offset + o.origin + core::ivec3(x, y, z), slots[i]});
                    }
        }
        std::sort(out.begin(), out.end(), [](const ComponentVoxel& a, const ComponentVoxel& b) {
            return std::tie(a.position.x, a.position.y, a.position.z) < std::tie(b.position.x, b.position.y, b.position.z);
        });
        return out;
    }

    uint64_t voxelContentHash(const Scene& scene, ComponentHandle handle) {
        const std::vector<ComponentVoxel> voxels = componentVoxels(scene, handle);
        if (voxels.empty()) return 0;
        uint64_t hash = 1469598103934665603ull;
        auto add = [&hash](int32_t v) {
            for (int i = 0; i < 4; i++) { hash ^= uint8_t(uint32_t(v) >> (8 * i)); hash *= 1099511628211ull; }
        };
        for (const ComponentVoxel& v : voxels) { add(v.position.x); add(v.position.y); add(v.position.z); add(v.slot); }
        return hash;
    }

    bool setComponentRendered(Scene& scene, ComponentHandle handle, bool rendered) {
        if (handle >= scene.components.size()) return false;
        bool changed = false;
        std::vector<ComponentHandle> pending{handle};
        while (!pending.empty()) {
            const ComponentHandle current = pending.back();
            pending.pop_back();
            if (current >= scene.components.size()) continue;
            ComponentRecord& record = scene.components[current];
            if (record.rendered != rendered) {
                record.rendered = rendered;
                changed = true;
            }
            if (record.kind == ComponentKind::Chunk && record.chunkHandle < scene.chunks.size()) {
                std::vector<ChunkHandle>& loose = scene.looseChunks;
                const bool listed = std::find(loose.begin(), loose.end(), record.chunkHandle) != loose.end();
                if (listed != rendered) {
                    if (rendered) loose.push_back(record.chunkHandle);
                    else loose.erase(std::remove(loose.begin(), loose.end(), record.chunkHandle), loose.end());
                    scene.looseChunkCount = static_cast<uint32_t>(loose.size());
                    changed = true;
                }
            } else if (record.kind == ComponentKind::Grid && record.gridIndex >= 0 &&
                       size_t(record.gridIndex) < scene.grids.size()) {
                // A grid's blocks are reached through cellToChunk, not the loose list: the flag is all.
                SceneGrid& grid = scene.grids[size_t(record.gridIndex)];
                if (grid.rendered != rendered) {
                    grid.rendered = rendered;
                    changed = true;
                }
            }
            for (ComponentHandle child : record.children) pending.push_back(child);
        }
        return changed;
    }

    bool isComponentRendered(const Scene& scene, ComponentHandle handle) {
        return handle < scene.components.size() && scene.components[handle].rendered;
    }

    bool hasUnloadedBlocks(const Scene& scene, ComponentHandle handle) {
        if (!isComponentAlive(scene, handle)) return false;
        const ComponentRecord& c = scene.components[handle];
        if (c.kind == ComponentKind::Chunk) return c.chunkHandle >= scene.chunks.size();
        if (c.kind != ComponentKind::Grid || c.gridIndex < 0 || size_t(c.gridIndex) >= scene.grids.size()) return false;
        const std::vector<int32_t>& cells = scene.grids[size_t(c.gridIndex)].cellToChunk;
        return std::find(cells.begin(), cells.end(), CELL_NOT_LOADED) != cells.end();
    }

    std::vector<ComponentHandle> deleteComponent(Scene& scene, ComponentHandle handle) {
        std::vector<ComponentHandle> removed;
        if (!isComponentAlive(scene, handle)) return removed;

        ComponentHandle oldParent = scene.components[handle].parent;
        if (oldParent < scene.components.size()) {
            std::vector<ComponentHandle>& siblings = scene.components[oldParent].children;
            siblings.erase(std::remove(siblings.begin(), siblings.end(), handle), siblings.end());
        }

        // **Every node in the subtree is tombstoned, not just the root.** Every flat scan over
        // scene.components -- saveComposeToDisk's, and the scene editor's many -- filters on the
        // tombstone, so a descendant left with its own name would still be a live component to all
        // of them, pointing at a chunk that has just been killed and at a parent that has disowned
        // it. (Promoted from the scene editor, where this was learned: nothing deleted a parent with
        // children until an asset did, every time it was baked.)
        // Every chunk row the subtree owned, freed below once nothing points at them.
        std::vector<ChunkHandle> deadChunks;
        auto disableSubtree = [&scene, &removed, &deadChunks](ComponentHandle current, auto& self) -> void {
            if (current >= scene.components.size()) return;
            ComponentRecord& record = scene.components[current];
            if (record.kind == ComponentKind::Chunk) {
                ChunkHandle chunkHandle = record.chunkHandle;
                if (chunkHandle < scene.chunks.size()) {
                    scene.chunks[chunkHandle].alive = false;
                    releaseBlob(scene, scene.chunks[chunkHandle].geometryPoolIndex);
                    deadChunks.push_back(chunkHandle);
                }
                std::vector<ChunkHandle>& loose = scene.looseChunks;
                loose.erase(std::remove(loose.begin(), loose.end(), chunkHandle), loose.end());
                scene.looseChunkCount = static_cast<uint32_t>(loose.size());
            } else if (record.kind == ComponentKind::Grid) {
                // A grid owns one chunk per populated cell and none of them are in looseChunks, so
                // the Chunk branch above reaches none of them. Left undone, deleting a grid killed
                // the component and left its blocks on screen.
                //
                // The SceneGrid itself stays in scene.grids, emptied: grid indices are positions in
                // that vector and every chunk carries one, so removing an entry would renumber every
                // grid after it -- the same reason a deleted component keeps its slot.
                if (record.gridIndex >= 0 && size_t(record.gridIndex) < scene.grids.size()) {
                    SceneGrid& grid = scene.grids[size_t(record.gridIndex)];
                    for (int32_t& cell : grid.cellToChunk) {
                        if (cell >= 0 && size_t(cell) < scene.chunks.size()) {
                            scene.chunks[cell].alive = false;
                            releaseBlob(scene, scene.chunks[cell].geometryPoolIndex);
                            deadChunks.push_back(ChunkHandle(cell));
                        }
                        cell = -1;
                    }
                    grid.componentHandle = INVALID_COMPONENT_HANDLE;
                }
            }
            // Copied rather than iterated in place: the recursion below clears the child list it is
            // walking, and the walk has to outlive that.
            std::vector<ComponentHandle> children = record.children;
            for (ComponentHandle child : children) {
                self(child, self);
            }
            ComponentRecord& tombstone = scene.components[current];
            tombstone.children.clear();
            tombstone.name = DELETED_NAME;
            tombstone.parent = INVALID_COMPONENT_HANDLE;
            // Every attachment: whatever any program had attached describes a component that no
            // longer exists.
            clearAttachments(scene, current);
            removed.push_back(current);
        };
        const bool wasRoot = scene.components[handle].parent == INVALID_COMPONENT_HANDLE;
        disableSubtree(handle, disableSubtree);
        if (wasRoot) unindexRoot(scene, handle);

        // Every removed row stops matching the refs made to it, recycled or not.
        for (ComponentHandle h : removed) scene.components[h].generation++;
        scene.slots.epoch++;

        // ---- Recycling ----
        //
        // The rows are emptied and queued for reuse. Emptying is what makes a waiting row cost almost
        // nothing -- its palette, paths and queues go now rather than when it is reused -- and it is
        // also what keeps the dead from leaking into anything that scans rows: the GPU palette, which
        // used to carry every palette ever loaded.
        if (scene.slots.enabled) {
            for (ChunkHandle c : deadChunks) {
                Chunk& chunk = scene.chunks[c];
                chunk.geometryPoolIndex = -1;   // released above; the row must not release it again
                chunk.geometryData.clear();
                chunk.gridIndex = -1;
                chunk.cellIndex = -1;
                chunk.componentHandle = INVALID_COMPONENT_HANDLE;
                chunk.headerDirty = true;       // its GPU row becomes the degenerate header
                scene.slots.chunks.push_back(c);
            }
            for (ComponentHandle h : removed) {
                ComponentRecord dead;
                dead.kind = ComponentKind::Asset;
                dead.chunkHandle = INVALID_CHUNK_HANDLE;
                dead.name = DELETED_NAME;
                dead.generation = scene.components[h].generation;
                scene.components[h] = std::move(dead);
                scene.slots.components.push_back(h);
            }
        }

        scene.deletions++;
        return removed;
    }

    bool setComponentParent(Scene& scene, ComponentHandle child, ComponentHandle newParent) {
        if (child >= scene.components.size()) return false;
        if (child == newParent) return false;

        // Reject cycles: newParent must not be a descendant of child.
        ComponentHandle walker = newParent;
        while (walker != INVALID_COMPONENT_HANDLE && walker < scene.components.size()) {
            if (walker == child) return false;
            walker = scene.components[walker].parent;
        }

        ComponentRecord& comp = scene.components[child];

        // Remove from old parent.
        ComponentHandle oldParent = comp.parent;
        if (oldParent < scene.components.size()) {
            std::vector<ComponentHandle>& siblings = scene.components[oldParent].children;
            siblings.erase(std::remove(siblings.begin(), siblings.end(), child), siblings.end());
        }

        // Attach to new parent. A Chunk/Grid leaf must never acquire children.
        if (newParent != INVALID_COMPONENT_HANDLE) {
            assert(newParent < scene.components.size());
            assert(scene.components[newParent].kind == ComponentKind::Asset);
            scene.components[newParent].children.push_back(child);
            comp.parent = newParent;
        } else {
            comp.parent = INVALID_COMPONENT_HANDLE;
        }
        if (oldParent == INVALID_COMPONENT_HANDLE && newParent != INVALID_COMPONENT_HANDLE) unindexRoot(scene, child);
        if (oldParent != INVALID_COMPONENT_HANDLE && newParent == INVALID_COMPONENT_HANDLE) indexRoot(scene, child);
        // Its id was unique among its old siblings; it may not be among its new ones.
        ensureUniqueLocalId(scene, child);

        // Re-bake the moved subtree.
        core::mat4 world = core::mat4(1.0f);
        ComponentHandle p = comp.parent;
        while (p != INVALID_COMPONENT_HANDLE && p < scene.components.size()) {
            const ComponentRecord& pc = scene.components[p];
            core::mat4 local = glm::translate(core::mat4(1.0f), pc.localPosition)
                             * glm::mat4_cast(pc.localRotation)
                             * glm::scale(core::mat4(1.0f), core::vec3(pc.localScale));
            world = local * world;
            p = pc.parent;
        }
        // The loop above accumulates the *ancestors'* transforms, and rebakeSubtree takes the world
        // matrix of the node it is handed rather than of that node's parent. So the moved
        // component's own local transform has to be applied here -- without it, a reparent silently
        // snaps the component to its new parent's origin and discards a placement the user set
        // deliberately. Every descendant was already correct: rebakeSubtree multiplies in each
        // child's local as it recurses. It was only the root of the moved subtree that lost its own.
        core::mat4 childLocal = glm::translate(core::mat4(1.0f), comp.localPosition)
                              * glm::mat4_cast(comp.localRotation)
                              * glm::scale(core::mat4(1.0f), core::vec3(comp.localScale));
        rebakeSubtree(scene, child, world * childLocal);

        return true;
    }
}
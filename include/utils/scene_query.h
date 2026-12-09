#ifndef PROJECTV_SCENE_QUERY_H
#define PROJECTV_SCENE_QUERY_H

#include <vector>
#include <string>
#include <cstdint>

#include "data_structures/scene.h"

namespace projv::utils {

    // --- Path-based lookup ---

    // Walk parents to build the full path: "bird_A/wing/leftWing"
    std::string getComponentPath(const Scene& scene, ComponentHandle h);

    // Parse a "/"-separated path and walk the tree to find the component.
    // Returns INVALID_COMPONENT_HANDLE if not found.
    ComponentHandle findComponentByPath(const Scene& scene, const std::string& path);

    // Find all components whose local name matches (fast linear scan).
    std::vector<ComponentHandle> findComponentsByName(const Scene& scene,
                                                       const std::string& localName);

    // --- Enumeration ---

    struct ComponentInfo {
        ComponentHandle handle;
        std::string     name;
        std::string     fullPath;
        ComponentKind   kind;
        std::string     sourcePath;
        core::vec3      worldPosition;
        uint32_t        voxelCount;  // 0 for Asset components
    };

    // List all components in tree order (depth-first), with metadata.
    std::vector<ComponentInfo> listComponents(const Scene& scene);

    // --- Per-component queries ---

    uint32_t getComponentVoxelCount(const Scene& scene, ComponentHandle h);

    // --- World transform computation ---

    core::mat4 getComponentWorldMatrix(const Scene& scene, ComponentHandle h);

    core::vec3 getComponentWorldPosition(const Scene& scene, ComponentHandle h);

    core::quat getComponentWorldRotation(const Scene& scene, ComponentHandle h);

    // --- Transform mutation ---
    //
    // All four take effect immediately: they rebake this component's whole subtree (world-space
    // position/rotation/scale of every Chunk/Grid it reaches), no separate "apply" step. Scale is
    // uniform only (v0.0) -- matches ComponentRecord::localScale and the compose.json loader, which
    // rejects a non-uniform scale on a data leaf outright.

    // Set the LOCAL position. Does NOT affect children directly — children
    // keep their local transforms; world transforms of the subtree change.
    void setComponentPosition(Scene& scene, ComponentHandle h, const core::vec3& localPos);

    void setComponentRotation(Scene& scene, ComponentHandle h, const core::quat& localRot);

    void setComponentScale(Scene& scene, ComponentHandle h, float localScale);

// Set position, rotation, and scale in one call (avoids a rebake per field).
    void setComponentTransform(Scene& scene, ComponentHandle h, const core::vec3& localPos,
                                const core::quat& localRot, float localScale);

    // --- Component lifecycle ---

    // Creates a new component. For kind==Chunk, allocates an empty chunk+blob and registers it.
    // For kind==Asset, creates a folder node only. Returns the handle of the new component, or
    // INVALID_COMPONENT_HANDLE on failure. If parent is valid and its kind == Asset, the new
    // component is attached as a child; otherwise it is a root.
    //
    // `resolution` and `voxelScale` describe the voxel grid of a kind==Chunk component, and are
    // ignored for kind==Asset. Neither is defaulted, deliberately: both are fixed for the lifetime of
    // the component, and a wrong default would be baked in silently.
    //
    // Resolution must be a power of FOUR (4, 16, 64, 256, 1024, ...), not merely a power of two --
    // the tree64 depth is derived from it exactly as the shader derives it, so anything else builds a
    // tree the renderer misreads. It also participates in blob identity (DataReference is keyed on
    // path + resolution + voxelScale), and together with voxelScale it fixes the component's
    // untransformed world size as nativeScale = voxelScale * resolution. Changing either after voxels
    // exist is a resample of the whole volume rather than an edit, which is why neither has a setter.
    //
    // Returns INVALID_COMPONENT_HANDLE for a Chunk whose resolution is not a power of four or whose
    // voxelScale is not positive.
    ComponentHandle addComponent(Scene& scene, ComponentKind kind, const std::string& name,
                                  ComponentHandle parent, uint32_t resolution, float voxelScale);

    // True for 4, 16, 64, 256, ... -- exactly the resolutions addComponent accepts. Exposed so a UI
    // can reject a bad entry up front instead of discovering it through a failed creation.
    bool isValidChunkResolution(uint32_t resolution);

    // Deep-copies a component and its entire subtree. For data components the geometry blob is
    // forked (shared until the copy is edited). Returns the handle of the top-level copy, or
    // INVALID_COMPONENT_HANDLE on failure. The copy is a root unless `parent` is given.
    ComponentHandle duplicateComponent(Scene& scene, ComponentHandle source,
                                        ComponentHandle parent = INVALID_COMPONENT_HANDLE);

    // ---- Persistent local ids (see ComponentRecord::localId) ----

    // The component under `document` -- an Asset node, or INVALID_COMPONENT_HANDLE for the scene's
    // roots -- whose localId is `id`, or INVALID_COMPONENT_HANDLE. Dead components are not found.
    ComponentHandle findComponentByLocalId(const Scene& scene, ComponentHandle document, uint32_t id);

    // One more than the largest localId among `parent`'s live children (or the roots).
    uint32_t nextLocalId(const Scene& scene, ComponentHandle parent);

    // Gives `handle` a fresh localId if it has none or shares one with a live sibling. Called by
    // everything that creates or moves a component; exposed for code that builds records by hand.
    void ensureUniqueLocalId(Scene& scene, ComponentHandle handle);

    // Deletes a component and its whole subtree, and returns every handle it removed, leaves first.
    // Returns nothing if `handle` is out of range or already deleted.
    //
    // Every removed row is renamed "__deleted__" (so isComponentAlive is false for it), detached and
    // emptied, and its generation is bumped (so a ComponentRef to it no longer resolves). Its chunks
    // are killed and their geometry released, a grid's cells are emptied (the SceneGrid itself stays,
    // for the same reason a row does: grids are indexed by position), and its attachments are
    // cleared. Scene.deletions is incremented.
    //
    // **The rows are reused** when Scene::slots.enabled (the default): a later addComponent,
    // duplicateComponent or instantiateComposeInto takes the slot, and the chunk rows, back. A bare
    // handle kept past this call can therefore come to name a different component -- keep a
    // ComponentRef for anything held across frames. With recycling off, the rows stay tombstones
    // forever, which is how a program that keeps bare handles stays safe.
    //
    // What it does not do is reach the GPU: the caller re-uploads, as after any other edit.
    std::vector<ComponentHandle> deleteComponent(Scene& scene, ComponentHandle handle);

    // False for a handle out of range or one deleteComponent has removed.
    bool isComponentAlive(const Scene& scene, ComponentHandle handle);

    // Stops drawing a component and everything under it, or draws it again, keeping every voxel
    // readable: hidden is not gone (a resolved result standing in for its parts, gameplay hiding, an
    // editor's isolate). Never done by clearing Chunk::alive or blanking a grid's cells, which every
    // geometry read goes through. True when anything changed; the caller re-uploads, as after an edit.
    bool setComponentRendered(Scene& scene, ComponentHandle handle, bool rendered);
    // The component's own flag (ComponentRecord::rendered); false for a handle out of range.
    bool isComponentRendered(const Scene& scene, ComponentHandle handle);

    // Whether a data component has a block on disk that is not in memory (utils/scene_loading.h):
    // a Chunk with no chunk row, or a grid cell marked CELL_NOT_LOADED. Not its children's.
    bool hasUnloadedBlocks(const Scene& scene, ComponentHandle handle);

    // A hash of a data component's voxels -- each solid voxel's position in the component's voxel
    // space and its palette slot, in position order -- so two machines can tell whether they hold the
    // same, whatever their trees' layout. 0 for a component with none. Decodes every chunk: not cheap.
    uint64_t voxelContentHash(const Scene& scene, ComponentHandle handle);
    // A data component's voxels: position in its voxel space and palette slot, in position order.
    struct ComponentVoxel { core::ivec3 position; uint8_t slot; };
    std::vector<ComponentVoxel> componentVoxels(const Scene& scene, ComponentHandle handle);

    // Whether a chunk has geometry to draw: alive, pooled, and its blob holds a tree. An edit can
    // carve a chunk down to nothing, and a chunk with nothing must be uploaded as empty -- the
    // shader reads a tree from wherever a chunk's range starts, so an empty range would read some
    // other blob's.
    bool chunkHasGeometry(const Scene& scene, ChunkHandle chunk);

    // ---- Holding a component across frames (see ComponentRef) ----

    // A ref to `handle` as it is now; an empty ref if it is not alive.
    ComponentRef refOf(const Scene& scene, ComponentHandle handle);

    // The handle `ref` names, while it still names the component it was made for;
    // INVALID_COMPONENT_HANDLE once that component is deleted, whatever has reused its slot since.
    ComponentHandle resolve(const Scene& scene, ComponentRef ref);
    inline bool isComponentAlive(const Scene& scene, ComponentRef ref) {
        return resolve(scene, ref) != INVALID_COMPONENT_HANDLE;
    }

    // ---- Rows ----

    // The live top-level components, in the order they were created. Cheap: kept by the engine's
    // own create, reparent and delete, and brought up to date with any rows appended to
    // Scene.components directly. Everything that asks for "the roots" reads this rather than
    // scanning every row, which is what made creating a root cost O(every row ever made).
    const std::vector<ComponentHandle>& rootComponents(const Scene& scene);

    // A row for a new component: a freed one when recycling is on and one is waiting, otherwise a new
    // one at the end. The row holds a dead placeholder until placeComponent fills it, so nothing
    // mistakes it for a component in between. For code that builds records by hand; addComponent and
    // the loaders already use it.
    ComponentHandle reserveComponentSlot(Scene& scene);
    // Fills a reserved row. Keeps the row's generation, and indexes it as a root if it has no parent.
    void placeComponent(Scene& scene, ComponentHandle handle, ComponentRecord&& record);

    // A chunk row: a freed one when recycling is on and one is waiting, otherwise a new one. The
    // chunk is moved in, given chunkID = its row, and marked headerDirty so the GPU writes the row.
    ChunkHandle allocateChunkSlot(Scene& scene, Chunk&& chunk);
    // Frees a chunk row for allocateChunkSlot to reuse (when recycling is on): dead, emptied, and
    // headerDirty so its GPU row becomes the degenerate header. The caller releases the chunk's blob
    // and clears any grid cell or list naming the row first. For code that made the row by hand.
    void freeChunkSlot(Scene& scene, ChunkHandle handle);

    // Moves `child` from its current parent to `newParent`. Pass INVALID_COMPONENT_HANDLE to
    // make it a root. Re-bakes the subtree world transforms. `newParent` must not be a descendant
    // of `child` (checked; returns false on cycle).
    bool setComponentParent(Scene& scene, ComponentHandle child, ComponentHandle newParent);
}

#endif
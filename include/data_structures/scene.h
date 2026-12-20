#ifndef PROJV_SCENE_H
#define PROJV_SCENE_H
#include <vector>
#include <string>
#include <memory>
#include <mutex>
#include <map>
#include <unordered_map>
#include <any>
#include <atomic>
#include <algorithm>
#include <cmath>
#include <stdint.h>

#include "core/math.h"
#include "data_structures/voxel.h"
#include "utils/tile_table.h"

namespace projv{

    constexpr uint32_t MAX_MATERIALS_PER_COMPONENT = 256u;   // the slot space: a material byte's values
    constexpr uint8_t  INVALID_MATERIAL = 255u;
    // The entries a palette may hold: slots 0..254. Slot 255 is INVALID_MATERIAL ("no slot": an edit
    // that names none, a name or colour not found), so a 256th entry is one nothing can tell apart
    // from none -- a voxel on it is cut into a piece without its material, say.
    constexpr uint32_t MAX_PALETTE_ENTRIES = MAX_MATERIALS_PER_COMPONENT - 1;

    // One palette entry: four words of properties plus an editor-facing name.
    //
    // The four words are exactly one RGBA32U texel, which is why the entry is this size and not some
    // other size. The palette texture used to pack four entries per texel and the shader fetched a
    // texel and selected one of its four components; at one entry per texel the SAME single
    // texelFetch returns all four words, so three extra properties cost no bandwidth and no extra
    // fetch. Going wider would cost a second fetch, which is the real budget here -- not memory. A
    // full 254-entry palette is 4 KB, against data textures measured in gigabytes.
    //
    // ---- The zero rule ----
    //
    // Words 1-3 are defined so that ALL ZEROES IS TODAY'S BEHAVIOUR: an opaque, non-emissive,
    // fully-rough dielectric shaded exactly as the colour-only pipeline shaded it. That is what
    // makes this change additive rather than a migration -- every compose.json already on disk
    // parses into palettes whose new words are zero, and renders identically.
    //
    // It is also why two of the fields are stored inverted from how you would name them out loud.
    // `glossiness` rather than roughness, because 0 has to mean "fully rough"; `transparency`
    // rather than opacity, because 0 has to mean "opaque". Storing roughness/opacity would make a
    // zero-filled legacy palette read as a scene of mirrors seen through glass.
    struct Material {
        // word0: albedo, R10G10B10 in bits 20-29 / 10-19 / 0-9. Bit-identical to the field this
        // struct has always had, so nothing that reads or writes a colour changes.
        uint32_t packedColor = 0;
        // word1: emission colour, same R10G10B10 layout. The intensity is separate (see below)
        // because a 10-bit channel cannot hold an emitter brighter than the sky.
        uint32_t packedEmission = 0;
        // word2: glossiness | metallic | transparency | ior, one byte each, high byte first.
        uint32_t packedSurface = 0;
        // word3: emissiveStrength | transmission | flags | reserved, one byte each, high byte first.
        uint32_t packedExtra = 0;
        std::string name;
        // The physics material this entry's voxels are made of: a name in the project's physics
        // material library (runtime/physics.h), saved as "physics" in compose.json. Empty: none,
        // so the voxels collide with their body's own values. Not part of the four GPU words --
        // the renderer never sees it -- so entries that look alike can still differ here, and
        // entries that differ in look can share one material and merge as one in collision.
        std::string physics;
    };

    // ---- Field accessors -------------------------------------------------------------------
    //
    // Free functions rather than members so Material stays a trivially-copyable POD-plus-string:
    // it is snapshotted wholesale by the editor's undo history and memcpy'd into the palette
    // texture, and both want it to stay dumb.

    inline uint32_t packRGB10(float r, float g, float b) {
        uint32_t red   = uint32_t(std::lround(std::clamp(r, 0.0f, 1.0f) * 1023.0f));
        uint32_t green = uint32_t(std::lround(std::clamp(g, 0.0f, 1.0f) * 1023.0f));
        uint32_t blue  = uint32_t(std::lround(std::clamp(b, 0.0f, 1.0f) * 1023.0f));
        return (red << 20) | (green << 10) | blue;
    }
    inline void unpackRGB10(uint32_t packed, float& r, float& g, float& b) {
        r = float((packed >> 20) & 0x3FFu) / 1023.0f;
        g = float((packed >> 10) & 0x3FFu) / 1023.0f;
        b = float((packed >>  0) & 0x3FFu) / 1023.0f;
    }

    inline uint32_t packByteField(float unitValue) {
        return uint32_t(std::lround(std::clamp(unitValue, 0.0f, 1.0f) * 255.0f));
    }

    // IOR occupies one byte as `1 + raw/128`, so raw 0 is 1.0 -- no refraction, which is what a
    // legacy palette must mean -- and the byte spans 1.0 to 2.99 in steps of 1/128. That covers
    // water (1.33), glass (1.5) and diamond (2.42) with room to spare, at a precision far finer
    // than anyone can see.
    inline uint32_t packIOR(float ior)   { return uint32_t(std::clamp(std::lround((ior - 1.0f) * 128.0f), 0L, 255L)); }
    inline float    unpackIOR(uint32_t raw) { return 1.0f + float(raw) / 128.0f; }

    // Emissive strength is exponential, not linear: an emitter is useful anywhere from "barely
    // glowing" to "brighter than the sun", and 256 linear steps across that range would put every
    // usable dim value in the first step. raw 0 is exactly zero (not emissive -- the zero rule
    // again), and 1..255 covers 2^-7.9 to 2^7.9, roughly 0.004 to 245, with raw 128 sitting at 1.0.
    inline float unpackEmissiveStrength(uint32_t raw) {
        return raw == 0u ? 0.0f : std::exp2(float(raw) / 16.0f - 8.0f);
    }
    inline uint32_t packEmissiveStrength(float strength) {
        if (strength <= 0.0f) return 0u;
        long raw = std::lround((std::log2(strength) + 8.0f) * 16.0f);
        return uint32_t(std::clamp(raw, 1L, 255L));
    }

    // word2 / word3 are byte lanes; these name them so no call site open-codes a shift.
    inline uint32_t packSurfaceWord(float glossiness, float metallic, float transparency, float ior) {
        return (packByteField(glossiness)  << 24) | (packByteField(metallic) << 16) |
               (packByteField(transparency) << 8) |  packIOR(ior);
    }
    inline uint32_t packExtraWord(float emissiveStrength, float transmission, uint32_t flags) {
        return (packEmissiveStrength(emissiveStrength) << 24) |
               (packByteField(transmission) << 16) | ((flags & 0xFFu) << 8);
    }
    inline float materialGlossiness(const Material& m)   { return float((m.packedSurface >> 24) & 0xFFu) / 255.0f; }
    inline float materialMetallic(const Material& m)     { return float((m.packedSurface >> 16) & 0xFFu) / 255.0f; }
    inline float materialTransparency(const Material& m) { return float((m.packedSurface >>  8) & 0xFFu) / 255.0f; }
    inline float materialIOR(const Material& m)          { return unpackIOR(m.packedSurface & 0xFFu); }
    inline float materialEmissiveStrength(const Material& m) { return unpackEmissiveStrength((m.packedExtra >> 24) & 0xFFu); }

    // The colour an emitter actually emits.
    //
    // Emission has to be storable INDEPENDENTLY of albedo -- the whole point is surfaces whose lit
    // appearance is unrelated to their unlit one, and `albedo * strength` cannot express the one that
    // matters most: a black voxel that glows. Multiplying by a zero albedo gives zero, so lava on
    // dark rock, an LED panel or a screen would have to be painted white to emit at all.
    //
    // But independent storage makes black the default emission colour, and black times any strength
    // is still nothing -- so raising Strength on a fresh material would do visibly nothing until a
    // colour was picked separately. Emitting black is meaningless (strength 0 is how you mean that),
    // which makes zero a free sentinel: it means "emit in the albedo's colour", which is what a
    // glowing version of a surface almost always wants. No flag bit and no extra state -- an entry
    // that has never had an emission colour set behaves the intuitive way, and one that has is
    // independent.
    inline uint32_t materialEffectiveEmissionColor(const Material& m) {
        return m.packedEmission != 0u ? m.packedEmission : m.packedColor;
    }
    inline float materialTransmission(const Material& m) { return float((m.packedExtra >> 16) & 0xFFu) / 255.0f; }
    inline uint32_t materialFlags(const Material& m)     { return (m.packedExtra >> 8) & 0xFFu; }

    // ---- The flags byte, allocated ---------------------------------------------------------
    //
    // `packedExtra`'s flags lane is eight bits that were zero in every palette on disk, which is the
    // property that makes animation opt-in with nothing to migrate: an existing scene means "not
    // animated" without anyone deciding that it does.
    //
    //   bit 0     MATERIAL_FLAG_ANIMATED  -- voxels of this material move
    //   bits 1-4  motion set index, 0..15 -- WHICH field moves them, and with what parameters
    //   bits 5-7  reserved
    //
    // The motion set is an index into a small table rather than parameters stored per material, and
    // that indirection is the difference between a mechanism and a menu: grass sway, leaf flutter, a
    // rising flame and a water surface are one traversal and four table rows, not four code paths.
    // The table is engine-owned and uploaded as a uniform array (see AnimationState in
    // utils/animation.h) -- material data selects a row, it does not carry one.
    //
    // Note what does NOT appear here: any bit meaning "this is scaffolding" or "this is fire". The
    // envelope is a separate structure now rather than voxels tagged in the palette, and fire is a
    // motion set whose kind is advection. Both were flag bits in the prototype and both stopped
    // being needed, which is why three bits are spare rather than none.
    constexpr uint32_t MATERIAL_FLAG_ANIMATED   = 1u << 0;
    constexpr uint32_t MATERIAL_MOTION_SET_SHIFT = 1u;
    constexpr uint32_t MATERIAL_MOTION_SET_MASK  = 0xFu;
    constexpr uint32_t MAX_MOTION_SETS = 16;

    inline bool     materialIsAnimated(const Material& m) { return (materialFlags(m) & MATERIAL_FLAG_ANIMATED) != 0u; }
    inline uint32_t materialMotionSet(const Material& m)  { return (materialFlags(m) >> MATERIAL_MOTION_SET_SHIFT) & MATERIAL_MOTION_SET_MASK; }
    // The flags byte for an animated material. Compose with the other lanes through packExtraWord,
    // or write the lane in place -- see setMaterialAnimation below for why in-place matters.
    inline uint32_t packAnimationFlags(bool animated, uint32_t motionSet) {
        return (animated ? MATERIAL_FLAG_ANIMATED : 0u) |
               ((motionSet & MATERIAL_MOTION_SET_MASK) << MATERIAL_MOTION_SET_SHIFT);
    }
    // Read-modify-write of the flags LANE only.
    //
    // Deliberately not `packExtraWord(...)`: that builds a whole word and would zero this material's
    // emissive strength, its transmission and the reserved byte along with them. The reserved byte is
    // spoken for -- an advection chain walks materials by it -- so a whole-word write here is a
    // silent way to break a flame while setting a flag on a leaf.
    inline void setMaterialAnimation(Material& m, bool animated, uint32_t motionSet) {
        uint32_t flags = packAnimationFlags(animated, motionSet);
        m.packedExtra = (m.packedExtra & ~(0xFFu << 8)) | ((flags & 0xFFu) << 8);
    }

    // Stable slot handle for a chunk. A chunk keeps its handle for its whole life, and the handle IS
    // its row in the GPU header texture and its index into Scene.chunks. Grids and the loose list
    // reference chunks by handle so add/remove never has to rebase anything. See Scene below.
    using ChunkHandle = uint32_t;

    // Stable handle for a compose component (one `data` leaf instance from a compose.json -- see
    // ComposeComponent in compose.h). A component becomes exactly one of: a single loose Chunk, or a
    // whole SceneGrid (when its .data file has more than one block).
    using ComponentHandle = uint32_t;
    static constexpr ComponentHandle INVALID_COMPONENT_HANDLE = 0xFFFFFFFFu;
    static constexpr ChunkHandle INVALID_CHUNK_HANDLE = 0xFFFFFFFFu;

    enum class ComponentKind { Chunk, Grid, Asset };

    // ---- Attachments ------------------------------------------------------------------------
    //
    // Data a *program* attaches to scene components and saves with them, which the engine stores,
    // copies and writes back but never interprets. The test for which side of that line a field
    // falls on: if engine code would ever branch on it, it is engine data and belongs on
    // ComponentRecord instead. The scene editor's boolean ops are the first attachment
    // ("projv.editor.csg") -- they used to be a field here, which put editor semantics in a format
    // no other program acts on.
    //
    // Read and written through utils/attachments.h, never directly. It is here rather than there so
    // that Scene can hold it without this header pulling in a JSON library.
    enum class AttachmentScope {
        Component,   // The entry for one component in its folder's compose.json.
        Document     // A folder's own compose.json: keyed by the Asset node that stands for the
                     // folder, or INVALID_COMPONENT_HANDLE for the top-level folder, which has none.
    };

    // What duplicating a component does to an attachment. Declared by the attachment's type; an
    // attachment nobody in this process has a type for is copied, because copying data whose
    // meaning is unknown is the choice that cannot lose it.
    enum class OnDuplicate { Copy, Drop };

    // Every attachment under one key.
    struct AttachmentTable {
        // Values that have been asked for as their type, keyed by handle. std::any rather than a
        // virtual clone hierarchy, so the table -- and with it Scene -- copies with no help.
        std::unordered_map<ComponentHandle, std::any> typed;
        // Values as they came off disk: JSON text, "v" included. Held this way until something asks
        // for the key as a type, and written back unchanged if nothing ever does -- which is what
        // lets a program open and save an asset without erasing another program's data.
        std::unordered_map<ComponentHandle, std::string> raw;
        // Set the first time the key is used as a type: how a typed value goes back to JSON text.
        std::string (*encode)(const std::any&) = nullptr;
        OnDuplicate onDuplicate = OnDuplicate::Copy;
        // Whether every entry in `raw` has already been offered to the type. Entries the type
        // refuses stay raw, so they are still written back, and are not offered again.
        bool rawDecoded = false;
    };

    struct AttachmentStore {
        // Decoding on first typed access is a cache fill, so a read through a const Scene may do it.
        // Main thread only, like the rest of the component tree.
        //
        // An ordered map, so every save writes keys in the same order.
        mutable std::map<std::string, AttachmentTable> tables;
    };

    // One queued edit. Continuous component-space coords (not Z-order). P1: append via
    // queueVoxelAdd/queueVoxelRemove, drained by updateScene.
    struct PendingVoxelOp {
        bool         isAdd;
        core::ivec3  position;
        uint32_t     packedColor;
        // An add that names a palette slot stores it as it is, and packedColor is ignored: the
        // caller has set the palette up (voxels copied with their entries, as fracture does).
        // INVALID_MATERIAL: the colour is interned, as usual.
        uint8_t      slot = INVALID_MATERIAL;
    };

    // Per-component edit queue. P1: drained by updateScene; cleared after drain.
    struct ComponentEditQueue {
        std::vector<PendingVoxelOp> ops;
    };

    // Reference to the .data file backing a component. One entry per unique
    // (path, resolution, voxelScale). P1: allocated lazily by updateScene on first edit.
    struct DataReference {
        std::string sourceDataPath;
        uint32_t    resolution;
        float       voxelScale;
    };

    // One entry per loaded component, in Scene.components, indexed by ComponentHandle. Populated by
    // loadComposeFromDisk at the same two sites that create a loose Chunk or push a SceneGrid.
    struct ComponentRecord {
        ComponentKind kind;
        // Valid when kind == ComponentKind::Chunk, unless its block is not loaded
        // (utils/scene_loading.h): then INVALID_CHUNK_HANDLE.
        ChunkHandle   chunkHandle = 0;
        int32_t       gridIndex = -1;   // valid when kind == ComponentKind::Grid
        std::string   sourcePath;       // provenance/debugging, mirrors GeometryBlob::sourceDataPath

        // True when this Asset node is a *reference* to the folder at `sourcePath` rather than
        // geometry this document owns. It is expanded in memory either way -- the renderer has to
        // see it -- so the flag matters at exactly one moment: saveComposeToDisk writes a linked node
        // as a bare `type: asset` entry pointing at `sourcePath`, and does not descend into it.
        //
        // Without it a link survives until the first save and then quietly becomes a copy, which is
        // the worst of the three behaviours: the user asked for propagation, still believes they have
        // it, and no longer do.
        //
        // Only meaningful for kind == Asset. A Chunk's equivalent question is Chunk::mutability.
        bool          externalSource = false;

        // P1 additions: per-component edit queue and lazily-assigned data reference.
        ComponentEditQueue editQueue;
        int32_t            dataRefID = -1;   // index into Scene.dataReferences; -1 = unassigned

        // P6: Identity
        std::string name;                    // local name (from compose.json or auto-generated)

        // **Persistent identity, local to the folder.** Unique among this component's siblings --
        // the entries of one compose.json -- and saved with it as the entry's "id", so it survives
        // a reload, a rename and a reorder, none of which a ComponentHandle does: handles are
        // positions in Scene.components for one load. 0 means "not assigned yet"; loading,
        // addComponent, duplicateComponent and setComponentParent all assign one.
        //
        // Local rather than global because one folder can be loaded more than once (two houses,
        // two copies of a prefab): its ids are the same in every copy, and each copy resolves them
        // against its own node -- utils::findComponentByLocalId(scene, node, id). This is what an
        // entity file (runtime/entities.h) links by.
        uint32_t localId = 0;

        // P6: Hierarchy (Chunk, Grid, Asset -- all three participate)
        ComponentHandle parent = INVALID_COMPONENT_HANDLE;
        std::vector<ComponentHandle> children;   // populated for Asset; empty for Chunk/Grid

        // P6: Local transform (relative to parent; all three use this)
        core::vec3 localPosition = core::vec3(0.0f);
        core::quat localRotation = core::quat(1.0f, 0.0f, 0.0f, 0.0f);
        float      localScale = 1.0f;            // uniform only (v0.0)

        // Per-component material palette: each component owns its own palette of
        // up to MAX_MATERIALS_PER_COMPONENT entries. Chunks/blobs of this component
        // reference local slots through their materialIDs texture; the GPU header's
        // paletteOffset + the local slot = global palette index.
        std::vector<Material> materialPalette;
        uint32_t paletteVersion = 0;
        // Bumped each time this row is freed. A ComponentRef carries the value it was made with, so
        // a holder can tell its component from whatever later reuses the slot. See ComponentRef.
        uint32_t generation = 0;

        // Whether the renderer draws this component's voxels (utils::setComponentRendered). Hidden is
        // not gone: the voxels stay readable to picking-by-component, bounds, physics and every edit.
        // What draws follows it -- a Chunk's membership of Scene::looseChunks, a Grid's
        // SceneGrid::rendered -- and the paths that re-list a chunk (a block streaming in, a chunk
        // becoming a grid) read it, so hiding outlives them. Not saved.
        //
        // Last, and new fields go after it: programs fill a ComponentRecord by position
        // (examples/00-hello-voxel), and a field put in the middle shifts what they set.
        bool rendered = true;
    };

    // A component named so that it can be told apart from a later occupant of its slot.
    //
    // A ComponentHandle is a row index, and rows are reused once freed (Scene::slots). Within one
    // call or one frame a bare handle is fine -- nothing frees a row under you -- but anything that
    // keeps a component across frames (an entity's link, a selection, an undo step) keeps one of
    // these: utils::resolve answers INVALID_COMPONENT_HANDLE once the component it named is gone,
    // rather than the handle of whatever took the slot.
    struct ComponentRef {
        ComponentHandle handle = INVALID_COMPONENT_HANDLE;
        uint32_t generation = 0;
        bool operator==(const ComponentRef&) const = default;
    };

    // Governs what happens when a `data` component's voxel data is modified and persisted.
    // (Runtime home; ComposeComponent in compose.h references it.) See docs/reference/formats/compose-json.md.
    enum class Mutability {
        Locked, // Never written back; instances of the same source share one buffer.
        Direct, // Edits are written in place to the source .data; same-policy instances still share.
        Copy    // Edits are written to a new .data (copy-on-write); original untouched.
    };

    struct ChunkHeader { // Designed to be user interfacable on CPU. Stored in disk. Only the necessary information for loading the chunk.
        uint32_t chunkID;
        core::vec3 position;
        float scale;
        float voxelScale;
        uint32_t resolution;
        core::quat rotation = core::quat(1.0f, 0.0f, 0.0f, 0.0f); // World rotation (w,x,y,z), identity by default.
    };

    #pragma pack(push, 1)
    struct GPUChunkHeader {
        uint32_t chunkID;
        float positionX;
        float positionY;
        float positionZ;
        float scale;
        uint32_t resolution;
        uint32_t geometryStartIndex;
        uint32_t geometryEndIndex;
        uint32_t materialIDStartIndex;      // the voxel pool texel its material bytes start at
        // Where the chunk's tile table's leaves start (utils/tile_table.h), a texel index into the
        // tree64 texture: geometryStartIndex is the table's masks and starts, this its leaves. These
        // two words were materialIDEndIndex and dataRefID, which no shader read.
        uint32_t leafStartIndex;
        uint32_t envelopeLeafStartIndex;   // the envelope's tile table's leaves; unused without one
        uint32_t paletteOffset; // replaced padding[1]: per-blob offset into global palette
        float rotationX;
        float rotationY;
        float rotationZ;
        float rotationW;
        // Levels dropped below `resolution` this specific chunk instance's ray traversal should cap
        // itself at, on top of whatever the ray-distance-based cutoff already allows (see
        // pjvComputeTargetLOD/pjvMarchRayThroughTree64_DDA in pjv_scene.sc). Free/per-frame-safe: no
        // GPU data movement, just a shader-side "stop descending here" clamp. Computed in makeHeader
        // from Chunk::requestedLOD vs. the blob's actual uploadedLOD -- see the comment there.
        uint32_t traversalLOD;
        // ---- The animation envelope, in the three words the 5th texel already had spare ---------
        //
        // The 5th texel came into existence for traversalLOD alone, and its other three slots were
        // claimed rather than left implicitly wasted. This is what they are for.
        //
        // `envelopeNodeCount == 0` is the test for "this chunk has no envelope", and it is the field
        // that carries the answer rather than the start index because offset 0 is a perfectly valid
        // place for the first blob's range to live.
        uint32_t envelopeStartIndex;        // the voxel pool texel its table starts at
        uint32_t envelopeNodeCount;         // the envelope table's texels before its leaves; 0 = no envelope
        uint32_t envelopeMotionStartIndex;  // the voxel pool texel its motion bytes start at
        // ---- The 6th texel: where the voxels are -------------------------------------------------
        //
        // The chunk's content box, in its uploaded tree's own voxel units (0..resolution), min
        // inclusive, max exclusive, 16 bits each. A ray that misses it cannot hit anything in the
        // chunk, and the traversal skips the march -- which is most of what a scene costs: a crate's
        // chunk is a 4 m cube around 1 m of voxels, a floor cell an 8 m cube around 1 m of floor, and
        // a ray crossing such a cube used to pay a whole march to find it empty.
        //
        // contentFlags bit 0 says the box is there; without it (an empty chunk, a resolution past
        // 16 bits) the whole cube is the box, as before.
        uint32_t contentMinXY;              // x | y << 16
        uint32_t contentMinZMaxX;           // min z | max x << 16
        uint32_t contentMaxYZ;              // max y | max z << 16
        uint32_t contentFlags;
    };
    // RGBA32U texels per header in the header texture; pjv_scene.sc's PJV_HEADER_TEXELS.
    constexpr uint32_t GPU_HEADER_TEXELS = sizeof(GPUChunkHeader) / 16;
    static_assert(sizeof(GPUChunkHeader) % 16 == 0, "a header is whole RGBA32U texels");
    // Headers in one row of the header texture: a power of two, so the shader finds a header's texel with a
    // shift and a mask rather than an integer divide (pjv_scene.sc's PJV_HEADERS_PER_ROW_SHIFT). 2048 rows of
    // six texels is 12288 texels wide, within the 16384 every D3D11 and Vulkan GPU supports.
    constexpr uint32_t GPU_HEADERS_PER_ROW = 2048;
    // Width in texels of the cell map and the loose list: a power of two for the same reason
    // (pjv_scene.sc's PJV_TABLE_ROW_SHIFT). They grow in rows.
    constexpr uint32_t GPU_TABLE_ROW_TEXELS = 4096;
    #pragma pack(pop)
    
    struct Chunk { // Only exists during runtime. Contains all of the header data and our geometry and color data, along with any extra runtime data not used in rendering.
        ChunkHeader header;
        std::vector<uint32_t> geometryData;
        // Levels dropped below this chunk's own native resolution (header.resolution), last
        // requested via requestChunkLOD. Drives this instance's GPU traversal cap (see makeHeader's
        // traversalLOD computation) independent of what's actually uploaded for a shared blob.
        //
        // This is a **VRAM** lever, not a rendering performance one: a coarser LOD means fewer nodes
        // resident, which is what it exists to control. Do not reach for it to fix a frame-time
        // problem -- it has very little effect on render cost. The same warning, at length and with
        // what to look at instead, is at the top of the PjvRayQuery struct in shaders/include/pjv_scene.sc.
        uint32_t requestedLOD = 0;
        // A coarse block (utils::SceneBlocks, docs/plans/scene-optimization.md D4, D5): the levels below
        // full detail it was loaded at, each 4x coarser per axis; its header.resolution is already the
        // coarse one. Such a chunk is for drawing only, listed in Scene::coarseChunks or
        // SceneGrid::coarseCells and nowhere else, so physics, edits, picking and saving see its block
        // as not loaded. 0 for every other chunk.
        uint8_t loadLod = 0;
        // Instancing: when >= 0, this chunk's geometry lives once in Scene.geometryPool[idx]
        // (shared across every instance of the same .data block) and geometryData above is left
        // empty. -1 = unpooled (interned into the pool by internChunkGeometry before any GPU work;
        // see internChunkGeometry in scene.h).
        int32_t geometryPoolIndex = -1;
        // Persistence policy for this instance (from its compose.json component). Drives whether an
        // edit is written back (Direct), copied off (Copy), or in-memory only (Locked).
        Mutability mutability = Mutability::Locked;
        // Slot liveness. Dead slots get a degenerate GPU header row (scale <= 0) that the shader
        // skips. Loaders create chunks alive.
        bool alive = true;
        // P6: true when the chunk's header (position/rotation) changed since the last GPU
        // sync. Set by rebakeSubtree, cleared by flushSceneUpdates → updateDirtyHeaders.
        bool headerDirty = false;
        // Residency key: which grid + cell this chunk fills, or -1/-1 when it is a loose
        // (transform-placed) leaf. Gives O(1) chunk->cell so eviction can clear the right
        // SceneGrid.cellToChunk slot without scanning. gridIndex indexes Scene.grids.
        int32_t gridIndex = -1;
        int32_t cellIndex = -1;
        // Which compose component this chunk came from. Only meaningful when loose (gridIndex == -1)
        // -- a grid-resident chunk's component is SceneGrid::componentHandle instead (one component
        // owns every cell of its grid).
        ComponentHandle componentHandle = INVALID_COMPONENT_HANDLE;
        // World-space edge length this chunk would have if its owning component's whole ancestor
        // chain had localScale == 1.0 everywhere (i.e. voxelScale * resolution, transform-independent).
        // Set once at load and never touched again; scene_query's rebakeSubtree multiplies it by the
        // scale extracted from the current world transform to get header.scale on every edit, rather
        // than trying to recover a scale factor from header.scale after the fact (there is nothing to
        // recover it relative to once a transform edit has already overwritten it).
        float nativeScale = 0.0f;
    };

    // A process-wide counter for GeometryBlob::contentStamp: every value is handed out once, so a
    // stamp names one particular content, whichever pool slot holds it and however often slots are
    // reused.
    inline std::atomic<uint64_t> blobContentStampCounter{0};
    inline uint64_t nextBlobContentStamp() { return ++blobContentStampCounter; }
    // The newest stamp handed out: when it has not moved, no blob's voxels have changed anywhere.
    inline uint64_t latestBlobContentStamp() { return blobContentStampCounter.load(); }

    // Bumped whenever a block is loaded or unloaded (utils/scene_loading.h). A block can come and go
    // without any blob's content changing -- it shares a blob that stays -- so this is what tells
    // physics to look at which chunks its bodies are built from.
    inline std::atomic<uint64_t> blockResidencyCounter{0};

    // One unique geometry blob shared across chunk instances. See Scene.geometryPool.
    struct GeometryBlob {
        // ---- The voxels -----------------------------------------------------------------------------
        //
        // **Read and written through utils/blob_voxels.h, never directly.** Two forms: the tile table
        // (utils/tile_table.h) -- what the GPU marches, what edits change in place and what physics
        // reads -- and the tree64 with its material bytes, the form a v1 .data stores and the brick-map
        // authoring path builds. `voxelForm` is the one held; the other is derived from it on demand and
        // is current while `derivedStamp == contentStamp`. Tiles derived from a tree replace it (the
        // form becomes Tiles), so a blob holds its voxels once. Material bytes name slots in the owning
        // component's palette, in either form. The tile table is shared, copy-on-write: a copy of the
        // blob, or a physics shape made of it (shareBlobTiles), holds the same table until one of them
        // is edited. Null is empty.
        enum class VoxelForm : uint8_t { Tree, Tiles };
        mutable VoxelForm voxelForm = VoxelForm::Tree;
        mutable std::vector<uint32_t> treeNodes;
        mutable std::vector<uint8_t>  treeMaterials;
        mutable std::shared_ptr<utils::TileTable> tiles;
        mutable uint64_t              derivedStamp = 0;
        // The animation envelope, and the motion set per set cell. Adjacent and optional: empty is
        // what every blob loaded from a v2 .data carries, and what almost every blob will always
        // carry. See DataBlock in compose.h for what they are and why the envelope is a SEPARATE
        // tree at a quarter resolution rather than voxels dilated into the geometry.
        //
        // The short version, because it is the invariant the whole design rests on: the geometry keeps
        // meaning the REST POSE. Nothing in here changes what an animation-blind renderer, the fold,
        // picking or the voxelizer see.
        std::vector<uint32_t> envelope;
        std::vector<uint8_t>  envelopeMotion;
        // A brick map an authoring path built the geometry from, kept for it. Edits do not use it: they
        // change the tile table in place (applyEditsToChunk).
        std::unique_ptr<VoxelBrickMap> brickMap;

        GeometryBlob() = default;
        GeometryBlob(GeometryBlob&&) = default;
        GeometryBlob& operator=(GeometryBlob&&) = default;
        GeometryBlob(const GeometryBlob& rhs);
        GeometryBlob& operator=(const GeometryBlob& rhs);
        // Provenance for persistence: the .data file and block this geometry came from. Deduped with
        // the blob (few per scene), so it stays off the per-chunk struct. A copy-on-write fork inherits
        // these, then repoints sourceDataPath at its new file once persisted.
        std::string sourceDataPath;
        core::ivec3 sourceBlockCoord = core::ivec3(0);
        // False on a fresh copy-on-write fork: sourceDataPath still points at the inherited *original*
        // source (read-only for us). The first Copy persist writes a new file, repoints sourceDataPath,
        // and sets this true; subsequent Copy persists then write in place to that owned file.
        bool ownsSourceFile = true;
        // Number of live chunks referencing this blob. Incremented when a chunk is bound to the blob,
        // decremented on chunk removal / COW fork-away. At 0 the blob's GPU range is freed and its pool
        // slot is recycled via Scene.blobFreeList. Bounds pool growth over a long dynamic session.
        uint32_t refCount = 0;

        // The box the voxels actually occupy, in chunk voxel coordinates, inclusive --
        // as distinct from the chunk's whole cube. Cached here by utils::blobContentBounds, which
        // fills it on first use; **every write that replaces the voxels clears contentBoundsValid**
        // (internChunkGeometry, replaceChunkGeometry and the edit path do). The loose-chunk BVH's
        // leaves are built from it, so a stale box would cull geometry that is really there.
        mutable core::ivec3 contentMin{0};
        mutable core::ivec3 contentMax{-1};
        mutable bool contentBoundsValid = false;
        // Names this blob's voxel content: equal stamps, equal voxels. A new blob gets a fresh
        // one, a copy keeps its source's (same voxels), and every write that replaces the voxels in
        // place takes a fresh one -- through markBlobContentChanged, which also clears
        // contentBoundsValid, so the two cannot drift apart. What caches derived from the voxels
        // (physics collision shapes) are keyed by. Local to this process: never persist or send it.
        uint64_t contentStamp = nextBlobContentStamp();
        // P5: true when the blob's GPU content is stale (newly forked, interned, or content changed).
        // Cleared by flushSceneUpdates after the incremental upload.
        bool dirty = false;
        // Storage LOD: how many levels to drop when uploading this blob to the GPU. The CPU
        // arrays above always stay full resolution -- only the GPU copy is coarsened, at upload
        // time, by downsampleTileTable. Each step is 4x coarser per axis (see clampRenderLOD in
        // voxel.h). This is the VRAM knob: distant geometry can be resident at a fraction of the
        // cost without any of it leaving CPU memory, so editing, persistence and the brick map are
        // all untouched by it. Set via setBlobRenderLOD below.
        uint32_t renderLOD = 0;
        // Its voxels are edited on the GPU (graphics/gpu_edit.h; docs/plans/gpu-compute.md, E2): what the GPU holds
        // is ahead of the CPU's table, anywhere in the cube. So what is derived from the CPU's table for drawing
        // covers the cube (the loose BVH's box), and the upload is never coarsened or sealed (the GPU's encoder
        // writes the pool range as it is).
        bool gpuEdited = false;
        // While GPU-edited and a program reads the ray scene: the bottom level the GPU writes its boxes for (a
        // gpu::RayBoxes id, a box a 16^3 block), which the ray scene names in place of one built from the CPU's
        // table; -1 when none. Set by its GpuEditable each frame.
        int32_t gpuEditRayBoxes = -1;
        // While GPU-edited: the CPU's edits to it (updateScene's, in order), not applied to the CPU's table -- which
        // the GPU's write-back would undo -- but handed to its GpuEditable, which applies them on the GPU at its next
        // frame end and writes them back with the rest.
        std::vector<utils::TileEdit> gpuPendingEdits;
    };
    
    // A grid cell whose block is on disk but not in memory (utils/scene_loading.h). Every reader
    // treats it as an empty cell (< 0); edits refuse it, since what is there has not been read.
    constexpr int32_t CELL_NOT_LOADED = -2;

    // A uniform grid of equal, grid-aligned chunks (one .data grid volume). Enables a
    // top-level DDA over cells instead of brute-forcing every chunk. See docs/reference/formats/compose-json.md.
    struct SceneGrid {
        core::vec3 origin;                  // World position of the grid's local (0,0,0) corner.
        float cellSize;                     // World size of one cell (one block).
        core::ivec3 dims;                   // Per-axis cell count.
        core::quat rotation;                // World rotation of the grid.
        std::vector<int32_t> cellToChunk;   // dims.x*dims.y*dims.z entries; index into Scene.chunks, -1 if empty, CELL_NOT_LOADED.
        // The compose component that owns this grid (every cell shares one component identity).
        ComponentHandle componentHandle = INVALID_COMPONENT_HANDLE;
        // Phase 2: cell coordinate (in the original .data block space) that sits at grid.origin.
        // After negative expansion this shifts away from (0,0,0). Used to linearize floorDiv'd
        // cell coordinates into the cellToChunk array.
        core::ivec3 originCellCoord{0};
        // Transform-independent cell size (see Chunk::nativeScale -- same idea, one level up).
        // rebakeSubtree multiplies this by the transform's extracted scale to get cellSize.
        float nativeCellSize = 0.0f;
        // Whether the renderer draws this grid's cells. The grid equivalent of Scene::looseChunks
        // membership, which is how an editor hides a loose chunk without disturbing it: a component
        // that has been folded into a resolved result must stop being drawn while staying fully
        // readable, so clearing Chunk::alive or blanking cellToChunk is not an option -- the fold
        // itself reads through both. Consumed by syncSceneTables (which emits every cell as empty
        // while this is false) and by picking's visibility mask, and by nothing else.
        bool rendered = true;
        // Coarse blocks drawn in cells that are not loaded (Chunk::loadLod): empty, or one entry per
        // cell as cellToChunk, -1 where there is none. Read by syncSceneTables only -- a cell with a
        // chunk in cellToChunk draws that one -- so everything else sees the cell as not loaded.
        std::vector<int32_t> coarseCells;
    };

    struct Scene {
        // Slot-indexed with holes: a chunk's index is its stable ChunkHandle and its GPU header row.
        std::vector<Chunk> chunks;
        std::vector<SceneGrid> grids;
        // Explicit set of loose (transform-placed) chunk handles. The shader iterates this list
        // instead of a positional [0, looseChunkCount) prefix, so a loose chunk can be added or
        // removed without any ordering constraint on Scene.chunks. Grid blocks are reached only via
        // SceneGrid.cellToChunk and are NOT listed here.
        std::vector<ChunkHandle> looseChunks;
        // Derived count of loose chunks, kept only so the legacy no-grid GPU fallback still works;
        // ordering of Scene.chunks is no longer load-bearing. Prefer looseChunks.size().
        uint32_t looseChunkCount = 0;
        // Coarse blocks of single-block components (Chunk::loadLod): drawn as loose chunks, and listed
        // nowhere else -- the component's chunkHandle stays invalid.
        std::vector<ChunkHandle> coarseChunks;
        // Shared geometry for .data blocks; chunks reference entries via Chunk.geometryPoolIndex.
        // Refcounted (GeometryBlob.refCount); empty slots recycled via blobFreeList.
        std::vector<GeometryBlob> geometryPool;
        std::vector<uint32_t> blobFreeList; // recycled empty geometryPool slots (LIFO).
        // One entry per loaded compose component, indexed by ComponentHandle. Populated by
        // loadComposeFromDisk; never compacted or reordered (handles are stable for the Scene's life).
        std::vector<ComponentRecord> components;
        // P1 addition: lazily populated by editing::updateScene on first edit per source.
        std::vector<DataReference>   dataReferences;
        // Program data saved with the components and folders of this scene. See AttachmentStore,
        // and utils/attachments.h for the only supported way to read or write it.
        AttachmentStore attachments;          // AttachmentScope::Component
        AttachmentStore documentAttachments;  // AttachmentScope::Document
        // How many times utils::deleteComponent has removed something. Code that holds component
        // handles across frames -- the runtime's scene bridge -- compares it with the value it last
        // saw and re-checks its handles only when it has moved, instead of on every frame.
        uint64_t deletions = 0;
        // The folder loadComposeFromDisk was given, canonical; empty for a scene built in memory.
        // The top-level folder has no node of its own, so this is how anything that reads files
        // beside its compose.json -- the runtime's entities.json -- finds it.
        std::string documentPath;

        // Free rows waiting for reuse, and whether to reuse them at all.
        struct SlotRecycling {
            // Off: a deleted row stays a tombstone forever, as it always did. A program that keeps
            // bare handles across frames (the scene editor, until it moves to ComponentRef) turns it
            // off so nothing it holds can come to name a different component.
            bool enabled = true;
            std::vector<ChunkHandle> chunks;          // dead chunk rows (LIFO)
            std::vector<ComponentHandle> components;  // dead component rows (LIFO)
            // Bumped whenever a component row is created or freed. Per-component caches indexed by
            // row (the GPU palette offsets) compare it, because a reused row can carry the very
            // palette version the old occupant had.
            uint64_t epoch = 0;
        };
        SlotRecycling slots;

        // The top-level components in creation order: utils::rootComponents, which keeps it. The
        // engine's own create / reparent / delete maintain it; rows a program appends to `components`
        // directly are picked up on the next read, by `indexedUpTo`.
        struct RootIndex {
            std::vector<ComponentHandle> roots;
            size_t indexedUpTo = 0;
        };
        mutable RootIndex rootIndex;

        // Guards every ComponentRecord::materialPalette (+ paletteVersion) against concurrent
        // interning. One mutex for the whole Scene rather than one per ComponentRecord: std::mutex
        // is neither movable nor copyable, so a per-component mutex would break growth of the
        // `components` vector. Locked by internMaterial (material.cpp) and by
        // rebuildGlobalPaletteTexture (gpu_interface.cpp), which live-iterates materialPalette once
        // a frame and would otherwise race with a concurrent intern from a worker thread.
        mutable std::mutex materialPaletteMutex;

        // The generation every new row of this Scene starts at. Drawn from a process-wide counter in
        // steps of 65536, so each Scene made has its own range: a ComponentRef from one Scene (a world
        // that was closed, a scene that was replaced) never resolves in another, as it would if both
        // numbered rows from 0. Copies keep it: a copy holds the same components.
        uint32_t generationBase = nextGenerationBase();
        static uint32_t nextGenerationBase() {
            static std::atomic<uint32_t> next{0};
            return next.fetch_add(1u << 16, std::memory_order_relaxed);
        }

        // std::mutex is neither movable nor copyable, which would otherwise make Scene itself
        // neither. Moving is needed: loadComposeFromDisk (compose_io.cpp) returns a Scene by value.
        // Copying is a real operation too -- a whole scene, attachments included, which the unit
        // tests rely on -- though nothing in the engine copies a live Scene on a hot path. (It used
        // to be forced by the old ECS, which stored resources in a std::any; the registry's context
        // does not need it.) Every field except the mutex is moved or copied; the destination gets
        // a fresh mutex, since a mutex has no state worth carrying and each Scene needs its own.
        //
        // **A member added to Scene has to be added to all four of these**, or a copy or a move
        // silently drops it. tests/unit/test_attachments.cpp checks it for the attachment stores.
        Scene() = default;
        Scene(Scene&& other) noexcept
            : chunks(std::move(other.chunks))
            , grids(std::move(other.grids))
            , looseChunks(std::move(other.looseChunks))
            , looseChunkCount(other.looseChunkCount)
            , coarseChunks(std::move(other.coarseChunks))
            , geometryPool(std::move(other.geometryPool))
            , blobFreeList(std::move(other.blobFreeList))
            , components(std::move(other.components))
            , dataReferences(std::move(other.dataReferences))
            , attachments(std::move(other.attachments))
            , documentAttachments(std::move(other.documentAttachments))
            , deletions(other.deletions)
            , documentPath(std::move(other.documentPath))
            , slots(std::move(other.slots))
            , rootIndex(std::move(other.rootIndex))
            , generationBase(other.generationBase)
        {}
        Scene& operator=(Scene&& other) noexcept {
            if (this == &other) return *this;
            chunks = std::move(other.chunks);
            grids = std::move(other.grids);
            looseChunks = std::move(other.looseChunks);
            looseChunkCount = other.looseChunkCount;
            coarseChunks = std::move(other.coarseChunks);
            geometryPool = std::move(other.geometryPool);
            blobFreeList = std::move(other.blobFreeList);
            components = std::move(other.components);
            dataReferences = std::move(other.dataReferences);
            attachments = std::move(other.attachments);
            documentAttachments = std::move(other.documentAttachments);
            deletions = other.deletions;
            documentPath = std::move(other.documentPath);
            slots = std::move(other.slots);
            rootIndex = std::move(other.rootIndex);
            generationBase = other.generationBase;
            return *this;
        }
        Scene(const Scene& other)
            : chunks(other.chunks)
            , grids(other.grids)
            , looseChunks(other.looseChunks)
            , looseChunkCount(other.looseChunkCount)
            , coarseChunks(other.coarseChunks)
            , geometryPool(other.geometryPool)
            , blobFreeList(other.blobFreeList)
            , components(other.components)
            , dataReferences(other.dataReferences)
            , attachments(other.attachments)
            , documentAttachments(other.documentAttachments)
            , deletions(other.deletions)
            , documentPath(other.documentPath)
            , slots(other.slots)
            , rootIndex(other.rootIndex)
            , generationBase(other.generationBase)
        {}
        Scene& operator=(const Scene& other) {
            if (this == &other) return *this;
            chunks = other.chunks;
            grids = other.grids;
            looseChunks = other.looseChunks;
            looseChunkCount = other.looseChunkCount;
            coarseChunks = other.coarseChunks;
            geometryPool = other.geometryPool;
            blobFreeList = other.blobFreeList;
            components = other.components;
            dataReferences = other.dataReferences;
            attachments = other.attachments;
            documentAttachments = other.documentAttachments;
            deletions = other.deletions;
            documentPath = other.documentPath;
            slots = other.slots;
            rootIndex = other.rootIndex;
            generationBase = other.generationBase;
            return *this;
        }
    };

    // Inserts a blob into the pool, reusing a recycled slot when one is free so live pool indices
    // stay stable. Pure data-structure op (no IO), so both loaders and the GPU builder can call it.
    inline int32_t poolInsertBlob(Scene& scene, GeometryBlob&& blob) {
        if (!scene.blobFreeList.empty()) {
            int32_t idx = static_cast<int32_t>(scene.blobFreeList.back());
            scene.blobFreeList.pop_back();
            scene.geometryPool[idx] = std::move(blob);
            return idx;
        }
        int32_t idx = static_cast<int32_t>(scene.geometryPool.size());
        scene.geometryPool.push_back(std::move(blob));
        return idx;
    }

    // Releases one chunk's reference to a pool blob. Decrements refCount; if it hits 0, recycles
    // the slot via blobFreeList so poolInsertBlob can reuse it. GPU-side teardown (freeing the
    // allocator range) is handled generically by uploadDirtyBlobs on the next flush, which frees
    // the range as soon as it sees refCount==0 on an uploaded blob -- this is the CPU-side half.
    inline void releaseBlob(Scene& scene, int32_t poolIdx) {
        if (poolIdx < 0 || poolIdx >= static_cast<int32_t>(scene.geometryPool.size())) return;
        GeometryBlob& blob = scene.geometryPool[poolIdx];
        if (blob.refCount == 0) return; // already released; avoid double-freeing the slot
        if (--blob.refCount == 0) scene.blobFreeList.push_back(static_cast<uint32_t>(poolIdx));
    }

    // Call after replacing a blob's voxels in place (setBlobTree / setBlobTiles do): drops the cached content bounds and takes a
    // fresh content stamp, so nothing derived from the old voxels is mistaken for the new.
    inline void markBlobContentChanged(GeometryBlob& blob) {
        blob.contentBoundsValid = false;
        blob.contentStamp = nextBlobContentStamp();
    }

    // Moves an unpooled chunk's owned geometry (geometryPoolIndex < 0) into a fresh refcount-1 pool blob
    // and points the chunk at it, so every chunk flows through the single pooled path. No-op (returns
    // the existing index) if the chunk is already pooled. Used by the voxelizer and defensively by
    // the GPU builder to guarantee no chunk reaches the GPU with geometryPoolIndex < 0.
    inline int32_t internChunkGeometry(Scene& scene, Chunk& chunk,
                                       std::unique_ptr<VoxelBrickMap> brickMap = nullptr) {
        if (chunk.geometryPoolIndex >= 0) return chunk.geometryPoolIndex;
        GeometryBlob blob;
        blob.treeNodes = std::move(chunk.geometryData);   // a fresh blob: its stamp already names this tree
        if (brickMap) blob.brickMap = std::move(brickMap);
        blob.refCount = 1;
        blob.dirty = true;
        chunk.geometryData.clear();
        chunk.geometryPoolIndex = poolInsertBlob(scene, std::move(blob));
        return chunk.geometryPoolIndex;
    }

    // Copy-on-write fork of a pool blob (P1 editing primitive). Creates a new GeometryBlob that is a
    // deep copy of geometryPool[srcIndex], with refCount = 1 (the editing chunk owns it). Does NOT
    // decrement the original's refCount -- other chunks may still share it. The caller is responsible
    // for pointing the editing chunk at the returned index. Returns srcIndex unchanged if it is
    // out of range (caller should intern the chunk first via internChunkGeometry).
    //
    // P6 optimization: if the blob's refCount is exactly 1 (sole owner), skip the copy and edit
    // in-place. The blob is marked dirty for the next GPU flush, and the same index is returned.
    // This avoids allocating a new pool entry and GPU range on every edit, which is the dominant
    // source of allocator pressure in sustained editing sessions.
    inline int32_t forkBlob(Scene& scene, int32_t srcIndex) {
        if (srcIndex < 0 || srcIndex >= static_cast<int32_t>(scene.geometryPool.size())) {
            return srcIndex;
        }
        // Sole owner — no copy needed, edit in place.
        if (scene.geometryPool[srcIndex].refCount == 1) {
            scene.geometryPool[srcIndex].dirty = true;
            return srcIndex;
        }
        GeometryBlob fork = scene.geometryPool[srcIndex]; // deep copy via copy ctor
        fork.refCount = 1;
        fork.dirty = true;
        return poolInsertBlob(scene, std::move(fork));
    }

    // Sets the storage LOD a blob's GPU copy is built at, and marks it dirty. Marking dirty is all
    // that is needed to make the change take effect: uploadDirtyBlobs re-uploads the blob at the
    // new detail and reports it in `uploadedPools`, which makes updateDirtyHeaders rewrite the
    // header row of every chunk referencing it -- picking up the reduced resolution. Returns true
    // if the LOD actually changed, so callers can rate-limit transitions.
    inline bool setBlobRenderLOD(Scene& scene, int32_t poolIdx, uint32_t lod) {
        if (poolIdx >= 0 && size_t(poolIdx) < scene.geometryPool.size() && scene.geometryPool[size_t(poolIdx)].gpuEdited)
            lod = 0;   // the GPU edits it at full detail
        if (poolIdx < 0 || poolIdx >= static_cast<int32_t>(scene.geometryPool.size())) return false;
        GeometryBlob& blob = scene.geometryPool[poolIdx];
        if (blob.renderLOD == lod) return false;
        blob.renderLOD = lod;
        blob.dirty = true;
        return true;
    }

    enum class ChunkLODResult : uint8_t { Unchanged, Coarsened, NeedsRegeneration };

    // Requests that `handle`'s GPU-visible geometry represent `requestedResolution`. If the chunk's
    // stored (native) resolution -- header.resolution, set once at generation time -- is >= the
    // request, the engine derives the coarser view via the existing GPU-upload truncation path
    // (setBlobRenderLOD/downsampleTileTable) and returns Coarsened (or Unchanged if already there); no
    // CPU regeneration is needed. If the request is finer than what's stored, nothing is changed --
    // NeedsRegeneration tells the caller it must generate finer geometry itself and install it via
    // replaceChunkGeometry, then call requestChunkLOD again. requestedResolution must be reachable
    // from the chunk's native resolution by exact 4x steps (same constraint tree64 depth already
    // has -- see voxel.h), matching whatever ring/step scheme the caller uses.
    inline ChunkLODResult requestChunkLOD(Scene& scene, ChunkHandle handle, uint32_t requestedResolution) {
        if (handle >= scene.chunks.size()) return ChunkLODResult::NeedsRegeneration;
        Chunk& chunk = scene.chunks[handle];
        uint32_t native = chunk.header.resolution;
        if (requestedResolution > native) return ChunkLODResult::NeedsRegeneration;

        uint32_t levels = 0;
        uint32_t res = native;
        while (res > requestedResolution && res > 1) { res /= 4; levels++; }

        if (levels == chunk.requestedLOD) return ChunkLODResult::Unchanged;
        chunk.requestedLOD = levels;

        int32_t poolIdx = chunk.geometryPoolIndex;
        if (poolIdx < 0 || poolIdx >= static_cast<int32_t>(scene.geometryPool.size()))
            return ChunkLODResult::Coarsened;

        GeometryBlob& blob = scene.geometryPool[poolIdx];
        uint32_t reconciled = levels;
        if (blob.refCount > 1) {
            // Shared blob: its one GPU upload must satisfy the pickiest (finest) sharer's request.
            // No reverse index from blob->chunks exists, so this scans scene.chunks -- only paid
            // when sharing is actually happening (the common refCount==1 case skips straight past).
            for (const Chunk& c : scene.chunks)
                if (c.alive && c.geometryPoolIndex == poolIdx)
                    reconciled = std::min(reconciled, c.requestedLOD);
        }

        if (!setBlobRenderLOD(scene, poolIdx, reconciled)) {
            // The blob's actual upload didn't move (a pickier sharer already wins), but this
            // chunk's own requested level changed -- its header row still needs rebuilding so the
            // shader picks up the new traversalLOD (see makeHeader in gpu_interface.cpp).
            chunk.headerDirty = true;
        }
        return ChunkLODResult::Coarsened;
    }

    // Installs newly generated geometry into an existing chunk in place, keeping its ChunkHandle,
    // grid-cell binding, and identity untouched -- no eviction needed. If the chunk currently owns
    // its blob solely (refCount == 1), overwrites it directly; if shared (refCount > 1), this chunk
    // gets a fresh blob of its own and detaches from the old one via releaseBlob (mirrors forkBlob's
    // sole-owner-vs-fork split). Raises header.resolution to newResolution and resets requestedLOD
    // (it was relative to the OLD native resolution) and renderLOD (stale coarsening no longer
    // applies to new content). This is what lets a chunk be "refined" (regenerated at higher detail
    // as the camera approaches) with zero pop-out: the chunk stays visible at its old resolution
    // right up until the new data lands, instead of being evicted and re-streamed from scratch.
    inline void replaceChunkGeometry(Scene& scene, ChunkHandle handle,
                                      std::vector<uint32_t> newGeometry,
                                      std::vector<uint8_t> newMaterialIDs,
                                      uint32_t newResolution,
                                      std::unique_ptr<VoxelBrickMap> newBrickMap = nullptr) {
        if (handle >= scene.chunks.size()) return;
        Chunk& chunk = scene.chunks[handle];
        int32_t oldIdx = chunk.geometryPoolIndex;

        int32_t targetIdx = -1;
        if (oldIdx >= 0 && oldIdx < static_cast<int32_t>(scene.geometryPool.size())) {
            if (scene.geometryPool[oldIdx].refCount == 1) {
                targetIdx = oldIdx; // sole owner: overwrite in place
            } else {
                GeometryBlob fresh;
                fresh.refCount = 1;
                targetIdx = poolInsertBlob(scene, std::move(fresh));
                releaseBlob(scene, oldIdx); // detach from the old shared blob
            }
        }
        if (targetIdx < 0) {
            GeometryBlob fresh;
            fresh.refCount = 1;
            targetIdx = poolInsertBlob(scene, std::move(fresh));
        }

        GeometryBlob& blob = scene.geometryPool[targetIdx];
        // setBlobTree, written out: this header cannot include utils/blob_voxels.h, which includes it.
        blob.treeNodes = std::move(newGeometry);
        blob.treeMaterials = std::move(newMaterialIDs);
        blob.tiles.reset();
        blob.voxelForm = GeometryBlob::VoxelForm::Tree;
        markBlobContentChanged(blob);
        if (newBrickMap) blob.brickMap = std::move(newBrickMap);
        blob.renderLOD = 0;
        blob.dirty = true;

        chunk.geometryPoolIndex = targetIdx;
        chunk.header.resolution = newResolution;
        chunk.requestedLOD = 0;
        chunk.headerDirty = true;
    }

    }

#endif

#ifndef PROJV_GPU_DATA_H
#define PROJV_GPU_DATA_H
#include <bitset>
#include <cstdint>
#include <memory>
#include <vector>

#include "graphics/gpu/gpu.h"
#include "core/math.h"
#include "graphics/range_allocator.h"
#include "utils/animation.h"

namespace projv {
    namespace graphics { struct BlobPrepQueue; }   // gpu_interface.cpp: large blobs prepared off the main thread
    // What the program gives the voxel pool (graphics::setVoxelMemory, createTexturesForScene;
    // docs/plans/scene-optimization.md D10, D12).
    struct VoxelMemory {
        // The most both banks may hold together, in bytes. 0: 85% of the GPU memory gpu::frameStats() reports free
        // with what the pool already holds, at most GPU_POOL_MAX_PAGES pages. A bank that grows holds
        // its old copy too for one frame while it copies: near the budget it grows by less, and never past
        // what the GPU reports free (graphics/voxel_pool_sizing.h). Set, each bank's first grow goes to its
        // share of it at once (graphics::budgetShare), so the pool can reach it: the pool then holds the
        // budget's pages whether or not the scene fills them. On sparse banks (GPUData::sparseBanks) none of
        // that: the banks have the pages the scene fills, given memory one at a time, up to the budget.
        uint64_t budgetBytes = 0;
        // Bytes of voxels (geometry and materials, before padding) a flush uploads at most, nearest the
        // streaming focus first (graphics::setVoxelStreamingFocus); the rest wait for later flushes.
        // With it set, the first build streams too: createTexturesForScene uploads nothing and makes
        // every chunk wait its turn. 0: everything dirty is uploaded in the flush that sees it, and the
        // first build uploads the whole scene before it returns.
        uint64_t uploadBytesPerFrame = 0;
    };

    // What the pool holds (graphics::voxelMemoryStats). Bytes are texel bytes; per bank,
    // [GPU_POOL_GEOMETRY] and [GPU_POOL_MATERIALS].
    struct VoxelMemoryStats {
        uint64_t budgetBytes = 0;              // as dataTextureBudget sees it now
        uint32_t pages[2] = {0, 0};
        uint64_t reservedBytes[2] = {0, 0};    // the pages' bytes
        uint64_t allocatedBytes[2] = {0, 0};   // in ranges, padding included
        uint64_t freeBytes[2] = {0, 0};
        uint64_t largestFreeRunBytes[2] = {0, 0};
        // The share of the free bytes outside each page's largest free run: room that only small
        // ranges can use (D13 compacts past 15%).
        double fragmentation[2] = {0.0, 0.0};
        uint64_t bytesPerLevel[8] = {};        // allocated, by the storage LOD a blob is uploaded at
        uint32_t blobs = 0;                    // uploaded
        uint32_t pendingBlobs = 0;             // dirty, waiting for a flush with upload room
        uint32_t grows = 0;                    // banks grown by GPU copy, since the first build
        uint32_t repacks = 0;                  // full CPU repacks, since the first build
        // Sparse banks (docs/plans/vulkan-backend.md D10, where gpu::caps().sparseTextures): each bank is reserved
        // at its largest and holds memory only for the pages it has; `pages` and `reservedBytes` count those.
        bool sparse = false;
        uint32_t maxBankPages = 0;             // what a bank can have, either way
        uint32_t commits = 0, releases = 0;    // sparse pages given memory, and given it back
    };

    // ---- The voxel pool (docs/plans/scene-optimization.md D8, D9) --------------------------------------
    //
    // Every blob's tile table and material bytes live in the pool: RGBA32U texels in pages of
    // 2^GPU_POOL_PAGE_SHIFT texels (256 MB), each one layer of a texture array GPU_POOL_WIDTH texels wide,
    // addressed by a 32-bit texel index (page << GPU_POOL_PAGE_SHIFT | offset); no range crosses a page.
    // Two banks, one texture array each, by kind: GPU_POOL_GEOMETRY holds the tables (and envelopes),
    // GPU_POOL_MATERIALS the material bytes (and envelope motion bytes), sixteen to a texel. Two, because
    // one Vulkan allocation -- one texture -- stops short of 4 GB (RADV's maxMemoryAllocationSize); by
    // kind, because then every fetch knows its bank: choosing one per fetch cost the march 7-10%. A bank
    // grows by pages as its kind needs them, so the split between the two follows the scene rather than a
    // fixed share. pjv_voxel_pool.sc holds the shader's side of the same constants.
    constexpr uint32_t GPU_POOL_WIDTH_SHIFT = 12;
    constexpr uint32_t GPU_POOL_WIDTH = 1u << GPU_POOL_WIDTH_SHIFT;
    constexpr uint32_t GPU_POOL_PAGE_SHIFT = 24;
    constexpr uint32_t GPU_POOL_PAGE_TEXELS = 1u << GPU_POOL_PAGE_SHIFT;
    constexpr uint64_t GPU_POOL_PAGE_BYTES = uint64_t(GPU_POOL_PAGE_TEXELS) * 16u;
    constexpr uint32_t GPU_POOL_MAX_BANK_PAGES = 12;   // 3 GB a texture
    constexpr uint32_t GPU_POOL_BANKS = 2;
    constexpr uint32_t GPU_POOL_GEOMETRY = 0, GPU_POOL_MATERIALS = 1;
    constexpr uint32_t GPU_POOL_MAX_PAGES = GPU_POOL_MAX_BANK_PAGES * GPU_POOL_BANKS;

    // Where a geometry-pool blob currently lives inside the voxel pool. Parallel to
    // Scene.geometryPool (indexed by the same pool index). This is the layout map the old one-shot
    // createTexturesForScene threw away — keeping it is what makes incremental add/update/remove
    // possible. Offsets are texel indices in their bank (the allocation unit), as the shader addresses
    // the pool: geometry and envelope ranges in GPU_POOL_GEOMETRY, material and motion ranges in
    // GPU_POOL_MATERIALS, sixteen material bytes to a texel.
    //
    // P6: per-blob over-allocation (geomTexelAllocated / typeTexelAllocated) rounds up the GPU range
    // so that in-place COW edits that grow the blob slightly can stay in the same range without
    // reallocation. The extra slack is sized relative to the blob's actual data (e.g. 25% + 64 min).
    // The allocator and texture headroom both account for this padding via `withHeadroom(paddedUsed)`.
    struct GPUBlobRange {
        uint32_t geomTexelOffset = 0;
        uint32_t geomTexelLen = 0;
        uint32_t geomTexelAllocated = 0;
        uint32_t matTexelOffset = 0;
        uint32_t matTexelLen = 0;
        uint32_t matTexelAllocated = 0;
        uint32_t matByteLen = 0;
        // ---- The animation envelope's ranges, when this blob has one ----------------------------
        //
        // The envelope's table and its motion bytes are allocated out of the same pool as the geometry,
        // so the feature needs no texture and no sampler of its own: the GPU layer has sixteen texture stages, the
        // engine parks the scene on 9..15, and 0..8 belong to a pass's own inputs
        // (PROJV_MAX_PASS_SAMPLERS). A second tree in the same pool is just another range.
        //
        // envTexelLen == 0 means this blob has no envelope, which is the case for almost every blob
        // and for every blob loaded from a v2 .data.
        uint32_t envTexelOffset = 0;
        uint32_t envTexelLen = 0;
        uint32_t envTexelAllocated = 0;
        uint32_t envMotionTexelOffset = 0;
        uint32_t envMotionTexelLen = 0;
        uint32_t envMotionTexelAllocated = 0;
        uint32_t envMotionByteLen = 0;
        // ---- Tile tables (utils/tile_table.h): what the two ranges hold ---------------------------
        //
        // A blob's geometry range (and its envelope's) holds its tile table: the region and block masks
        // and starts, then the leaves. geomTexelLen / envTexelLen count all of it. These say where the
        // leaves start, in texels from the range's start -- 0 for an empty table.
        uint32_t geomLeafStart = 0;
        uint32_t envLeafStart = 0;
        // Storage LOD of the data actually resident in the textures right now. Distinct from
        // GeometryBlob::renderLOD, which is the *requested* value and may not be flushed yet.
        // makeHeader reads this one so the header's resolution always describes the tree that is
        // really there; uploadDirtyBlobs compares the two to detect an LOD change.
        uint32_t uploadedLOD = 0;
        bool uploaded = false;
    };

    struct GPUData {
        // Which build this is: createTexturesForScene gives every GPUData it makes a number no other
        // has had in this process (0: never built). A renderer that keeps something of the scene across
        // frames -- a history, reservoirs -- starts again when it changes (graphics/scene_gpu.h).
        uint64_t generation = 0;

        // The voxel pool's banks (see GPU_POOL_BANKS): [GPU_POOL_GEOMETRY], [GPU_POOL_MATERIALS]. bankPages: the
        // pages each has memory for.
        gpu::Texture voxelBanks[GPU_POOL_BANKS] = {};
        uint32_t bankPages[GPU_POOL_BANKS] = {0, 0};
        // Sparse banks (docs/plans/vulkan-backend.md D10): each made at its largest, `bankReserve` pages, and given
        // memory a page at a time as it fills (an absent page in its allocator has none). A page that stays empty
        // for kReleaseFlushes flushes gives its memory back.
        bool sparseBanks = false;
        uint32_t bankReserve = 0;
        std::vector<uint8_t> pageResident[GPU_POOL_BANKS];   // which pages have memory
        std::vector<uint16_t> emptyFlushes[GPU_POOL_BANKS];
        uint32_t commits = 0, releases = 0;
        bool commitFailedLogged = false;
        gpu::Texture materialPaletteTexture {};
        gpu::Texture headerTexture {};
        gpu::Texture gridInfoTexture {};
        gpu::Texture cellMapTexture {};
        gpu::Texture looseListTexture {};

        gpu::Uniform voxelBankSamplers[GPU_POOL_BANKS] = {};
        gpu::Uniform materialPaletteSampler {};
        gpu::Uniform headerSampler {};
        gpu::Uniform gridInfoSampler {};
        gpu::Uniform cellMapSampler {};
        gpu::Uniform looseListSampler {};
        gpu::Uniform paletteDimsUniform {};

        // Each bank's allocator over its pages.
        graphics::PagedAllocator bankAlloc[GPU_POOL_BANKS];
        // The program's settings (graphics::setVoxelMemory), and where streamed uploads start from.
        VoxelMemory memory;
        core::vec3 streamFocus{0.0f};
        bool streamFocusSet = false;
        uint32_t pendingBlobs = 0, grows = 0, repacks = 0;
        // The last bank grow's new bytes, for the flushes the GPU's memory stats may not have caught up with it
        // (counted down), and whether a grow put off for want of GPU memory has been logged (gpu_interface.cpp
        // growBank).
        uint64_t recentGrowBytes = 0;
        uint32_t recentGrowFlushes = 0;
        bool growDeferredLogged = false;
        // With a program budget, whether each bank has had its share of it (graphics::budgetShare): its first
        // grow goes there at once. A repack or a new budget clears them.
        bool bankSized[GPU_POOL_BANKS] = {false, false};
        // Large blobs (a full-detail streamed block) are sealed and packed on a thread of their own and uploaded
        // when ready, so the flush that takes them is not the one that pays for them (gpu_interface.cpp).
        std::shared_ptr<graphics::BlobPrepQueue> blobPrep;
        // The streaming now under way, for the line it logs when it ends: flushes, and their time.
        uint32_t streamFlushes = 0;
        double streamTotalMs = 0.0, streamMaxMs = 0.0;
        uint32_t poolPages() const { return bankPages[0] + bankPages[1]; }
        uint64_t poolBytes() const { return uint64_t(poolPages()) * GPU_POOL_PAGE_BYTES; }

        // Buried colour (D15): a solid brick of mixed slots that no ray can reach is uploaded as one
        // slot. On by default; PROJV_SEAL_BURIED=0 turns it off (for comparing captures).
        bool sealBuried = true;
        // Each component's sealable slots (opaque, not emissive, not animated), as the last upload saw
        // them; a change re-uploads the component's blobs. Parallel to Scene.components.
        std::vector<std::bitset<256>> componentSealable;
        // Components whose sealable slots changed outside a flush (updatePaletteEntry).
        std::vector<uint32_t> resealComponents;   // ComponentHandles

        // Material palette texture dimensions, in texels. RGBA32U with ONE ENTRY PER TEXEL: the four
        // words of a Material (see scene.h) are the texel's four components, so a global palette
        // index is a texel index directly. Width is a power of two because the shader addresses it
        // with `& (width - 1)` and `>> log2(width)`; height exists because a palette can outgrow one
        // row now that an entry costs a whole texel.
        uint32_t paletteWidth = 0;
        uint32_t paletteHeight = 0;

        uint32_t headerCapacity = 0;

        uint32_t looseCount = 0;
        uint32_t looseCapacity = 0;
        // The loose list as last uploaded (leaf order, the BVH's nodes after it) and a signature of what
        // it was built from: the handles, their headers and their blobs' content stamps. A flush whose
        // loose chunks hash the same reuses it, skipping the BVH build and the upload -- with
        // thousands of static props those were most of a flush.
        uint64_t looseSignature = 0;
        bool looseSignatureValid = false;
        uint32_t looseBVHNodeCount = 0;

        uint32_t gridInfoTexWidth = 0;
        uint32_t cellMapTexWidth = 0, cellMapTexHeight = 0;
        uint32_t looseListTexWidth = 0, looseListTexHeight = 0;

        uint32_t uploadedChunkCount = 0;

        // Offset of each component's palette in the global palette texture,
        // indexed by ComponentHandle. Parallel to Scene.components.
        std::vector<uint32_t> componentPaletteOffsets;
        // Sum of all components' paletteVersion values; rebuilt when any changes.
        uint64_t componentPaletteVersion = 0;
        // Scene::slots.epoch at the last palette upload: offsets are per row, and a reused row can carry
        // the same palette version its old occupant had.
        uint64_t componentSlotEpoch = ~0ull;

        std::vector<GPUBlobRange> blobRanges;

        // The motion table and the current time, uploaded to every pass that declares them.
        //
        // It lives here rather than in a file-scope global because a renderer writing an image
        // sequence and a voxelizer asked for frame 37 both need to sample deterministically --
        // `inline Camera cam` is the pattern this deliberately does not repeat. Assign it before
        // rendering; the engine uploads whatever is here.
        AnimationState animation;

        // Ray queries (docs/plans/ray-queries.md; where gpu::caps().rayQuery, while a program reads it): the loose
        // and grid chunks as instances of their blobs' block boxes, rebuilt when they change. Bound to every pass.
        gpu::RayScene rayScene;
        std::vector<gpu::RayBoxes> rayBlobs;        // by geometry pool index
        std::vector<uint64_t> rayBlobStamps;        // the content stamp each was built from
        uint32_t rayBlobBuilds = 0;                 // bottom levels built, all told
        uint64_t raySignature = 0;                  // the loose list's and the cell map's, as last built
    };
}

#endif

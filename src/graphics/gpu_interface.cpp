#include "graphics/gpu_interface.h"
#include "graphics/voxel_pool_sizing.h"
#include "utils/block_table.h"
#include "utils/blob_voxels.h"
#include "utils/tile_table.h"
#include "utils/scene_query.h"
#include "utils/loose_bvh.h"
#include "utils/material.h"
#include "utils/voxel_management.h"

#include <bitset>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <span>
#include <algorithm>
#include <atomic>
#include <optional>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace projv::graphics {
    namespace {
        // ---- The voxel pool's VRAM budget ----
        //
        // The pool (gpuData.h, GPU_POOL_*) is sized from actual GPU memory rather than fixed constants,
        // so a bigger card automatically buys a bigger scene. Geometry and materials share it: there is
        // no split between them to tune (docs/plans/scene-optimization.md D8 -- the fixed 82/18 split it
        // replaces gave materials 18% of the bytes, and S0 measured them at 45-77%).
        //
        // Share of GPU memory the pool may claim. Everything else the renderer needs -- cascade/gbuffer/
        // TAA targets, the header and scene tables, bgfx's own staging -- comes out of the remainder,
        // so this cannot safely approach 1.0.
        constexpr double kVramFraction = 0.85;

        // bgfx only reports GPU memory on Vulkan and D3D11/12, and not until a frame has been
        // submitted -- which has NOT happened when createTexturesForScene first runs. Until then we
        // size from this fallback; the first growDataTextures re-queries and repacks into the real
        // budget, so the sizing self-corrects rather than being stuck here.
        //
        // Kept deliberately small: that one resize is the only moment two sets of data textures are
        // resident at once (bgfx creates in cmdPre and destroys in cmdPost), so the transient peak is
        // budget + this. Every later repack reuses the textures in place and costs nothing extra.
        constexpr uint64_t kVramFallbackBytes = 512ull << 20;

        // Never size below this, even if the driver reports an implausibly small budget.
        constexpr uint64_t kVramFloorBytes = 256ull << 20;

        // A first build (createTexturesForScene) takes no more of the budget than the scene holds times
        // this, and no less than kVramFloorBytes between the two textures; growDataTextures repacks into
        // the whole budget when an upload no longer fits. Sized from the budget alone, a scene of 200 MB
        // took 3.2 GB of an 8 GB card -- and an empty one the same -- so a program that builds a second
        // scene's textures beside the first's (the island demo entering a world: bgfx frees a texture
        // frames after its destroy) overflowed VRAM: a five-second frame and a lost device.
        constexpr uint64_t kFirstBuildHeadroom = 4;

        // HARD per-texture ceiling, independent of how much VRAM exists.
        //
        // bimg::imageGetSize accumulates a texture's byte size into a uint32 and bgfx exposes it as
        // TextureInfo::storageSize (also uint32), so ANY single texture >= 4 GB silently wraps. A
        // 32768x9222 RGBA32U tree64 is 4.83 GB and was reported to bgfx as 539 MB — it created
        // without error and rendered nothing at all.
        //
        // 2 GB keeps a factor of two clear of that wall and also avoids any signed-int32 size
        // intermediate. Raising it toward 3 GB is possible and buys proportionally more chunks, but
        // do it one step at a time and watch for a black screen — that is what going over looks like.
        // Going meaningfully past ~4 GB of geometry needs a second texture, not a bigger one.
        constexpr uint64_t kMaxTextureBytes = 2ull << 30;

        // `n` bytes from `p`, for gpu::updateTexture (which copies them).
        std::span<const uint8_t> bytes(const void* p, size_t n) { return {static_cast<const uint8_t*>(p), n}; }

        uint32_t maxTexSize() {
            uint32_t m = gpu::caps().maxTextureSize;
            return m ? m : 16384u;
        }

        // Estimate bytes used by a texture (RGBA32U = 16 bytes/texel, RGBA8U = 4 bytes/texel).
        uint64_t texBytes(uint32_t w, uint32_t h, bool rgba32) {
            return static_cast<uint64_t>(w) * h * (rgba32 ? 16u : 4u);
        }

        // Guard the uint32 storageSize wall described at kMaxTextureBytes. A texture at or past 4 GB
        // is mis-reported to bgfx and renders nothing, so this is an error rather than a warning.
        void checkTextureSize(const char* name, uint64_t bytes) {
            constexpr uint64_t kGB = 1024ull * 1024 * 1024;
            if (bytes >= (4ull << 30)) {
                core::error("{} texture is {:.2f} GB — bgfx stores texture size in a uint32, so this "
                            "wraps to {:.2f} GB and the texture will render nothing",
                            name, double(bytes) / kGB, double(bytes & 0xFFFFFFFFull) / kGB);
            } else if (bytes > kMaxTextureBytes) {
                core::info("WARNING: {} texture is {:.2f} GB — above the {:.2f} GB ceiling we size to",
                           name, double(bytes) / kGB, double(kMaxTextureBytes) / kGB);
            }
        }

        // Extra slack so early incremental adds don't immediately force a grow.
        uint32_t withHeadroom(uint32_t used) { return used + used / 2 + 1024; }

        // Per-blob over-allocation padding so in-place COW edits that grow the blob slightly
        // don't need a new GPU range. The padded total feeds withHeadroom, so the allocator's own
        // free space scales with it.
        //
        // Slack is PROPORTIONAL ONLY, and only on blobs big enough to be an edit target. The rule
        // was `needed + max(needed/4, 64)`, and that flat 64-texel floor was sized for blobs of a
        // few thousand texels. A streaming world's blobs are not all that size: on the outer LOD
        // ring a geometry blob is about 58 texels, which the floor took to 122 -- 111% overhead --
        // to absorb an edit those chunks never receive, because an edit only ever lands where the
        // player can reach and that is always the full-resolution near ring.
        //
        // Measured over a settled radius-110 view (155k outer-ring chunks, [VRAMFIT]): the old rule
        // spent 396 MiB of a 1522 MiB data-texture footprint on padding, and the outer ring ran at
        // 70% efficiency. That matters because the materialID texture's capacity (32768x12747 texels,
        // 1556 MiB) is the hard ceiling on view distance -- overflowing it drops material bytes and
        // renders wrong colours, so every MiB of padding there is view distance not spent.
        //
        // A blob below the threshold gets none. If an edit ever does land on one, the growth test in
        // uploadDirtyBlobs sees `nodes > geomTexelAllocated`, frees and reallocates -- correct, and
        // cheap next to the re-bake that edit already triggered.
        constexpr uint32_t kPadMinTexels = 4096;
        uint32_t paddedAlloc(uint32_t needed) {
            if (needed < kPadMinTexels) return needed;
            return needed + needed / 4u;
        }

        static uint32_t nextPowerOfTwo(uint32_t v) {
            if (v == 0) return 1;
            v--;
            v |= v >> 1;
            v |= v >> 2;
            v |= v >> 4;
            v |= v >> 8;
            v |= v >> 16;
            v++;
            return v;
        }

        // What the GPU has free now (gpuFreeBytes: gpuMemoryMax less gpuMemoryUsed), -1 unreported.
        int64_t gpuFreeNow() {
            const gpu::FrameStats& stats = gpu::frameStats();
            return gpuFreeBytes(stats.gpuMemoryMax, stats.gpuMemoryUsed);
        }

        // Total bytes the two data textures may use, together.
        //
        // bgfx reports gpuMemoryMax as the device-local heaps' BUDGET, which Vulkan (VK_EXT_memory_budget)
        // and D3D12 define to include what the process already holds, and gpuMemoryUsed as what it holds:
        // the free bytes are the difference (gpuFreeBytes). The pool's own bytes are added back to them
        // before taking the fraction, so the budget does not shrink every time we regrow into it. (Until
        // 2026-12 gpuMemoryMax was taken as the free bytes, which counted the pool twice: the budget grew
        // with the pool, past the card -- docs/plans/known-latent-issues.md #32.)
        // The most pages a bank can have: a sparse bank's reserve, else the 3 GB a texture bgfx can address.
        uint32_t maxBankPages(const GPUData& g) { return g.sparseBanks ? g.bankReserve : GPU_POOL_MAX_BANK_PAGES; }
        uint32_t maxPoolPages(const GPUData& g) { return maxBankPages(g) * GPU_POOL_BANKS; }

        uint64_t dataTextureBudget(const GPUData& gpuData, bool quiet = false) {
            // The program's, when it set one (D10): at least a page a bank, at most every page there is.
            if (gpuData.memory.budgetBytes)
                return std::clamp<uint64_t>(gpuData.memory.budgetBytes, uint64_t(GPU_POOL_BANKS) * GPU_POOL_PAGE_BYTES,
                                            uint64_t(maxPoolPages(gpuData)) * GPU_POOL_PAGE_BYTES);
            const uint64_t ours = gpuData.poolBytes();
            const int64_t freeNow = gpuFreeNow();
            const uint64_t budget = defaultPoolBudget(freeNow, ours, kVramFraction, kVramFallbackBytes, kVramFloorBytes);
            if (quiet) return budget;
            if (freeNow < 0)
                core::info("dataTextureBudget: GPU memory not reported yet — using {} MB fallback "
                           "(will re-query on the first repack)", kVramFallbackBytes >> 20);
            else
                core::info("dataTextureBudget: {} MB free + {} MB already ours, {:.0f}% -> {} MB budget",
                           uint64_t(freeNow) >> 20, ours >> 20, kVramFraction * 100.0, budget >> 20);
            return budget;
        }

        // Upload a contiguous texel prefix into a fresh texture, one band of whole rows at a time.
        //
        // Deliberately does NOT materialise a full-size host buffer. At multi-GB dimensions that
        // would cost the texture's size in a std::vector plus the same again in the backend's copy, and
        // bgfx's copy size is a uint32 so a >=4 GB single copy is not even expressible. Banding
        // keeps transient host memory at kBandBytes and makes upload cost proportional to the data
        // actually present rather than to the texture's capacity.
        //
        // Texels past `src` are left UNINITIALISED rather than zeroed. Every read is bounded by
        // GPUBlobRange/header offsets, so untouched texels are never fetched.
        void uploadPrefixBanded(gpu::Texture tex, uint32_t w, uint32_t h,
                                const void* src, size_t srcBytes, uint32_t bytesPerTexel) {
            if (!gpu::isValid(tex) || srcBytes == 0) return;
            const size_t rowBytes = static_cast<size_t>(w) * bytesPerTexel;
            const size_t rowsTotal = std::min<size_t>(h, (srcBytes + rowBytes - 1) / rowBytes);
            constexpr size_t kBandBytes = 64ull << 20;
            const size_t rowsPerBand = std::max<size_t>(1, kBandBytes / rowBytes);

            std::vector<uint8_t> tail;   // only used for a final partial row
            for (size_t row = 0; row < rowsTotal; row += rowsPerBand) {
                size_t rows = std::min(rowsPerBand, rowsTotal - row);
                size_t off  = row * rowBytes;
                size_t want = rows * rowBytes;
                size_t have = std::min(want, srcBytes - off);
                const void* data = static_cast<const uint8_t*>(src) + off;
                if (have < want) {
                    // gpu::updateTexture needs a whole rectangle; pad the last band's remainder.
                    tail.assign(want, 0u);
                    std::memcpy(tail.data(), data, have);
                    data = tail.data();
                }
                gpu::updateTexture(tex, 0, 0, uint16_t(row), uint16_t(w), uint16_t(rows), bytes(data, static_cast<uint32_t>(want)));
            }
        }

        // Rewrite an existing data texture's leading texels in place. Used by a repack when the
        // dimensions have not changed, which avoids a destroy+create pair: bgfx puts CreateTexture
        // in cmdPre (start of frame) and DestroyTexture in cmdPost (end of frame), so the pair
        // transiently holds BOTH allocations — at multi-GB sizes that is an out-of-memory.
        void refillDataTexture(gpu::Texture tex, uint32_t w, uint32_t h,
                               const std::vector<uint32_t>& texels) {
            size_t capacityWords = static_cast<size_t>(w) * h * 4;
            if (texels.size() > capacityWords) {
                core::error("tree64 texture ({}x{}): packed layout is {} words but the texture holds "
                            "{} — {} words DROPPED; blobs past the cut render garbage geometry",
                            w, h, texels.size(), capacityWords, texels.size() - capacityWords);
            }
            uploadPrefixBanded(tex, w, h, texels.data(),
                               std::min(texels.size(), capacityWords) * sizeof(uint32_t), 16u);
        }

        // Create an RGBA32U MUTABLE texture (no initial data → mutable, gpu::updateTexture works)
        // and fill its leading texels from `texels` (4 uints per texel).
        gpu::Texture createDataTexture(uint32_t w, uint32_t h, const std::vector<uint32_t>& texels) {
            checkTextureSize("RGBA32U", texBytes(w, h, true));
            gpu::Texture tex = gpu::createTexture({.width = int(uint16_t(w)), .height = int(uint16_t(h)), .format = gpu::Format::RGBA32U, .flags = gpu::SamplePoint});
            if (!gpu::isValid(tex)) {
                core::error("createDataTexture({}x{}) RGBA32U ({:.2f} GB) failed — out of VRAM? "
                            "Nothing will render. Lower kVramFraction.",
                            w, h, double(texBytes(w, h, true)) / double(1ull << 30));
                return {};
            }
            refillDataTexture(tex, w, h, texels);
            return tex;
        }

        // A dead/unused header row: scale <= 0 makes the shader's broadphase reject it.
        GPUChunkHeader degenerateHeader() {
            GPUChunkHeader h{};
            h.scale = 0.0f;
            h.rotationW = 1.0f;
            return h;
        }

// Build the GPU header for a live chunk from its pool blob's current GPU range.
GPUChunkHeader makeHeader(const Chunk& chunk, const GPUBlobRange& r,
                              const Scene& scene, const GPUData& gpuData) {
    // No geometry, nothing to draw: a header the shader's broadphase rejects, rather than a range of
    // length zero whose start the traversal would read as a tree root anyway.
    if (r.geomTexelLen == 0) return degenerateHeader();
    GPUChunkHeader g{};
    g.chunkID = chunk.header.chunkID;
    g.geometryStartIndex = r.geomTexelOffset;
    g.geometryEndIndex = r.geomTexelOffset + r.geomTexelLen;
    g.materialIDStartIndex = r.matTexelOffset;   // a pool texel; pjvMaterialID adds the byte
    // Each table's leaves follow its masks and starts in the same range (see GPUBlobRange).
    g.leafStartIndex = r.geomTexelOffset + r.geomLeafStart;
    g.envelopeLeafStartIndex = r.envTexelOffset + r.envLeafStart;
    // Zero (an envelope table with no texels before its leaves: none at all) is how a chunk says it has
    // no animation envelope, and it is the common case.
    // Nothing else in the header changes for such a chunk, which is what makes the structure
    // adjacent: a renderer that never looks at these words cannot tell they exist.
    g.envelopeStartIndex = r.envTexelOffset;
    g.envelopeNodeCount = r.envLeafStart;
    g.envelopeMotionStartIndex = r.envMotionTexelOffset;
    g.positionX = chunk.header.position.x;
    g.positionY = chunk.header.position.y;
    g.positionZ = chunk.header.position.z;
    // Storage LOD: the chunk's CPU resolution is always full detail, but the tree actually resident
    // in the texture may have had levels dropped. The header must describe the tree that is really
    // there, so it reads the range's uploadedLOD rather than the blob's (possibly not-yet-flushed)
    // requested value. `scale` is deliberately NOT adjusted -- holding it fixed while resolution
    // shrinks is exactly what grows each voxel's world size and keeps the chunk's world footprint,
    // position and grid cell identical.
    g.resolution = resolutionAtLOD(chunk.header.resolution, r.uploadedLOD);
    g.scale = chunk.header.scale;

    ComponentHandle comp = INVALID_COMPONENT_HANDLE;
    if (chunk.gridIndex >= 0 && static_cast<size_t>(chunk.gridIndex) < scene.grids.size())
        comp = scene.grids[chunk.gridIndex].componentHandle;
    else
        comp = chunk.componentHandle;
    g.paletteOffset = (comp < gpuData.componentPaletteOffsets.size())
        ? gpuData.componentPaletteOffsets[comp] : 0u;

    g.rotationX = chunk.header.rotation.x;
    g.rotationY = chunk.header.rotation.y;
    g.rotationZ = chunk.header.rotation.z;
    g.rotationW = chunk.header.rotation.w;

    // Traversal LOD: how many extra levels *this chunk instance* wants the shader to stop short of
    // what's actually uploaded (r.uploadedLOD), on top of the ray-distance-based cutoff it already
    // applies (see pjvComputeTargetLOD in pjv_scene.sc). Only meaningful when this instance wants
    // *less* detail than the shared blob currently has resident -- e.g. one of several chunk
    // instances sharing a blob that another, closer instance forced finer. The `>` guard matters: in
    // a transient frame where reconciliation just lowered the blob's requested LOD but the upload
    // flush hasn't happened yet, r.uploadedLOD can still exceed chunk.requestedLOD, and an unguarded
    // unsigned subtraction here would underflow.
    g.traversalLOD = (chunk.requestedLOD > r.uploadedLOD) ? (chunk.requestedLOD - r.uploadedLOD) : 0u;

    // The content box, in the uploaded tree's voxels: the blob's bounds at full resolution, scaled
    // down by the levels dropped (each a factor of 4) and rounded outward, so it never shrinks below
    // what is drawn.
    if (chunk.geometryPoolIndex >= 0 && static_cast<size_t>(chunk.geometryPoolIndex) < scene.geometryPool.size()) {
        core::ivec3 low, high;
        if (utils::blobContentBounds(scene.geometryPool[chunk.geometryPoolIndex], low, high)) {
            const uint32_t shift = 2u * clampRenderLOD(chunk.header.resolution, r.uploadedLOD);
            core::ivec3 lo = glm::max(low, core::ivec3(0)) >> int(shift);
            core::ivec3 hi = ((high >> int(shift)) + core::ivec3(1));
            hi = glm::min(hi, core::ivec3(int(g.resolution)));
            if (g.resolution <= 0xFFFFu && glm::all(glm::lessThan(lo, hi))) {
                g.contentMinXY = uint32_t(lo.x) | (uint32_t(lo.y) << 16);
                g.contentMinZMaxX = uint32_t(lo.z) | (uint32_t(hi.x) << 16);
                g.contentMaxYZ = uint32_t(hi.y) | (uint32_t(hi.z) << 16);
                g.contentFlags = 1u;
            }
        }
    }

    return g;
}

        // Pack a blob's geometry into RGBA32U texels (1 node -> RGB + its child pointer in alpha).
        std::vector<uint32_t> packGeometryTexels(const std::vector<uint32_t>& geometry) {
            auto t0 = std::chrono::high_resolution_clock::now();
            uint32_t nodes = static_cast<uint32_t>(geometry.size() / 3);
            std::vector<uint32_t> out(size_t(nodes) * 4, 0u);
            for (uint32_t n = 0; n < nodes; n++) {
                out[size_t(n) * 4 + 0] = geometry[size_t(n) * 3 + 0];
                out[size_t(n) * 4 + 1] = geometry[size_t(n) * 3 + 1];
                out[size_t(n) * 4 + 2] = geometry[size_t(n) * 3 + 2];
                uint32_t childPtr = geometry[size_t(n) * 3 + 2] >> 1;
                out[size_t(n) * 4 + 3] = childPtr;
            }
            auto t1 = std::chrono::high_resolution_clock::now();
            double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
            core::perf("packGeometryTexels: {} nodes: {:.2f}ms", nodes, ms);
            return out;
        }



        // A tree packed for upload: its tile table (utils/tile_table.h), what the GPU marches. The
        // table replaces the tree on the GPU, and its own materials replace the tree's `materials`
        // (they add the full tiles' bytes): `outMaterials` is what goes to the materialID texture.
        // `leafStart` is where the table's leaves start, in texels from its start. An empty tree packs
        // to nothing.
        std::vector<uint32_t> packTiles(const std::vector<uint32_t>& tree64, const std::vector<uint8_t>& materials,
                                        uint32_t& leafStart, std::vector<uint8_t>& outMaterials) {
            leafStart = 0;
            outMaterials.clear();
            if (tree64.size() < 3) return {};
            uint32_t stray = 0;
            utils::TileTable table = utils::buildTileTable(tree64, materials, utils::tree64Resolution(tree64), &stray);
            if (stray) core::warn("packTiles: {} leaves above the 4^3 level -- they will not be drawn", stray);
            leafStart = table.leafStart;
            outMaterials = std::move(table.materials);
            return std::move(table.texels);
        }

        // Resolve what a blob should actually upload, applying its storage LOD.
        //
        // Both upload paths (uploadDirtyBlobs and the growDataTextures repack) go through here, so
        // they cannot disagree about a blob's on-GPU size -- a disagreement would mean the allocator
        // reserved one length and the header advertised another.
        //
        // The envelope is deliberately NOT downsampled alongside the geometry.
        //
        // Storage LOD exists to trade geometric detail for VRAM at distance, and it is applied to a
        // tree whose cells are voxels. The envelope's cells are already 4x4x4 voxels, so one LOD step
        // would make them 16 voxels across -- far past the one-to-two voxels of displacement the
        // envelope exists to bound, which would turn a blade's swept volume into a region the size of
        // a bush and cost a 16^3 block resolve for it. And it buys nothing: a chunk coarse enough to
        // want LOD is a chunk whose animation is well below a pixel, which is what the query's
        // animResolveDistance already turns off. So a coarsened blob keeps its envelope at full
        // envelope resolution, and the resolve simply stops running at that distance.
        // At renderLOD 0 that is the blob's own tile table, uploaded as it is. Coarsened, it is downsampled
        // into caller-owned scratch: the blob's own voxels always stay full resolution.
        //
        // Then, with `sealable` given, buried colour goes (D15, utils::sealBuriedBricks): a solid brick of
        // mixed slots no ray can reach is uploaded as one slot. Only the GPU's copy; the blob is untouched.
        const utils::TileTable& effectiveTiles(const utils::TileTable& base, uint32_t renderLOD, utils::TileTable& scratch,
                                               const std::bitset<256>* sealable, utils::TileTable& sealScratch) {
            const utils::TileTable* tiles = &base;
            if (renderLOD != 0) {
                scratch = utils::downsampleTileTable(*tiles, renderLOD);
                tiles = &scratch;
            }
            if (sealable && sealable->any() && utils::sealBuriedBricks(*tiles, *sealable, sealScratch)) return sealScratch;
            return *tiles;
        }
        const utils::TileTable& effectiveBlobTiles(const GeometryBlob& blob, utils::TileTable& scratch,
                                                   const std::bitset<256>* sealable, utils::TileTable& sealScratch) {
            const utils::TileTable* tiles = &utils::blobTiles(blob);
            if (blob.renderLOD != 0) {
                scratch = utils::downsampleTileTable(*tiles, blob.renderLOD);
                tiles = &scratch;
            }
            if (sealable && sealable->any() && utils::sealBuriedBricks(*tiles, *sealable, sealScratch)) return sealScratch;
            return *tiles;
        }

        // Material bytes as pool texels: sixteen to a texel, four to a word, little-endian -- the order
        // pjvPoolByte reads them in.
        std::vector<uint32_t> packMaterialTexels(const std::vector<uint8_t>& bytes) {
            std::vector<uint32_t> out(((bytes.size() + 15) / 16) * 4, 0u);
            if (!bytes.empty()) std::memcpy(out.data(), bytes.data(), bytes.size());
            return out;
        }

        // Guardrail: two live blobs must never share GPU texels, and no range may run past the end
        // of its texture. A material overlap here is exactly the "geometry is fine but the colors
        // are wrong" failure -- the allocator handed out a range that still holds another blob's
        // material IDs. It names the offenders when it fires.
        //
        // OFF by default -- build with -DPROJV_VALIDATE_GPU_RANGES to enable. This was called on
        // every flush, i.e. on essentially every frame that streams anything, and it is not the
        // "cheap O(n log n)" its original note claimed: n is the live blob count, which a streaming
        // scene carries in the tens of thousands (57,000 measured in the terrain example), so each
        // call builds two ~1MB vectors and sorts them. That is milliseconds of frame time per
        // frame, spent re-proving an invariant that only changes when the allocator changes.
#if defined(PROJV_VALIDATE_GPU_RANGES)
        void validateBlobRanges(const projv::Scene& scene, const GPUData& gpuData, const char* where) {
            struct Span { uint32_t lo, hi; size_t blob; };
            std::vector<Span> perBank[GPU_POOL_BANKS];
            size_t n = std::min(scene.geometryPool.size(), gpuData.blobRanges.size());
            for (size_t b = 0; b < n; b++) {
                if (scene.geometryPool[b].refCount == 0) continue;
                const GPUBlobRange& r = gpuData.blobRanges[b];
                if (!r.uploaded) continue;
                // One list a bank: an envelope overlapping another blob's geometry is exactly as broken as
                // two geometries overlapping.
                std::vector<Span>& geo = perBank[GPU_POOL_GEOMETRY];
                std::vector<Span>& mat = perBank[GPU_POOL_MATERIALS];
                if (r.geomTexelLen) geo.push_back({r.geomTexelOffset, r.geomTexelOffset + r.geomTexelLen, b});
                if (r.envTexelLen) geo.push_back({r.envTexelOffset, r.envTexelOffset + r.envTexelLen, b});
                if (r.matTexelLen) mat.push_back({r.matTexelOffset, r.matTexelOffset + r.matTexelLen, b});
                if (r.envMotionTexelLen) mat.push_back({r.envMotionTexelOffset, r.envMotionTexelOffset + r.envMotionTexelLen, b});
            }
            for (uint32_t bank = 0; bank < GPU_POOL_BANKS; ++bank) {
            std::vector<Span>& spans = perBank[bank];
            std::sort(spans.begin(), spans.end(), [](const Span& a, const Span& b) { return a.lo < b.lo; });
            uint32_t reported = 0;
            for (size_t i = 0; i + 1 < spans.size(); i++) {
                if (spans[i].hi > spans[i + 1].lo && reported++ < 4) {
                    core::error("{}: bank {} OVERLAP — blob {} [{},{}) vs blob {} [{},{})", where, bank, spans[i].blob,
                                spans[i].lo, spans[i].hi, spans[i + 1].blob, spans[i + 1].lo, spans[i + 1].hi);
                }
            }
            for (const Span& sp : spans) {
                if ((sp.lo >> GPU_POOL_PAGE_SHIFT) != ((sp.hi - 1u) >> GPU_POOL_PAGE_SHIFT) ||
                    !gpuData.bankAlloc[bank].present(sp.lo >> GPU_POOL_PAGE_SHIFT))
                    core::error("{}: blob {} range [{},{}) crosses a page or lies in none of bank {}'s {} pages",
                                where, sp.blob, sp.lo, sp.hi, bank, gpuData.bankPages[bank]);
            }
            }
        }
#else
        inline void validateBlobRanges(const projv::Scene&, const GPUData&, const char*) {}
#endif

        // The slots a buried brick may be sealed with: opaque, not emissive, not animated (D15). A slot past
        // the palette is left out.
        std::bitset<256> sealableSlots(const ComponentRecord& comp) {
            std::bitset<256> out;
            for (size_t i = 0; i < comp.materialPalette.size() && i < 256; ++i) {
                const Material& m = comp.materialPalette[i];
                const uint32_t transparency = (m.packedSurface >> 8) & 0xFFu;
                const uint32_t emissive = (m.packedExtra >> 24) & 0xFFu;
                const uint32_t transmission = (m.packedExtra >> 16) & 0xFFu;
                const uint32_t flags = (m.packedExtra >> 8) & 0xFFu;
                if (transparency == 0 && emissive == 0 && transmission == 0 && flags == 0) out.set(i);
            }
            return out;
        }

        } // anonymous namespace

    // Build the global palette texture from every component's materialPalette.
    // Stores per-component offsets in gpuData.componentPaletteOffsets.
    // Returns true if the texture was actually rebuilt.
    static bool rebuildGlobalPaletteTexture(const Scene& scene, GPUData& gpuData) {
        std::vector<uint32_t> globalPalette;
        gpuData.componentPaletteOffsets.assign(scene.components.size(), 0);
        uint32_t palOff = 0;
        uint64_t totalVersion = 0;

        {
            // Locked against the same mutex internMaterial uses: this loop live-iterates
            // ComponentRecord::materialPalette and reads paletteVersion, both of which a worker
            // thread can now be concurrently mutating via the thread-safe internMaterial -- without
            // this, a concurrent push_back reallocating the vector mid-iteration here would be a
            // genuine data race (iterator invalidation), not just a stale read.
            std::lock_guard<std::mutex> lock(scene.materialPaletteMutex);
            for (size_t h = 0; h < scene.components.size(); ++h) {
                const ComponentRecord& comp = scene.components[h];
                gpuData.componentPaletteOffsets[h] = palOff;
                // Four words per entry, in the order the shader's pjvDecodeMaterial reads them.
                for (const Material& m : comp.materialPalette) {
                    globalPalette.push_back(m.packedColor);
                    globalPalette.push_back(m.packedEmission);
                    globalPalette.push_back(m.packedSurface);
                    globalPalette.push_back(m.packedExtra);
                }
                palOff += static_cast<uint32_t>(comp.materialPalette.size());
                totalVersion += comp.paletteVersion;
            }
        }

        // **A cache guard must not skip when there is nothing cached.** The version watermark answers
        // "has any palette changed since the last upload"; it cannot answer "has there ever been an
        // upload", and those come apart in exactly one case -- which is the ordinary one.
        //
        // A component loaded from a compose.json carries its palette straight out of the file
        // (loadComposeFromDisk assigns materialPalette and never touches paletteVersion), so every
        // component of a freshly loaded scene sits at version 0 and the whole scene sums to 0. A
        // fresh GPUData also stores 0. The two matched, the palette was declared already uploaded,
        // and the texture was never created at all -- so every voxel sampled an invalid texture and
        // the entire scene rendered black, with a palette panel that was completely correct because
        // nothing was wrong on the CPU side. Adding any palette entry bumped a version, broke the
        // tie, and repaired the whole scene at once, which is a confusing thing to watch.
        //
        // Testing the texture is what closes it, and it is the honest test: an invalid handle means
        // the GPU cannot be holding what the CPU has, whatever the versions say.
        bool haveTexture = gpu::isValid(gpuData.materialPaletteTexture);
        // An empty palette is up to date too, once its one-entry texture is made (below): requiring
        // entries here made a scene with none -- a title screen, scene gpu's stand-in during a
        // replacement -- destroy and remake the texture every frame.
        bool upToDate = totalVersion == gpuData.componentPaletteVersion && haveTexture &&
                        scene.slots.epoch == gpuData.componentSlotEpoch;

        core::trace("PAL-CPU: compOffsets[0]={} totalVer={} storedVer={} haveTexture={} rebuilt={}",
                   gpuData.componentPaletteOffsets.empty() ? 0xFFFF : gpuData.componentPaletteOffsets[0],
                   totalVersion, gpuData.componentPaletteVersion, haveTexture, !upToDate);

        if (upToDate) return false;
        gpuData.componentPaletteVersion = totalVersion;
        gpuData.componentSlotEpoch = scene.slots.epoch;

        // **No palette at all still gets a texture.** Returning here instead left the sampler with no
        // texture behind it, and a voxel's palette slot then read whatever the driver had bound in
        // that slot -- undefined, and different whenever any other texture's allocation moved: the
        // same palette-less scene rendered orange with the loose-chunk BVH off and black with it on.
        // One zeroed entry makes every such read the same (black), whatever else the frame allocates.
        if (globalPalette.empty()) globalPalette.assign(4, 0u);

        // One RGBA32U texel per entry, so the texel count IS the entry count -- the palette used to
        // pack four entries into a texel and the shader picked one of the four components out of the
        // fetch. It no longer has to: a single texelFetch returns a whole material.
        //
        // The width must stay a power of two because the shader addresses texels with `& (w - 1)`
        // and `>> log2(w)`. It is also capped and allowed to wrap onto further rows: at four times
        // the texels per entry, a palette that once fit in one row of a 16384-wide texture would
        // reach the width limit at a quarter of the entries, and silently creating a texture
        // narrower than the data is the failure that renders a scene black.
        const uint32_t entries = std::max(palOff, 1u);
        uint32_t maxSz = maxTexSize();
        uint32_t maxPot = (maxSz >= 0x80000000u) ? 0x80000000u : (nextPowerOfTwo(maxSz + 1u) >> 1u);
        uint32_t width = nextPowerOfTwo(entries);
        uint32_t widthCap = std::min(4096u, maxPot);
        if (width > widthCap) width = widthCap;
        if (width == 0) width = 1;
        uint32_t height = (entries + width - 1u) / width;
        if (height > maxSz) {
            core::error("rebuildGlobalPaletteTexture: {} palette entries need {} rows of {}, past the "
                        "{} texture limit -- entries past the cut render black.",
                        entries, height, width, maxSz);
            height = maxSz;
        }
        globalPalette.resize(static_cast<size_t>(width) * height * 4u, 0u);

        if (width != gpuData.paletteWidth || height != gpuData.paletteHeight ||
            !gpu::isValid(gpuData.materialPaletteTexture)) {
            if (gpu::isValid(gpuData.materialPaletteTexture)) gpu::destroy(gpuData.materialPaletteTexture);
            gpuData.materialPaletteTexture = createDataTexture(width, height, globalPalette);
        } else {
            gpu::updateTexture(gpuData.materialPaletteTexture, 0, 0, 0,
                                  uint16_t(width), uint16_t(height), bytes(globalPalette.data(), globalPalette.size() * sizeof(uint32_t)));
        }
        core::info("rebuildGlobalPaletteTexture: {} components, {} palette entries, {}x{} texels",
                   scene.components.size(), palOff, width, height);
        gpuData.paletteWidth = width;
        gpuData.paletteHeight = height;
        return true;
    }

    // Not rebuilt: return false so callers know headers don't need rewriting.

    void updatePaletteEntry(const Scene& scene, GPUData& gpuData, ComponentHandle componentHandle, uint8_t slot) {
        if (!gpu::isValid(gpuData.materialPaletteTexture) || gpuData.paletteWidth == 0) {
            return;   // Nothing uploaded yet; the first build will pick the value up.
        }
        if (componentHandle >= gpuData.componentPaletteOffsets.size() ||
            componentHandle >= scene.components.size()) {
            core::warn("updatePaletteEntry: component handle {} has no palette offset yet.", componentHandle);
            return;
        }

        std::lock_guard<std::mutex> lock(scene.materialPaletteMutex);
        if (slot >= scene.components[componentHandle].materialPalette.size()) {
            core::warn("updatePaletteEntry: slot {} out of range for component {}.", slot, componentHandle);
            return;
        }

        // One entry per texel, so this writes exactly the entry that changed. It used to have to
        // reconstruct the three neighbouring entries sharing the texel -- which could belong to the
        // next component's palette -- just to rewrite one colour.
        uint32_t texelIndex = gpuData.componentPaletteOffsets[componentHandle] + slot;
        const Material& material = scene.components[componentHandle].materialPalette[slot];
        // A slot that became see-through, emissive or animated (or stopped being) changes which bricks
        // may be sealed (D15): the component's blobs upload again at the next flush.
        if (gpuData.sealBuried && componentHandle < gpuData.componentSealable.size() &&
            sealableSlots(scene.components[componentHandle]) != gpuData.componentSealable[componentHandle])
            gpuData.resealComponents.push_back(componentHandle);
        uint32_t texel[4] = { material.packedColor, material.packedEmission,
                              material.packedSurface, material.packedExtra };

        uint32_t x = texelIndex % gpuData.paletteWidth;
        uint32_t y = texelIndex / gpuData.paletteWidth;
        gpu::updateTexture(gpuData.materialPaletteTexture, 0, uint16_t(x), uint16_t(y), 1, 1, bytes(texel, sizeof(texel)));

        // The GPU now matches the CPU, so move the watermark rebuildGlobalPaletteTexture compares
        // against. Without this the next flushSceneUpdates would see a version it has not seen,
        // rebuild the entire palette texture, and dirty every chunk header to no effect.
        uint64_t totalVersion = 0;
        for (const ComponentRecord& component : scene.components) {
            totalVersion += component.paletteVersion;
        }
        gpuData.componentPaletteVersion = totalVersion;
    }

    void setTextureToData(std::shared_ptr<ConstructedRenderer> constructedRenderer, uint32_t textureID, unsigned char * data, uint32_t textureWidth, uint32_t textureHeight) {  
        projv::core::ivec2 textureDimensions = constructedRenderer->resources.textures.textureResolutions.at(textureID);
        // A keyed lookup, not a scan. This used to walk an unordered_map by integer index -- which
        // INSERTS key `i` on every iteration, because operator[] on a map does -- and then compared
        // the resulting bool against a texture ID, so the answer was meaningless for every ID above 1.
        //
        // "Resizable" here means the JSON does not pin this texture's size, so data of a different
        // size is a new size rather than a contradiction.
        bool textureIsResizable =
            constructedRenderer->resources.textures.relativeTextureScales.count(textureID) > 0;

        if(textureDimensions.x != int(textureWidth) || textureDimensions.y != int(textureHeight)) {
            const std::string mismatch =
                "Texture " + std::to_string(textureID) + ": passed dimensions don't match. Expected: (" +
                std::to_string(textureDimensions.x) + ", " + std::to_string(textureDimensions.y) +
                "), got: (" + std::to_string(textureWidth) + ", " + std::to_string(textureHeight) + "). ";
            if(textureIsResizable) {
                // Not fatal: this texture follows the data uploaded into it, so the new size is the
                // answer rather than the problem. Previously this branch constructed a
                // std::invalid_argument and dropped it on the floor -- no throw, no log, nothing.
                core::warn("{}Texture follows its resource data, so it will take the new size.", mismatch);
            } else {
                throw std::invalid_argument(
                    mismatch + "Ensure the resolution in resources.json matches the loaded image, or "
                    "declare the texture with \"sizeMode\": \"fixed\" at the image's size."
                );
            }
        }
        // The byte count comes from the texture's own FORMAT, not from an assumption about it.
        //
        // This was `textureWidth * textureHeight * 4`, which is right only for the 8-bit-per-channel
        // formats. Anything wider silently uploaded a fraction of the data and left the rest of the
        // texture whatever it happened to be: an RGBA32F table is 16 bytes per texel, so exactly the
        // first quarter of it arrived. Nothing errored -- the handle was valid, the draw succeeded,
        // and the shader simply read zeros past the quarter mark. A 64-row antenna table behaved
        // like a 16-row one, and the entries past the sixteenth contributed nothing to the picture.
        gpu::Format format = gpu::Format::RGBA8;
        auto formatIt = constructedRenderer->resources.textures.textureFormats.find(textureID);
        if (formatIt != constructedRenderer->resources.textures.textureFormats.end()) {
            format = formatIt->second;
        }
        const size_t dataSize = size_t(textureWidth) * size_t(textureHeight) * gpu::bytesPerTexel(format);
        gpu::updateTexture(constructedRenderer->resources.textures.textureHandles[textureID], 0, 0, 0, textureWidth,
                           textureHeight, bytes(data, dataSize));
    }

    gpu::Texture createArbitraryTexture(std::vector<uint32_t>& data) {
        int textureHeight = 4096;
        int maxTextureSize = int(gpu::caps().maxTextureSize);
        if(maxTextureSize < textureHeight) {
            textureHeight = maxTextureSize;
        }
        int pixelSize = data.size() / 4;
        int dataWidth = (pixelSize / textureHeight);
        core::info("createArbitraryTexture: Creating texture with height {}px", textureHeight);
        core::info("createArbitraryTexture: Creating texture with width {}px", dataWidth);
        if(pixelSize % textureHeight != 0) {
            dataWidth += 1;
        } 
        gpu::Texture dataTexture = gpu::createTexture({.width = dataWidth, .height = textureHeight, .format = gpu::Format::RGBA32U,
                                                       .flags = gpu::SamplePoint},
                                                      bytes(data.data(), size_t(dataWidth) * textureHeight * sizeof(uint32_t) * 4));
        return dataTexture;
    }


    gpu::Texture createArbitraryTextureRGB(std::vector<uint32_t>& data)
    {
        int textureHeight = 4096;
        int maxTextureSize = int(gpu::caps().maxTextureSize);
        if (maxTextureSize < textureHeight) {
            textureHeight = maxTextureSize;
        }

        constexpr uint32_t valuesPerPixel = 3;

        uint32_t pixelCount =
            (data.size() + valuesPerPixel - 1) / valuesPerPixel;

        int dataWidth = pixelCount / textureHeight;
        if (pixelCount % textureHeight != 0) {
            dataWidth += 1;
        }

        core::info("createArbitraryTextureRGB: Creating texture with height {}px", textureHeight);
        core::info("createArbitraryTextureRGB: Creating texture with width {}px", dataWidth);

        // RGBA32U requires 4 uint32 per pixel
        std::vector<uint32_t> packed(dataWidth * textureHeight * 4, 0);

        uint32_t src = 0;
        uint32_t dst = 0;

        while (src < data.size()) {
            // R
            packed[dst + 0] = data[src++];

            // G
            if (src < data.size())
                packed[dst + 1] = data[src++];

            // B
            if (src < data.size())
                packed[dst + 2] = data[src++];

            // A stays 0
            packed[dst + 3] = 0;

            dst += 4;
        }

        gpu::Texture texture = gpu::createTexture({.width = int(dataWidth), .height = int(textureHeight),
                                                   .format = gpu::Format::RGBA32U, .flags = gpu::SamplePoint},
                                                  bytes(packed.data(), packed.size() * sizeof(uint32_t)));

        return texture;
    }

    // ---- Header texture layout ----
    //
    // One header is GPU_HEADER_TEXELS consecutive RGBA32U texels (scene.h; 6 since the content box
    // joined -- a texel is atomic, so one new field forces a whole new texel). The texture used to be
    // a single row, which capped the scene at maxTextureSize/N chunks on a 32768-wide GPU -- and past
    // that cap chunks silently got no header row (invisible) while updateDirtyHeaders re-entered
    // growHeaderTexture every frame, rebuilding the whole texture. It is now 2D: a fixed row width,
    // growing in rows.
    //
    // The width is held to a multiple of GPU_HEADER_TEXELS so a header never straddles a row
    // boundary. That keeps a single-header update one updateTexture2D of a few texels, and lets the
    // shader resolve a header with a shift and a mask (GPU_HEADERS_PER_ROW is a power of two). The shader derives the same layout from textureSize()
    // -- see headers() and PJV_HEADER_TEXELS in pjv_scene.sc -- so there is no uniform to keep in
    // sync, but the invariant is load-bearing on both sides.
    uint32_t headerTexWidth() { return GPU_HEADERS_PER_ROW * GPU_HEADER_TEXELS; }
    uint32_t headersPerRow() { return GPU_HEADERS_PER_ROW; }

    // Largest number of chunk slots the header texture can address.
    uint32_t maxHeaderSlots() {
        return headersPerRow() * maxTexSize();
    }

    gpu::Texture createHeaderTexture(std::vector<projv::GPUChunkHeader>& headers) {
        const uint32_t hpr = headersPerRow();
        const uint32_t w = headerTexWidth();
        const uint32_t h = std::max<uint32_t>(1u, (static_cast<uint32_t>(headers.size()) + hpr - 1) / hpr);
        checkTextureSize("header", texBytes(w, h, true));

        // Pad to a whole number of rows so the fill below is one contiguous upload. Dead slots are
        // degenerate (scale <= 0), which the shader's broadphase rejects.
        headers.resize(static_cast<size_t>(h) * hpr, degenerateHeader());

        // Create MUTABLE texture (no initial data → mutable, so gpu::updateTexture works later).
        gpu::Texture headerTexture = gpu::createTexture({.width = int(uint16_t(w)), .height = int(uint16_t(h)), .format = gpu::Format::RGBA32U, .flags = gpu::SamplePoint});
        if (!gpu::isValid(headerTexture)) {
            core::info("ERROR: createHeaderTexture({}x{}) failed — out of VRAM?", w, h);
            return {};
        }

        gpu::updateTexture(headerTexture, 0, 0, 0, uint16_t(w), uint16_t(h), bytes(
            headers.data(),
            headers.size() * sizeof(projv::GPUChunkHeader)));
        return headerTexture;
    }

    // Blit one header row in place. Single point of truth for header->(x,y) addressing.
    void writeHeaderTexel(gpu::Texture tex, uint32_t slot, const projv::GPUChunkHeader& hdr) {
        const uint32_t hpr = headersPerRow();
        uint16_t x = static_cast<uint16_t>((slot % hpr) * GPU_HEADER_TEXELS);
        uint16_t y = static_cast<uint16_t>(slot / hpr);
        gpu::updateTexture(tex, 0, x, y, uint16_t(GPU_HEADER_TEXELS), 1, bytes(&hdr, sizeof(hdr)));
    }

    // Headers written as runs: consecutive slots in one row, one update a run.
    struct HeaderRun {
        gpu::Texture tex;
        uint32_t first = 0;
        std::vector<projv::GPUChunkHeader> headers;
        void add(uint32_t slot, const projv::GPUChunkHeader& hdr) {
            const uint32_t hpr = headersPerRow();
            if (!headers.empty() && (slot != first + headers.size() || slot / hpr != first / hpr)) flush();
            if (headers.empty()) first = slot;
            headers.push_back(hdr);
        }
        void flush() {
            if (headers.empty()) return;
            const uint32_t hpr = headersPerRow();
            gpu::updateTexture(tex, 0, uint16_t((first % hpr) * GPU_HEADER_TEXELS), uint16_t(first / hpr),
                                  uint16_t(headers.size() * GPU_HEADER_TEXELS), 1, bytes(headers.data(), uint32_t(headers.size() * sizeof(projv::GPUChunkHeader))));
            headers.clear();
        }
    };

    // Builds a 1-row RGBA32U texture from a raw uint list (4 uints per texel). Used for the
    // small grid-info table, read in the shader via texelFetch(gridInfo, ivec2(texel, 0)).
    gpu::Texture createUintRowTexture(std::vector<uint32_t> data) {
        while (data.size() % 4 != 0) data.push_back(0);
        if (data.empty()) data.resize(4, 0);
        int width = static_cast<int>(data.size() / 4);
        gpu::Texture tex = gpu::createTexture({.width = int(width), .height = int(1), .format = gpu::Format::RGBA32U, .flags = gpu::SamplePoint});
        gpu::updateTexture(tex, 0, 0, 0, uint16_t(width), 1, bytes(data.data(), data.size() * sizeof(uint32_t)));
        return tex;
    }

    // Rows of GPU_TABLE_ROW_TEXELS texels (4 uints each) that `words` uints fill.
    uint32_t tableRows(size_t words) {
        const size_t texels = (words + 3) / 4;
        return std::max<uint32_t>(1u, static_cast<uint32_t>((texels + GPU_TABLE_ROW_TEXELS - 1) / GPU_TABLE_ROW_TEXELS));
    }

    // Builds the flattened cell -> chunk map (or the loose list) as an RGBA32U texture: rows of
    // GPU_TABLE_ROW_TEXELS texels, as many as the data fills, padded to whole rows. The width is a
    // power of two so the shader addresses a texel with a shift and a mask (pjvTableTexel).
    gpu::Texture createCellMapTexture(std::vector<uint32_t> data) {
        if (data.empty()) data.push_back(0xFFFFFFFFu);
        const int dataWidth = static_cast<int>(GPU_TABLE_ROW_TEXELS);
        int textureHeight = std::max(1, static_cast<int>(tableRows(data.size())));
        data.resize(static_cast<size_t>(dataWidth) * textureHeight * 4, 0xFFFFFFFFu);
        checkTextureSize("cellMap", texBytes(dataWidth, textureHeight, true));
        gpu::Texture tex = gpu::createTexture({.width = int(dataWidth), .height = int(textureHeight), .format = gpu::Format::RGBA32U, .flags = gpu::SamplePoint});
        if (!gpu::isValid(tex)) {
            core::info("ERROR: createCellMapTexture({}x{}) failed — out of VRAM?",
                      dataWidth, textureHeight);
            return {};
        }
        gpu::updateTexture(tex, 0, 0, 0, uint16_t(dataWidth), uint16_t(textureHeight), bytes(data.data(), data.size() * sizeof(uint32_t)));
        return tex;
    }

    namespace {
        // Compute the loose-handle list the shader iterates. Compose scenes carry it explicitly (may
        // be empty when every chunk is gridded); a legacy scene with neither loose list nor grids
        // treats all live chunks as loose.
        // Whether a chunk's voxels, as they are now, are on the GPU: its blob uploaded and not waiting for an
        // upload. A chunk with no blob counts as on it (nothing to wait for).
        bool voxelsOnGPU(const projv::Scene& scene, const GPUData& gpuData, uint32_t h) {
            if (h >= scene.chunks.size()) return false;
            const int32_t pool = scene.chunks[h].geometryPoolIndex;
            if (pool < 0 || size_t(pool) >= scene.geometryPool.size()) return true;
            return !scene.geometryPool[size_t(pool)].dirty && size_t(pool) < gpuData.blobRanges.size() &&
                   gpuData.blobRanges[size_t(pool)].uploaded;
        }

        std::vector<uint32_t> computeLooseList(const projv::Scene& scene, const GPUData& gpuData) {
            std::vector<uint32_t> loose;
            if (scene.grids.empty() && scene.looseChunks.empty() && scene.coarseChunks.empty()) {
                for (uint32_t h = 0; h < scene.chunks.size(); h++)
                    if (scene.chunks[h].alive) loose.push_back(h);
                return loose;
            }
            // Coarse blocks of single-block components draw as loose chunks (Chunk::loadLod). A component with
            // both -- its loader holding the coarse block while full detail uploads (holdUntilUploaded) -- draws
            // one: the full detail once its voxels are on the GPU, the coarse block until then.
            std::unordered_map<uint32_t, uint32_t> coarseOf;   // component -> its coarse chunk
            for (ChunkHandle h : scene.coarseChunks)
                if (h < scene.chunks.size()) coarseOf[scene.chunks[h].componentHandle] = h;
            std::unordered_set<uint32_t> coarseHidden;
            for (ChunkHandle h : scene.looseChunks) {
                auto it = h < scene.chunks.size() ? coarseOf.find(scene.chunks[h].componentHandle) : coarseOf.end();
                if (it == coarseOf.end()) {
                    loose.push_back(h);
                } else if (voxelsOnGPU(scene, gpuData, h)) {
                    loose.push_back(h);
                    coarseHidden.insert(it->second);
                }
            }
            for (ChunkHandle h : scene.coarseChunks)
                if (!coarseHidden.count(h)) loose.push_back(h);
            return loose;
        }

        // Ray queries (docs/plans/ray-queries.md, a prototype): a bottom level per blob, a box per occupied 4^3 brick,
        // grouped a geometry per 16^3 cell of its tile table's block grid, in the grid's order (x fastest), each an
        // occupied block's 64 bricks (x fastest; the empty ones inactive, a NaN minimum) or nothing: so a hit's
        // geometry index names its block and its primitive index the brick, with no table to look them up in. The
        // top level: `chunks` (the loose ones and the grids'), each its blob's boxes placed as the chunk is, its
        // custom index the chunk's header.
        void syncRayScene(projv::Scene& scene, GPUData& gpuData, std::span<const uint32_t> chunks) {
            if (!gpuData.rayScene.valid()) gpuData.rayScene = gpu::createRayScene();
            std::vector<gpu::RayInstance> instances;
            instances.reserve(chunks.size());
            for (uint32_t h : chunks) {
                if (h >= scene.chunks.size()) continue;
                const Chunk& c = scene.chunks[h];
                if (!c.alive || c.header.scale <= 0.0f || c.header.resolution == 0 || c.geometryPoolIndex < 0 ||
                    size_t(c.geometryPoolIndex) >= scene.geometryPool.size())
                    continue;
                const size_t pool = size_t(c.geometryPoolIndex);
                const GeometryBlob& blob = scene.geometryPool[pool];
                // Edited on the GPU: the bottom level it writes there, a box a block.
                const bool gpuBoxes = blob.gpuEdited && blob.gpuEditRayBoxes >= 0;
                if (gpuData.rayBlobs.size() <= pool) {
                    gpuData.rayBlobs.resize(pool + 1);
                    gpuData.rayBlobStamps.resize(pool + 1, 0);
                }
                if (!gpuBoxes && (!gpuData.rayBlobs[pool].valid() || gpuData.rayBlobStamps[pool] != blob.contentStamp)) {
                    if (gpuData.rayBlobs[pool].valid()) gpu::destroy(gpuData.rayBlobs[pool]);
                    gpuData.rayBlobs[pool] = {};
                    const utils::TileTable& tiles = utils::blobTiles(blob);
                    const utils::TileLayout layout = utils::tileTableLayout(tiles);
                    const core::ivec3 dims = layout.blockDims;
                    if (dims.x > 0 && dims.y > 0 && dims.z > 0) {
                        const float nan = std::numeric_limits<float>::quiet_NaN();
                        const float edge = float(tiles.resolution);
                        std::vector<gpu::RayBox> boxes;
                        std::vector<uint32_t> groups;   // a geometry a block: its 64 bricks, x fastest (none if empty)
                        for (int z = 0; z < dims.z; z++)
                            for (int y = 0; y < dims.y; y++)
                                for (int x = 0; x < dims.x; x++) {
                                    const core::ivec3 block = layout.blockOrigin + core::ivec3(x, y, z);
                                    const bool occupied = utils::tileTableBlockOccupied(tiles, layout, block);
                                    groups.push_back(occupied ? 64u : 0u);
                                    if (!occupied) continue;
                                    for (int b = 0; b < 64; b++) {
                                        const core::ivec3 brick = block * 4 + core::ivec3(b & 3, (b >> 2) & 3, b >> 4);
                                        boxes.push_back(utils::tileTableBrickOccupied(tiles, layout, brick)
                                                            ? gpu::RayBox{core::vec3(brick * 4), glm::min(core::vec3(brick * 4 + 4), core::vec3(edge))}
                                                            : gpu::RayBox{core::vec3(nan), core::vec3(nan)});
                                    }
                                }
                        if (!boxes.empty()) gpuData.rayBlobs[pool] = gpu::createRayBoxes(boxes, groups);
                        gpuData.rayBlobBuilds++;
                    }
                    gpuData.rayBlobStamps[pool] = blob.contentStamp;
                }
                if (!gpuBoxes && !gpuData.rayBlobs[pool].valid()) continue;
                // Voxel units to the world: the chunk's rotation, scaled by scale / resolution, then its position.
                const glm::mat3 r = glm::mat3_cast(c.header.rotation) * (c.header.scale / float(c.header.resolution));
                gpu::RayInstance in;
                for (int row = 0; row < 3; row++) {
                    for (int col = 0; col < 3; col++) in.transform[row * 4 + col] = r[col][row];
                    in.transform[row * 4 + 3] = c.header.position[row];
                }
                // The custom index (24 bits): the header, and in its top bit whether its boxes are blocks.
                if (h >= (1u << 23)) continue;
                in.customIndex = h | (gpuBoxes ? 1u << 23 : 0u);
                in.boxes = gpuBoxes ? gpu::RayBoxes{uint32_t(blob.gpuEditRayBoxes)} : gpuData.rayBlobs[pool];
                instances.push_back(in);
            }
            gpu::updateRayScene(gpuData.rayScene, instances);
        }

        // (Re)build the three small scene tables (gridInfo counts+descriptors, cellMap, looseList)
        // from current CPU state.
        // Below this many loose chunks the shader's linear loop is cheaper than walking a tree.
        // Two, not one: a BVH over a single chunk is that chunk's box. It was eight, which left a scene
        // with a few loose objects decoding every object's 6-texel header for every ray; building the
        // tree for them measured 3-5% faster in examples/99-ray-lab (six objects, 2560x1440).
        constexpr size_t LOOSE_BVH_MIN_CHUNKS = 2;

        void syncSceneTables(projv::Scene& scene, GPUData& gpuData) {
            auto t0 = std::chrono::high_resolution_clock::now();
            std::vector<uint32_t> looseList = computeLooseList(scene, gpuData);

            // The loose-chunk BVH (utils/loose_bvh.h), rebuilt from the current headers on every
            // flush -- moved bodies included. The list is rewritten in leaf order, so each leaf is a
            // contiguous run of it, and the nodes follow it in the same texture, starting at the
            // first texel boundary after the list: two texels a node, {min.xyz, max.x} and
            // {max.yz, a, b}. gridInfo texel 0's fourth word carries the node count, 0 meaning "no
            // tree, walk the list" -- which is what an older shader reads it as anyway.
            // What the loose list and its tree are built from, hashed (FNV-1a over the handles, their
            // headers and their blobs' content stamps): when it matches the last upload's, the uploaded
            // texture is still right and neither the tree nor the texture is rebuilt.
            uint64_t signature = 1469598103934665603ull;
            auto mixIn = [&signature](const void* data, size_t bytes) {
                const unsigned char* p = static_cast<const unsigned char*>(data);
                for (size_t i = 0; i < bytes; i++) { signature ^= p[i]; signature *= 1099511628211ull; }
            };
            const uint32_t bvhOn = utils::looseBVHEnabled() ? 1u : 0u;
            mixIn(&bvhOn, sizeof(bvhOn));
            for (uint32_t h : looseList) {
                mixIn(&h, sizeof(h));
                if (h >= scene.chunks.size()) continue;
                const Chunk& c = scene.chunks[h];
                const float hdr[9] = {c.header.position.x, c.header.position.y, c.header.position.z, c.header.scale,
                                      c.header.rotation.w, c.header.rotation.x, c.header.rotation.y, c.header.rotation.z,
                                      c.alive ? 1.0f : 0.0f};
                mixIn(hdr, sizeof(hdr));
                mixIn(&c.header.resolution, sizeof(c.header.resolution));
                mixIn(&c.geometryPoolIndex, sizeof(c.geometryPoolIndex));
                if (c.geometryPoolIndex >= 0 && size_t(c.geometryPoolIndex) < scene.geometryPool.size())
                    mixIn(&scene.geometryPool[size_t(c.geometryPoolIndex)].contentStamp,
                          sizeof(scene.geometryPool[size_t(c.geometryPoolIndex)].contentStamp));
            }
            const bool looseUnchanged = gpuData.looseSignatureValid && signature == gpuData.looseSignature &&
                                        gpu::isValid(gpuData.looseListTexture);

            uint32_t bvhNodeCount = 0;
            std::vector<uint32_t> bvhNodes;
            if (looseUnchanged) {
                bvhNodeCount = gpuData.looseBVHNodeCount;
                looseList.resize(gpuData.looseCount);   // only the count is read below; the texture stays
            } else if (utils::looseBVHEnabled() && looseList.size() >= LOOSE_BVH_MIN_CHUNKS) {
                std::vector<ChunkHandle> handles(looseList.begin(), looseList.end());
                utils::LooseBVH bvh = utils::buildLooseBVH(scene, handles);
                looseList.assign(bvh.chunks.begin(), bvh.chunks.end());
                bvhNodeCount = static_cast<uint32_t>(bvh.nodes.size());
                bvhNodes.reserve(bvh.nodes.size() * 8);
                auto bits = [](float f) { uint32_t u; std::memcpy(&u, &f, 4); return u; };
                for (const utils::LooseBVHNode& node : bvh.nodes) {
                    bvhNodes.insert(bvhNodes.end(), {bits(node.minimum.x), bits(node.minimum.y), bits(node.minimum.z),
                                                     bits(node.maximum.x), bits(node.maximum.y), bits(node.maximum.z),
                                                     node.a, node.b});
                }
            }
            gpuData.looseCount = static_cast<uint32_t>(looseList.size());

            std::vector<uint32_t> gridInfoData, cellMapData;
            auto pushU = [](std::vector<uint32_t>& v, uint32_t u) { v.push_back(u); };
            auto pushF = [](std::vector<uint32_t>& v, float f) { uint32_t u; std::memcpy(&u, &f, 4); v.push_back(u); };
            pushU(gridInfoData, static_cast<uint32_t>(scene.grids.size()));
            pushU(gridInfoData, gpuData.looseCount);
            pushU(gridInfoData, static_cast<uint32_t>(scene.chunks.size()));
            pushU(gridInfoData, bvhNodeCount);
            for (const projv::SceneGrid& g : scene.grids) {
                uint32_t cellMapOffset = static_cast<uint32_t>(cellMapData.size());
                pushF(gridInfoData, g.origin.x); pushF(gridInfoData, g.origin.y); pushF(gridInfoData, g.origin.z);
                pushF(gridInfoData, g.cellSize);
                pushU(gridInfoData, static_cast<uint32_t>(g.dims.x));
                pushU(gridInfoData, static_cast<uint32_t>(g.dims.y));
                pushU(gridInfoData, static_cast<uint32_t>(g.dims.z));
                pushU(gridInfoData, cellMapOffset);
                pushF(gridInfoData, g.rotation.x); pushF(gridInfoData, g.rotation.y);
                pushF(gridInfoData, g.rotation.z); pushF(gridInfoData, g.rotation.w);
                // Sized up front and written by index: push_back over a million cells reallocates
                // its way up from nothing on every single call.
                size_t base = cellMapData.size();
                cellMapData.resize(base + g.cellToChunk.size());
                // A hidden grid is uploaded as a grid of empty cells rather than dropped from the
                // descriptor list: descriptors are indexed by position, so removing one would
                // renumber every grid after it. The CPU-side map is left exactly as it is -- see
                // SceneGrid::rendered, and note that everything reading geometry reads through it.
                // A cell whose chunk has no geometry (carved to nothing) is uploaded as empty: the
                // shader would read a tree from the start of its empty range, which is someone else's.
                // A cell with no chunk of its own draws its coarse block, if it has one (Chunk::loadLod).
                const bool coarse = g.coarseCells.size() == g.cellToChunk.size();
                // A cell with both -- its loader holding the coarse block while full detail uploads
                // (LoaderConfig::holdUntilUploaded) -- draws the coarse block until the full detail's voxels
                // are on the GPU, so a block gaining detail never leaves a gap.
                for (size_t i = 0; i < g.cellToChunk.size(); i++) {
                    int32_t c = g.rendered ? g.cellToChunk[i] : -1;
                    if (c >= 0 && coarse && g.coarseCells[i] >= 0 && !voxelsOnGPU(scene, gpuData, uint32_t(c))) c = g.coarseCells[i];
                    if (c < 0 && coarse && g.rendered) c = g.coarseCells[i];
                    if (c >= 0 && !utils::chunkHasGeometry(scene, ChunkHandle(c))) c = -1;
                    cellMapData[base + i] = c < 0 ? 0xFFFFFFFFu : static_cast<uint32_t>(c);
                }
            }

            // The ray scene (ray queries), while a program reads it: the loose chunks and every chunk a grid cell
            // draws, remade when either changes.
            if (gpu::caps().rayQuery && !gpu::rayScenesRead() && gpuData.rayScene.valid()) {
                // Nothing reads it any more: its memory back.
                for (gpu::RayBoxes& b : gpuData.rayBlobs) if (b.valid()) gpu::destroy(b);
                gpu::destroy(gpuData.rayScene);
                gpuData.rayScene = {};
                gpuData.rayBlobs.clear();
                gpuData.rayBlobStamps.clear();
            }
            if (gpu::caps().rayQuery && gpu::rayScenesRead()) {
                // The loose list's signature (its chunks' content stamps in it), then each cell's chunk and its blob's
                // content stamp: a grid chunk whose voxels change in place (water re-voxelized as it moves) keeps
                // its cell, and its bottom level must still follow it.
                uint64_t cells = signature;
                // GPU-edited chunks' bottom levels, which come and go with a program reading the ray scene.
                for (uint32_t i = 0; i < gpuData.looseCount && i < looseList.size(); i++) {
                    const uint32_t c = looseList[i];
                    if (c >= scene.chunks.size()) continue;
                    const int32_t pool = scene.chunks[c].geometryPoolIndex;
                    if (pool < 0 || size_t(pool) >= scene.geometryPool.size() || !scene.geometryPool[size_t(pool)].gpuEdited) continue;
                    cells ^= uint64_t(uint32_t(scene.geometryPool[size_t(pool)].gpuEditRayBoxes)) + (uint64_t(c) << 32);
                    cells *= 1099511628211ull;
                }
                for (uint32_t c : cellMapData) {
                    cells ^= c;
                    cells *= 1099511628211ull;
                    if (c == 0xFFFFFFFFu || c >= scene.chunks.size()) continue;
                    const int32_t pool = scene.chunks[c].geometryPoolIndex;
                    if (pool >= 0 && size_t(pool) < scene.geometryPool.size()) {
                        cells ^= scene.geometryPool[size_t(pool)].contentStamp;
                        cells *= 1099511628211ull;
                    }
                }
                if (!gpuData.rayScene.valid() || cells != gpuData.raySignature) {
                    std::vector<uint32_t> chunks(looseList.begin(), looseList.begin() + gpuData.looseCount);
                    for (uint32_t c : cellMapData)
                        if (c != 0xFFFFFFFFu) chunks.push_back(c);
                    const auto rayStart = std::chrono::high_resolution_clock::now();
                    const uint32_t buildsBefore = gpuData.rayBlobBuilds;
                    syncRayScene(scene, gpuData, chunks);
                    gpuData.raySignature = cells;
                    core_perf_every(60, "syncRayScene: {} chunks, {} bottom levels made: {:.3f} ms", chunks.size(),
                                    gpuData.rayBlobBuilds - buildsBefore,
                                    std::chrono::duration<double, std::milli>(std::chrono::high_resolution_clock::now() - rayStart).count());
                }
            }

            gpuData.looseCapacity = static_cast<uint32_t>(looseList.size());
            if (!gpu::isValid(gpuData.headerTexture)) { auto t1 = std::chrono::high_resolution_clock::now(); double ms = std::chrono::duration<double, std::milli>(t1 - t0).count(); core::perf("syncSceneTables (headless): {:.2f}ms", ms); return; }

            // --- GridInfo (1-row) ---
            {
                while (gridInfoData.size() % 4 != 0) gridInfoData.push_back(0);
                if (gridInfoData.empty()) gridInfoData.resize(4, 0);
                uint32_t neededW = static_cast<uint32_t>(gridInfoData.size() / 4);
                if (neededW != gpuData.gridInfoTexWidth || !gpu::isValid(gpuData.gridInfoTexture)) {
                    if (gpu::isValid(gpuData.gridInfoTexture)) gpu::destroy(gpuData.gridInfoTexture);
                    gpuData.gridInfoTexture = createUintRowTexture(gridInfoData);
                    gpuData.gridInfoTexWidth = neededW;
                } else {
                    gpu::updateTexture(gpuData.gridInfoTexture, 0, 0, 0, uint16_t(neededW), 1, bytes(gridInfoData.data(), gridInfoData.size() * sizeof(uint32_t)));
                }
            }

            // --- CellMap (2D) ---
            {
                if (cellMapData.empty()) cellMapData.push_back(0xFFFFFFFFu);
                uint32_t neededW = GPU_TABLE_ROW_TEXELS;
                uint32_t neededH = tableRows(cellMapData.size());
                if (neededW != gpuData.cellMapTexWidth || neededH != gpuData.cellMapTexHeight || !gpu::isValid(gpuData.cellMapTexture)) {
                    if (gpu::isValid(gpuData.cellMapTexture)) gpu::destroy(gpuData.cellMapTexture);
                    gpuData.cellMapTexture = createCellMapTexture(cellMapData);
                    gpuData.cellMapTexWidth = neededW;
                    gpuData.cellMapTexHeight = neededH;
                } else {
                    // NOTE (perf): this rebuilds and re-uploads the entire cellMap on every flush,
                    // and the cellMap is sized by the grid's CELL COUNT rather than by how many
                    // cells are occupied -- a 221x22x221 streaming grid is 1.07M cells / 4.3MB from
                    // the very first frame. Measured at ~1.1ms per flush in the terrain example,
                    // constant, whether one cell changed or none did.
                    //
                    // Diffing the rebuilt buffer against a cached copy was tried and did not pay:
                    // the rebuild and the comparison together cost about what the upload did, and
                    // during streaming the changed rows span most of the texture anyway (a grid
                    // cell's linear index is unrelated to its 3D proximity to the camera, so a
                    // handful of nearby admissions scatter across the whole table). The fix that
                    // would actually work is dirty-cell tracking at the SceneGrid level -- record
                    // the touched index range where cellToChunk is written -- which is a change to
                    // the grid's write sites, not to this function.
                    cellMapData.resize(static_cast<size_t>(neededW) * neededH * 4, 0xFFFFFFFFu);
                    gpu::updateTexture(gpuData.cellMapTexture, 0, 0, 0, uint16_t(neededW), uint16_t(neededH), bytes(cellMapData.data(), cellMapData.size() * sizeof(uint32_t)));
                }
            }

            // --- LooseList (2D), with the BVH's nodes after it ---
            if (!looseUnchanged) {
                gpuData.looseSignature = signature;
                gpuData.looseSignatureValid = true;
                gpuData.looseBVHNodeCount = bvhNodeCount;
                if (bvhNodeCount > 0) {
                    while (looseList.size() % 4 != 0) looseList.push_back(0xFFFFFFFFu);
                    looseList.insert(looseList.end(), bvhNodes.begin(), bvhNodes.end());
                }
                if (looseList.empty()) looseList.push_back(0xFFFFFFFFu);
                uint32_t neededW = GPU_TABLE_ROW_TEXELS;
                uint32_t neededH = tableRows(looseList.size());
                if (neededW != gpuData.looseListTexWidth || neededH != gpuData.looseListTexHeight || !gpu::isValid(gpuData.looseListTexture)) {
                    if (gpu::isValid(gpuData.looseListTexture)) gpu::destroy(gpuData.looseListTexture);
                    gpuData.looseListTexture = createCellMapTexture(looseList);
                    gpuData.looseListTexWidth = neededW;
                    gpuData.looseListTexHeight = neededH;
                } else {
                    looseList.resize(static_cast<size_t>(neededW) * neededH * 4, 0xFFFFFFFFu);
                    gpu::updateTexture(gpuData.looseListTexture, 0, 0, 0, uint16_t(neededW), uint16_t(neededH), bytes(looseList.data(), looseList.size() * sizeof(uint32_t)));
                }
            }

            auto t1 = std::chrono::high_resolution_clock::now();
            double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
            core_perf_every(60, "syncSceneTables: {} grids {} loose {} chunks: {:.2f}ms",
                       scene.grids.size(), looseList.size(), scene.chunks.size(), ms);
        }
    }

    // ======================== The voxel pool: packing and incremental upload ========================

    namespace {
        // Uploads `count` texels (four words each) to texels [index, index + count) of `bank`, which lie in
        // one page and so one layer: a partial first row, the whole rows in bands, a partial last row.
        void uploadPoolSpan(const GPUData& g, uint32_t bank, uint32_t index, const uint32_t* words, uint32_t count) {
            if (count == 0) return;
            const gpu::Texture tex = g.voxelBanks[bank];
            if (!gpu::isValid(tex)) return;
            const uint32_t layer = index >> GPU_POOL_PAGE_SHIFT;
            const uint32_t local = index & (GPU_POOL_PAGE_TEXELS - 1u);
            uint32_t x = local & (GPU_POOL_WIDTH - 1u), y = local >> GPU_POOL_WIDTH_SHIFT, done = 0;
            if (x != 0) {
                const uint32_t n = std::min(count, GPU_POOL_WIDTH - x);
                gpu::updateTexture(tex, uint16_t(layer), uint16_t(x), uint16_t(y), uint16_t(n), 1, bytes(words, n * 16u));
                done += n; y++;
            }
            constexpr uint32_t kBandRows = 1024;   // 64 MB a band
            while (count - done >= GPU_POOL_WIDTH) {
                const uint32_t rows = std::min(kBandRows, (count - done) / GPU_POOL_WIDTH);
                gpu::updateTexture(tex, uint16_t(layer), 0, uint16_t(y), uint16_t(GPU_POOL_WIDTH), uint16_t(rows), bytes(words + size_t(done) * 4, rows * GPU_POOL_WIDTH * 16u));
                done += rows * GPU_POOL_WIDTH; y += rows;
            }
            if (done < count) {
                gpu::updateTexture(tex, uint16_t(layer), 0, uint16_t(y), uint16_t(count - done), 1, bytes(words + size_t(done) * 4, (count - done) * 16u));
            }
        }

        // Testing layers past 0 without a GB of scene: PROJV_POOL_SKIP_PAGES=n leaves each bank's first n
        // pages empty. Unset, it changes nothing.
        uint32_t envPages(const char* name, uint32_t fallback) {
            const char* v = std::getenv(name);
            return v ? uint32_t(std::max(0, std::atoi(v))) : fallback;
        }

        // `count` more pages for a bank's allocator. Testing growth without GBs of scene:
        // PROJV_POOL_TEST_PAGE_TEXELS=n offers only the last n texels of each page, so a small scene
        // fills pages, and banks grow, as a big one would.
        uint32_t squeezedTexels() {
            static const uint32_t squeeze = envPages("PROJV_POOL_TEST_PAGE_TEXELS", 0u);
            return squeeze == 0 || squeeze >= GPU_POOL_PAGE_TEXELS ? GPU_POOL_PAGE_TEXELS : squeeze;
        }
        void squeezePage(PagedAllocator& alloc, uint32_t p) {
            if (squeezedTexels() < GPU_POOL_PAGE_TEXELS)
                (void)alloc.reserve(p << GPU_POOL_PAGE_SHIFT, GPU_POOL_PAGE_TEXELS - squeezedTexels());
        }
        void addPoolPages(PagedAllocator& alloc, uint32_t count) {
            const uint32_t first = alloc.pageCount();
            alloc.addPages(count);
            for (uint32_t p = first; p < first + count; ++p) squeezePage(alloc, p);
        }
        // A page there and holding nothing (all it offers free).
        bool poolPageEmpty(const PagedAllocator& alloc, uint32_t p) {
            return alloc.present(p) && alloc.pageFreeTexels(p) == squeezedTexels();
        }

        // A bank of `pages` pages. A blit destination, so a bank can grow by copy (growBank); or sparse, its pages
        // without memory until committed.
        gpu::Texture createBank(uint32_t pages, bool sparse = false) {
            return gpu::createTexture({.width = int(GPU_POOL_WIDTH), .height = int(GPU_POOL_PAGE_TEXELS / GPU_POOL_WIDTH),
                                       .layers = uint16_t(pages), .format = gpu::Format::RGBA32U,
                                       .flags = gpu::SamplePoint | gpu::CopyDst | (sparse ? gpu::Sparse : 0u)});
        }

        // Pages a flush finds a sparse page empty before it gives the page's memory back: about a second, so a
        // page emptied and filled again from one moment to the next keeps it.
        constexpr uint16_t kReleaseFlushes = 60;

        // Sparse banks (D10 of docs/plans/vulkan-backend.md), where the device has them: each bank made once, at
        // the most pages the device lets it span, then given memory a page at a time. A bank can hold the whole
        // budget, so there is no split between the two and no copy. False: the banks are made as before.
        bool makeSparseBanks(GPUData& g) {
            if (g.sparseBanks) return true;
            const gpu::Caps& caps = gpu::caps();
            if (!caps.sparseTextures) return false;
            const char* env = std::getenv("PROJV_POOL_SPARSE");
            if (env != nullptr && std::strcmp(env, "0") == 0) return false;
            // A texel index addresses 256 pages; a texture array, maxTextureLayers; the device's sparse address
            // space holds both banks; and no bank needs more pages than the GPU has memory.
            const int64_t vram = gpu::frameStats().gpuMemoryMax;
            const uint64_t vramPages = vram > 0 ? (uint64_t(vram) + GPU_POOL_PAGE_BYTES - 1) / GPU_POOL_PAGE_BYTES : 64u;
            const uint64_t reserve = std::min<uint64_t>({256u, caps.maxTextureLayers, caps.sparseAddressBytes / GPU_POOL_BANKS /
                                                         GPU_POOL_PAGE_BYTES, vramPages});
            // Less than a copied bank could grow to (lavapipe's 2 GB of sparse address space is 4 pages a bank): copy.
            if (reserve < std::min<uint64_t>(GPU_POOL_MAX_BANK_PAGES, vramPages)) {
                static bool logged = false;
                if (!logged)
                    core::info("voxel pool: the device's sparse address space holds {} pages a bank, fewer than a bank "
                               "grown by copy: the banks grow by copy", reserve);
                logged = true;
                return false;
            }
            gpu::Texture banks[GPU_POOL_BANKS];
            for (uint32_t b = 0; b < GPU_POOL_BANKS; ++b) banks[b] = createBank(uint32_t(reserve), true);
            if (!gpu::isValid(banks[0]) || !gpu::isValid(banks[1])) {
                for (gpu::Texture t : banks)
                    if (gpu::isValid(t)) gpu::destroy(t);
                core::warn("voxel pool: sparse banks could not be made; the banks grow by copy");
                return false;
            }
            for (uint32_t b = 0; b < GPU_POOL_BANKS; ++b) {
                if (gpu::isValid(g.voxelBanks[b])) gpu::destroy(g.voxelBanks[b]);
                g.voxelBanks[b] = banks[b];
                g.bankPages[b] = 0;
                g.pageResident[b].assign(reserve, 0);
                g.emptyFlushes[b].assign(reserve, 0);
            }
            g.sparseBanks = true;
            g.bankReserve = uint32_t(reserve);
            core::info("voxel pool: sparse banks of {} pages each ({:.1f} GB), given memory a page at a time", reserve,
                       double(reserve * GPU_POOL_PAGE_BYTES) / double(1ull << 30));
            return true;
        }

        // Gives sparse page `p` of `bank` memory (true), or takes it back. Its allocator's page comes and goes with it.
        bool commitPage(GPUData& g, uint32_t bank, uint32_t p, bool resident) {
            if (!gpu::commitLayers(g.voxelBanks[bank], uint16_t(p), 1, resident)) return false;
            g.pageResident[bank][p] = resident;
            g.emptyFlushes[bank][p] = 0;
            if (resident) {
                g.bankPages[bank]++;
                g.commits++;
            } else {
                g.bankPages[bank]--;
                g.releases++;
            }
            return true;
        }

        // Makes each bank hold `pages[bank]` pages, keeping a bank whose layer count is unchanged. bgfx
        // creates in cmdPre and destroys in cmdPost, so a bank that changes size is held twice for a frame;
        // one that keeps its size costs nothing.
        bool resizeBanks(GPUData& g, const uint32_t (&pages)[GPU_POOL_BANKS]) {
            bool ok = true;
            if (makeSparseBanks(g)) {
                // Pages [0, pages[bank]) with memory and the rest without, so bankPages[bank] of them from page 0 (fewer
                // when the GPU has no memory for one: then the pages from it on have none).
                for (uint32_t b = 0; b < GPU_POOL_BANKS; ++b) {
                    const uint32_t want = std::clamp(pages[b], 1u, g.bankReserve);
                    bool failed = false;
                    for (uint32_t p = 0; p < g.bankReserve; ++p) {
                        const bool wanted = p < want && !failed;
                        if (wanted == bool(g.pageResident[b][p])) continue;
                        if (commitPage(g, b, p, wanted)) continue;
                        failed = true;
                        ok = false;
                        core::error("voxel pool: page {} of bank {} could not be given memory -- out of VRAM? Its chunks will "
                                    "not render.", p, b);
                    }
                }
                return ok;
            }
            for (uint32_t b = 0; b < GPU_POOL_BANKS; ++b) {
                const uint32_t want = std::clamp(pages[b], 1u, GPU_POOL_MAX_BANK_PAGES);
                if (want == g.bankPages[b] && gpu::isValid(g.voxelBanks[b])) continue;
                if (gpu::isValid(g.voxelBanks[b])) gpu::destroy(g.voxelBanks[b]);
                g.voxelBanks[b] = createBank(want);
                g.bankPages[b] = gpu::isValid(g.voxelBanks[b]) ? want : 0u;
                if (!g.bankPages[b]) {
                    core::error("voxel pool: bank {} of {} pages ({:.2f} GB) could not be created -- out of VRAM? "
                                "Its chunks will not render.", b, want, double(want * GPU_POOL_PAGE_BYTES) / double(1ull << 30));
                    ok = false;
                }
            }
            return ok;
        }

        uint32_t pagesFor(uint64_t bytes) {
            return uint32_t(std::min<uint64_t>(GPU_POOL_MAX_BANK_PAGES, (bytes + GPU_POOL_PAGE_BYTES - 1) / GPU_POOL_PAGE_BYTES));
        }

        // Kept free beside a grow's new bank when the GPU reports its memory: render targets made this frame,
        // bgfx's staging for the frame's uploads, and what the stats (a frame or two old) have not seen.
        constexpr uint64_t kGrowReserveBytes = 512ull << 20;
        // Flushes a grow's new bank is counted against the GPU's free bytes, in case the stats predate it.
        constexpr uint32_t kGrowStatsLagFlushes = 3;

        enum class Grow { Grown, NoRoom, Deferred };

        // Grows `bank` by copy (D10): a new array of more pages, the old layers blitted across on the GPU, the
        // old array destroyed -- no CPU repack, and every range keeps its index. How many more is bankGrowth's
        // (graphics/voxel_pool_sizing.h): twice, within the budget with the other bank's pages counted; less
        // near the budget, since the GPU holds old and new until the copy is done; and never past what the GPU
        // reports free. NoRoom: the budget is spent, or the renderer cannot blit (the caller repacks instead).
        // Deferred: the GPU has no room for the copy now -- the old bank is kept, the blob waits (logged once
        // until a grow succeeds), and the caller must not repack, which would hold two banks just the same.
        //
        // The blit runs at view 0, before anything samples the bank, but after the frame's texture
        // updates: an update to the new array this frame in an old layer would be overwritten. So once a
        // bank has grown, nothing more is uploaded this frame (uploadDirtyBlobs stops; the rest are still
        // dirty). Updates already sent to the old array this frame are copied with it.
        // Bytes in a bank's ranges, padding included: its pages less their free runs.
        uint64_t bankUsedBytes(const PagedAllocator& alloc) {
            return uint64_t(alloc.presentCount()) * GPU_POOL_PAGE_BYTES - alloc.freeTexels() * 16u;
        }

        // A sparse bank grows by a page given memory (D10 of docs/plans/vulkan-backend.md): its first absent page,
        // nothing copied, so the blob that needed it takes its room in the same flush. NoRoom: the budget is spent;
        // Deferred: the GPU has no memory for it now.
        Grow growSparseBank(GPUData& g, uint32_t bank) {
            const char* kind = bank == GPU_POOL_GEOMETRY ? "geometry" : "material";
            const uint32_t budgetPages = uint32_t(std::min<uint64_t>(maxPoolPages(g), dataTextureBudget(g, true) / GPU_POOL_PAGE_BYTES));
            PagedAllocator& alloc = g.bankAlloc[bank];
            const uint32_t p = alloc.firstAbsent();
            if (g.poolPages() + 1 > budgetPages || p >= g.bankReserve) {
                core::error("voxel pool: the {} bank is full at {} pages and the budget ({:.2f} GB) has no room for more", kind,
                            g.bankPages[bank], double(uint64_t(budgetPages) * GPU_POOL_PAGE_BYTES) / double(1ull << 30));
                return Grow::NoRoom;
            }
            if (!commitPage(g, bank, p, true)) {
                if (!g.commitFailedLogged)
                    core::error("voxel pool: the GPU has no memory for another page of the {} bank ({:.2f} GB held); the blobs "
                                "that do not fit wait", kind, double(g.poolBytes()) / double(1ull << 30));
                g.commitFailedLogged = true;
                return Grow::Deferred;
            }
            alloc.restorePage(p);
            squeezePage(alloc, p);
            g.commitFailedLogged = false;
            core::info("voxel pool: {} page {} given memory ({:.2f} GB in all)", kind, p, double(g.poolBytes()) / double(1ull << 30));
            return Grow::Grown;
        }

        // Sparse pages that have held nothing for kReleaseFlushes flushes give their memory back; a bank keeps one.
        void releaseEmptyPages(GPUData& g) {
            if (!g.sparseBanks) return;
            uint32_t released = 0;
            for (uint32_t bank = 0; bank < GPU_POOL_BANKS; ++bank) {
                PagedAllocator& alloc = g.bankAlloc[bank];
                for (uint32_t p = 0; p < alloc.pageCount(); ++p) {
                    if (!alloc.present(p)) continue;
                    if (!poolPageEmpty(alloc, p)) {
                        g.emptyFlushes[bank][p] = 0;
                        continue;
                    }
                    if (++g.emptyFlushes[bank][p] < kReleaseFlushes || g.bankPages[bank] <= 1) continue;
                    if (commitPage(g, bank, p, false)) {
                        alloc.dropPage(p);
                        released++;
                    }
                }
            }
            if (released)
                core::info("voxel pool: {} empty page{} gave {} memory back ({:.2f} GB in all)", released, released == 1 ? "" : "s",
                           released == 1 ? "its" : "their", double(g.poolBytes()) / double(1ull << 30));
        }

        Grow growBank(GPUData& g, uint32_t bank) {
            if (g.sparseBanks) return growSparseBank(g, bank);
            if (!gpu::caps().textureCopy || !gpu::isValid(g.voxelBanks[bank])) return Grow::NoRoom;
            // Quiet: a grow put off for want of memory asks again every flush.
            const uint32_t budgetPages = uint32_t(std::min<uint64_t>(GPU_POOL_MAX_PAGES, dataTextureBudget(g, true) / GPU_POOL_PAGE_BYTES));
            const uint32_t other = g.bankPages[bank ^ 1u], old = g.bankPages[bank];
            int64_t freeNow = gpuFreeNow();
            if (freeNow >= 0 && g.recentGrowFlushes > 0)
                freeNow = std::max<int64_t>(0, freeNow - int64_t(g.recentGrowBytes));
            BankGrowth growth = bankGrowth(old, other, budgetPages, GPU_POOL_MAX_BANK_PAGES, freeNow,
                                           GPU_POOL_PAGE_BYTES, kGrowReserveBytes);
            // A budget the program set: the bank's first grow goes to its share of it at once, while the copy is
            // of a small bank, if the GPU has room for it now (else it grows as above and tries again next time).
            if (g.memory.budgetBytes && !g.bankSized[bank]) {
                const uint64_t used[2] = {bankUsedBytes(g.bankAlloc[bank]), bankUsedBytes(g.bankAlloc[bank ^ 1u])};
                const uint32_t share = budgetShare(used[0], used[1], other, g.bankSized[bank ^ 1u], budgetPages,
                                                   GPU_POOL_MAX_BANK_PAGES);
                const bool fits = freeNow < 0 || uint64_t(share) * GPU_POOL_PAGE_BYTES + kGrowReserveBytes <= uint64_t(freeNow);
                if (share > std::max(old, growth.pages) && fits) {
                    growth.pages = share;
                    growth.limit = GrowLimit::Share;
                } else if (share > std::max(old, growth.pages) && g.recentGrowFlushes > 0) {
                    // Just after a grow the GPU's stats may not show it yet, so it is counted against them for a few
                    // flushes, and the share can look as if it will not fit when it will. Wait them out rather than
                    // grow a step: every step after this one holds a bigger old bank beside its copy. (Quiet: the
                    // blobs that wait meanwhile do not each say so.)
                    g.growDeferredLogged = true;
                    return Grow::Deferred;
                }
                if (std::max(old, growth.pages) >= share) g.bankSized[bank] = true;
            }
            const char* kind = bank == GPU_POOL_GEOMETRY ? "geometry" : "material";
            if (!growth.grows(old)) {
                if (growth.limit == GrowLimit::GpuMemory) {
                    if (!g.growDeferredLogged)
                        core::error("voxel pool: {} bank is full at {} pages and the GPU has {:.2f} GB free, too little "
                                    "to grow it by copy; it stays as it is and the blobs that do not fit wait",
                                    kind, old, double(std::max<int64_t>(freeNow, 0)) / double(1ull << 30));
                    g.growDeferredLogged = true;
                    return Grow::Deferred;
                }
                core::error("voxel pool: bank {} is full at {} pages and the budget ({:.2f} GB) has no room for more",
                            bank, old, double(uint64_t(budgetPages) * GPU_POOL_PAGE_BYTES) / double(1ull << 30));
                return Grow::NoRoom;
            }
            const uint32_t pages = growth.pages;
            const gpu::Texture grown = createBank(pages);
            if (!gpu::isValid(grown)) return Grow::NoRoom;
            gpu::copyTexture(0, grown, 0, 0, 0, g.voxelBanks[bank], 0, 0, 0, int(GPU_POOL_WIDTH),
                             int(GPU_POOL_PAGE_TEXELS / GPU_POOL_WIDTH), uint16_t(old));
            gpu::destroy(g.voxelBanks[bank]);   // in cmdPost: after the blit
            g.voxelBanks[bank] = grown;
            g.bankPages[bank] = pages;
            addPoolPages(g.bankAlloc[bank], pages - g.bankAlloc[bank].pageCount());
            g.grows++;
            g.recentGrowBytes = uint64_t(pages) * GPU_POOL_PAGE_BYTES;
            g.recentGrowFlushes = kGrowStatsLagFlushes;
            g.growDeferredLogged = false;
            static const char* const kLimits[] = {"doubled", "a bank's most", "the budget", "near the budget: the copy",
                                                  "the GPU's free memory", "its share of the budget"};
            core::info("voxel pool: {} bank grown by copy, {} -> {} pages ({}; {:.2f} GB in all)", kind, old, pages,
                       kLimits[size_t(growth.limit)], double(g.poolBytes()) / double(1ull << 30));
            return Grow::Grown;
        }

        // How far a blob is from the streaming focus: its nearest drawing chunk's centre. Blobs nothing
        // draws come last.
        std::vector<float> blobDistances(const Scene& scene, const GPUData& g) {
            std::vector<float> out(scene.geometryPool.size(), std::numeric_limits<float>::max());
            for (const Chunk& c : scene.chunks) {
                if (!c.alive || c.geometryPoolIndex < 0 || size_t(c.geometryPoolIndex) >= out.size()) continue;
                // Unrotated: near enough to order uploads by.
                const core::vec3 centre = c.header.position + core::vec3(0.5f * c.header.scale * float(c.header.resolution));
                const float d = glm::length(centre - g.streamFocus);
                float& slot = out[size_t(c.geometryPoolIndex)];
                slot = std::min(slot, d);
            }
            return out;
        }

        // The component a chunk draws with (its grid's, for a grid cell): its palette, and so its slots.
        ComponentHandle chunkComponent(const Scene& scene, const Chunk& chunk) {
            if (chunk.gridIndex >= 0 && static_cast<size_t>(chunk.gridIndex) < scene.grids.size())
                return scene.grids[chunk.gridIndex].componentHandle;
            return chunk.componentHandle;
        }

        // Recomputes every component's sealable slots; a component whose set changed (or that
        // updatePaletteEntry flagged) has its blobs marked dirty, so they upload sealed the new way.
        void refreshSealable(Scene& scene, GPUData& g) {
            if (!g.sealBuried) return;
            std::vector<uint8_t> changed(scene.components.size(), 0);
            bool any = false;
            {
                std::lock_guard<std::mutex> lock(scene.materialPaletteMutex);
                if (g.componentSealable.size() != scene.components.size()) g.componentSealable.resize(scene.components.size());
                for (size_t h = 0; h < scene.components.size(); ++h) {
                    const std::bitset<256> now = sealableSlots(scene.components[h]);
                    if (now != g.componentSealable[h]) { g.componentSealable[h] = now; changed[h] = 1; any = true; }
                }
            }
            for (uint32_t h : g.resealComponents)
                if (h < changed.size()) { changed[h] = 1; any = true; }
            g.resealComponents.clear();
            if (!any) return;
            for (const Chunk& c : scene.chunks) {
                if (!c.alive || c.geometryPoolIndex < 0 || size_t(c.geometryPoolIndex) >= scene.geometryPool.size()) continue;
                const ComponentHandle comp = chunkComponent(scene, c);
                if (comp < changed.size() && changed[comp]) scene.geometryPool[size_t(c.geometryPoolIndex)].dirty = true;
            }
        }

        // Each blob's sealable slots: those sealable in every component that draws it (a blob shared by
        // two palettes is sealed only where both agree). Empty for a blob nothing draws, and with sealing off.
        std::vector<std::bitset<256>> blobSealable(const Scene& scene, const GPUData& g) {
            std::vector<std::bitset<256>> out(scene.geometryPool.size());
            if (!g.sealBuried) return out;
            std::vector<uint8_t> seen(scene.geometryPool.size(), 0);
            for (const Chunk& c : scene.chunks) {
                if (!c.alive || c.geometryPoolIndex < 0 || size_t(c.geometryPoolIndex) >= out.size()) continue;
                const ComponentHandle comp = chunkComponent(scene, c);
                std::bitset<256> slots = comp < g.componentSealable.size() ? g.componentSealable[comp] : std::bitset<256>{};
                const size_t b = size_t(c.geometryPoolIndex);
                if (scene.geometryPool[b].gpuEdited) slots.reset();   // the GPU's encoder writes it as it is
                out[b] = seen[b] ? (out[b] & slots) : slots;
                seen[b] = 1;
            }
            return out;
        }

        // What a blob puts in the pool: its tile table (coarsened, sealed), its material bytes, and its
        // envelope's table and motion bytes, each as texels. Owns its table when it made one (a coarser
        // level, a sealed copy), so blobs can be prepared on several threads at once.
        struct PreparedBlob {
            const utils::TileTable* stored = nullptr;   // the blob's own, when used as it is
            std::shared_ptr<const utils::TileTable> keep;   // what `stored` points into, when prepared off the main thread
            utils::TileTable owned;
            std::vector<uint32_t> materials, env, envMotion;
            uint32_t envLeafStart = 0, matBytes = 0, envMotBytes = 0;
            const utils::TileTable& table() const { return stored ? *stored : owned; }
            uint32_t geomTexels() const { return uint32_t(table().texels.size() / 4); }
            uint32_t matTexels() const { return uint32_t(materials.size() / 4); }
            uint32_t envTexels() const { return uint32_t(env.size() / 4); }
            uint32_t envMotTexels() const { return uint32_t(envMotion.size() / 4); }
            uint64_t bytes() const { return (uint64_t(geomTexels()) + matTexels() + envTexels() + envMotTexels()) * 16u; }
        };

        // Touches only `blob` (blobTiles may derive and cache its table), so different blobs can be
        // prepared on different threads.
        // The same from a snapshot of a blob (shareBlobTiles, its envelope copied): what a thread of its own
        // prepares while the blob goes on changing.
        PreparedBlob prepareSnapshot(std::shared_ptr<const utils::TileTable> base, uint32_t renderLOD, const std::bitset<256>* sealable,
                                     const std::vector<uint32_t>& envelope, const std::vector<uint8_t>& envelopeMotion) {
            PreparedBlob p;
            utils::TileTable lod, seal;
            const utils::TileTable& tiles = effectiveTiles(*base, renderLOD, lod, sealable, seal);
            if (&tiles == &seal) p.owned = std::move(seal);
            else if (&tiles == &lod) p.owned = std::move(lod);
            else {
                p.stored = &tiles;
                p.keep = std::move(base);
            }
            p.materials = packMaterialTexels(p.table().materials);
            p.matBytes = uint32_t(p.table().materials.size());
            std::vector<uint8_t> envMaterials;
            p.env = packTiles(envelope, envelopeMotion, p.envLeafStart, envMaterials);
            p.envMotion = packMaterialTexels(envMaterials);
            p.envMotBytes = uint32_t(envMaterials.size());
            return p;
        }

        PreparedBlob prepareBlob(const GeometryBlob& blob, const std::bitset<256>* sealable) {
            PreparedBlob p;
            utils::TileTable lod, seal;
            const utils::TileTable& tiles = effectiveBlobTiles(blob, lod, sealable, seal);
            if (&tiles == &seal) p.owned = std::move(seal);
            else if (&tiles == &lod) p.owned = std::move(lod);
            else p.stored = &tiles;
            p.materials = packMaterialTexels(p.table().materials);
            p.matBytes = uint32_t(p.table().materials.size());
            // The envelope is never coarsened or sealed -- see effectiveBlobTiles.
            std::vector<uint8_t> envMaterials;
            p.env = packTiles(blob.envelope, blob.envelopeMotion, p.envLeafStart, envMaterials);
            p.envMotion = packMaterialTexels(envMaterials);
            p.envMotBytes = uint32_t(envMaterials.size());
            return p;
        }

        // Prepares `blobs` (pool indices), on as many threads as are worth it: sealing and coarsening are
        // most of a first build's time.
        std::vector<PreparedBlob> prepareBlobs(const Scene& scene, const std::vector<uint32_t>& blobs,
                                               const std::vector<std::bitset<256>>& sealable) {
            std::vector<PreparedBlob> out(blobs.size());
            auto one = [&](size_t i) {
                const uint32_t b = blobs[i];
                out[i] = prepareBlob(scene.geometryPool[b], b < sealable.size() ? &sealable[b] : nullptr);
            };
            const unsigned threads = std::min<unsigned>(std::max(1u, std::thread::hardware_concurrency()),
                                                        unsigned(blobs.size() / 4));
            if (threads <= 1) {
                for (size_t i = 0; i < blobs.size(); ++i) one(i);
                return out;
            }
            std::atomic<size_t> next{0};
            std::vector<std::thread> workers;
            for (unsigned t = 0; t < threads; ++t)
                workers.emplace_back([&] { for (size_t i; (i = next++) < blobs.size();) one(i); });
            for (std::thread& w : workers) w.join();
            return out;
        }

        // A blob's stored table this large or more (bytes) is prepared off the main thread: sealing and packing a
        // full-detail 1024^3 block took 300 ms and more, on the thread that draws.
        constexpr uint64_t ASYNC_PREP_BYTES = 2ull << 20;
        constexpr size_t   ASYNC_PREP_THREADS = 4;   // at most this many at once
        // The most a flush stages for the voxel pool (see uploadDirtyBlobs): 96 MB, so a big scene arrives over a few
        // frames rather than in one that stalls. The backend's upload buffer grows to what a frame asks of it; the
        // size is bgfx's old limit (three quarters of its 128 MB staging buffer), kept.
        constexpr uint64_t FLUSH_STAGING_BYTES = 96ull << 20;

        // The bank each of a blob's four ranges lives in: geometry, materials, envelope, envelope motion.
        constexpr uint32_t kRangeBank[4] = {GPU_POOL_GEOMETRY, GPU_POOL_MATERIALS, GPU_POOL_GEOMETRY, GPU_POOL_MATERIALS};

        // Allocates a prepared blob's four ranges (padded for edits; an absent envelope takes none) and
        // records them in `r`. Returns -1, or the bank that had no room for one of them -- then nothing is
        // held and `r` is untouched.
        int allocBlobRanges(PagedAllocator (&alloc)[GPU_POOL_BANKS], const PreparedBlob& p, GPUBlobRange& r) {
            const uint32_t len[4] = {p.geomTexels(), p.matTexels(), p.envTexels(), p.envMotTexels()};
            uint32_t size[4], at[4];
            for (int i = 0; i < 4; ++i) {
                size[i] = (i >= 2 && len[i] == 0) ? 0u : paddedAlloc(len[i]);
                at[i] = size[i] ? alloc[kRangeBank[i]].alloc(size[i]) : 0u;
                if (at[i] == PagedAllocator::INVALID) {
                    for (int k = 0; k < i; ++k) alloc[kRangeBank[k]].free(at[k], size[k]);
                    return int(kRangeBank[i]);
                }
            }
            r.geomTexelOffset = at[0]; r.geomTexelLen = len[0]; r.geomTexelAllocated = size[0];
            r.matTexelOffset = at[1]; r.matTexelLen = len[1]; r.matTexelAllocated = size[1];
            r.envTexelOffset = at[2]; r.envTexelLen = len[2]; r.envTexelAllocated = size[2];
            r.envMotionTexelOffset = at[3]; r.envMotionTexelLen = len[3]; r.envMotionTexelAllocated = size[3];
            r.uploaded = true;
            return -1;
        }

        void freeBlobRanges(PagedAllocator (&alloc)[GPU_POOL_BANKS], GPUBlobRange& r) {
            alloc[GPU_POOL_GEOMETRY].free(r.geomTexelOffset, r.geomTexelAllocated);
            alloc[GPU_POOL_MATERIALS].free(r.matTexelOffset, r.matTexelAllocated);
            alloc[GPU_POOL_GEOMETRY].free(r.envTexelOffset, r.envTexelAllocated);
            alloc[GPU_POOL_MATERIALS].free(r.envMotionTexelOffset, r.envMotionTexelAllocated);
            r.geomTexelAllocated = r.matTexelAllocated = r.envTexelAllocated = r.envMotionTexelAllocated = 0;
            r.envTexelLen = r.envLeafStart = r.envMotionTexelLen = 0;
            r.uploaded = false;
        }

        void recordPrepared(const GeometryBlob& blob, const PreparedBlob& p, GPUBlobRange& r) {
            r.geomTexelLen = p.geomTexels();
            r.matTexelLen = p.matTexels();
            r.matByteLen = p.matBytes;
            r.envTexelLen = p.envTexels();
            r.envMotionTexelLen = p.envMotTexels();
            r.envMotionByteLen = p.envMotBytes;
            r.geomLeafStart = p.table().leafStart;
            r.envLeafStart = p.envLeafStart;
            r.uploadedLOD = blob.renderLOD;
        }
    }

    // Packs every live blob into a fresh layout and uploads it: the first build, and the fallback when an
    // upload finds no room. Each bank gets the pages its kind fills, and room past them: a first build
    // takes kFirstBuildHeadroom times what each holds (the two sharing kVramFloorBytes at least, by what
    // they hold), a grow doubles a bank that is running full -- all within the budget, which only a scene
    // that does not fit in it overrides. A blob that fits nowhere (past GPU_POOL_MAX_BANK_PAGES, or bigger
    // than a page) is left out, and says so.
    static void packPool(projv::Scene& scene, GPUData& gpuData, bool firstBuild) {
        auto t0 = std::chrono::high_resolution_clock::now();
        gpuData.blobRanges.assign(scene.geometryPool.size(), GPUBlobRange{});
        gpuData.bankSized[0] = gpuData.bankSized[1] = false;
        refreshSealable(scene, gpuData);
        const std::vector<std::bitset<256>> sealable = blobSealable(scene, gpuData);

        makeSparseBanks(gpuData);
        const uint32_t bankMax = maxBankPages(gpuData);
        PagedAllocator alloc[GPU_POOL_BANKS];
        static const uint32_t skipPages = std::min(envPages("PROJV_POOL_SKIP_PAGES", 0u), GPU_POOL_MAX_BANK_PAGES - 1u);
        std::vector<std::vector<uint32_t>> stage[GPU_POOL_BANKS];   // each page's texels, as far as used
        for (uint32_t bank = 0; bank < GPU_POOL_BANKS; ++bank) {
            alloc[bank].reset(0, GPU_POOL_PAGE_SHIFT);
            addPoolPages(alloc[bank], bankMax);
            for (uint32_t p = 0; p < skipPages; ++p) (void)alloc[bank].reserve(p << GPU_POOL_PAGE_SHIFT, GPU_POOL_PAGE_TEXELS);
            stage[bank].resize(bankMax);
        }
        auto put = [&](uint32_t bank, uint32_t at, const std::vector<uint32_t>& words) {
            if (words.empty()) return;
            std::vector<uint32_t>& page = stage[bank][at >> GPU_POOL_PAGE_SHIFT];
            const size_t local = size_t(at & (GPU_POOL_PAGE_TEXELS - 1u)) * 4;
            if (page.size() < local + words.size()) page.resize(local + words.size(), 0u);
            std::memcpy(&page[local], words.data(), words.size() * sizeof(uint32_t));
        };

        uint64_t used = 0, padded[GPU_POOL_BANKS] = {0, 0};
        uint32_t live = 0, dropped = 0, pagesUsed[GPU_POOL_BANKS] = {0, 0};
        std::vector<uint32_t> liveBlobs;
        for (size_t b = 0; b < scene.geometryPool.size(); b++)
            if (scene.geometryPool[b].refCount > 0) liveBlobs.push_back(uint32_t(b));
        const std::vector<PreparedBlob> prepared = prepareBlobs(scene, liveBlobs, sealable);
        for (size_t i = 0; i < liveBlobs.size(); ++i) {
            const size_t b = liveBlobs[i];
            GeometryBlob& blob = scene.geometryPool[b];
            live++;
            blob.dirty = false;
            const PreparedBlob& p = prepared[i];
            GPUBlobRange& r = gpuData.blobRanges[b];
            if (allocBlobRanges(alloc, p, r) >= 0) {
                if (dropped++ < 4)
                    core::error("voxel pool: blob {} ({} texels) fits nowhere in {} pages a bank -- it will not render",
                                b, p.geomTexels() + p.matTexels(), bankMax);
                continue;
            }
            recordPrepared(blob, p, r);
            put(GPU_POOL_GEOMETRY, r.geomTexelOffset, p.table().texels);
            put(GPU_POOL_MATERIALS, r.matTexelOffset, p.materials);
            put(GPU_POOL_GEOMETRY, r.envTexelOffset, p.env);
            put(GPU_POOL_MATERIALS, r.envMotionTexelOffset, p.envMotion);
            used += uint64_t(p.geomTexels()) + p.matTexels() + p.envTexels() + p.envMotTexels();
            padded[GPU_POOL_GEOMETRY] += uint64_t(r.geomTexelAllocated) + r.envTexelAllocated;
            padded[GPU_POOL_MATERIALS] += uint64_t(r.matTexelAllocated) + r.envMotionTexelAllocated;
        }

        // Each bank's pages: those holding data, the headroom it is given, then the budget's say.
        const uint32_t budgetPages = std::max<uint32_t>(GPU_POOL_BANKS, uint32_t(std::min<uint64_t>(
            maxPoolPages(gpuData), dataTextureBudget(gpuData) / GPU_POOL_PAGE_BYTES)));
        const uint64_t paddedAll = std::max<uint64_t>(1, padded[0] + padded[1]);
        uint32_t want[GPU_POOL_BANKS];
        for (uint32_t bank = 0; bank < GPU_POOL_BANKS; ++bank) {
            for (uint32_t p = 0; p < bankMax; ++p)
                if (!stage[bank][p].empty()) pagesUsed[bank] = p + 1;
            pagesUsed[bank] = std::max(pagesUsed[bank], skipPages);
            if (gpuData.sparseBanks) {
                want[bank] = pagesUsed[bank];   // room past them is a page given memory when needed
            } else if (firstBuild) {
                const uint64_t floorShare = uint64_t(double(kVramFloorBytes) * double(padded[bank]) / double(paddedAll));
                want[bank] = pagesFor(std::max(padded[bank] * 16u * kFirstBuildHeadroom, floorShare));
            } else {
                want[bank] = std::max({gpuData.bankPages[bank], pagesUsed[bank] * 2u, pagesUsed[bank] + 1u});
            }
            want[bank] = std::clamp(std::max(want[bank], pagesUsed[bank]), 1u, bankMax);
        }
        // Past the budget, the bank with the most room to spare gives a page back, down to what it holds.
        while (want[0] + want[1] > budgetPages) {
            const uint32_t spare0 = want[0] - std::max(1u, pagesUsed[0]), spare1 = want[1] - std::max(1u, pagesUsed[1]);
            if (spare0 == 0 && spare1 == 0) break;
            want[spare0 >= spare1 ? 0 : 1]--;
        }
        if (pagesUsed[0] + pagesUsed[1] > budgetPages)
            core::error("voxel pool: the scene needs {} pages ({:.2f} GB), past the {:.2f} GB budget",
                        pagesUsed[0] + pagesUsed[1],
                        double(uint64_t(pagesUsed[0] + pagesUsed[1]) * GPU_POOL_PAGE_BYTES) / double(1ull << 30),
                        double(uint64_t(budgetPages) * GPU_POOL_PAGE_BYTES) / double(1ull << 30));

        resizeBanks(gpuData, want);
        for (uint32_t bank = 0; bank < GPU_POOL_BANKS; ++bank) {
            for (uint32_t p = 0; p < pagesUsed[bank]; ++p)
                uploadPoolSpan(gpuData, bank, p << GPU_POOL_PAGE_SHIFT, stage[bank][p].data(),
                               uint32_t(stage[bank][p].size() / 4));
            alloc[bank].pages.resize(gpuData.bankPages[bank]);
            gpuData.bankAlloc[bank] = std::move(alloc[bank]);
        }

        rebuildGlobalPaletteTexture(scene, gpuData);
        validateBlobRanges(scene, gpuData, "packPool");

        auto t1 = std::chrono::high_resolution_clock::now();
        core::info("voxel pool: {} blobs packed{} -- {:.1f} MB used, {:.1f} MB with padding (geometry {:.1f}, "
                   "materials {:.1f}); pages: geometry {} ({} holding data), materials {} ({}), {:.2f} GB of a "
                   "{:.2f} GB budget: {:.1f} ms",
                   live, firstBuild ? "" : " (grown)", double(used * 16) / double(1 << 20),
                   double((padded[0] + padded[1]) * 16) / double(1 << 20), double(padded[0] * 16) / double(1 << 20),
                   double(padded[1] * 16) / double(1 << 20), gpuData.bankPages[0], pagesUsed[0], gpuData.bankPages[1],
                   pagesUsed[1], double(gpuData.poolBytes()) / double(1ull << 30),
                   double(uint64_t(budgetPages) * GPU_POOL_PAGE_BYTES) / double(1ull << 30),
                   std::chrono::duration<double, std::milli>(t1 - t0).count());
    }

    // The streamed first build (D12): banks sized from the stored tables (what packPool's first build
    // would give them, before sealing shrinks anything), every live blob dirty, nothing uploaded. The
    // flushes that follow upload them at the program's rate, nearest first.
    static void startStreamedPool(projv::Scene& scene, GPUData& gpuData) {
        makeSparseBanks(gpuData);
        gpuData.blobRanges.assign(scene.geometryPool.size(), GPUBlobRange{});
        uint64_t estimate[GPU_POOL_BANKS] = {0, 0};
        uint32_t live = 0;
        for (GeometryBlob& blob : scene.geometryPool) {
            if (blob.refCount == 0) continue;
            live++;
            blob.dirty = true;
            const utils::TileTable& t = utils::blobTiles(blob);
            const uint32_t shift = 4u * std::min(blob.renderLOD, 4u);
            estimate[GPU_POOL_GEOMETRY] += uint64_t(paddedAlloc(uint32_t((t.texels.size() / 4) >> shift))) * 16u;
            estimate[GPU_POOL_MATERIALS] += uint64_t(paddedAlloc(uint32_t(((t.materials.size() + 15) / 16) >> shift))) * 16u;
        }
        const uint32_t budgetPages = std::max<uint32_t>(GPU_POOL_BANKS, uint32_t(std::min<uint64_t>(
            maxPoolPages(gpuData), dataTextureBudget(gpuData) / GPU_POOL_PAGE_BYTES)));
        uint32_t want[GPU_POOL_BANKS];
        for (uint32_t bank = 0; bank < GPU_POOL_BANKS; ++bank) {
            // Sparse: a page each, the rest given memory as the stream fills them.
            want[bank] = gpuData.sparseBanks ? 1u : std::clamp(pagesFor(estimate[bank]), 1u, GPU_POOL_MAX_BANK_PAGES);
            gpuData.bankAlloc[bank].reset(0, GPU_POOL_PAGE_SHIFT);
        }
        while (want[0] + want[1] > budgetPages && (want[0] > 1 || want[1] > 1)) want[want[0] >= want[1] ? 0 : 1]--;
        resizeBanks(gpuData, want);
        for (uint32_t bank = 0; bank < GPU_POOL_BANKS; ++bank) addPoolPages(gpuData.bankAlloc[bank], gpuData.bankPages[bank]);
        gpuData.pendingBlobs = live;
        rebuildGlobalPaletteTexture(scene, gpuData);
        core::info("voxel pool: streaming {} blobs -- pages: geometry {}, materials {} ({:.2f} GB), from {:.1f} MB "
                   "stored; {:.1f} MB a frame", live, gpuData.bankPages[0], gpuData.bankPages[1],
                   double(gpuData.poolBytes()) / double(1ull << 30),
                   double(estimate[0] + estimate[1]) / double(1 << 20),
                   double(gpuData.memory.uploadBytesPerFrame) / double(1 << 20));
    }

    static void growDataTextures(projv::Scene& scene, GPUData& gpuData) {
        gpuData.repacks++;
        packPool(scene, gpuData, false);
    }

    // Upload only blobs flagged dirty (new forks / interned chunks) to their existing or newly
    // allocated pool ranges. Returns the set of pool indices that were just uploaded (for header
    // rewrite). Returns std::nullopt when the pool is full (caller should fall back to grow).
    //
    // P6: per-blob over-allocation. Allocations use paddedAlloc() so in-place edits that grow the
    // blob slightly fit without reallocation. The reallocation check compares against the *allocated*
    // size, not the used size. When freeing, the padded allocated length is returned, not the used.
    // Large blobs being prepared off the main thread (ASYNC_PREP_BYTES). A job prepares a snapshot of its blob --
    // the table shared (shareBlobTiles), the envelope and the sealable set copied -- on a detached thread, which
    // touches nothing but its own Job; the flush uploads the result once it is done, if the blob is still what
    // was snapshotted (its contentStamp, renderLOD and sealable set), and starts it again if not.
    struct BlobPrepQueue {
        struct Job {
            uint64_t contentStamp = 0;
            uint32_t renderLOD = 0;
            std::bitset<256> sealable;
            std::atomic<bool> done{false};
            PreparedBlob out;
        };
        std::unordered_map<uint32_t, std::shared_ptr<Job>> jobs;   // by pool index
        size_t running() const {
            size_t n = 0;
            for (const auto& [b, job] : jobs) n += !job->done.load(std::memory_order_acquire);
            return n;
        }
    };

    static std::optional<std::unordered_set<uint32_t>> uploadDirtyBlobs(projv::Scene& scene, GPUData& gpuData) {
        auto t0 = std::chrono::high_resolution_clock::now();
        std::unordered_set<uint32_t> uploadedPools;
        uint32_t dirtyUploaded = 0;

        if (gpuData.blobRanges.size() < scene.geometryPool.size())
            gpuData.blobRanges.resize(scene.geometryPool.size());

        // Rebuild the global palette texture from every component's materialPalette.
        // If the palette texture changed (new components, palette growth), mark all
        // chunks headerDirty so updateDirtyHeaders rewrites every header row with
        // the current componentPaletteOffsets.
        bool paletteRebuilt = rebuildGlobalPaletteTexture(scene, gpuData);
        if (paletteRebuilt) {
            for (Chunk& c : scene.chunks) {
                if (c.alive) c.headerDirty = true;
            }
        }
        if (paletteRebuilt || !gpuData.resealComponents.empty() ||
            gpuData.componentSealable.size() != scene.components.size())
            refreshSealable(scene, gpuData);

        // Free what nothing uses any more, and list what is dirty.
        std::vector<uint32_t> dirty;
        for (size_t b = 0; b < scene.geometryPool.size(); b++) {
            GeometryBlob& blob = scene.geometryPool[b];
            GPUBlobRange& r = gpuData.blobRanges[b];
            if (blob.refCount == 0) {
                if (r.uploaded) freeBlobRanges(gpuData.bankAlloc, r);
                continue;
            }
            if (blob.dirty) dirty.push_back(uint32_t(b));
        }

        // Large blobs go to the prep queue: started here (nearest first, a few at once), uploaded from here when
        // done. Only the small ones are prepared below, on this thread.
        if (!gpuData.blobPrep) gpuData.blobPrep = std::make_shared<BlobPrepQueue>();
        BlobPrepQueue& queue = *gpuData.blobPrep;
        std::vector<std::bitset<256>> sealable;
        if (!dirty.empty()) sealable = blobSealable(scene, gpuData);
        if (gpuData.streamFocusSet && dirty.size() > 1) {
            const std::vector<float> dist = blobDistances(scene, gpuData);
            std::stable_sort(dirty.begin(), dirty.end(), [&](uint32_t x, uint32_t y) { return dist[x] < dist[y]; });
        }
        for (auto it = queue.jobs.begin(); it != queue.jobs.end();) {   // blobs no longer waiting: their jobs go
            const uint32_t b = it->first;
            const bool waiting = b < scene.geometryPool.size() && scene.geometryPool[b].refCount > 0 && scene.geometryPool[b].dirty;
            it = waiting ? std::next(it) : queue.jobs.erase(it);
        }
        std::vector<uint32_t> readyBlobs;
        std::vector<PreparedBlob> readyPrepared;
        {
            std::vector<uint32_t> small;
            for (uint32_t b : dirty) {
                const GeometryBlob& blob = scene.geometryPool[b];
                const std::bitset<256> seal = b < sealable.size() ? sealable[b] : std::bitset<256>();
                const utils::TileTable& t = utils::blobTiles(blob);
                // A GPU-edited blob is placed, not uploaded (its GpuEditable fills its range): here, at once, so the
                // range it was padded for is there for this frame's copy.
                if (blob.gpuEdited || uint64_t(t.texels.size()) * 4 + t.materials.size() < ASYNC_PREP_BYTES) {
                    small.push_back(b);
                    continue;
                }
                auto found = queue.jobs.find(b);
                const bool current = found != queue.jobs.end() && found->second->contentStamp == blob.contentStamp &&
                                     found->second->renderLOD == blob.renderLOD && found->second->sealable == seal;
                if (current) {
                    if (found->second->done.load(std::memory_order_acquire)) {
                        readyBlobs.push_back(b);
                        readyPrepared.push_back(std::move(found->second->out));
                        queue.jobs.erase(found);
                    }
                    continue;
                }
                if (found != queue.jobs.end()) queue.jobs.erase(found);   // stale: its thread finishes into nothing
                if (queue.running() >= ASYNC_PREP_THREADS) continue;
                auto job = std::make_shared<BlobPrepQueue::Job>();
                job->contentStamp = blob.contentStamp;
                job->renderLOD = blob.renderLOD;
                job->sealable = seal;
                std::thread([job, table = utils::shareBlobTiles(blob), env = blob.envelope, motion = blob.envelopeMotion]() mutable {
                    job->out = prepareSnapshot(std::move(table), job->renderLOD, &job->sealable, env, motion);
                    job->done.store(true, std::memory_order_release);
                }).detach();
                queue.jobs.emplace(b, std::move(job));
            }
            dirty.swap(small);
        }

        // With an upload rate set, this flush takes the nearest blobs that fit in it (always at least
        // one), by the size of their stored tables; the rest wait for the next flush (D12). Blobs prepared
        // off the thread count against it first.
        const uint64_t rate = gpuData.memory.uploadBytesPerFrame;
        // Whatever the rate, a flush stages at most FLUSH_STAGING_BYTES: past bgfx's per-frame staging buffer
        // (shared with the headers and the scene tables) every texture update allocates its own Vulkan
        // memory, milliseconds each -- a flush of tens of MB in thousands of updates stalled for seconds
        // (known-latent-issues #45). What does not fit waits for the next flush, drawing what it had.
        const uint64_t budget = rate ? std::min(rate, FLUSH_STAGING_BYTES) : FLUSH_STAGING_BYTES;
        uint64_t budgetLeft = budget;
        if (!readyBlobs.empty()) {
            uint64_t bytes = 0;
            size_t take = 0;
            while (take < readyBlobs.size()) {
                const uint64_t est = readyPrepared[take].bytes();
                if (take > 0 && bytes + est > budget) break;
                bytes += est;
                take++;
            }
            // What is left over keeps its result for the next flush: back in the queue, done.
            for (size_t i = take; i < readyBlobs.size(); i++) {
                auto job = std::make_shared<BlobPrepQueue::Job>();
                const GeometryBlob& blob = scene.geometryPool[readyBlobs[i]];
                job->contentStamp = blob.contentStamp;
                job->renderLOD = blob.renderLOD;
                job->sealable = readyBlobs[i] < sealable.size() ? sealable[readyBlobs[i]] : std::bitset<256>();
                job->out = std::move(readyPrepared[i]);
                job->done.store(true, std::memory_order_release);
                queue.jobs.emplace(readyBlobs[i], std::move(job));
            }
            readyBlobs.resize(take);
            readyPrepared.resize(take);
            budgetLeft = bytes >= budget ? 0 : budget - bytes;   // they go first; small blobs take what is left
        }
        if (!dirty.empty()) {
            // GPU-edited blobs first: they cost the budget nothing, and wait for no one.
            std::stable_partition(dirty.begin(), dirty.end(), [&](uint32_t b) { return scene.geometryPool[b].gpuEdited; });
            uint64_t bytes = 0;
            size_t take = 0;
            while (take < dirty.size()) {
                const GeometryBlob& blob = scene.geometryPool[dirty[take]];
                const utils::TileTable& t = utils::blobTiles(blob);
                const uint64_t est = blob.gpuEdited ? 0 : (t.texels.size() * 4 + t.materials.size()) >> (4u * std::min(blob.renderLOD, 4u));
                if ((take > 0 || !readyBlobs.empty()) && est > 0 && bytes + est > budgetLeft) break;
                bytes += est;
                take++;
            }
            dirty.resize(take);
        }

        std::vector<PreparedBlob> prepared = prepareBlobs(scene, dirty, sealable);
        const size_t firstReady = dirty.size();
        for (size_t i = 0; i < readyBlobs.size(); i++) {
            dirty.push_back(readyBlobs[i]);
            prepared.push_back(std::move(readyPrepared[i]));
        }
        // A blob prepared off the thread that this flush does not upload keeps its result for a later one.
        auto requeueOne = [&](size_t i) {
            const uint32_t b = dirty[i];
            auto job = std::make_shared<BlobPrepQueue::Job>();
            const GeometryBlob& blob = scene.geometryPool[b];
            job->contentStamp = blob.contentStamp;
            job->renderLOD = blob.renderLOD;
            job->sealable = b < sealable.size() ? sealable[b] : std::bitset<256>();
            job->out = std::move(prepared[i]);
            job->done.store(true, std::memory_order_release);
            queue.jobs.insert_or_assign(b, std::move(job));
        };
        auto requeueReady = [&](size_t from) {
            for (size_t i = std::max(from, firstReady); i < dirty.size(); i++) requeueOne(i);
        };
        if (gpuData.recentGrowFlushes > 0 && --gpuData.recentGrowFlushes == 0) gpuData.recentGrowBytes = 0;

        uint64_t staged = 0;   // the budget, by what is really uploaded (the choice above estimates)
        for (size_t i = 0; i < dirty.size(); ++i) {
            const size_t b = dirty[i];
            GeometryBlob& blob = scene.geometryPool[b];
            GPUBlobRange& r = gpuData.blobRanges[b];
            const PreparedBlob& p = prepared[i];
            const uint64_t cost = blob.gpuEdited ? 0 : p.bytes();   // (nothing of a GPU-edited blob's is uploaded)
            if (staged > 0 && cost > 0 && staged + cost > budget) {
                requeueReady(i);
                break;
            }
            staged += cost;

            // An LOD change forces a realloc even when the blob shrank. The normal test only fires
            // on growth, so without this a demoted blob would keep its old oversized range until
            // the next full repack -- and reclaiming that VRAM is the entire point of the LOD. The
            // condition is deliberately scoped to LOD changes so the editing path's realloc
            // behaviour (and its 25% growth slack) is left alone.
            bool lodChanged = r.uploaded && r.uploadedLOD != blob.renderLOD;
            bool needRealloc = !r.uploaded || p.geomTexels() > r.geomTexelAllocated
                               || p.matTexels() > r.matTexelAllocated || lodChanged
                               || p.envTexels() > r.envTexelAllocated
                               || p.envMotTexels() > r.envMotionTexelAllocated;
            if (needRealloc) {
                // The new ranges first, the old freed after: a blob that does not fit keeps drawing what
                // it had until there is room.
                const GPUBlobRange old = r;
                int full = allocBlobRanges(gpuData.bankAlloc, p, r);
                // A sparse bank grows by a page, nothing copied, and the blob takes its room at once (each bank at most
                // once: a range larger than a page fits in none).
                Grow sparseGrow = Grow::Grown;
                for (uint32_t tries = 0; full >= 0 && gpuData.sparseBanks && tries < GPU_POOL_BANKS; ++tries) {
                    sparseGrow = growBank(gpuData, uint32_t(full));
                    if (sparseGrow != Grow::Grown) break;
                    full = allocBlobRanges(gpuData.bankAlloc, p, r);
                }
                if (full >= 0) {
                    // Once per wait: while a grow is put off, every blob that does not fit meets the same full bank.
                    if (!gpuData.growDeferredLogged)
                        core::perf("uploadDirtyBlobs: bank {} full at blob {} (geom={} mat={} env={} envMot={})",
                                   full, b, p.geomTexels(), p.matTexels(), p.envTexels(), p.envMotTexels());
                    // Grown by copy: nothing more this frame (see growBank); the rest stay dirty. Deferred (no
                    // GPU memory for the copy): this blob waits and keeps drawing what it had; the next may fit.
                    const Grow grow = gpuData.sparseBanks ? (sparseGrow == Grow::Grown ? Grow::NoRoom : sparseGrow)
                                                          : growBank(gpuData, uint32_t(full));
                    if (grow == Grow::Grown) {
                        requeueReady(i);
                        break;
                    }
                    if (grow == Grow::Deferred) {
                        if (i >= firstReady) requeueOne(i);
                        continue;
                    }
                    return std::nullopt;   // no room to grow: the caller repacks
                }
                if (old.uploaded) {
                    GPUBlobRange freed = old;
                    freeBlobRanges(gpuData.bankAlloc, freed);
                }
            }
            recordPrepared(blob, p, r);

            // A GPU-edited blob's voxels are the GPU's: its GpuEditable copies its table into the range it finds
            // (graphics/gpu_edit.h), so what the CPU holds, a frame or more behind, is not sent.
            if (!blob.gpuEdited) {
                uploadPoolSpan(gpuData, GPU_POOL_GEOMETRY, r.geomTexelOffset, p.table().texels.data(), r.geomTexelLen);
                // Per-blob material bytes are local palette slots; the shader adds the header's paletteOffset.
                uploadPoolSpan(gpuData, GPU_POOL_MATERIALS, r.matTexelOffset, p.materials.data(), r.matTexelLen);
            }
            uploadPoolSpan(gpuData, GPU_POOL_GEOMETRY, r.envTexelOffset, p.env.data(), r.envTexelLen);
            uploadPoolSpan(gpuData, GPU_POOL_MATERIALS, r.envMotionTexelOffset, p.envMotion.data(), r.envMotionTexelLen);

            blob.dirty = false;
            uploadedPools.insert(static_cast<uint32_t>(b));
            dirtyUploaded++;
        }

        uint32_t pending = 0;
        for (const GeometryBlob& blob : scene.geometryPool) pending += (blob.refCount > 0 && blob.dirty) ? 1u : 0u;
        // A stream's flushes are timed, and summed up in a line when the last of it lands.
        if (rate && (dirtyUploaded || gpuData.pendingBlobs)) {
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::high_resolution_clock::now() - t0).count();
            gpuData.streamFlushes++;
            gpuData.streamTotalMs += ms;
            gpuData.streamMaxMs = std::max(gpuData.streamMaxMs, ms);
            if (pending == 0) {
                if (gpuData.streamFlushes > 1) core::info("voxel pool: streamed in {} flushes, {:.1f} ms in all, {:.1f} ms the longest",
                           gpuData.streamFlushes, gpuData.streamTotalMs, gpuData.streamMaxMs);
                gpuData.streamFlushes = 0;
                gpuData.streamTotalMs = gpuData.streamMaxMs = 0.0;
            }
        }
        gpuData.pendingBlobs = pending;

        validateBlobRanges(scene, gpuData, "uploadDirtyBlobs");

        auto t1 = std::chrono::high_resolution_clock::now();
        double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
        core_perf_every(60, "uploadDirtyBlobs: {} dirty blobs: {:.2f}ms", dirtyUploaded, ms);
        return uploadedPools;
    }

    // Recreate the header texture with larger capacity (grow fallback). Rewrites all rows from
    // current scene.chunks state. Does not touch the data textures.
    // With pre-allocation at maxSlots, this should only run during initial setup.
    static void growHeaderTexture(projv::Scene& scene, GPUData& gpuData) {
        uint32_t maxSlots = maxHeaderSlots();
        uint32_t newCap = std::min(withHeadroom(static_cast<uint32_t>(scene.chunks.size())), maxSlots);
        if (newCap <= gpuData.headerCapacity) newCap = gpuData.headerCapacity + 1024;
        if (newCap > maxSlots) newCap = maxSlots;
        // Past this the scene simply cannot be addressed; say so once rather than silently
        // dropping chunks (which is what the old single-row texture did at 8192).
        if (scene.chunks.size() > maxSlots) {
            core::error("growHeaderTexture: {} chunks exceeds the {} addressable header slots — "
                        "chunks past that will not render", scene.chunks.size(), maxSlots);
        }

        if (gpu::isValid(gpuData.headerTexture)) gpu::destroy(gpuData.headerTexture);
        gpuData.headerCapacity = newCap;

        std::vector<GPUChunkHeader> headers(newCap, degenerateHeader());
        for (ChunkHandle h = 0; h < scene.chunks.size() && h < newCap; h++) {
            const Chunk& c = scene.chunks[h];
            if (c.alive && c.geometryPoolIndex >= 0 &&
                static_cast<size_t>(c.geometryPoolIndex) < gpuData.blobRanges.size()) {
                headers[h] = makeHeader(c, gpuData.blobRanges[c.geometryPoolIndex], scene, gpuData);
            }
        }
        gpuData.headerTexture = createHeaderTexture(headers);
        if (newCap > gpuData.uploadedChunkCount)
            gpuData.uploadedChunkCount = static_cast<uint32_t>(scene.chunks.size());
        core::perf("growHeaderTexture: new capacity {}", newCap);
    }

    // Rewrite the GPU header row for chunks that are new or whose geometryPoolIndex points at a
    // freshly uploaded blob. `uploadedPools` is the set of pool indices uploaded this cycle
    // (returned by uploadDirtyBlobs). Grows the header texture if chunk count exceeds capacity.
    static void updateDirtyHeaders(projv::Scene& scene, GPUData& gpuData,
                                    const std::unordered_set<uint32_t>& uploadedPools) {
        auto t0 = std::chrono::high_resolution_clock::now();
        uint32_t updated = 0;
        // Consecutive slots in one row go up as one update, not one each: every texture update past bgfx's
        // per-frame staging buffer allocates its own Vulkan memory (milliseconds each on NVIDIA), so a first
        // build's tens of thousands of single headers stalled for a minute (known-latent-issues #45).
        HeaderRun run{gpuData.headerTexture, 0, {}};

        for (ChunkHandle h = 0; h < scene.chunks.size(); h++) {
            const Chunk& c = scene.chunks[h];
            if (!c.alive) continue;

            bool needsUpdate = (h >= gpuData.uploadedChunkCount);  // brand new chunk
            if (!needsUpdate && c.headerDirty) {
                needsUpdate = true;                       // header changed (P6 transform)
            }
            if (!needsUpdate && c.geometryPoolIndex >= 0) {
                // Existing chunk — check if its pool blob was just uploaded.
                uint32_t pIdx = static_cast<uint32_t>(c.geometryPoolIndex);
                if (uploadedPools.find(pIdx) != uploadedPools.end())
                    needsUpdate = true;
            }

            if (!needsUpdate) continue;

            if (h >= gpuData.headerCapacity) {
                // Already at the addressable ceiling: growing cannot help, and re-entering it every
                // frame would rebuild the whole texture every frame. Skip the chunk instead.
                if (gpuData.headerCapacity >= maxHeaderSlots()) continue;
                growHeaderTexture(scene, gpuData);
                // grow rewrote all headers; we're done.
                auto t1 = std::chrono::high_resolution_clock::now();
                double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
                core::perf("updateDirtyHeaders (via grow): all {} rows: {:.2f}ms", scene.chunks.size(), ms);
                return;
            }

            GPUChunkHeader hdr = degenerateHeader();
            if (c.geometryPoolIndex >= 0 &&
                static_cast<size_t>(c.geometryPoolIndex) < gpuData.blobRanges.size()) {
                hdr = makeHeader(c, gpuData.blobRanges[c.geometryPoolIndex], scene, gpuData);
            }

            run.add(h, hdr);
            scene.chunks[h].headerDirty = false;   // P6: clear after sync
            updated++;
        }
        run.flush();

        // Advance the watermark to cover all existing chunks.
        if (gpuData.uploadedChunkCount < scene.chunks.size())
            gpuData.uploadedChunkCount = static_cast<uint32_t>(scene.chunks.size());

        auto t1 = std::chrono::high_resolution_clock::now();
        double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
        core_perf_every(60, "updateDirtyHeaders: {} rows: {:.2f}ms", updated, ms);
    }

    // Build (or rebuild) the tree64/voxelType/header textures from current scene state via one contiguous
    // bulk pack + a single createTexture2D per texture. Reassigns every blob's GPU range and reseeds the
    // allocators. Destroys the old data/header textures first; leaves samplers and the small scene tables alone.
    static void buildDataAndHeaderTextures(projv::Scene& scene, GPUData& gpuData) {
        auto t0 = std::chrono::high_resolution_clock::now();
        if (gpuData.memory.uploadBytesPerFrame) startStreamedPool(scene, gpuData);
        else packPool(scene, gpuData, true);

        // Pre-allocate header texture at max possible slots so it never grows.
        uint32_t maxSlots = maxHeaderSlots();
        gpuData.headerCapacity = std::min(withHeadroom(static_cast<uint32_t>(scene.chunks.size())), maxSlots);
        if (scene.chunks.size() > static_cast<size_t>(maxSlots))
            core::error("buildDataAndHeaderTextures: {} chunks exceed header texture slot limit {}", scene.chunks.size(), maxSlots);
        std::vector<GPUChunkHeader> headers(gpuData.headerCapacity, degenerateHeader());
        for (uint32_t h = 0; h < scene.chunks.size() && h < gpuData.headerCapacity; h++) {
            const Chunk& c = scene.chunks[h];
            if (c.alive && c.geometryPoolIndex >= 0)
                headers[h] = makeHeader(c, gpuData.blobRanges[c.geometryPoolIndex], scene, gpuData);
        }
        if (gpu::isValid(gpuData.headerTexture)) gpu::destroy(gpuData.headerTexture);
        gpuData.headerTexture = createHeaderTexture(headers);
        gpuData.uploadedChunkCount = static_cast<uint32_t>(scene.chunks.size());
        auto t1 = std::chrono::high_resolution_clock::now();
        double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
        core::perf("buildDataAndHeaderTextures: {} chunks: {:.2f}ms", scene.chunks.size(), ms);
    }

    GPUData createTexturesForScene(projv::Scene& scene) {
        return createTexturesForScene(scene, VoxelMemory{});
    }

    GPUData createTexturesForScene(projv::Scene& scene, const VoxelMemory& memory) {
        core::render("createTexturesForScene: {} chunks {} grids {} blobs",
                     scene.chunks.size(), scene.grids.size(), scene.geometryPool.size());

        GPUData gpuData;
        static std::atomic<uint64_t> builds{0};
        gpuData.generation = ++builds;
        gpuData.memory = memory;

        // Single-model: fold any chunk still owning geometry (legacy loaders) into the refcounted pool
        // so the build reads only from Scene.geometryPool.
        for (Chunk& c : scene.chunks)
            if (c.alive && c.geometryPoolIndex < 0) internChunkGeometry(scene, c);

        // Buried colour (D15) is sealed unless PROJV_SEAL_BURIED=0 says otherwise.
        if (const char* seal = std::getenv("PROJV_SEAL_BURIED")) gpuData.sealBuried = std::atoi(seal) != 0;
        // Any program's first build streams with PROJV_VOXEL_UPLOAD_MB=n (n MB a frame), for testing.
        if (const char* rate = std::getenv("PROJV_VOXEL_UPLOAD_MB"))
            gpuData.memory.uploadBytesPerFrame = uint64_t(std::max(0, std::atoi(rate))) << 20;

        // 1-3. Data + header textures via the bulk pack.
        buildDataAndHeaderTextures(scene, gpuData);

        // 4. Small scene tables (gridInfo / cellMap / looseList).
        syncSceneTables(scene, gpuData);

        // 5. Samplers.
        gpuData.voxelBankSamplers[0] = gpu::createUniform("voxelBank0", gpu::UniformType::Sampler);
        gpuData.voxelBankSamplers[1] = gpu::createUniform("voxelBank1", gpu::UniformType::Sampler);
        gpuData.materialPaletteSampler = gpu::createUniform("materialPalette", gpu::UniformType::Sampler);
        gpuData.headerSampler = gpu::createUniform("headerData", gpu::UniformType::Sampler);
        gpuData.gridInfoSampler = gpu::createUniform("gridInfo", gpu::UniformType::Sampler);
        gpuData.cellMapSampler = gpu::createUniform("cellMap", gpu::UniformType::Sampler);
        gpuData.looseListSampler = gpu::createUniform("looseList", gpu::UniformType::Sampler);

        gpuData.paletteDimsUniform = gpu::createUniform("paletteDims", gpu::UniformType::Vec4);

        core::render("createTexturesForScene: done pool={} pages ({:.2f} GB) headers={} grids={} loose={}",
                     gpuData.poolPages(), double(gpuData.poolBytes()) / double(1ull << 30),
                     gpuData.headerCapacity, scene.grids.size(), scene.looseChunkCount);

        return gpuData;
    }

    void flushSceneUpdates(projv::Scene& scene, GPUData& gpuData) {
        auto t0 = std::chrono::high_resolution_clock::now();
        core_render_every(60, "flushSceneUpdates: start chunks={} blobs={}", scene.chunks.size(), scene.geometryPool.size());

        // 1. Incremental blob upload (or full grow fallback).
        auto maybePools = uploadDirtyBlobs(scene, gpuData);
        std::unordered_set<uint32_t> uploadedPools;

        if (maybePools.has_value()) {
            uploadedPools = std::move(maybePools.value());
        } else {
            core::perf("flushSceneUpdates: allocator full, growing data textures");
            core::info("========== TEXTURE RESIZE ========== chunks={} blobs={}", scene.chunks.size(), scene.geometryPool.size());
            growDataTextures(scene, gpuData);
            for (size_t b = 0; b < scene.geometryPool.size(); b++)
                if (scene.geometryPool[b].refCount > 0)
                    uploadedPools.insert(static_cast<uint32_t>(b));
        }

        // 2. Incremental header row rewrite.
        updateDirtyHeaders(scene, gpuData, uploadedPools);
        releaseEmptyPages(gpuData);

        // 3. Rebuild small scene tables (full rebuild — they are tiny).
        syncSceneTables(scene, gpuData);

        auto t1 = std::chrono::high_resolution_clock::now();
        double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
        core_perf_every_ms(2000, "flushSceneUpdates: {} pools uploaded: {:.2f}ms",
                   uploadedPools.size(), ms);
        core_render_every(60, "flushSceneUpdates: done pools={} chunks={} grids={}",
                     uploadedPools.size(), scene.chunks.size(), scene.grids.size());
    }

    void rebuildSceneTextures(projv::Scene& scene, GPUData& gpuData) {
        // 1-3. Rebuild data + header textures (destroys old, creates new).
        buildDataAndHeaderTextures(scene, gpuData);

        // 4. Rebuild small scene tables (gridInfo / cellMap / looseList).
        syncSceneTables(scene, gpuData);

        // Samplers are preserved from the initial createTexturesForScene call.
    }

    void destroyGPUData(GPUData& gpuData) {
        auto killT = [](gpu::Texture& t) { if (gpu::isValid(t)) { gpu::destroy(t); t = {}; } };
        auto killU = [](gpu::Uniform& u) { if (gpu::isValid(u)) { gpu::destroy(u); u = {}; } };
        for (gpu::Texture& bank : gpuData.voxelBanks) killT(bank);
        killT(gpuData.materialPaletteTexture);
        killT(gpuData.headerTexture);
        killT(gpuData.gridInfoTexture); killT(gpuData.cellMapTexture); killT(gpuData.looseListTexture);
        for (gpu::Uniform& sampler : gpuData.voxelBankSamplers) killU(sampler);
        killU(gpuData.materialPaletteSampler);
        killU(gpuData.headerSampler);
        killU(gpuData.gridInfoSampler); killU(gpuData.cellMapSampler); killU(gpuData.looseListSampler);
        killU(gpuData.paletteDimsUniform);
        for (gpu::RayBoxes& b : gpuData.rayBlobs) if (b.valid()) gpu::destroy(b);
        if (gpuData.rayScene.valid()) gpu::destroy(gpuData.rayScene);
        gpuData = GPUData{};
    }

    void setVoxelMemory(GPUData& gpuData, const VoxelMemory& memory) {
        if (memory.budgetBytes != gpuData.memory.budgetBytes) gpuData.bankSized[0] = gpuData.bankSized[1] = false;
        gpuData.memory = memory;
    }

    void setVoxelStreamingFocus(GPUData& gpuData, const core::vec3& position) {
        gpuData.streamFocus = position;
        gpuData.streamFocusSet = true;
    }

    uint64_t blobPoolBytes(const GPUData& gpuData, int32_t geometryPoolIndex) {
        if (geometryPoolIndex < 0 || size_t(geometryPoolIndex) >= gpuData.blobRanges.size()) return 0;
        const GPUBlobRange& r = gpuData.blobRanges[size_t(geometryPoolIndex)];
        if (!r.uploaded) return 0;
        return (uint64_t(r.geomTexelAllocated) + r.matTexelAllocated + r.envTexelAllocated + r.envMotionTexelAllocated) * 16u;
    }

    VoxelMemoryStats voxelMemoryStats(const GPUData& gpuData) {
        VoxelMemoryStats st;
        st.budgetBytes = dataTextureBudget(gpuData, true);
        for (uint32_t bank = 0; bank < GPU_POOL_BANKS; ++bank) {
            const PagedAllocator& alloc = gpuData.bankAlloc[bank];
            st.pages[bank] = gpuData.bankPages[bank];
            st.reservedBytes[bank] = uint64_t(gpuData.bankPages[bank]) * GPU_POOL_PAGE_BYTES;
            uint64_t freeTexels = 0, runs = 0, largest = 0;
            for (const RangeAllocator& page : alloc.pages) {
                for (const RangeAllocator::FreeRange& fr : page.freeList) freeTexels += fr.length;
                runs += page.largestFreeRun();
                largest = std::max<uint64_t>(largest, page.largestFreeRun());
            }
            st.freeBytes[bank] = freeTexels * 16u;
            st.allocatedBytes[bank] = uint64_t(alloc.presentCount()) * GPU_POOL_PAGE_BYTES - st.freeBytes[bank];
            st.largestFreeRunBytes[bank] = largest * 16u;
            st.fragmentation[bank] = freeTexels ? 1.0 - double(runs) / double(freeTexels) : 0.0;
        }
        for (const GPUBlobRange& r : gpuData.blobRanges) {
            if (!r.uploaded) continue;
            st.blobs++;
            st.bytesPerLevel[std::min(r.uploadedLOD, 7u)] += (uint64_t(r.geomTexelAllocated) + r.matTexelAllocated
                                                             + r.envTexelAllocated + r.envMotionTexelAllocated) * 16u;
        }
        st.pendingBlobs = gpuData.pendingBlobs;
        st.grows = gpuData.grows;
        st.repacks = gpuData.repacks;
        st.sparse = gpuData.sparseBanks;
        st.maxBankPages = maxBankPages(gpuData);
        st.commits = gpuData.commits;
        st.releases = gpuData.releases;
        return st;
    }

    void updateChunkHeader(projv::Scene& scene, GPUData& gpuData, ChunkHandle h) {
        if (h >= scene.chunks.size() || !scene.chunks[h].alive) return;
        if (!gpu::isValid(gpuData.headerTexture)) return;
        const Chunk& c = scene.chunks[h];
        GPUChunkHeader hdr = degenerateHeader();
        if (c.geometryPoolIndex >= 0 &&
            static_cast<size_t>(c.geometryPoolIndex) < gpuData.blobRanges.size()) {
            hdr = makeHeader(c, gpuData.blobRanges[c.geometryPoolIndex], scene, gpuData);
        }
        if (h >= gpuData.headerCapacity) return;
        writeHeaderTexel(gpuData.headerTexture, h, hdr);
    }
}

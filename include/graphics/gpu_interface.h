#ifndef PROJV_GPU_INTERFACE_H
#define PROJV_GPU_INTERFACE_H



#include <memory>
#include <string>
#include <cstdint>
#include <cstring>
#include <vector>
#include <type_traits>

#include "data_structures/constructedRenderer.h"
#include "data_structures/gpuData.h"
#include "data_structures/scene.h"

#include "core/log.h"

#include "bgfx/bgfx.h"

namespace projv::graphics {
    /**
     * Sets the uniform value in constructed renderer. Values are passed to the GPU automatically when the constructed renderer is performed.
     * @param constructedRenderer The constructed renderer where the values will be updated.
     * @param uniformName The name of the uniform to be updated in constructedRenderer. This corresponds to the name specified in the resource json.
     * @param data The value to set the uniform to: vec4, mat3 or mat4; float, vec2 and vec3 are widened
     * to a vec4. Const values and temporaries are fine; any other type is a compile error.
     */
    template <typename T>
    void setUniformToValue(std::shared_ptr<ConstructedRenderer> constructedRenderer, std::string uniformName, const T& data) {
        static_assert(std::is_same_v<T, float> || std::is_same_v<T, core::vec2> || std::is_same_v<T, core::vec3> ||
                          std::is_same_v<T, core::vec4> || std::is_same_v<T, core::mat3> || std::is_same_v<T, core::mat4>,
                      "setUniformToValue takes a float, vec2, vec3, vec4, mat3 or mat4");
        std::vector<uint8_t> buffer;
        if constexpr (std::is_same_v<T, float>) {
            core::trace("Function: setUniformToValue. Typename T for data is a float. float is not supported, it will be passed as a vec4");
            buffer.resize(sizeof(float[4]));
            core::vec4 temp(data, 0.0f, 0.0f, 0.0f);
            memcpy(buffer.data(), &temp, sizeof(float[4]));
        } else if constexpr (std::is_same_v<T, core::vec2>) {
            core::trace("Function: setUniformToValue. Typename T for data is a vec2. vec2 is not supported, it will be passed as a vec4");
            buffer.resize(sizeof(float[4]));
            core::vec4 temp(data.x, data.y, 0.0f, 0.0f);
            memcpy(buffer.data(), &temp, sizeof(float[4]));
        } else if constexpr (std::is_same_v<T, core::vec3>) {
            core::trace("Function: setUniformToValue. Typename T for data is a vec3. vec3 is not supported, it will be passed as a vec4");
            buffer.resize(sizeof(float[4]));
            core::vec4 temp(data.x, data.y, data.z, 0.0f);
            memcpy(buffer.data(), &temp, sizeof(float[4]));
        } else if constexpr (std::is_same_v<T, core::vec4>) {
            buffer.resize(sizeof(float[4]));
            memcpy(buffer.data(), &data, sizeof(float[4]));
        } else if constexpr (std::is_same_v<T, core::mat3>) {
            buffer.resize(sizeof(float[9]));
            memcpy(buffer.data(), &data, sizeof(float[9]));
        } else {   // mat4, by the static_assert
            buffer.resize(sizeof(float[16]));
            memcpy(buffer.data(), &data, sizeof(float[16]));
        }

        constructedRenderer->resources.uniformValues[uniformName] = std::move(buffer);
    }

    /**
     * Allows you to set the data for a texture in resources.json created with the CPUBuffer origin.
     * @param constructedRenderer The constructed renderer where the values will be updated.
     * @param textureID The texID specified in your resources.json.
     * @param data A raw char* to the data you want to set to texture to. Ensure the resolutions and formats match.
     * @param textureWidth The width of the texture you are passing. It automatically checks if they are the same and warns and resizes if not.
     * @param textureHeight The height of the texture you are passing. It automatically checks if they are the same and warns and resizes if not.
     */
    void setTextureToData(std::shared_ptr<ConstructedRenderer> constructedRenderer, uint32_t textureID, unsigned char * data, uint32_t textureWidth, uint32_t textureHeight);

    /**
     * Creates a bgfx::TextureHandle from an std::vector<uint32_t>. It is row-major, RGBA32U. Examples of how to read from it can be found in the uint32_t tree64s(int index); function in the tree64 traversal shader.
     * @param data The std::vector<uint32_t>& to create the texture based on. It is copied by bgfx.
     * @return Returns a bgfx::TextureHandle for the texture created from the data.
     */
    bgfx::TextureHandle createArbitraryTexture(std::vector<uint32_t>& data);

    /**
     * Creates a bgfx::TextureHandle from a collection of projv::GPUChunkHeader. It is row-major, RGBA32U. Examples of how to read from it can be found in the chunkHeader headers(int index); function in the tree64 traversal shader.
     * @param data The std::vector<uint32_t>& to create the texture based on. It is copied by bgfx.
     * @return Returns a bgfx::TextureHandle for the texture created from the data.
     */
    bgfx::TextureHandle createHeaderTexture(std::vector<projv::GPUChunkHeader>& headers);

    /**
     * Creates a projv::GPUData with all of the resources needed to pass a projv::Scene to the GPU.
     * Performs the bulk upload once, then seeds the persistent allocation table (suballocators,
     * blobRanges, capacities with headroom) so the incremental primitives below can mutate the pools
     * afterward without a full rebuild. Any chunk still owning geometry (geometryPoolIndex < 0) is
     * interned into the pool first, so the GPU path is single-model.
     * @param scene A projv::Scene& containing the entire scene to be rendered.
     * @return Returns a projv::GPUData containing all of the created resources for rendering.
     */
    GPUData createTexturesForScene(projv::Scene& scene);

    /**
     * createTexturesForScene with the pool's settings from the start: its budget, and, with
     * `memory.uploadBytesPerFrame` set, a first build that streams -- it makes the pool and the
     * headers and returns, and later flushSceneUpdates calls upload the scene, nearest the streaming
     * focus first. A chunk draws once its blob is uploaded. (docs/plans/scene-optimization.md D10, D12)
     */
    GPUData createTexturesForScene(projv::Scene& scene, const VoxelMemory& memory);

    /**
     * Sets the pool's budget and upload rate. A lower budget does not shrink the pool; it stops
     * it growing. Takes effect at the next flush.
     */
    void setVoxelMemory(GPUData& gpuData, const VoxelMemory& memory);

    /** Where streamed uploads start: blobs are uploaded nearest this point (world space) first. */
    void setVoxelStreamingFocus(GPUData& gpuData, const core::vec3& position);

    /** What the voxel pool holds now: pages, bytes, fragmentation, bytes per level, what is pending. */
    VoxelMemoryStats voxelMemoryStats(const GPUData& gpuData);

    /** Bytes the voxel pool holds for a blob (`scene.geometryPool` index): its ranges as allocated, padding
     *  included, so what it takes of the pool's budget. 0 while it is not uploaded. A SceneLoader's budget
     *  counts these when given them (`LoaderConfig::poolBytes`). */
    uint64_t blobPoolBytes(const GPUData& gpuData, int32_t geometryPoolIndex);

    /**
     * Rebuild data/header textures and scene tables from current CPU state, reusing an existing
     * GPUData's samplers and layout state. Destroys old data textures and creates new ones via
     * buildDataAndHeaderTextures + syncSceneTables. The caller must ensure samplers are valid
     * (first-time callers use createTexturesForScene; subsequent edits call this).
     * @param scene  The scene with edited chunks/geometry.
     * @param gpuData Existing GPUData to rebuild the texture content of (samplers preserved).
     */
    void rebuildSceneTextures(projv::Scene& scene, GPUData& gpuData);

    /**
     * P5: Incremental GPU update after utils::updateScene. Uploads only pool blobs flagged
     * dirty (new forks / interned chunks) and rewrites only the affected header rows, reusing
     * the persistent RangeAllocator / GPUBlobRange state in gpuData. Grows the data / header
     * textures only when an allocator is full (rare, amortized O(1)). The small scene tables
     * (gridInfo / cellMap / looseList) are still rebuilt in full (they are tiny).
     *
     * First-time setup is done by createTexturesForScene; subsequent edits call this instead
     * of rebuildSceneTextures.
     */
    void flushSceneUpdates(projv::Scene& scene, GPUData& gpuData);

    /**
     * Updates a single chunk's GPU header row after modifying its position or other header
     * fields. This is a lightweight direct write to the header texture — it does NOT go through
     * the full flushSceneUpdates pipeline. Useful for moving a preview chunk each frame.
     * @param scene  The scene containing the chunk.
     * @param gpuData GPU data with the header texture and blobRanges.
     * @param chunkHandle  Handle of the chunk whose header row to rewrite.
     */
    void updateChunkHeader(projv::Scene& scene, GPUData& gpuData, ChunkHandle chunkHandle);

    /**
     * Pushes one changed palette slot to the GPU: a single texel write, with no header rewrite
     * and no blob traffic. flushSceneUpdates would carry the change too, but it rebuilds the whole
     * palette texture and marks every chunk header dirty — the wrong price for something an editor
     * does on every frame of a colour drag.
     *
     * Writes the slot's whole four-word entry (colour and every material property), because at one
     * entry per texel that is the same single write either way.
     *
     * Size-preserving edits only (utils::setMaterialColor / setMaterialProperties /
     * setMaterialName). Adding or removing an entry shifts every later component's palette offset,
     * so it has to go through flushSceneUpdates instead.
     *
     * @param scene The scene holding the authoritative palette.
     * @param gpuData The GPU mirror to patch.
     * @param componentHandle The component whose palette changed.
     * @param slot The changed slot.
     */
    void updatePaletteEntry(const projv::Scene& scene, GPUData& gpuData, ComponentHandle componentHandle, uint8_t slot);

    /**
     * Destroys every texture and uniform held by a GPUData and resets its layout state. Fixes the
     * leak from repeatedly rebuilding a scene; call before reloading.
     * @param gpuData The GPU data to tear down.
     */
    void destroyGPUData(GPUData& gpuData);
}

#endif

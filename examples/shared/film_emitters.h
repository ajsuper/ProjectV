// The film renderer's emitter list (docs/plans/film-renderer.md, D13): every emissive voxel in the scene, as
// lights the GPU can draw from (ReSTIR DI). The engine keeps no such list; this builds one from the palettes
// and tile tables.
//
// Only components whose palette has an emissive entry are looked at, and in their chunks only the voxels of
// those entries. A light is chunk-relative -- the chunk's handle (its GPU header row), the voxel's local
// position, its palette slot -- so the shader places it through the chunk's live pose (a lamp on a moving
// body moves with it) and reads its emission from the palette. Each light also carries which of its six
// faces are exposed (a neon tube's inner faces are not), its power (luminance x exposed area), and an alias
// table entry (Walker 1977), so the GPU draws a light in proportion to its power with two reads.
//
// Rebuilt when any blob's voxels change (latestBlobContentStamp: a break), a chunk is added or removed, or a
// palette changes -- but each blob's own emissive voxels are cached, by its contentStamp and its component's
// palette version, so a rebuild rescans only the blobs that changed. (The first scan of a Teardown map walks
// every voxel of every chunk whose palette has an emitter: 0.7 to 2.3 s. A break is one blob.)
#pragma once

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdint>
#include <vector>

#include "core/log.h"
#include "core/math.h"
#include "data_structures/scene.h"
#include "utils/blob_voxels.h"
#include "utils/tile_table.h"

namespace film {
    struct Emitters {
        // Two RGBA32F texels a light (values are integers below 2^24 where they are ids: exact in a float):
        //   0: header row, x + 1024 y, z, palette slot + 256 x face mask (bit i: face i exposed; -x +x -y +y -z +z)
        //   1: alias probability, alias index, power, 0
        std::vector<float> texels;
        uint32_t count = 0;
        float totalPower = 0.0f;
        uint64_t builtStamp = ~0ull;
        size_t builtChunks = 0;
        uint64_t builtPalettes = 0;
        bool truncated = false;
        // Per blob (geometry pool index): its emissive voxels, local, and what they were found for.
        struct BlobLights {
            uint64_t contentStamp = 0;
            uint32_t paletteVersion = 0;
            uint32_t component = ~0u;
            struct Local { uint16_t x, y, z; uint8_t slot, faces; };
            std::vector<Local> lights;
        };
        std::vector<BlobLights> blobs;
    };

    constexpr uint32_t EMITTER_TEXTURE_WIDTH = 1024;    // texels; two a light
    constexpr uint32_t EMITTER_TEXTURE_HEIGHT = 512;
    constexpr uint32_t MAX_EMITTERS = EMITTER_TEXTURE_WIDTH / 2 * EMITTER_TEXTURE_HEIGHT;

    // A sum that changes whenever a palette does: the components' palette versions.
    inline uint64_t paletteSignature(const projv::Scene& scene) {
        uint64_t sum = scene.slots.epoch * 1000003ull;
        for (const projv::ComponentRecord& c : scene.components) sum = sum * 31ull + c.paletteVersion;
        return sum;
    }

    // Rebuilds the list if the scene's voxels, chunks or palettes changed since it was built. True when it did.
    inline bool updateEmitters(const projv::Scene& scene, Emitters& out) {
        const uint64_t stamp = projv::latestBlobContentStamp();
        const uint64_t palettes = paletteSignature(scene);
        if (stamp == out.builtStamp && scene.chunks.size() == out.builtChunks && palettes == out.builtPalettes) return false;
        const auto start = std::chrono::steady_clock::now();

        struct Light { uint32_t header, x, y, z, slot, faces; float power; };
        std::vector<Light> lights;
        static const projv::core::ivec3 faceDirs[6] = {{-1, 0, 0}, {1, 0, 0}, {0, -1, 0}, {0, 1, 0}, {0, 0, -1}, {0, 0, 1}};
        bool truncated = false;
        for (size_t h = 0; h < scene.chunks.size() && !truncated; h++) {
            const projv::Chunk& chunk = scene.chunks[h];
            if (!chunk.alive || chunk.geometryPoolIndex < 0 || chunk.componentHandle >= scene.components.size()) continue;
            const std::vector<projv::Material>& palette = scene.components[chunk.componentHandle].materialPalette;
            float slotPower[256] = {};
            bool any = false;
            for (size_t s = 0; s < palette.size() && s < 255; s++) {
                const float strength = projv::materialEmissiveStrength(palette[s]);
                if (strength <= 0.0f) continue;
                const uint32_t c = projv::materialEffectiveEmissionColor(palette[s]);
                // R10G10B10, sRGB-encoded: the luminance of the decoded colour, roughly (a power to draw by).
                auto channel = [](uint32_t v) { float f = float(v & 1023u) / 1023.0f; return f * f; };
                const float lum = 0.2126f * channel(c >> 20) + 0.7152f * channel(c >> 10) + 0.0722f * channel(c);
                slotPower[s] = strength * std::max(lum, 1e-3f);
                any = true;
            }
            if (!any) continue;
            const size_t blobIndex = size_t(chunk.geometryPoolIndex);
            const projv::GeometryBlob& blob = scene.geometryPool[blobIndex];
            if (projv::utils::blobEmpty(blob)) continue;
            if (out.blobs.size() < scene.geometryPool.size()) out.blobs.resize(scene.geometryPool.size());
            Emitters::BlobLights& cached = out.blobs[blobIndex];
            const uint32_t paletteVersion = scene.components[chunk.componentHandle].paletteVersion;
            if (cached.contentStamp != blob.contentStamp || cached.paletteVersion != paletteVersion ||
                cached.component != chunk.componentHandle) {
                cached.lights.clear();
                const projv::utils::TileTable& tiles = projv::utils::blobTiles(blob);
                projv::utils::forEachTileVoxel(tiles, [&](const projv::core::ivec3& v, uint8_t slot) {
                    if (slotPower[slot] <= 0.0f) return;
                    uint32_t faces = 0;
                    for (int f = 0; f < 6; f++)
                        if (!projv::utils::tileTableVoxel(tiles, v + faceDirs[f])) faces |= 1u << f;
                    if (faces == 0) return;   // buried: it lights nothing
                    cached.lights.push_back({uint16_t(v.x), uint16_t(v.y), uint16_t(v.z), slot, uint8_t(faces)});
                });
                cached.contentStamp = blob.contentStamp;
                cached.paletteVersion = paletteVersion;
                cached.component = chunk.componentHandle;
            }
            const float edge = chunk.header.scale / float(std::max(chunk.header.resolution, 1u));
            for (const Emitters::BlobLights::Local& l : cached.lights) {
                if (lights.size() >= MAX_EMITTERS) { truncated = true; break; }
                const float area = float(std::popcount(uint32_t(l.faces))) * edge * edge;
                lights.push_back({uint32_t(h), l.x, l.y, l.z, l.slot, l.faces, slotPower[l.slot] * area});
            }
        }

        // The alias table (Vose's method): each light's share of the power, in n equal columns.
        const size_t n = lights.size();
        std::vector<float> prob(n, 1.0f);
        std::vector<uint32_t> alias(n, 0);
        double total = 0.0;
        for (const Light& l : lights) total += l.power;
        if (n > 0 && total > 0.0) {
            std::vector<double> scaled(n);
            std::vector<uint32_t> small, large;
            for (size_t i = 0; i < n; i++) {
                scaled[i] = lights[i].power / total * double(n);
                (scaled[i] < 1.0 ? small : large).push_back(uint32_t(i));
            }
            while (!small.empty() && !large.empty()) {
                const uint32_t s = small.back(); small.pop_back();
                const uint32_t l = large.back();
                prob[s] = float(scaled[s]);
                alias[s] = l;
                scaled[l] -= 1.0 - scaled[s];
                if (scaled[l] < 1.0) { large.pop_back(); small.push_back(l); }
            }
            for (uint32_t i : large) { prob[i] = 1.0f; alias[i] = i; }
            for (uint32_t i : small) { prob[i] = 1.0f; alias[i] = i; }
        }

        out.texels.assign(size_t(std::max<size_t>(n, 1)) * 8, 0.0f);
        for (size_t i = 0; i < n; i++) {
            const Light& l = lights[i];
            float* t = &out.texels[i * 8];
            t[0] = float(l.header);
            t[1] = float(l.x + 1024u * l.y);
            t[2] = float(l.z);
            t[3] = float(l.slot + 256u * l.faces);
            t[4] = prob[i];
            t[5] = float(alias[i]);
            t[6] = l.power;
            t[7] = 0.0f;
        }
        out.count = uint32_t(n);
        out.totalPower = float(total);
        out.builtStamp = stamp;
        out.builtChunks = scene.chunks.size();
        out.builtPalettes = palettes;
        out.truncated = truncated;
        const float ms = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - start).count();
        projv::core::info("film: {} emitters (total power {:.1f}){} built in {:.1f} ms", n, total,
                          truncated ? " -- TRUNCATED at the texture's size" : "", ms);
        return true;
    }
}

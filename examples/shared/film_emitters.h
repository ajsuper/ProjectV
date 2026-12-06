// The film renderer's emitter list (docs/plans/film-renderer.md, D13): the scene's emissive voxels, as lights
// the GPU can draw from (ReSTIR DI). The engine keeps no such list; this builds one from the palettes and tile
// tables.
//
// Only components whose palette has an emissive entry are looked at, and in their chunks only the voxels of
// those entries. **A light is a brick's worth**: the exposed emissive voxels of one palette entry inside one
// 4x4x4 brick (Settings::emitterBrick: more for millimetre voxels), merged -- at their centroid, with how many of their faces are exposed towards each of the six
// axes, so the light's projected area towards any point is the voxels' own. A Teardown map has a few thousand
// such bricks; a Minecraft build voxelized with a resource pack's emission maps had over 262144 single voxels
// (the texture's size) and lost the rest, which merging brings under it. A light is chunk-relative -- the
// chunk's handle (its GPU header row), the centroid in its voxels, the palette slot -- so the shader places it
// through the chunk's live pose (a lamp on a moving body moves with it) and reads its emission from the
// palette. Each also carries its power (luminance x exposed area) and an alias-table entry (Walker 1977), so
// the GPU draws a light in proportion to its power with two reads.
//
// Rebuilt when any blob's voxels change (latestBlobContentStamp: a break), a chunk is added or removed, or a
// palette changes -- but each blob's merged lights are cached, by its contentStamp and its component's palette
// version, so a rebuild rescans only the blobs that changed (the scan) and re-places every chunk's lights and
// redraws the alias table (the assembly). The scan runs on every core, a blob a job (each scanned once, however
// many chunks share it); the assembly on the caller's thread. Both are timed and logged; FILM_EMITTER_REBUILD=1 forces the
// assembly every frame, to measure what a break costs.
#pragma once

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <thread>
#include <unordered_map>
#include <vector>

#include "core/log.h"
#include "core/math.h"
#include "data_structures/scene.h"
#include "utils/blob_voxels.h"
#include "utils/tile_table.h"

namespace film {
    constexpr uint32_t EMITTER_TEXELS = 3;                // a light's texels
    constexpr uint32_t EMITTER_TEXTURE_WIDTH = 1536;      // a multiple of EMITTER_TEXELS: no light straddles a row
    constexpr uint32_t EMITTER_TEXTURE_HEIGHT = 512;
    constexpr uint32_t MAX_EMITTERS = EMITTER_TEXTURE_WIDTH / EMITTER_TEXELS * EMITTER_TEXTURE_HEIGHT;
    constexpr int      EMITTER_BRICK = 4;                 // voxels a merged light spans, each way (Settings::emitterBrick)

    struct Emitters {
        // Three RGBA32F texels a light (ids and packed counts are integers below 2^24: exact in a float):
        //   0: header row, cx + 4096 cy, cz, palette slot   (c: the centroid in quarter voxels)
        //   1: alias probability, alias index, power, voxels merged
        //   2: exposed faces towards -x + 65 x towards +x, the same for y, for z, brick x 2048 + faces' scale
        //      (each 0..64, times the scale: a light of more than 64 faces a side stores them over it)
        std::vector<float> texels;
        uint32_t count = 0;
        uint64_t voxels = 0;            // exposed emissive voxels in all
        float totalPower = 0.0f;
        uint64_t builtStamp = ~0ull;
        size_t builtChunks = 0;
        uint64_t builtPalettes = 0;
        bool truncated = false;
        // What the last rebuild cost (CPU, milliseconds): rescanning changed blobs, then placing every light
        // and drawing the alias table.
        float scanMs = 0.0f, assembleMs = 0.0f;
        std::vector<uint32_t> hosts;    // the chunks (header rows) that carry lights: film.h watches their poses
        size_t blobsScanned = 0;
        int brick = EMITTER_BRICK;      // voxels a light spans, each way, for the lights built (a change rebuilds all)
        // Per blob and component (a blob instanced by two components is lit by each one's palette): its merged
        // lights, local, and the blob content and palette version they were found for.
        struct BlobLights {
            uint64_t contentStamp = ~0ull;
            uint32_t paletteVersion = 0;
            struct Local { uint16_t cx, cy, cz; uint8_t slot; uint16_t faces[6]; uint32_t voxels; };   // c in quarter voxels
            std::vector<Local> lights;
        };
        std::unordered_map<uint64_t, BlobLights> blobs;   // key: geometry pool index << 32 | component
    };

    // A sum that changes whenever a palette does: the components' palette versions.
    inline uint64_t paletteSignature(const projv::Scene& scene) {
        uint64_t sum = scene.slots.epoch * 1000003ull;
        for (const projv::ComponentRecord& c : scene.components) sum = sum * 31ull + c.paletteVersion;
        return sum;
    }

    // A palette entry's power per unit of exposed area: its emissive strength times its colour's luminance.
    inline float emitterSlotPower(const projv::Material& m) {
        const float strength = projv::materialEmissiveStrength(m);
        if (strength <= 0.0f) return 0.0f;
        const uint32_t c = projv::materialEffectiveEmissionColor(m);
        // R10G10B10, sRGB-encoded: the luminance of the decoded colour, roughly (a power to draw by).
        auto channel = [](uint32_t v) { float f = float(v & 1023u) / 1023.0f; return f * f; };
        const float lum = 0.2126f * channel(c >> 20) + 0.7152f * channel(c >> 10) + 0.0722f * channel(c);
        return strength * std::max(lum, 1e-3f);
    }

    // One blob's emissive voxels of the slots `emissive` marks, merged by brick and slot.
    inline void scanBlobEmitters(const projv::GeometryBlob& blob, const bool* emissive, int brick, std::vector<Emitters::BlobLights::Local>& out) {
        static const projv::core::ivec3 faceDirs[6] = {{-1, 0, 0}, {1, 0, 0}, {0, -1, 0}, {0, 1, 0}, {0, 0, -1}, {0, 0, 1}};
        struct Acc { uint32_t sx = 0, sy = 0, sz = 0, voxels = 0; uint32_t faces[6] = {}; };
        std::unordered_map<uint64_t, Acc> bricks;
        const projv::utils::TileTable& tiles = projv::utils::blobTiles(blob);
        // Most blobs of a component whose palette has an emitter hold none of its voxels: the table's material
        // bytes (every leaf voxel's and tile's slot) say so in one pass, without walking the voxels. (Lee
        // Chemicals walked 6790 blobs for 179 emissive voxels: 2.2 s on load.)
        out.clear();
        bool present = false;
        for (uint8_t s : tiles.materials)
            if (emissive[s]) { present = true; break; }
        if (!present) return;
        projv::utils::forEachTileVoxel(tiles, [&](const projv::core::ivec3& v, uint8_t slot) {
            if (!emissive[slot]) return;
            uint32_t exposed[6];
            bool any = false;
            for (int f = 0; f < 6; f++) {
                exposed[f] = projv::utils::tileTableVoxel(tiles, v + faceDirs[f]) ? 0u : 1u;
                any = any || exposed[f] != 0u;
            }
            if (!any) return;   // buried: it lights nothing
            const uint64_t key = (uint64_t(v.x / brick) & 0xFFFFull) | ((uint64_t(v.y / brick) & 0xFFFFull) << 16) |
                                 ((uint64_t(v.z / brick) & 0xFFFFull) << 32) | (uint64_t(slot) << 48);
            Acc& a = bricks[key];
            a.sx += uint32_t(4 * v.x + 2);   // voxel centres, in quarter voxels
            a.sy += uint32_t(4 * v.y + 2);
            a.sz += uint32_t(4 * v.z + 2);
            a.voxels++;
            for (int f = 0; f < 6; f++) a.faces[f] += exposed[f];
        });
        out.reserve(bricks.size());
        for (const auto& [key, a] : bricks) {
            Emitters::BlobLights::Local l{};
            l.cx = uint16_t(a.sx / a.voxels);
            l.cy = uint16_t(a.sy / a.voxels);
            l.cz = uint16_t(a.sz / a.voxels);
            l.slot = uint8_t(key >> 48);
            for (int f = 0; f < 6; f++) l.faces[f] = uint16_t(std::min(a.faces[f], 65535u));
            l.voxels = a.voxels;
            out.push_back(l);
        }
    }

    // Rebuilds the list if the scene's voxels, chunks or palettes changed since it was built. True when it did.
    // `brick`: the voxels a light spans each way. 4 by default; a scene of very fine voxels (millimetres) asks
    // for more, or its emitters pass the texture's size.
    inline bool updateEmitters(const projv::Scene& scene, Emitters& out, int brick = EMITTER_BRICK) {
        brick = std::clamp(brick, 1, 256);
        if (brick != out.brick) {   // every cached blob's lights were merged at the old size
            out.blobs.clear();
            out.builtStamp = ~0ull;
            out.brick = brick;
        }
        const uint64_t stamp = projv::latestBlobContentStamp();
        const uint64_t palettes = paletteSignature(scene);
        static const bool forced = std::getenv("FILM_EMITTER_REBUILD") != nullptr;   // measure a break's cost
        if (!forced && stamp == out.builtStamp && scene.chunks.size() == out.builtChunks && palettes == out.builtPalettes) return false;
        const bool first = out.builtStamp == ~0ull;
        using clock = std::chrono::steady_clock;
        double scanMs = 0.0;
        size_t scanned = 0;
        const auto start = clock::now();

        struct Light { uint32_t header; const Emitters::BlobLights::Local* local; float power; };
        std::vector<Light> lights;
        uint64_t voxels = 0;
        bool truncated = false;
        // Each component's slot powers, once (its chunks share them): computing them per chunk was most of the
        // assembly on a map of thousands of chunks.
        struct Slots { float power[256]; bool emissive[256]; bool any; };
        std::vector<int32_t> slotsOf(scene.components.size(), -1);
        std::vector<Slots> slotTables;
        auto slotsFor = [&](uint32_t component) -> const Slots& {
            if (slotsOf[component] < 0) {
                const std::vector<projv::Material>& palette = scene.components[component].materialPalette;
                Slots t{};
                for (size_t s = 0; s < palette.size() && s < 255; s++) {
                    t.power[s] = emitterSlotPower(palette[s]);
                    t.emissive[s] = t.power[s] > 0.0f;
                    t.any = t.any || t.emissive[s];
                }
                slotsOf[component] = int32_t(slotTables.size());
                slotTables.push_back(t);
            }
            return slotTables[size_t(slotsOf[component])];
        };
        auto live = [&](const projv::Chunk& chunk) {
            return chunk.alive && chunk.geometryPoolIndex >= 0 && chunk.componentHandle < scene.components.size();
        };

        auto keyOf = [](const projv::Chunk& chunk) { return uint64_t(chunk.geometryPoolIndex) << 32 | uint64_t(chunk.componentHandle); };

        // 1. The (blob, component) pairs whose cache is stale -- each once, however many chunks share it -- with
        // their cache entries made here, on one thread, so the workers only write into entries that exist.
        struct Job { size_t blob; uint32_t component; int32_t slots; Emitters::BlobLights* cache; };
        std::vector<Job> jobs;
        for (size_t h = 0; h < scene.chunks.size(); h++) {
            const projv::Chunk& chunk = scene.chunks[h];
            if (!live(chunk)) continue;
            const Slots& slots = slotsFor(chunk.componentHandle);
            if (!slots.any) continue;
            const projv::GeometryBlob& blob = scene.geometryPool[size_t(chunk.geometryPoolIndex)];
            if (projv::utils::blobEmpty(blob)) continue;
            Emitters::BlobLights& cached = out.blobs[keyOf(chunk)];
            const uint32_t paletteVersion = scene.components[chunk.componentHandle].paletteVersion;
            if (cached.contentStamp == blob.contentStamp && cached.paletteVersion == paletteVersion) continue;
            cached.contentStamp = blob.contentStamp;   // claimed: the next chunk sharing it finds it current
            cached.paletteVersion = paletteVersion;
            jobs.push_back({size_t(chunk.geometryPoolIndex), chunk.componentHandle, slotsOf[chunk.componentHandle], &cached});
        }
        // blobTiles may derive a blob's table on demand -- a write to that blob -- so derive them here, on one
        // thread, before the workers read them.
        for (const Job& j : jobs) (void)projv::utils::blobTiles(scene.geometryPool[j.blob]);

        // 2. Scan them on every core: each job its own blob and cache entry, nothing shared but the job counter.
        const auto s0 = clock::now();
        {
            std::atomic<size_t> next{0};
            auto work = [&] {
                for (size_t i = next++; i < jobs.size(); i = next++) {
                    const Job& j = jobs[i];
                    scanBlobEmitters(scene.geometryPool[j.blob], slotTables[size_t(j.slots)].emissive, brick, j.cache->lights);
                }
            };
            const size_t workers = std::min<size_t>(std::max(1u, std::thread::hardware_concurrency()), jobs.size());
            std::vector<std::thread> threads;
            for (size_t w = 1; w < workers; w++) threads.emplace_back(work);
            work();
            for (std::thread& t : threads) t.join();
        }
        scanMs = std::chrono::duration<double, std::milli>(clock::now() - s0).count();
        scanned = jobs.size();

        // 3. Every chunk's lights, placed.
        for (size_t h = 0; h < scene.chunks.size() && !truncated; h++) {
            const projv::Chunk& chunk = scene.chunks[h];
            if (!live(chunk)) continue;
            const Slots& slots = slotsFor(chunk.componentHandle);
            if (!slots.any) continue;
            auto found = out.blobs.find(keyOf(chunk));
            if (found == out.blobs.end()) continue;   // an empty blob
            const Emitters::BlobLights& cached = found->second;
            const float edge = chunk.header.scale / float(std::max(chunk.header.resolution, 1u));
            for (const Emitters::BlobLights::Local& l : cached.lights) {
                if (lights.size() >= MAX_EMITTERS) { truncated = true; break; }
                uint32_t faces = 0;
                for (int f = 0; f < 6; f++) faces += l.faces[f];
                lights.push_back({uint32_t(h), &l, slots.power[l.slot] * float(faces) * edge * edge});
                voxels += l.voxels;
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
            std::vector<uint32_t> under, over;   // not "small": a Windows header macro (AGENTS.md)
            for (size_t i = 0; i < n; i++) {
                scaled[i] = lights[i].power / total * double(n);
                (scaled[i] < 1.0 ? under : over).push_back(uint32_t(i));
            }
            while (!under.empty() && !over.empty()) {
                const uint32_t s = under.back(); under.pop_back();
                const uint32_t l = over.back();
                prob[s] = float(scaled[s]);
                alias[s] = l;
                scaled[l] -= 1.0 - scaled[s];
                if (scaled[l] < 1.0) { over.pop_back(); under.push_back(l); }
            }
            for (uint32_t i : over) { prob[i] = 1.0f; alias[i] = i; }
            for (uint32_t i : under) { prob[i] = 1.0f; alias[i] = i; }
        }

        out.texels.assign(size_t(std::max<size_t>(n, 1)) * EMITTER_TEXELS * 4, 0.0f);
        for (size_t i = 0; i < n; i++) {
            const Emitters::BlobLights::Local& l = *lights[i].local;
            float* t = &out.texels[i * EMITTER_TEXELS * 4];
            t[0] = float(lights[i].header);
            t[1] = float(uint32_t(l.cx) + 4096u * uint32_t(l.cy));
            t[2] = float(l.cz);
            t[3] = float(l.slot);
            t[4] = prob[i];
            t[5] = float(alias[i]);
            t[6] = lights[i].power;
            t[7] = float(l.voxels);
            // At most 64 faces a side fit the packing: more are stored over a scale (rounded, never to none).
            uint32_t most = 0;
            for (int f = 0; f < 6; f++) most = std::max<uint32_t>(most, l.faces[f]);
            const uint32_t scale = std::max(1u, (most + 63u) / 64u);
            uint32_t f6[6];
            for (int f = 0; f < 6; f++) f6[f] = l.faces[f] == 0 ? 0u : std::clamp((l.faces[f] + scale / 2u) / scale, 1u, 64u);
            t[8] = float(f6[0] + 65u * f6[1]);
            t[9] = float(f6[2] + 65u * f6[3]);
            t[10] = float(f6[4] + 65u * f6[5]);
            t[11] = float(uint32_t(brick) * 2048u + scale);
        }
        const double totalMs = std::chrono::duration<double, std::milli>(clock::now() - start).count();
        out.count = uint32_t(n);
        out.voxels = voxels;
        out.hosts.clear();
        for (size_t i = 0; i < n; i++)
            if (out.hosts.empty() || out.hosts.back() != lights[i].header) out.hosts.push_back(lights[i].header);
        out.totalPower = float(total);
        out.builtStamp = stamp;
        out.builtChunks = scene.chunks.size();
        out.builtPalettes = palettes;
        out.truncated = truncated;
        out.scanMs = float(scanMs);
        out.assembleMs = float(totalMs - scanMs);
        out.blobsScanned = scanned;
        static uint32_t logged = 0;
        if (!forced || first || (logged++ % 120) == 0)
            projv::core::info("film: {} lights from {} emissive voxels{}; scan {:.1f} ms ({} blobs), assembly {:.2f} ms, {} KB",
                              n, voxels, truncated ? " -- TRUNCATED at the texture's size" : "", scanMs, scanned,
                              out.assembleMs, (n * EMITTER_TEXELS * 16 + 1023) / 1024);
        return true;
    }
}

// projv_voxel_report: what a scene's voxels cost on the GPU, and what coarser levels would cost.
//
//   projv_voxel_report <compose folder> [more folders...] [--levels N] [--no-surface]
//
// For every live blob it takes the tile table the GPU is given (utils::blobTiles) and splits it into
// the parts the data textures hold: the dense masks and starts, the leaves, and the material bytes,
// plus the padding gpu_interface.cpp's paddedAlloc adds. It counts solid and surface voxels (a solid
// voxel with an empty face neighbour), and with --levels the same costs for each coarser level
// (downsampleTileTable), which is what a stored pyramid would hold (docs/plans/scene-optimization.md).
// CPU only: no window, no GPU.
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "data_structures/scene.h"
#include "data_structures/voxel.h"
#include "utils/blob_voxels.h"
#include "utils/compose_io.h"
#include "utils/tile_table.h"

using namespace projv;

namespace {
    // gpu_interface.cpp's paddedAlloc, kept in step by hand (it is file-local there).
    uint64_t paddedAlloc(uint64_t needed) { return needed < 4096 ? needed : needed + needed / 4; }

    struct Cost {
        uint64_t blobs = 0, instances = 0;
        uint64_t maskTexels = 0, leafTexels = 0, materialBytes = 0, paddedBytes = 0;
        uint64_t uniformLeaves = 0, mixedLeaves = 0, solidMixedLeaves = 0;
        uint64_t fullBlocks = 0, fullBricks = 0;
        uint64_t solid = 0, surface = 0, buriedMixedBricks = 0;

        uint64_t geometryBytes() const { return (maskTexels + leafTexels) * 16; }
        uint64_t bytes() const { return geometryBytes() + materialBytes; }
        void add(const Cost& o) {
            blobs += o.blobs; instances += o.instances; maskTexels += o.maskTexels; leafTexels += o.leafTexels;
            materialBytes += o.materialBytes; paddedBytes += o.paddedBytes; uniformLeaves += o.uniformLeaves;
            mixedLeaves += o.mixedLeaves; solidMixedLeaves += o.solidMixedLeaves; fullBlocks += o.fullBlocks; fullBricks += o.fullBricks;
            solid += o.solid; surface += o.surface; buriedMixedBricks += o.buriedMixedBricks;
        }
    };

    // Surface voxels (a solid voxel with an empty face neighbour), and the bricks that are solid, of more
    // than one material, and have no surface voxel: buried, so their colours cannot be seen until an edit
    // opens them.
    void surfaceVoxels(const utils::TileTable& t, uint64_t& surface, uint64_t& buriedMixed) {
        static const core::ivec3 kDirs[6] = {{1,0,0},{-1,0,0},{0,1,0},{0,-1,0},{0,0,1},{0,0,-1}};
        struct Brick { uint32_t solid = 0, surface = 0; int first = -1; bool mixed = false; };
        std::unordered_map<uint64_t, Brick> bricks;
        const int res = int(t.resolution);
        surface = 0;
        utils::forEachTileVoxel(t, [&](const core::ivec3& p, uint8_t slot) {
            const core::ivec3 b = p / 4;
            Brick& br = bricks[(uint64_t(b.x) << 42) | (uint64_t(b.y) << 21) | uint64_t(b.z)];
            br.solid++;
            if (br.first < 0) br.first = slot; else if (br.first != slot) br.mixed = true;
            for (const core::ivec3& d : kDirs) {
                core::ivec3 q = p + d;
                if (q.x < 0 || q.y < 0 || q.z < 0 || q.x >= res || q.y >= res || q.z >= res
                    || !utils::tileTableVoxel(t, q)) { surface++; br.surface++; return; }
            }
        });
        buriedMixed = 0;
        for (const auto& [key, br] : bricks)
            if (br.solid == 64 && br.mixed && br.surface == 0) buriedMixed++;
    }

    Cost measure(const utils::TileTable& t, bool surface) {
        Cost c;
        c.blobs = 1;
        const uint64_t texels = t.texels.size() / 4;
        c.maskTexels = t.leafStart <= texels ? t.leafStart : texels;
        c.leafTexels = texels - c.maskTexels;
        c.materialBytes = t.materials.size();
        c.paddedBytes = paddedAlloc(texels) * 16 + paddedAlloc((t.materials.size() + 3) / 4) * 4;
        for (uint64_t i = c.maskTexels; i < texels; ++i) {
            if (tree64LeafIsUniform(t.texels[i * 4 + 2])) { c.uniformLeaves++; continue; }
            c.mixedLeaves++;
            // A solid brick of more than one material: tiles cannot hold it, so it is a leaf and 64 bytes.
            if (t.texels[i * 4] == 0xFFFFFFFFu && t.texels[i * 4 + 1] == 0xFFFFFFFFu) c.solidMixedLeaves++;
        }
        c.fullBlocks = t.fullBlocks;
        c.fullBricks = t.fullBricks;
        c.solid = utils::tileTableVoxelCount(t);
        if (surface) surfaceVoxels(t, c.surface, c.buriedMixedBricks);
        return c;
    }

    void print(const char* name, const Cost& c) {
        const double mb = 1.0 / (1 << 20);
        const uint64_t leaves = c.uniformLeaves + c.mixedLeaves;
        std::printf("  %-8s blobs %7llu  geometry %9.1f MB (masks %5.1f%%)  materials %8.1f MB  "
                    "material share %4.1f%%  padded +%4.1f%%\n",
                    name, (unsigned long long)c.blobs, c.geometryBytes() * mb,
                    c.geometryBytes() ? 100.0 * c.maskTexels * 16 / c.geometryBytes() : 0.0,
                    c.materialBytes * mb, c.bytes() ? 100.0 * c.materialBytes / c.bytes() : 0.0,
                    c.bytes() ? 100.0 * (double(c.paddedBytes) - c.bytes()) / c.bytes() : 0.0);
        std::printf("           leaves %llu (uniform %4.1f%%, solid but mixed %4.1f%%)  full bricks %llu  full blocks %llu  "
                    "solid %llu  surface %llu",
                    (unsigned long long)leaves, leaves ? 100.0 * c.uniformLeaves / leaves : 0.0,
                    leaves ? 100.0 * c.solidMixedLeaves / leaves : 0.0,
                    (unsigned long long)c.fullBricks, (unsigned long long)c.fullBlocks,
                    (unsigned long long)c.solid, (unsigned long long)c.surface);
        if (c.surface) std::printf("  -> %.2f B per surface voxel\n           buried solid mixed bricks %llu"
                                   " (as tiles: %.1f MB less)", double(c.bytes()) / c.surface,
                                   (unsigned long long)c.buriedMixedBricks, c.buriedMixedBricks * 79.0 * mb);
        std::printf("\n");
    }
}

int main(int argc, char** argv) {
    std::vector<std::string> folders;
    uint32_t levels = 0;
    bool surface = true;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--levels" && i + 1 < argc) levels = uint32_t(std::atoi(argv[++i]));
        else if (a == "--no-surface") surface = false;
        else folders.push_back(a);
    }
    if (folders.empty()) {
        std::fprintf(stderr, "usage: projv_voxel_report <compose folder>... [--levels N] [--no-surface]\n");
        return 2;
    }

    for (const std::string& folder : folders) {
        Scene scene = utils::loadComposeFromDisk(folder);
        std::vector<int32_t> live;
        uint64_t instances = 0;
        for (size_t b = 0; b < scene.geometryPool.size(); ++b)
            if (scene.geometryPool[b].refCount > 0) { live.push_back(int32_t(b)); instances += scene.geometryPool[b].refCount; }

        std::vector<std::vector<Cost>> perThread;
        const unsigned threads = std::max(1u, std::thread::hardware_concurrency());
        perThread.assign(threads, std::vector<Cost>(levels + 1));
        std::atomic<size_t> next{0};
        std::vector<std::thread> pool;
        for (unsigned w = 0; w < threads; ++w) {
            pool.emplace_back([&, w] {
                for (size_t i; (i = next++) < live.size();) {
                    const utils::TileTable& full = utils::blobTiles(scene.geometryPool[size_t(live[i])]);
                    perThread[w][0].add(measure(full, surface));
                    for (uint32_t l = 1; l <= levels; ++l) {
                        if (clampRenderLOD(full.resolution, l) < l) break;   // already at the 4^3 floor
                        perThread[w][l].add(measure(utils::downsampleTileTable(full, l), surface));
                    }
                }
            });
        }
        for (std::thread& t : pool) t.join();

        std::vector<Cost> total(levels + 1);
        for (const auto& per : perThread)
            for (uint32_t l = 0; l <= levels; ++l) total[l].add(per[l]);

        std::printf("%s: %zu blobs, %llu instances\n", folder.c_str(), live.size(), (unsigned long long)instances);
        for (uint32_t l = 0; l <= levels; ++l) {
            char name[16];
            std::snprintf(name, sizeof name, "level %u", l);
            print(name, total[l]);
        }
    }
    return 0;
}

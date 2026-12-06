// models.h -- the ultra-res demo's scanned models (docs/plans/scanned-models.md): a solid model's sparse signed
// distance field, made from its glTF (cgltf) and colour texture (stb_image) at the run's lattice spacing, and
// cached on disk under the model, the cell and a hash of its source files, so a new --voxel-mm or a changed
// model is made again and anything else loads.
//
// Include after stb_image.h's definition and with CGLTF_IMPLEMENTATION defined once (main.cpp).

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include <glm/gtc/type_ptr.hpp>

#include "cgltf.h"
#include "diorama.h"

namespace ultra::models {
    using projv::core::ivec3;
    using projv::core::vec3;

    constexpr uint32_t FORMAT = 5;   // what the cache holds; a change makes every model again
    constexpr uint32_t MAGIC = 0x4c4f5355u;   // "USOL"

    inline uint64_t fnv(const void* data, size_t n, uint64_t h = 1469598103934665603ull) {
        const auto* b = static_cast<const uint8_t*>(data);
        for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 1099511628211ull;
        return h;
    }
    // The model's source: every file in its folder, by name, hashed.
    inline uint64_t sourceHash(const std::filesystem::path& folder) {
        std::vector<std::filesystem::path> files;
        for (const auto& e : std::filesystem::recursive_directory_iterator(folder))
            if (e.is_regular_file()) files.push_back(e.path());
        std::sort(files.begin(), files.end());
        uint64_t h = fnv(&FORMAT, sizeof FORMAT);
        for (const auto& f : files) {
            const std::string rel = std::filesystem::relative(f, folder).generic_string();
            h = fnv(rel.data(), rel.size(), h);
            std::ifstream in(f, std::ios::binary);
            std::vector<char> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            h = fnv(bytes.data(), bytes.size(), h);
        }
        return h;
    }

    // ---- The mesh ----

    struct Mesh {
        std::vector<vec3> positions;
        std::vector<glm::vec2> uvs;
        std::vector<uint32_t> indices;    // three a triangle
        std::vector<int> texture;         // a triangle's colour texture (index into textures), -1 none
        struct Texture { int w = 0, h = 0; std::vector<uint8_t> rgb; };
        std::vector<Texture> textures;
    };

    inline bool loadMesh(const std::filesystem::path& gltf, Mesh& mesh) {
        cgltf_options options{};
        cgltf_data* data = nullptr;
        if (cgltf_parse_file(&options, gltf.string().c_str(), &data) != cgltf_result_success) return false;
        if (cgltf_load_buffers(&options, data, gltf.string().c_str()) != cgltf_result_success) { cgltf_free(data); return false; }
        std::map<const cgltf_image*, int> images;
        auto textureOf = [&](const cgltf_material* material) -> int {
            if (!material || !material->has_pbr_metallic_roughness) return -1;
            const cgltf_texture* t = material->pbr_metallic_roughness.base_color_texture.texture;
            if (!t || !t->image || !t->image->uri) return -1;
            if (auto it = images.find(t->image); it != images.end()) return it->second;
            Mesh::Texture tex;
            const std::string path = (gltf.parent_path() / t->image->uri).string();
            int channels = 0;
            if (stbi_uc* px = stbi_load(path.c_str(), &tex.w, &tex.h, &channels, 3)) {
                tex.rgb.assign(px, px + size_t(tex.w) * size_t(tex.h) * 3);
                stbi_image_free(px);
            }
            const int index = tex.rgb.empty() ? -1 : int(mesh.textures.size());
            if (index >= 0) mesh.textures.push_back(std::move(tex));
            images[t->image] = index;
            return index;
        };
        for (cgltf_size n = 0; n < data->nodes_count; n++) {
            const cgltf_node& node = data->nodes[n];
            if (!node.mesh) continue;
            float world[16];
            cgltf_node_transform_world(&node, world);
            const glm::mat4 M = glm::make_mat4(world);
            for (cgltf_size p = 0; p < node.mesh->primitives_count; p++) {
                const cgltf_primitive& prim = node.mesh->primitives[p];
                if (prim.type != cgltf_primitive_type_triangles) continue;
                const cgltf_accessor *pos = nullptr, *uv = nullptr;
                for (cgltf_size a = 0; a < prim.attributes_count; a++) {
                    if (prim.attributes[a].type == cgltf_attribute_type_position) pos = prim.attributes[a].data;
                    if (prim.attributes[a].type == cgltf_attribute_type_texcoord && prim.attributes[a].index == 0) uv = prim.attributes[a].data;
                }
                if (!pos) continue;
                const uint32_t base = uint32_t(mesh.positions.size());
                for (cgltf_size v = 0; v < pos->count; v++) {
                    float x[3] = {0, 0, 0}, t[2] = {0, 0};
                    cgltf_accessor_read_float(pos, v, x, 3);
                    if (uv) cgltf_accessor_read_float(uv, v, t, 2);
                    mesh.positions.push_back(vec3(M * glm::vec4(x[0], x[1], x[2], 1.0f)));
                    mesh.uvs.push_back(glm::vec2(t[0], t[1]));
                }
                const int tex = textureOf(prim.material);
                const cgltf_size count = prim.indices ? prim.indices->count : pos->count;
                for (cgltf_size i = 0; i + 2 < count; i += 3) {
                    for (int k = 0; k < 3; k++)
                        mesh.indices.push_back(base + uint32_t(prim.indices ? cgltf_accessor_read_index(prim.indices, i + k) : i + k));
                    mesh.texture.push_back(tex);
                }
            }
        }
        cgltf_free(data);
        return !mesh.indices.empty();
    }

    // ---- The distance field ----

    // The point of triangle abc nearest p (Ericson, Real-Time Collision Detection 5.1.5), its barycentrics, and
    // which feature it lies on: 0 the face, 1..3 a vertex (a, b, c), 4..6 an edge (ab, bc, ca).
    inline vec3 nearestOnTriangle(vec3 p, vec3 a, vec3 b, vec3 c, vec3& bary, int& feature) {
        const vec3 ab = b - a, ac = c - a, ap = p - a;
        const float d1 = glm::dot(ab, ap), d2 = glm::dot(ac, ap);
        if (d1 <= 0.0f && d2 <= 0.0f) { bary = vec3(1, 0, 0); feature = 1; return a; }
        const vec3 bp = p - b;
        const float d3 = glm::dot(ab, bp), d4 = glm::dot(ac, bp);
        if (d3 >= 0.0f && d4 <= d3) { bary = vec3(0, 1, 0); feature = 2; return b; }
        const float vc = d1 * d4 - d3 * d2;
        if (vc <= 0.0f && d1 >= 0.0f && d3 <= 0.0f) {
            const float v = d1 / (d1 - d3);
            bary = vec3(1 - v, v, 0); feature = 4; return a + v * ab;
        }
        const vec3 cp = p - c;
        const float d5 = glm::dot(ab, cp), d6 = glm::dot(ac, cp);
        if (d6 >= 0.0f && d5 <= d6) { bary = vec3(0, 0, 1); feature = 3; return c; }
        const float vb = d5 * d2 - d1 * d6;
        if (vb <= 0.0f && d2 >= 0.0f && d6 <= 0.0f) {
            const float w = d2 / (d2 - d6);
            bary = vec3(1 - w, 0, w); feature = 6; return a + w * ac;
        }
        const float va = d3 * d6 - d5 * d4;
        if (va <= 0.0f && (d4 - d3) >= 0.0f && (d5 - d6) >= 0.0f) {
            const float w = (d4 - d3) / ((d4 - d3) + (d5 - d6));
            bary = vec3(0, 1 - w, w); feature = 5; return b + w * (c - b);
        }
        const float denom = 1.0f / (va + vb + vc);
        const float v = vb * denom, w = vc * denom;
        bary = vec3(1 - v - w, v, w);
        feature = 0;
        return a + ab * v + ac * w;
    }

    // The field from a mesh: cells of `cell` metres, distances clamped to `band`. The sign of a cell near the
    // surface by the angle-weighted pseudo-normal of the feature nearest it (Baerentzen and Aanaes), so seams and
    // edges sign right; bricks the surface does not reach, inside or outside by columns from the top.
    inline SolidModel buildSolid(const Mesh& mesh, float cell, unsigned threads) {
        SolidModel s;
        s.cell = cell;
        s.band = 3.0f * cell;
        // Welded vertices (photogrammetry meshes split them at UV seams), for the pseudo-normals.
        std::vector<uint32_t> weld(mesh.positions.size());
        {
            std::unordered_map<uint64_t, uint32_t> at;
            for (size_t i = 0; i < mesh.positions.size(); i++) {
                const ivec3 q = ivec3(glm::round(mesh.positions[i] * 1.0e5f));
                const uint64_t key = (uint64_t(uint32_t(q.x)) * 73856093ull) ^ (uint64_t(uint32_t(q.y)) * 19349663ull) ^ (uint64_t(uint32_t(q.z)) * 83492791ull);
                weld[i] = at.emplace(key, uint32_t(i)).first->second;
            }
        }
        const size_t triangles = mesh.indices.size() / 3;
        std::vector<vec3> faceNormal(triangles), vertexNormal(mesh.positions.size(), vec3(0.0f));
        std::unordered_map<uint64_t, vec3> edgeNormal;
        std::unordered_map<uint64_t, int> edgeFaces;
        auto edgeKey = [&](uint32_t a, uint32_t b) {
            a = weld[a]; b = weld[b];
            if (a > b) std::swap(a, b);
            return (uint64_t(a) << 32) | b;
        };
        s.lo = vec3(std::numeric_limits<float>::max());
        s.hi = vec3(std::numeric_limits<float>::lowest());
        for (size_t t = 0; t < triangles; t++) {
            const uint32_t i0 = mesh.indices[3 * t], i1 = mesh.indices[3 * t + 1], i2 = mesh.indices[3 * t + 2];
            const vec3 a = mesh.positions[i0], b = mesh.positions[i1], c = mesh.positions[i2];
            s.lo = glm::min(s.lo, glm::min(a, glm::min(b, c)));
            s.hi = glm::max(s.hi, glm::max(a, glm::max(b, c)));
            const vec3 n = glm::cross(b - a, c - a);
            const float len = glm::length(n);
            faceNormal[t] = len > 0.0f ? n / len : vec3(0.0f);
            const uint32_t idx[3] = {i0, i1, i2};
            const vec3 p[3] = {a, b, c};
            for (int k = 0; k < 3; k++) {
                const vec3 e1 = p[(k + 1) % 3] - p[k], e2 = p[(k + 2) % 3] - p[k];
                const float l1 = glm::length(e1), l2 = glm::length(e2);
                if (l1 > 0.0f && l2 > 0.0f) {
                    const float angle = std::acos(std::clamp(glm::dot(e1, e2) / (l1 * l2), -1.0f, 1.0f));
                    vertexNormal[weld[idx[k]]] += angle * faceNormal[t];
                }
                edgeNormal[edgeKey(idx[k], idx[(k + 1) % 3])] += faceNormal[t];
                edgeFaces[edgeKey(idx[k], idx[(k + 1) % 3])]++;
            }
        }
        for (const auto& [key, faces] : edgeFaces)
            if (faces == 1) { s.open = true; break; }
        // The grid: the bounds and the band, and a cell more.
        const float margin = s.band + cell;
        s.origin = s.lo - vec3(margin);
        s.bricks = glm::max(ivec3(1), ivec3(glm::ceil((s.hi - s.lo + vec3(2.0f * margin)) / (8.0f * cell))));
        const size_t brickCount = size_t(s.bricks.x) * size_t(s.bricks.y) * size_t(s.bricks.z);
        // Each brick's triangles: those within the band of it.
        std::vector<std::vector<uint32_t>> byBrick(brickCount);
        for (size_t t = 0; t < triangles; t++) {
            const vec3 a = mesh.positions[mesh.indices[3 * t]], b = mesh.positions[mesh.indices[3 * t + 1]], c = mesh.positions[mesh.indices[3 * t + 2]];
            const vec3 lo = glm::min(a, glm::min(b, c)) - vec3(s.band), hi = glm::max(a, glm::max(b, c)) + vec3(s.band);
            const ivec3 b0 = glm::clamp(ivec3(glm::floor((lo - s.origin) / (8.0f * cell))), ivec3(0), s.bricks - 1);
            const ivec3 b1 = glm::clamp(ivec3(glm::floor((hi - s.origin) / (8.0f * cell))), ivec3(0), s.bricks - 1);
            for (int z = b0.z; z <= b1.z; z++)
                for (int y = b0.y; y <= b1.y; y++)
                    for (int x = b0.x; x <= b1.x; x++) byBrick[s.brickIndex(ivec3(x, y, z))].push_back(uint32_t(t));
        }
        s.brickOf.assign(brickCount, SolidModel::OUTSIDE);
        std::vector<size_t> surface;
        for (size_t i = 0; i < brickCount; i++)
            if (!byBrick[i].empty()) {
                s.brickOf[i] = int32_t(surface.size());
                surface.push_back(i);
            }
        s.dist.assign(surface.size() * 512, 0);
        s.slots.assign(surface.size() * 512, 0);
        std::atomic<size_t> next{0};
        auto work = [&] {
            for (size_t k; (k = next.fetch_add(1)) < surface.size();) {
                const size_t i = surface[k];
                const ivec3 b(int(i % size_t(s.bricks.x)), int((i / size_t(s.bricks.x)) % size_t(s.bricks.y)),
                              int(i / (size_t(s.bricks.x) * size_t(s.bricks.y))));
                for (int c = 0; c < 512; c++) {
                    const ivec3 l(c & 7, (c >> 3) & 7, c >> 6);
                    const vec3 p = s.origin + (vec3(b * 8 + l) + vec3(0.5f)) * cell;
                    float best = std::numeric_limits<float>::max();
                    uint32_t bestTri = 0;
                    int bestFeature = 0;
                    vec3 bestPoint(0.0f), bestBary(0.0f);
                    for (uint32_t t : byBrick[i]) {
                        vec3 bary;
                        int feature;
                        const vec3 q = nearestOnTriangle(p, mesh.positions[mesh.indices[3 * t]], mesh.positions[mesh.indices[3 * t + 1]],
                                                         mesh.positions[mesh.indices[3 * t + 2]], bary, feature);
                        const vec3 dq = p - q;
                        const float d2 = glm::dot(dq, dq);
                        if (d2 < best) { best = d2; bestTri = t; bestFeature = feature; bestPoint = q; bestBary = bary; }
                    }
                    const uint32_t* tri = &mesh.indices[3 * size_t(bestTri)];
                    vec3 normal = faceNormal[bestTri];
                    if (bestFeature >= 1 && bestFeature <= 3) normal = vertexNormal[weld[tri[bestFeature - 1]]];
                    else if (bestFeature >= 4) normal = edgeNormal[edgeKey(tri[bestFeature - 4], tri[(bestFeature - 3) % 3])];
                    const float distance = std::sqrt(best);
                    const float inside = glm::dot(p - bestPoint, normal) < 0.0f ? 1.0f : -1.0f;
                    const float density = std::clamp(inside * distance, -s.band, s.band);
                    s.dist[k * 512 + size_t(c)] = int8_t(std::lround(density / s.band * 127.0f));
                    // The colour of the nearest surface, for every cell in the band: a voxel the relief or the
                    // rounding puts a little off the mesh must still find its colour, not the brick's.
                    const int tex = mesh.texture[bestTri];
                    if (tex >= 0) {
                        const glm::vec2 uv = bestBary.x * mesh.uvs[tri[0]] + bestBary.y * mesh.uvs[tri[1]] + bestBary.z * mesh.uvs[tri[2]];
                        const Mesh::Texture& T = mesh.textures[size_t(tex)];
                        const int x = std::clamp(int((uv.x - std::floor(uv.x)) * float(T.w)), 0, T.w - 1);
                        const int y = std::clamp(int((uv.y - std::floor(uv.y)) * float(T.h)), 0, T.h - 1);
                        const uint8_t* px = &T.rgb[(size_t(y) * size_t(T.w) + size_t(x)) * 3];
                        uint8_t slot = nearestSlot(px[0], px[1], px[2]);
                        s.slots[k * 512 + size_t(c)] = slot ? slot : 1;
                    }
                }
            }
        };
        std::vector<std::thread> pool;
        for (unsigned t = 1; t < std::max(1u, threads); t++) pool.emplace_back(work);
        work();
        for (std::thread& t : pool) t.join();
        // The bricks the surface does not reach, column by column from the top: outside above the first surface
        // brick, then inside or outside as the most of that surface brick's lowest layer of cells is. Not a flood
        // fill from the grid's edge: photogrammetry scans are often open underneath (namaqualand_boulder_02 is), and
        // a flood would come in through the hole and hollow the rock out. Below an open bottom it reads as inside,
        // which is in the ground the model is sunk into.
        for (int z = 0; z < s.bricks.z; z++)
            for (int x = 0; x < s.bricks.x; x++) {
                bool inside = false;
                for (int y = s.bricks.y - 1; y >= 0; y--) {
                    const size_t i = s.brickIndex(ivec3(x, y, z));
                    const int32_t k = s.brickOf[i];
                    if (k >= 0) {
                        int balance = 0;
                        for (int c = 0; c < 64; c++) {   // y = 0: the cells l.x + 8 * l.z
                            const int8_t q = s.dist[size_t(k) * 512 + size_t((c & 7) + 64 * (c >> 3))];
                            balance += q > 0 ? 1 : (q < 0 ? -1 : 0);
                        }
                        inside = balance > 0;
                    } else
                        s.brickOf[i] = inside ? SolidModel::INSIDE : SolidModel::OUTSIDE;
                }
            }
        // Each cell's steps (Chebyshev, capped at 255) to the nearest cell inside the band: a two-pass chamfer
        // over every cell of the grid, the cells inside the band its seeds.
        const ivec3 cells = s.bricks * 8;
        const size_t cellCount = size_t(cells.x) * size_t(cells.y) * size_t(cells.z);
        std::vector<uint8_t> steps(cellCount, 255);
        auto cellIndex = [&](int x, int y, int z) { return size_t(x) + size_t(cells.x) * (size_t(y) + size_t(cells.y) * size_t(z)); };
        for (size_t k = 0; k < surface.size(); k++) {
            const size_t i = surface[k];
            const ivec3 b(int(i % size_t(s.bricks.x)), int((i / size_t(s.bricks.x)) % size_t(s.bricks.y)),
                          int(i / (size_t(s.bricks.x) * size_t(s.bricks.y))));
            for (int c = 0; c < 512; c++) {
                const int8_t q = s.dist[k * 512 + size_t(c)];
                if (q > -127 && q < 127) steps[cellIndex(b.x * 8 + (c & 7), b.y * 8 + ((c >> 3) & 7), b.z * 8 + (c >> 6))] = 0;
            }
        }
        for (int pass = 0; pass < 2; pass++) {
            const int dir = pass == 0 ? 1 : -1;
            const int z0 = pass == 0 ? 0 : cells.z - 1, z1 = pass == 0 ? cells.z : -1;
            const int y0 = pass == 0 ? 0 : cells.y - 1, y1 = pass == 0 ? cells.y : -1;
            const int x0 = pass == 0 ? 0 : cells.x - 1, x1 = pass == 0 ? cells.x : -1;
            for (int z = z0; z != z1; z += dir)
                for (int y = y0; y != y1; y += dir)
                    for (int x = x0; x != x1; x += dir) {
                        uint8_t& here = steps[cellIndex(x, y, z)];
                        if (here == 0) continue;
                        int best = here;
                        // The 13 neighbours already passed in this sweep's order.
                        for (int dz = -1; dz <= 0; dz++)
                            for (int dy = -1; dy <= 1; dy++)
                                for (int dx = -1; dx <= 1; dx++) {
                                    if (dz == 0 && (dy > 0 || (dy == 0 && dx >= 0))) continue;
                                    const int nx = x + dx * dir, ny = y + dy * dir, nz = z + dz * dir;
                                    if (nx < 0 || ny < 0 || nz < 0 || nx >= cells.x || ny >= cells.y || nz >= cells.z) continue;
                                    best = std::min(best, int(steps[cellIndex(nx, ny, nz)]) + 1);
                                }
                        here = uint8_t(std::min(best, 255));
                    }
        }
        s.steps.assign(surface.size() * 512, 0);
        s.brickSteps.assign(brickCount, 0);
        for (size_t i = 0; i < brickCount; i++) {
            const ivec3 b(int(i % size_t(s.bricks.x)), int((i / size_t(s.bricks.x)) % size_t(s.bricks.y)),
                          int(i / (size_t(s.bricks.x) * size_t(s.bricks.y))));
            uint8_t fewest = 255;
            for (int c = 0; c < 512; c++) {
                const uint8_t k = steps[cellIndex(b.x * 8 + (c & 7), b.y * 8 + ((c >> 3) & 7), b.z * 8 + (c >> 6))];
                fewest = std::min(fewest, k);
                if (s.brickOf[i] >= 0) s.steps[size_t(s.brickOf[i]) * 512 + size_t(c)] = k;
            }
            s.brickSteps[i] = fewest;
        }
        return s;
    }

    // ---- The cache ----

    template <typename T>
    void put(std::ofstream& out, const T& v) { out.write(reinterpret_cast<const char*>(&v), sizeof v); }
    template <typename T>
    bool get(std::ifstream& in, T& v) { return bool(in.read(reinterpret_cast<char*>(&v), sizeof v)); }
    template <typename T>
    void putVector(std::ofstream& out, const std::vector<T>& v) {
        put(out, uint64_t(v.size()));
        out.write(reinterpret_cast<const char*>(v.data()), std::streamsize(v.size() * sizeof(T)));
    }
    template <typename T>
    bool getVector(std::ifstream& in, std::vector<T>& v) {
        uint64_t n = 0;
        if (!get(in, n) || n > (1ull << 32)) return false;
        v.resize(size_t(n));
        return bool(in.read(reinterpret_cast<char*>(v.data()), std::streamsize(v.size() * sizeof(T))));
    }

    inline bool save(const std::filesystem::path& path, const SolidModel& s) {
        std::filesystem::create_directories(path.parent_path());
        const std::filesystem::path partial = path.string() + ".partial";
        {
            std::ofstream out(partial, std::ios::binary);
            if (!out) return false;
            put(out, MAGIC); put(out, FORMAT);
            put(out, s.cell); put(out, s.band); put(out, s.origin); put(out, s.bricks); put(out, s.lo); put(out, s.hi);
            putVector(out, s.brickOf); putVector(out, s.dist); putVector(out, s.slots); putVector(out, s.steps); putVector(out, s.brickSteps); put(out, uint8_t(s.open));
            if (!out) return false;
        }
        std::error_code e;
        std::filesystem::rename(partial, path, e);   // whole or not at all
        return !e;
    }
    inline bool load(const std::filesystem::path& path, SolidModel& s) {
        std::ifstream in(path, std::ios::binary);
        uint32_t magic = 0, format = 0;
        if (!in || !get(in, magic) || !get(in, format) || magic != MAGIC || format != FORMAT) return false;
        if (!get(in, s.cell) || !get(in, s.band) || !get(in, s.origin) || !get(in, s.bricks) || !get(in, s.lo) || !get(in, s.hi)) return false;
        if (!getVector(in, s.brickOf) || !getVector(in, s.dist) || !getVector(in, s.slots) || !getVector(in, s.steps) || !getVector(in, s.brickSteps)) return false;
        uint8_t open = 0;
        if (!get(in, open)) return false;
        s.open = open != 0;
        const size_t bricks = size_t(s.bricks.x) * size_t(s.bricks.y) * size_t(s.bricks.z);
        if (s.brickOf.size() != bricks || s.brickSteps.size() != bricks || s.dist.size() != s.slots.size() || s.steps.size() != s.dist.size() ||
            s.dist.size() % 512 != 0) return false;
        for (int32_t k : s.brickOf)
            if (k >= int32_t(s.dist.size() / 512) || k < SolidModel::INSIDE) return false;
        return true;
    }

    // The solid model in folder `models/<name>` (its <name>.gltf), at cell `cell`: from the cache if it holds
    // this source at this cell, else made (and saved). nullptr if the model cannot be read.
    inline std::shared_ptr<const SolidModel> solid(const std::filesystem::path& models, const std::string& name, float cell,
                                                   const std::filesystem::path& cache, unsigned threads, bool& made) {
        made = false;
        const std::filesystem::path folder = models / name;
        if (!std::filesystem::exists(folder / (name + ".gltf"))) return nullptr;
        const uint64_t hash = fnv(&cell, sizeof cell, sourceHash(folder));
        char tag[64];
        std::snprintf(tag, sizeof tag, "_%dum_%016llx.sdf", int(std::lround(cell * 1.0e6f)), static_cast<unsigned long long>(hash));
        const std::filesystem::path path = cache / (name + tag);
        auto s = std::make_shared<SolidModel>();
        if (load(path, *s)) return s;
        Mesh mesh;
        if (!loadMesh(folder / (name + ".gltf"), mesh)) return nullptr;
        *s = buildSolid(mesh, cell, threads);
        made = true;
        // Other voxel sizes stay in the cache: each is still good for runs at its size.
        save(path, *s);
        return s;
    }
}

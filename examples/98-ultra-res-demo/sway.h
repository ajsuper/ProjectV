#pragma once
// The diorama's plants moved by the wind, by moving their voxels: each plant's prims bent by a wind field and drawn
// again into voxels, several times a second, in chunks of their own beside the full-detail blocks (sway_layer.h).
//
// Nothing is warped at render time: the renderer marches ordinary tile tables. A plant bends because each of its prims'
// points moves, and points two prims share move alike -- so a blade's five pieces, a tree's limbs and the leaves on them
// stay joined however far they go. That is what a per-voxel displacement cannot do past a voxel or two; here the motion
// can be centimetres.
//   herbs, vines  bend by distance from the root, squared: stiff at the foot, loose at the tip
//   trees         bend by their give (Prim::fa, fb, from Diorama::limb): none in the trunk and the thick limbs, which
//                 are not moved at all (they stay in the blocks), toward all of it at the twigs' tips
//
// The plants are drawn in groups, each moved and drawn at one moment of the wind, and each group whole: the small
// plants by where they stand (a GROUP_CELL square of ground), each tree on its own. A group's chunks are placed to fit
// it (its prims' boxes, and as far as they can move), so groups overlap a little but never share a plant -- and so
// can be drawn again at any moment, each on its own, without a plant tearing where two chunks meet.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <map>
#include <tuple>
#include <vector>

#include "diorama.h"

namespace ultra::sway {
    // A blow (left click): a cone of air from `from` along `dir`, `range` long, `radius` wide at its mouth and widening by
    // `spread` a metre. What is in it bends downstream and out from its middle -- a jet: a herb laid nearly flat (blowReach),
    // a tree's twigs centimetres -- buffeted, not steady. It
    // rises fast when it is turned on, and when it is turned off falls away, each plant springing back past where it
    // stood, at its own pace.
    struct Blow {
        bool on = false;
        vec3 from{0.0f}, dir{0.0f, 0.0f, -1.0f};
        float range = 1.4f, radius = 0.08f, spread = 0.4f;
        float changed = -1e9f;   // when it was last turned on or off (the sway's clock)
        float level = 0.0f;      // how strong it was then, 0 to 1
        // How strong it is at time t, 0 to 1 (before the spring back).
        float at(float t) const {
            const float since = std::max(0.0f, t - changed);
            return on ? level + (1.0f - level) * (1.0f - std::exp(-since / 0.12f)) : level * std::exp(-since / 0.5f);
        }
        bool blowing(float t) const { return on || at(t) > 0.01f; }
        // Turned on or off at time t (it carries on from how strong it is).
        void set(bool now, float t) {
            if (now == on) return;
            level = at(t);
            changed = t;
            on = now;
        }
        // Where p is in the cone, as how hard it is blown there (0 outside, 1 on its axis near the mouth) and which way
        // (along the ground: down the cone and out from its middle).
        float field(vec3 p, vec3& push) const {
            const vec3 rel = p - from;
            const float along = glm::dot(rel, dir);
            if (along <= 0.0f || along > range) return 0.0f;
            const vec3 perp = rel - dir * along;
            const float pd = glm::length(perp), r = radius + spread * along;
            if (pd >= r) return 0.0f;
            auto smooth = [](float a, float b, float x) { const float u = std::clamp((x - a) / (b - a), 0.0f, 1.0f); return u * u * (3.0f - 2.0f * u); };
            const float fall = (1.0f - smooth(0.6f * r, r, pd)) * (1.0f - smooth(0.7f * range, range, along));
            vec3 h = vec3(dir.x, 0.0f, dir.z) + 0.8f * (pd / r) * vec3(perp.x, 0.0f, perp.z) / std::max(pd, 1e-5f);
            const float l = glm::length(h);
            if (l < 1e-4f) return 0.0f;
            push = h / std::max(l, 1.0f);
            return fall;
        }
    };

    // The wind: where it blows (radians round from +x toward +z, as the sun), how hard (0 still, 1 a breeze, 2 a gale),
    // and its gusts -- fronts `gustWave` metres apart crossing the ground at `gustSpeed`.
    struct Wind {
        float strength = 1.0f;
        float heading = 0.6f;
        float gustWave = 2.0f, gustSpeed = 0.6f;
        float voxel = 0.001f;   // the world's finest voxel: how far things go is counted in them
        // How much of the motion is the wind's gusts, shared by neighbours, rather than each plant's own swing: 1 the
        // gust fronts lean whole patches together, 0 every plant moves on its own.
        float coherence = 0.0f;
        Blow blow;
    };
    constexpr float MAX_STRENGTH = 3.0f;   // what the groups' chunks leave room for

    // How far a plant's loosest point goes at strength 1 and a full gust, in voxels: a few, the thin things least. More
    // and a drawing's step from the last reads as a jump, not a sway (the voxels can only move whole).
    inline float tipVoxels(const Diorama::Plant& pl) {
        switch (pl.kind) {
            case Diorama::HERB: return pl.reach < 0.08f ? 4.0f : 7.0f;   // a clover or a blade 4, a fern or a flower 7
            case Diorama::VINE: return 6.0f;
            case Diorama::TREE: return pl.reach < 0.25f ? 6.0f : 9.0f;   // a bush's twigs 6, a tree's 9
        }
        return 0.0f;
    }
    // Each plant its own: a number in [0, 1) from its phase, k picking which.
    inline float own01(const Diorama::Plant& pl, float k) {
        const float x = pl.phase * k;
        return x - std::floor(x);
    }
    // How far this plant goes, of its kind's tipVoxels: 0.7 to 1.3, so no two patches move alike.
    inline float bigness(const Diorama::Plant& pl) { return 0.7f + 0.6f * own01(pl, 5.77f); }
    // Its own swing: grass quicker, trees slow (radians a second), each plant 0.75 to 1.25 of its kind's.
    inline float swing(const Diorama::Plant& pl) {
        float s = 1.0f;
        switch (pl.kind) {
            case Diorama::HERB: s = 3.0f + 0.05f / std::max(pl.reach, 0.01f); break;
            case Diorama::VINE: s = 1.8f; break;
            case Diorama::TREE: s = 1.3f + 0.25f / std::max(pl.reach, 0.1f); break;
        }
        return s * (0.75f + 0.5f * own01(pl, 3.183f));
    }
    constexpr float FLUTTER = 0.3f;   // a leaf's own bob along its face, voxels (its turn, leafTurn, is the most of it)
    constexpr float MAX_TURN = 1.6f;  // the most a leaf turns, radians (what the groups' chunks leave room for)
    // How far the blow takes a plant's loosest point, metres: a herb or a vine most of its height (laid over: its stem
    // keeps its length, so its tip comes down as it goes), a tree's twigs a few centimetres.
    inline float blowReach(const Diorama::Plant& pl) {
        return pl.kind == Diorama::TREE ? (pl.reach < 0.25f ? 0.04f : 0.06f) : 0.9f * pl.reach;
    }

    // The farthest any point of `pl` can move in `w`: what its group's chunks leave room for.
    inline float reachOfMotion(const Diorama::Plant& pl, const Wind& w) {
        return w.strength * (1.3f * 1.25f * tipVoxels(pl) + FLUTTER) * w.voxel + w.voxel + blowReach(pl);
    }

    // Where point `p` of plant `pl` (its give `flex`, for a tree) has moved to at time `t`, as an offset.
    // The blow on plant `pl` at point p (its give `give`), as an offset: a herb blown by where its middle is, whole; a
    // tree by the point, so a limb in the cone bends and one out of it does not.
    inline vec3 blowOffset(const Diorama::Plant& pl, vec3 p, float give, const Wind& w, float t) {
        const Blow& b = w.blow;
        if (!b.blowing(t) || give <= 0.0f) return vec3(0.0f);
        vec3 push;
        const vec3 where = pl.kind == Diorama::TREE ? p : pl.root + vec3(0.0f, 0.5f * pl.reach, 0.0f);
        const float fall = b.field(where, push);
        if (fall <= 0.0f) return vec3(0.0f);
        float level = b.at(t);
        if (!b.on) level *= std::cos(1.6f * swing(pl) * std::max(0.0f, t - b.changed));   // springing back, past where it stood
        // Held over by it, with a shiver: the jet's churn small and quick, each plant out of step. A herb or a vine is
        // pinned (a few percent), a tree's twigs shake more.
        const float ph = pl.phase;
        const float shake = pl.kind == Diorama::TREE ? 1.0f : 0.35f;
        const float churn = 1.0f - shake * (0.1f + 0.06f * std::sin(41.0f * t + 2.0f * ph) + 0.04f * std::sin(67.0f * t + 5.0f * ph));
        const vec3 side(-push.z, 0.0f, push.x);
        const vec3 way = push + side * (shake * 0.06f * std::sin(53.0f * t + 3.0f * ph));
        return way * (blowReach(pl) * std::min(1.0f, 0.85f * bigness(pl) + 0.15f) * give * std::min(1.0f, 1.3f * fall) * level * churn);
    }

    inline vec3 offset(const Diorama::Plant& pl, vec3 p, float flex, const Wind& w, float t) {
        if (w.strength <= 0.0f && !w.blow.blowing(t)) return vec3(0.0f);
        const vec3 rel = p - pl.root;
        const float len = glm::length(rel);
        const bool tree = pl.kind == Diorama::TREE;
        float give;
        if (tree) {
            if (flex <= 0.0f) return vec3(0.0f);
            give = flex;
        } else {
            if (len < 1e-5f) return vec3(0.0f);
            const float s = std::min(len / pl.reach, 1.0f);
            give = s * s;
        }
        const float amount = w.strength * tipVoxels(pl) * bigness(pl) * w.voxel * give;
        const float dx = std::cos(w.heading), dz = std::sin(w.heading);
        const float along = pl.root.x * dx + pl.root.z * dz;
        // A gust front crossing the ground, a slower swell under it, and the plant's own swing on top -- a tree's
        // varying through its crown (smoothly with the point, so what is joined moves alike), its limbs out of step.
        const float front = 0.5f + 0.5f * std::sin(6.2832f * (along - w.gustSpeed * t) / w.gustWave);
        const float swell = 0.75f + 0.25f * std::sin(0.41f * t + 0.7f * along);
        const float within = tree ? 9.0f * (p.x + 0.6f * p.y + 0.8f * p.z) : 0.0f;
        const float sw = swing(pl);   // a sway and a quicker, smaller one on it: never quite the same twice
        const float own = 0.75f * std::sin(sw * t + pl.phase + within) + 0.25f * std::sin(2.71f * sw * t + 1.3f * pl.phase + within);
        const float c = std::clamp(w.coherence, 0.0f, 1.0f);
        const float push = glm::mix(0.5f + 0.5f * own, (0.25f + 0.75f * front * front) * swell * (0.75f + 0.25f * own), c);
        const float across = 0.3f * std::sin(1.37f * swing(pl) * t + 1.7f * pl.phase + 1.3f * within) * glm::mix(1.0f, 0.4f + 0.6f * front, c);
        vec3 d(amount * (push * dx - across * dz), 0.0f, amount * (push * dz + across * dx));
        d += blowOffset(pl, p, give, w, t);
        // No further than the groups' chunks leave room for (the strongest wind's reach).
        const float cap = MAX_STRENGTH * 1.25f * 1.3f * tipVoxels(pl) * w.voxel + blowReach(pl), h = std::sqrt(d.x * d.x + d.z * d.z);
        if (h > cap) d *= cap / h;
        const float hx = d.x, hz = d.z;
        // Bent, a herb's point comes back toward the root (a stem keeps its length): a blade pushed over sinks, a vine's
        // end swings up.
        if (!tree && len > 1e-5f) {
            const float h2 = std::min(hx * hx + hz * hz, 0.9f * len * len);
            d -= rel / len * (0.5f * h2 / len);
        }
        return d;
    }

    // Prim `i` of the diorama as it is at time `t`: its points moved with its plant, a leaf fluttering on its own too.
    inline Prim moved(const Diorama& d, uint32_t i, const Wind& w, float t) {
        Prim q = d.prims[i];
        const Diorama::Plant& pl = d.plants[d.primPlant[i]];
        switch (q.kind) {
            case Prim::CAPSULE:
            case Prim::BLADE:
            case Prim::PRISM: {
                q.da = offset(pl, q.a, q.fa, w, t);
                q.db = offset(pl, q.b, q.fb, w, t);
                q.a += q.da;
                q.b += q.db;
                if (q.kind != Prim::CAPSULE) {   // the strip's width stays square to it
                    const vec3 ab = q.b - q.a;
                    const float l = glm::length(ab);
                    if (l > 1e-7f) {
                        const vec3 dir = ab / l;
                        const vec3 axis = q.axis - dir * glm::dot(q.axis, dir);
                        if (glm::length(axis) > 1e-5f) q.axis = glm::normalize(axis);
                    }
                }
                break;
            }
            case Prim::LEAF: {
                const float ph = float(hash(int(i), 0, 0, 0xf1u) & 1023u) / 1023.0f * 6.2832f;
                const float gustiness = std::min(w.strength, 2.0f);
                q.da = offset(pl, q.a, q.fa, w, t) + q.b * (FLUTTER * w.voxel * gustiness * std::sin(11.0f * t + ph));
                q.a += q.da;
                q.db = q.da;
                // It turns a little about its own axes: the light on it flickers as a real leaf's does.
                const vec3 across = glm::cross(q.b, q.axis);
                const vec3 n = glm::normalize(q.b + gustiness * (0.28f * std::sin(7.3f * t + ph) * q.axis +
                                                                 0.22f * std::sin(5.1f * t + 1.9f * ph) * across));
                q.b = n;
                const vec3 axis = q.axis - n * glm::dot(q.axis, n);
                if (glm::length(axis) > 1e-5f) q.axis = glm::normalize(axis);
                break;
            }
            case Prim::CAP:
                q.da = q.db = offset(pl, q.a, q.fa, w, t);
                q.a += q.da;
                break;
        }
        return q;
    }

    // How far leaf `i` has moved at time `t` -- its plant's bend and its own flutter, as moved() has it, without the
    // turn: a leaf is drawn once where it was made and moved by whole voxels (LeafCache), not drawn again.
    // Where it is moved from: its stalk's end, which the stalk moves alike, so the leaf stays on it as it turns.
    inline vec3 leafHinge(const Prim& q) { return q.a - q.axis * q.ra; }
    inline vec3 leafShift(const Diorama& d, uint32_t i, const Wind& w, float t) {
        const Prim& q = d.prims[i];
        const Diorama::Plant& pl = d.plants[d.primPlant[i]];
        const float ph = float(hash(int(i), 0, 0, 0xf1u) & 1023u) / 1023.0f * 6.2832f;
        return offset(pl, leafHinge(q), q.fa, w, t) + q.b * (FLUTTER * w.voxel * std::min(w.strength, 2.0f) * std::sin(7.0f * t + ph));
    }
    // A turn of `angle` radians about unit axis `a`.
    inline glm::mat3 turnAbout(vec3 a, float angle) {
        const float c = std::cos(angle), s = std::sin(angle), k = 1.0f - c;
        return glm::mat3(c + a.x * a.x * k,       a.y * a.x * k + a.z * s, a.z * a.x * k - a.y * s,
                         a.x * a.y * k - a.z * s, c + a.y * a.y * k,       a.z * a.y * k + a.x * s,
                         a.x * a.z * k + a.y * s, a.y * a.z * k - a.x * s, c + a.z * a.z * k);
    }
    // How leaf `i` is turned at time `t`, about its stalk's end: it pitches (its tip up and down), twists about its
    // midrib (showing its edge, then its face) and swings a little aside -- each leaf at its own pace and its own size
    // of it, two waves to each so it never quite repeats. The wind makes it more.
    inline glm::mat3 leafTurn(const Diorama& d, uint32_t i, const Wind& w, float t) {
        if (w.strength <= 0.0f && !w.blow.blowing(t)) return glm::mat3(1.0f);
        const Prim& q = d.prims[i];
        const uint32_t h = hash(int(i), 0, 0, 0x7a11u);
        auto unit = [&](int k) { return float((h >> (8 * k)) & 255u) / 255.0f; };
        const float ph = 6.2832f * unit(0), f = 0.7f + 0.8f * unit(1), big = 0.6f + 0.8f * unit(2);
        // Blown, it flaps: a quick wave on top, as hard as the blow is where it hangs.
        float blown = 0.0f;
        vec3 push(0.0f);
        if (w.blow.blowing(t)) blown = w.blow.field(leafHinge(q), push) * w.blow.at(t);
        // Its own sway fades as the blow holds it.
        const float amp = std::min(0.7f * MAX_TURN, (w.strength > 0.0f ? 0.12f + 0.16f * w.strength : 0.0f) * big) *
                          (1.0f - 0.85f * std::min(blown, 1.0f));
        const vec3 across = glm::cross(q.b, q.axis);
        // Held, it shivers: small and quick.
        const float flap = 0.12f * blown;
        const float pitch = amp * (0.65f * std::sin(3.1f * f * t + ph) + 0.35f * std::sin(7.9f * f * t + 2.3f * ph)) +
                            flap * std::sin(43.0f * f * t + 1.1f * ph);
        const float roll = 1.3f * amp * (0.7f * std::sin(4.3f * f * t + 1.7f * ph) + 0.3f * std::sin(11.1f * f * t + 0.6f * ph)) +
                           1.5f * flap * std::sin(59.0f * f * t + 0.3f * ph);
        const float yaw = 0.5f * amp * std::sin(2.2f * f * t + 2.9f * ph);
        glm::mat3 r = turnAbout(q.b, yaw) * turnAbout(across, pitch) * turnAbout(q.axis, std::clamp(roll, -0.6f * MAX_TURN, 0.6f * MAX_TURN));
        if (blown > 0.0f) {   // streamed: its tip swung toward downstream, most of the way, as a flag's
            const vec3 hinge = glm::cross(q.axis, push);
            const float s = glm::length(hinge);
            if (s > 1e-4f) {
                const float toward = std::atan2(s, glm::dot(q.axis, push));
                r = turnAbout(hinge / s, std::min(0.9f * std::min(blown, 1.0f) * toward, 0.6f * MAX_TURN)) * r;
            }
        }
        return r;
    }

    // A group's leaves drawn once, where they were made, as voxels to move by whole voxels: a leaf is small and is not
    // bent (only carried and fluttered), and drawing one -- a curled sheet a voxel thick, tested voxel by voxel -- is the
    // dearest thing a group does. Made by the first buildGroup to need it; the group's alone after (one worker at a time).
    struct LeafCache {
        bool made = false;
        struct Leaf {
            ivec3 anchor{0};                 // in voxels from the world's origin
            std::vector<uint32_t> voxels;    // x | y << 8 | z << 16 | slot << 24, from the anchor
            ivec3 lo{0}, hi{0};              // their box, from the anchor
            vec3 hinge{0.0f};                // what it turns about (leafHinge), in voxels from the anchor
        };
        std::vector<int32_t> leafOf;         // per prim of the group: its leaf, -1 not a leaf
        std::vector<Leaf> leaves;
    };

    // A group's chunks' voxels across: a metre at 1 mm, so a group is one chunk. The flush's cost is by the chunk (a
    // few texture updates each, ~10 us apiece), not by the byte, and a table holds only the box its voxels fill.
    constexpr uint32_t CHUNK = 1024;
    // The points a turned leaf's voxel is splatted at: 4 (a tetrahedron's corners: no holes seen, a fifth faster) or 8 (a cube; ULTRA_LEAF_SAMPLES).
    inline int leafSamples = 4;
    constexpr float GROUP_CELL = 0.256f;     // the small plants are grouped by the square of ground they stand in (the default)

    // Plants drawn together, at one moment: their moving prims (in the diorama's order), the grid of chunks that holds
    // them wherever they move to, and where the group is (for its distance to the camera, and which block it is drawn
    // over: the one its plants stand in).
    struct Group {
        std::vector<uint32_t> prims;
        ivec3 origin{0};    // the chunk grid's corner, in voxels from the world's origin
        ivec3 chunks{1};    // per axis
        vec3 centre{0.0f};
        ivec3 cell{0};      // the block
        bool tree = false;
        size_t chunkCount() const { return size_t(chunks.x) * size_t(chunks.y) * size_t(chunks.z); }
    };

    // The diorama's moving plants as groups: the small plants by the square they stand in, a tree's moving pieces
    // (Diorama::primUnit) by the square they start from -- each piece whole, with whatever stands there.
    inline std::vector<Group> makeGroups(const World& world, float groupCell = GROUP_CELL) {
        const Diorama& d = *world.diorama;
        const float vox = world.voxel, cell = world.cell();
        Wind widest;
        widest.strength = MAX_STRENGTH;
        widest.voxel = vox;
        struct Bucket { std::vector<uint32_t> prims; vec3 anchors{0.0f}; int count = 0; bool trees = false; };
        std::map<std::tuple<int, int, int>, Bucket> byKey;
        auto square = [&](vec3 p) {
            const ivec3 sq = ivec3(glm::floor((p - world.origin) / groupCell));
            return std::tuple<int, int, int>{sq.x, sq.y, sq.z};
        };
        for (uint32_t p = 0; p < uint32_t(d.plants.size()); p++) {
            const Diorama::Plant& pl = d.plants[p];
            if (pl.kind != Diorama::TREE) {
                Bucket& b = byKey[square(pl.root)];
                for (uint32_t i = pl.first; i < pl.first + pl.count; i++)
                    if (d.primPlant[i] == p) b.prims.push_back(i);
                b.anchors += pl.root;
                b.count++;
                continue;
            }
            std::map<uint32_t, std::vector<uint32_t>> pieces;   // unit: prims (a tree's still parts are in no unit)
            for (uint32_t i = pl.first; i < pl.first + pl.count; i++)
                if (d.primPlant[i] == p) pieces[d.primUnit[i]].push_back(i);
            for (auto& [unit, list] : pieces) {
                const vec3 start = d.prims[list.front()].a;
                Bucket& b = byKey[square(start)];
                b.prims.insert(b.prims.end(), list.begin(), list.end());
                b.anchors += start;
                b.count++;
                b.trees = true;
            }
        }
        std::vector<Group> groups;
        for (auto& [key, b] : byKey) {
            if (b.prims.empty()) continue;
            Group g;
            g.prims = std::move(b.prims);
            std::sort(g.prims.begin(), g.prims.end());
            vec3 lo(1e9f), hi(-1e9f);
            for (uint32_t i : g.prims) {
                float m = reachOfMotion(d.plants[d.primPlant[i]], widest);
                if (d.prims[i].kind == Prim::LEAF) m += 2.0f * d.prims[i].ra * MAX_TURN;   // its tip, turned about its stalk
                vec3 plo, phi;
                d.prims[i].box(vox, plo, phi);
                lo = glm::min(lo, plo - vec3(m));
                hi = glm::max(hi, phi + vec3(m));
            }
            g.tree = b.trees;
            g.cell = ivec3(glm::floor((b.anchors / float(b.count) - world.origin) / cell));
            g.origin = ivec3(glm::floor((lo - world.origin) / vox)) - ivec3(1);
            g.origin -= ((g.origin % 2) + 2) % 2;   // even: its chunks' corner on the 2 mm grid too (buildGroup's lod 1)
            const ivec3 span = ivec3(glm::ceil((hi - world.origin) / vox)) + ivec3(1) - g.origin;
            g.chunks = (span + ivec3(int(CHUNK) - 1)) / int(CHUNK);
            g.centre = 0.5f * (lo + hi);
            groups.push_back(std::move(g));
        }
        return groups;
    }

    // Where buildGroup's time goes (--sway-bench, one thread): by plant kind, and by phase.
    struct Profile {
        double moveMs = 0.0, binMs = 0.0, encodeMs = 0.0;
        double stampMs[3] = {}, voxels[3] = {}, stamps[3] = {};
    };

    // Group `g`'s chunks' voxels (x fastest), its prims as they are at time `t`, or where they were made when `still`.
    // An empty chunk is an empty table.
    inline std::vector<projv::utils::TileTable> buildGroup(const World& world, const Group& g, const Wind& w, float t, bool still,
                                                           LeafCache* cache = nullptr, uint64_t* voxelsOut = nullptr,
                                                           Profile* prof = nullptr, uint32_t lod = 0) {
        using Clock = std::chrono::steady_clock;
        auto since = [](Clock::time_point a) { return std::chrono::duration<double, std::milli>(Clock::now() - a).count(); };
        auto t0 = Clock::now();
        const Diorama& d = *world.diorama;
        // At `lod` 1 its voxels are twice the size (a group further off; the chunks' tables half as many across, the
        // chunks the same size). The leaves' cache is the lod's own.
        const float vox = world.voxel * float(1u << lod);
        const uint32_t res = CHUNK >> lod;
        const ivec3 origin = g.origin / int(1u << lod);   // g.origin is even (makeGroups)
        const vec3 corner = world.origin + vec3(origin) * vox;
        const ivec3 blocks = g.chunks * int(res / 16);   // 16^3 blocks across the whole grid
        const Scans* scans = d.scans && d.scans->rock.ok() ? d.scans.get() : nullptr;
        // The colour's jitter by where the voxel was made, as the block's (makeBlock's voxelSlot at full detail), so a
        // moving blade keeps its speckle rather than the speckle staying put as it passes.
        ivec3 shift(0);
        auto voxelSlot = [&](int family, float shade, ivec3 v) {
            if (family == CRYSTAL) return slotOf(family, shade);
            const ivec3 at = v - shift;
            const float j = (float(hash(at.x, at.y, at.z, 0x5eedu) & 1023u) / 1023.0f - 0.5f) * 2.0f * 0.1f;
            return slotOf(family, shade + j);
        };
        projv::utils::TileBlockCells cells;
        if (cache && !cache->made) {   // the leaves, drawn where they were made, on the world's grid of 16^3 blocks
            cache->made = true;
            cache->leafOf.assign(g.prims.size(), -1);
            for (size_t k = 0; k < g.prims.size(); k++) {
                const Prim& p = d.prims[g.prims[k]];
                if (p.kind != Prim::LEAF) continue;
                vec3 plo, phi;
                p.box(vox, plo, phi);
                const ivec3 b0 = ivec3(glm::floor((plo - world.origin) / (16.0f * vox)));
                const ivec3 b1 = ivec3(glm::floor((phi - world.origin) / (16.0f * vox)));
                if (glm::any(glm::greaterThan(b1 - b0, ivec3(14)))) continue;   // too big to pack: drawn each time
                LeafCache::Leaf leaf;
                leaf.anchor = b0 * 16;
                leaf.lo = ivec3(255);
                leaf.hi = ivec3(0);
                shift = ivec3(0);
                for (int z = b0.z; z <= b1.z; z++)
                    for (int y = b0.y; y <= b1.y; y++)
                        for (int x = b0.x; x <= b1.x; x++) {
                            const ivec3 b(x, y, z);
                            cells.fill(0);
                            if (!stampPrim(p, world.origin + vec3(b * 16) * vox, vox, lod, b * 16, cells, voxelSlot, scans)) continue;
                            for (int c = 0; c < 4096; c++)
                                if (cells[size_t(c)]) {
                                    const ivec3 at = b * 16 + ivec3(c & 15, (c >> 4) & 15, c >> 8) - leaf.anchor;
                                    leaf.voxels.push_back(uint32_t(at.x) | uint32_t(at.y) << 8 | uint32_t(at.z) << 16 |
                                                          uint32_t(cells[size_t(c)] - 1) << 24);
                                    leaf.lo = glm::min(leaf.lo, at);
                                    leaf.hi = glm::max(leaf.hi, at);
                                }
                        }
                if (leaf.voxels.empty()) continue;
                leaf.hinge = (leafHinge(p) - world.origin) / vox - vec3(leaf.anchor);
                cache->leafOf[k] = int32_t(cache->leaves.size());
                cache->leaves.push_back(std::move(leaf));
            }
        }
        // A leaf turned: its voxels where they land (turned's keys: x, y, z + 2048 from the anchor in 12 bits each, over
        // the slot in 8), each voxel splatted at 8 points within it so that a sheet turned off the grid has no holes.
        // Its turned voxels are turned[turnedAt, turnedAt + turnedCount) of the thread's scratch: one buffer for them all,
        // and the build's lists kept from one build to the next on the thread, not allocated for each.
        struct Now { Prim prim; ivec3 move{0}; int32_t leaf = -1; uint8_t kind = 0; uint32_t turnedAt = 0, turnedCount = 0; };
        struct Scratch {
            std::vector<uint64_t> turned;
            std::vector<Now> now;
            std::vector<std::pair<uint64_t, uint32_t>> binned;
        };
        thread_local Scratch scratch;
        std::vector<uint64_t>& turnedAll = scratch.turned;
        turnedAll.clear();
        constexpr int OFF = 2048;
        const int samples = leafSamples == 4 ? 4 : 8;
        auto turnLeaf = [&](const LeafCache::Leaf& leaf, const glm::mat3& r, vec3 move, Now& n, ivec3& lo, ivec3& hi) {
            static const vec3 cube[8] = {{-1, -1, -1}, {1, -1, -1}, {-1, 1, -1}, {1, 1, -1}, {-1, -1, 1}, {1, -1, 1}, {-1, 1, 1}, {1, 1, 1}};
            static const vec3 tetra[4] = {{-1, -1, -1}, {1, 1, -1}, {1, -1, 1}, {-1, 1, 1}};
            vec3 sub[8];
            for (int s = 0; s < samples; s++) sub[s] = r * ((samples == 4 ? tetra[s] : cube[s]) * 0.25f);
            n.turnedAt = uint32_t(turnedAll.size());
            // No sort: a voxel's 8 points are merged among themselves (most land in one cell), and what two voxels share
            // the block's fill takes once (a cell set is not set again).
            lo = ivec3(1 << 30);
            hi = ivec3(-(1 << 30));
            for (uint32_t packed : leaf.voxels) {
                const vec3 v(float(packed & 255u) + 0.5f, float((packed >> 8) & 255u) + 0.5f, float((packed >> 16) & 255u) + 0.5f);
                const vec3 at = leaf.hinge + r * (v - leaf.hinge) + move;
                uint64_t mine[8];
                int count = 0;
                for (int s = 0; s < samples; s++) {
                    const ivec3 c = ivec3(glm::floor(at + sub[s]));
                    const ivec3 q = c + ivec3(OFF);
                    if (glm::any(glm::lessThan(q, ivec3(0))) || glm::any(glm::greaterThan(q, ivec3(4095)))) continue;
                    const uint64_t key = uint64_t(q.x) << 32 | uint64_t(q.y) << 20 | uint64_t(q.z) << 8 | (packed >> 24);
                    bool seen = false;
                    for (int j = 0; j < count && !seen; j++) seen = mine[j] == key;
                    if (seen) continue;
                    mine[count++] = key;
                    turnedAll.push_back(key);
                    lo = glm::min(lo, c);
                    hi = glm::max(hi, c);
                }
            }
            n.turnedCount = uint32_t(turnedAll.size()) - n.turnedAt;
        };
        std::vector<Now>& now = scratch.now;
        now.clear();
        now.reserve(g.prims.size());
        std::vector<std::pair<uint64_t, uint32_t>>& binned = scratch.binned;   // (block in the grid, index into now): prim order within a block
        binned.clear();
        for (size_t k = 0; k < g.prims.size(); k++) {
            const uint32_t i = g.prims[k];
            Now n;
            n.kind = uint8_t(d.plants[d.primPlant[i]].kind);
            n.leaf = cache ? cache->leafOf[k] : -1;
            ivec3 v0, v1;   // its voxels' box, from the grid's corner
            if (n.leaf >= 0) {
                const LeafCache::Leaf& leaf = cache->leaves[size_t(n.leaf)];
                if (still || (w.strength <= 0.0f && !w.blow.blowing(t))) {
                    v0 = leaf.anchor + leaf.lo - origin;
                    v1 = leaf.anchor + leaf.hi - origin;
                } else {
                    ivec3 lo, hi;
                    turnLeaf(leaf, leafTurn(d, i, w, t), leafShift(d, i, w, t) / vox, n, lo, hi);
                    if (n.turnedCount == 0) continue;
                    v0 = leaf.anchor + lo - origin;
                    v1 = leaf.anchor + hi - origin;
                }
            } else {
                n.prim = still ? d.prims[i] : moved(d, i, w, t);
                vec3 plo, phi;
                n.prim.box(vox, plo, phi);
                v0 = ivec3(glm::floor((plo - corner) / vox));
                v1 = ivec3(glm::floor((phi - corner) / vox));
            }
            const ivec3 b0 = glm::max(glm::ivec3(glm::floor(vec3(v0) / 16.0f)), ivec3(0));
            const ivec3 b1 = glm::min(glm::ivec3(glm::floor(vec3(v1) / 16.0f)), blocks - 1);
            if (glm::any(glm::greaterThan(b0, b1))) continue;
            const uint32_t index = uint32_t(now.size());
            now.push_back(n);
            for (int z = b0.z; z <= b1.z; z++)
                for (int y = b0.y; y <= b1.y; y++)
                    for (int x = b0.x; x <= b1.x; x++)
                        binned.push_back({uint64_t(x) + uint64_t(blocks.x) * (uint64_t(y) + uint64_t(blocks.y) * uint64_t(z)), index});
        }
        if (prof) { prof->moveMs += since(t0); t0 = Clock::now(); }
        std::sort(binned.begin(), binned.end());
        if (prof) prof->binMs += since(t0);
        std::vector<projv::utils::TileTableBuilder> builders;
        builders.reserve(g.chunkCount());
        for (size_t c = 0; c < g.chunkCount(); c++) builders.emplace_back(res);
        std::vector<uint8_t> any(g.chunkCount(), 0);
        uint64_t voxels = 0;
        const int per = int(res / 16);
        for (size_t k = 0; k < binned.size();) {
            const uint64_t key = binned[k].first;
            const ivec3 block(int(key % uint64_t(blocks.x)), int((key / uint64_t(blocks.x)) % uint64_t(blocks.y)),
                              int(key / (uint64_t(blocks.x) * uint64_t(blocks.y))));
            const vec3 bCorner = corner + vec3(block * 16) * vox;
            cells.fill(0);
            uint64_t drawn = 0;
            const ivec3 blockAt = origin + block * 16;   // its first voxel, from the world's origin
            for (; k < binned.size() && binned[k].first == key; k++) {
                const Now& m = now[binned[k].second];
                const auto s0 = prof ? Clock::now() : Clock::time_point{};
                uint64_t n = 0;
                if (m.leaf >= 0) {   // a leaf: its voxels where they were made, moved
                    const LeafCache::Leaf& leaf = cache->leaves[size_t(m.leaf)];
                    const ivec3 from = leaf.anchor + m.move - blockAt;
                    for (uint32_t ti = m.turnedAt; ti < m.turnedAt + m.turnedCount; ti++) {   // where its voxels landed
                        const uint64_t key = turnedAll[ti];
                        const int x = from.x + int(key >> 32) - OFF, y = from.y + int((key >> 20) & 4095u) - OFF,
                                  z = from.z + int((key >> 8) & 4095u) - OFF;
                        if (unsigned(x) > 15u || unsigned(y) > 15u || unsigned(z) > 15u) continue;
                        uint16_t& c = cells[size_t(x + 16 * (y + 16 * z))];
                        if (c) continue;
                        c = uint16_t((key & 255u) + 1u);
                        n++;
                    }
                    if (m.turnedCount == 0) for (uint32_t packed : leaf.voxels) {
                        const int x = from.x + int(packed & 255u), y = from.y + int((packed >> 8) & 255u), z = from.z + int((packed >> 16) & 255u);
                        if (unsigned(x) > 15u || unsigned(y) > 15u || unsigned(z) > 15u) continue;
                        uint16_t& c = cells[size_t(x + 16 * (y + 16 * z))];
                        if (c) continue;
                        c = uint16_t((packed >> 24) + 1u);
                        n++;
                    }
                } else {
                    shift = ivec3(glm::round(0.5f * (m.prim.da + m.prim.db) / vox));
                    n = stampPrim(m.prim, bCorner, vox, lod, blockAt, cells, voxelSlot, scans);
                }
                drawn += n;
                if (prof) {
                    const int kind = m.kind;
                    prof->stampMs[kind] += since(s0);
                    prof->voxels[kind] += double(n);
                    prof->stamps[kind] += 1.0;
                }
            }
            if (drawn) {
                const auto e0 = prof ? Clock::now() : Clock::time_point{};
                const ivec3 chunk = block / per;
                const size_t c = size_t(chunk.x) + size_t(g.chunks.x) * (size_t(chunk.y) + size_t(g.chunks.y) * size_t(chunk.z));
                builders[c].add(block - chunk * per, cells);
                any[c] = 1;
                if (prof) prof->encodeMs += since(e0);
            }
            voxels += drawn;
        }
        if (voxelsOut) *voxelsOut = voxels;
        const auto f0 = prof ? Clock::now() : Clock::time_point{};
        std::vector<projv::utils::TileTable> tables(g.chunkCount());
        for (size_t c = 0; c < g.chunkCount(); c++) {
            if (any[c]) tables[c] = builders[c].finish();
            tables[c].resolution = res;
        }
        if (prof) prof->encodeMs += since(f0);
        return tables;
    }
}

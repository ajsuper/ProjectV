// The large scale of a rock face, carved in 3D (santa-fe-reference S30; the user: big faces had the small
// detail but none of the large -- cracks, recessed sections). Matched to three granite faces the user chose
// (Hermits Peak; Organ Needle; near Baldy Peak, Organ Mountains), after two rounds the user judged: beds and
// facets (triangles, "not good at all"), then Worley ribs ("so clearly oval", "too clean and uniform").
//
//   gullies    erosion's pattern, not cells: stripes along the fall line at four wavelengths (36, 15, 7 and
//              3 m), each steered by the slope the coarser ones carved, so gullies fork and wander as water
//              cut them; the ridges between sharp-crested, the gullies round-bottomed. Their depth waxes and
//              wanes down the face. (After the idea of runevision's erosion filter: oriented stripes blended
//              over a jittered grid, octaves steered by the gradient so far -- written here from the idea.)
//   fallen     blocks have fallen out, two sizes, angular: cells on a rotated, staggered grid, a fall-out leaves
//              a notch with flat roof and floor and straight sides, more often by a gully; its scar is fresh,
//              paler rock.
//   cracks     some cell walls are open: thin, dark.
//   crumble    the surface is rough at every scale left: 3D noise of a metre and of a third of one.
//
// A voxel is carved when its horizontal depth into the rock -- (smooth surface - y) / gradient, exact on a
// plane face -- is less than the recess there. Features fade by the ring's voxel (a crack under a voxel is
// gone), and the whole carve stops at 3.2 m voxels. Only steep bare rock is carved (`w`).
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>

#include "mountains/surface.hpp"
#include "mountains/trees.hpp"   // valueNoise3

namespace mountains {

constexpr double kFaceRecessCap = 15.0 * kGameScale;   // the most any point is carved, m
// Which terms carve (bits: 1 gullies, 2 fallen blocks, 4 cracks, 8 crumble): for judging one at a time.
inline int gFaceTerms = 0xF;

namespace detail_faces {
constexpr double kFacePi = 3.14159265358979;
// Boundaries of irregular cells along a coordinate: boundary k at (k + jitter) * S, jitter in +-0.2.
inline double boundary(int64_t k, double S, uint32_t seed) { return (double(k) + 0.4 * (unit(hash2(k, 0, seed)) - 0.5)) * S; }
inline int64_t cellOf(double q, double S, uint32_t seed, double& lo, double& hi) {
    int64_t k = int64_t(std::floor(q / S));
    lo = boundary(k, S, seed);
    if (q < lo) { --k; hi = lo; lo = boundary(k, S, seed); return k; }
    hi = boundary(k + 1, S, seed);
    if (q >= hi) { ++k; lo = hi; hi = boundary(k + 1, S, seed); }
    return k;
}
// A grid cell along one coordinate: which, where in it (0..1), how far to its nearer wall.
struct Cell { int64_t c = 0; double local = 0.5, wall = 1e9; };
inline Cell cellAt(double q, double S, uint32_t seed) {
    Cell r;
    double lo, hi;
    r.c = cellOf(q, S, seed, lo, hi);
    r.local = (q - lo) / std::max(1e-9, hi - lo);
    r.wall = std::min(q - lo, hi - q);
    return r;
}
}  // namespace detail_faces

// Everything about a face voxel that depends only on its column.
struct FaceColumn {
    double w = 0;           // how much of a face this is (0: none)
    double g = 1;           // the face's gradient
    double top = 0;         // the smooth surface's height, m
    double x = 0, z = 0;    // where
    double v = 0.1;         // the ring's voxel
    double gullyBig = 0;    // the coarsest gullies' recess, before their waxing and waning
    double gullyFine = 0;   // the finer three's
    double gully = 0;       // 0..1, how near a gully's floor
    double tone = 0.5;      // the column's tone: broad patches, varnish streaks
    double varnish = 0;     // 0..1, a streak of desert varnish
    uint32_t region = 0;    // which rock (a few tens of metres)
    double a = 0;           // along the face (horizontal, across the fall line), m
    double crumble = 0.5;   // 0..1, how broken the surface is here
    int carveVoxels = 0;    // how far down from the top the carve can reach, voxels
};

struct FaceVoxel {
    bool solid = true;
    double tone = 0.5, crack = 0;
    bool fresh = false;     // a fallen block's scar
    int lichen = -1;        // a lichen shade, or none
    uint32_t region = 0;
};

inline FaceColumn faceColumn(double x, double z, const Sample& s, double top, double v) {
    using namespace detail_faces;
    FaceColumn f;
    static const bool off = std::getenv("SANTA_FE_NO_FACES") != nullptr;   // for measuring
    if (off) return f;
    const double slope = std::sqrt(s.gx * s.gx + s.gz * s.gz);
    f.w = smoothstep(0.25, 0.7, rockWeight(s)) * smoothstep(0.6, 1.0, slope) * (1.0 - smoothstep(1.6, 3.2, v));
    if (f.w <= 0.0) return f;
    const double G = kGameScale;
    f.g = std::clamp(slope, 0.6, 4.0);
    f.top = top;
    f.x = x;
    f.z = z;
    f.v = v;
    // Gullies: per octave, stripes running down the (steered) fall line, their phase blended over a
    // jittered grid; the gradient each octave carves steers the next.
    double gx = s.gx, gz = s.gz;
    static const double lambda[4] = {24.0, 10.0, 4.5, 2.0}, amp[4] = {9.5, 4.5, 1.1, 0.35};
    for (int o = 0; o < 4 && (gFaceTerms & 1); ++o) {
        const double L = lambda[o] * G, A = amp[o] * G;
        const double fade = 1.0 - smoothstep(0.12 * L, 0.4 * L, v);
        if (fade <= 0.0) break;
        const double gl = std::max(1e-6, std::sqrt(gx * gx + gz * gz));
        const double px = -gz / gl, pz = gx / gl;   // across the fall line
        const int64_t ix = int64_t(std::floor(x / L)), iz = int64_t(std::floor(z / L));
        double wc = 0, ws = 0, wsum = 0;
        for (int dj = -1; dj <= 1; ++dj)
            for (int di = -1; di <= 1; ++di) {
                const uint32_t h = hash2(ix + di, iz + dj, 1201U + uint32_t(o));
                const double qx = (double(ix + di) + unit(h)) * L, qz = (double(iz + dj) + unit(hash32(h + 1U))) * L;
                const double d2 = ((x - qx) * (x - qx) + (z - qz) * (z - qz)) / (L * L);
                const double wt = std::max(0.0, 1.0 - d2 / 2.25);
                if (wt <= 0.0) continue;
                const double ph = 2.0 * kFacePi * (((x - qx) * px + (z - qz) * pz) / L + unit(hash32(h + 2U)));
                wc += wt * wt * std::cos(ph);
                ws += wt * wt * std::sin(ph);
                wsum += wt * wt;
            }
        const double mag = std::sqrt(wc * wc + ws * ws);
        if (mag < 1e-9) continue;
        const double contrast = smoothstep(0.1, 0.6, mag / std::max(1e-9, wsum));   // where phases cancel, less
        const double c = wc / mag, sn = ws / mag;
        // Sharp ridges (c = -1), rounded floors (c = 1).
        const double ridge = std::max(1e-3, 0.5 - 0.5 * c);
        const double r = A * (1.0 - std::pow(ridge, 0.6)) * contrast * fade;
        if (o == 0) f.gullyBig = r; else f.gullyFine += r;
        if (o <= 1) f.gully = std::max(f.gully, (1.0 - std::pow(ridge, 0.6)) * contrast * fade * (o == 0 ? 1.0 : 0.6));
        // d r / d(x, z): along `p`, from the phase.
        const double dr = A * 0.6 * 0.5 * std::pow(ridge, -0.4) * (-sn) * (2.0 * kFacePi / L) * contrast * fade;
        // A recess r lowers the ground by g r: the next octave runs down that slope too.
        gx -= 0.6 * f.g * std::clamp(dr, -2.0, 2.0) * px;
        gz -= 0.6 * f.g * std::clamp(dr, -2.0, 2.0) * pz;
    }
    // The block grid's columns: along the face, by the landform's own fall line.
    const double a = (-s.gz * x + s.gx * z) / std::max(1e-6, slope);
    f.a = a;
    f.region = hash2(int64_t(std::floor(x / (40.0 * G))), int64_t(std::floor(z / (40.0 * G))), 1235U);
    f.crumble = clamp01(0.5 + 1.3 * fbm(x / (30.0 * G), z / (30.0 * G), 3, 1237));
    // Tone: broad patches; desert varnish in streaks down the face (on a steep face, noise in x, z is
    // drawn out down it by the gradient).
    f.varnish = smoothstep(0.12, 0.3, fbm(x / (4.0 * G), z / (4.0 * G), 2, 1241)) * smoothstep(0.0, 0.25, fbm(x / (20.0 * G), z / (20.0 * G), 2, 1243));
    f.tone = 0.5 + 0.25 * fbm(x / (18.0 * G), z / (18.0 * G), 2, 1245) - 0.2 * f.gully;
    f.carveVoxels = int(std::ceil(kFaceRecessCap * f.w * f.g / v)) + 1;
    return f;
}

// The voxel at height y (its centre, m).
inline FaceVoxel faceVoxel(const FaceColumn& f, double y) {
    using namespace detail_faces;
    FaceVoxel o;
    o.region = f.region;
    const double G = kGameScale;
    const double v = f.v;
    // Gullies wax and wane down the face.
    const double wax = clamp01(0.65 + 1.1 * fbm((f.x + 0.6 * y) / (45.0 * G), (f.z - 0.6 * y) / (45.0 * G), 2, 1251));
    double recess = f.gullyBig * wax + f.gullyFine * wax * wax;   // the fine gullies in stretches, not striping everything
    const double depth = (f.top - y) / f.g;   // horizontal, into the rock
    // Most voxels are decided before the finer terms: deeper than they could ever carve (the rock inside, which
    // nobody sees until it is dug), or already carved.
    const double finerMost = 4.8 * G + 1.5 * G + 1.0 * G + 0.9 * G;   // the most each finer term carves
    if (depth >= std::min(recess + finerMost, kFaceRecessCap) * f.w) { o.tone = f.tone; return o; }
    if (depth < std::min(recess, kFaceRecessCap) * f.w) { o.solid = false; return o; }
    // The block grid on the face: columns along it, rows up it, the rows dipping and the columns leaning,
    // and every wall wandering -- fractures, not masonry. (The dip and lean are constants: they multiply
    // coordinates thousands of metres large, so any change from column to column would scramble the grid.)
    constexpr double kDip = 0.3, kLean = 0.15;
    const double wa = 1.1 * G * fbm(f.a / (8.0 * G), y / (8.0 * G), 2, 1255), wy = 0.8 * G * fbm(f.a / (8.0 * G) + 5.1, y / (8.0 * G), 2, 1257);
    const double A = f.a + kLean * y + wa, Y = y + kDip * f.a + wy;
    // Fallen blocks, two sizes; rows staggered per column, so breaks do not line up. A scar's back is a
    // broken facet, tilted its own way.
    auto fallen = [&](double Sa, double Sy, double pFall, double dMin, double dMax, uint32_t seed, Cell& col, Cell& row) {
        col = cellAt(A, Sa, seed);
        row = cellAt(Y + unit(hash2(col.c, 0, seed + 1U)) * Sy, Sy, seed + 7U);
        const uint32_t h = hash2(col.c, row.c, seed + 3U);
        if (unit(h) >= pFall) return 0.0;
        const double d = dMin + (dMax - dMin) * unit(hash32(h + 1U));
        const double tilt = 1.2 * ((unit(hash32(h + 2U)) - 0.5) * (col.local - 0.5) + (unit(hash32(h + 3U)) - 0.5) * (row.local - 0.5));
        return d * std::max(0.2, 1.0 + tilt);
    };
    const double cBig = 1.0 - smoothstep(0.6 * G, 2.0 * G, v), cSmall = 1.0 - smoothstep(0.25 * G, 0.7 * G, v);
    Cell colBig, rowBig, colSmall, rowSmall;
    // Breakage gathers in zones (`broken`): smooth slab beside shattered rock, not the same everywhere.
    const double broken = smoothstep(0.6, 0.95, f.crumble);
    const double dBig = cBig > 0.0 && (gFaceTerms & 2) ? fallen(4.0 * G, 2.6 * G, (0.03 + 0.15 * f.gully + 0.4 * broken), 0.8 * G, 3.0 * G, 1261U, colBig, rowBig) * cBig : 0.0;
    const double dSmall = cSmall > 0.0 && (gFaceTerms & 2) ? fallen(1.4 * G, 0.9 * G, (0.02 + 0.1 * f.gully + 0.45 * broken), 0.25 * G, 0.9 * G, 1263U, colSmall, rowSmall) * cSmall : 0.0;
    recess += dBig + dSmall;
    // Open cracks: the big grid's column walls -- joints, open over a stretch of the face -- and its row
    // walls now and then.
    double crack = 0.0;
    if (cSmall > 0.0 && cBig > 0.0 && (gFaceTerms & 4)) {
        const double width = 0.13 * G;
        double cv = 0.0, ch = 0.0;
        if (colBig.wall < width && unit(hash2(colBig.c, int64_t(std::floor(Y / (7.0 * G))), 1271U)) < 0.06 + 0.4 * broken) cv = 1.0 - colBig.wall / width;
        if (rowBig.wall < width && unit(hash2(colBig.c, rowBig.c, 1273U)) < 0.02 + 0.2 * broken) ch = 1.0 - rowBig.wall / width;
        crack = std::max(cv, ch) * cSmall;
        recess += 1.0 * G * crack;
    }
    // Crumble.
    const double cr1 = 1.0 - smoothstep(0.2 * G, 0.6 * G, v), cr2 = 1.0 - smoothstep(0.08 * G, 0.25 * G, v);
    const double gr = 0.5 + 0.5 * valueNoise3(f.x / (0.7 * G), y / (0.7 * G), f.z / (0.7 * G), 1281U);
    if (gFaceTerms & 8) recess += (0.1 + 0.5 * f.crumble) * G * gr * cr1;
    if (cr2 > 0.0 && (gFaceTerms & 8)) recess += (0.05 + 0.25 * f.crumble) * G * (0.5 + 0.5 * valueNoise3(f.x / (0.22 * G), y / (0.22 * G), f.z / (0.22 * G), 1283U)) * cr2;
    recess = std::min(recess, kFaceRecessCap) * f.w;
    o.solid = depth >= recess;
    if (!o.solid) return o;
    // Tone: a scar is fresh and pale (and no varnish, no lichen yet); old rock is varnished in streaks.
    o.fresh = dBig > 0.0 || dSmall > 0.0;
    o.crack = crack;
    o.tone = f.tone + (o.fresh ? 0.25 : -0.35 * f.varnish);
    if (!o.fresh) {
        const double patch = valueNoise3(f.x / (1.2 * G), y / (1.2 * G), f.z / (1.2 * G), 1291U) + 0.5 * f.gully - 0.3;
        if (patch > 0.45) {   // in patches, more often in a gully's damp
            const double k = unit(hash2(int64_t(std::floor(f.x / (6.0 * G))) * 131 + int64_t(std::floor(y / (6.0 * G))), int64_t(std::floor(f.z / (6.0 * G))), 1293U));
            o.lichen = k < 0.4 ? 0 : (k < 0.75 ? 1 : (k < 0.96 ? 2 : (k < 0.99 ? 3 : 4)));   // black, dark and pale grey-green; chartreuse, orange rare
        }
    }
    return o;
}

// The ground a prop rests on at (x, z): the highest solid point the carve leaves under `groundTop` (the
// landform and the rock blocks), so boulders and plants on a face sit in its recesses instead of floating
// over them. Searched in 0.2 m steps (a prop's footing need not be finer).
inline double faceGround(double x, double z, const Sample& s, double groundTop, double v) {
    const FaceColumn f = faceColumn(x, z, s, s.height, v);
    if (f.w <= 0.0) return groundTop;
    const double lowest = s.height - kFaceRecessCap * f.w * f.g, step = std::max(v, 0.2);
    double y = groundTop;
    for (; y > lowest; y -= step)
        if (faceVoxel(f, y).solid) return y;
    return y;
}

}  // namespace mountains

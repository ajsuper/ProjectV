// film_trace.sc -- what the tracing passes (gbuffer, sky_trace, shafts) include: the engine's scene query
// behind one small function, then the pipeline's shared pieces.
//
// Every ray goes through pjvRaySceneIntersectFrom, the engine's bare nearest-solid query -- the one the
// voxel renderer uses (no transparency peel, no refraction). Each pass calls filmTrace from ONE place,
// inside a loop whose bound is a uniform: a traversal inlined at a second call site makes every ray in
// the shader slower, and an unrollable bound would copy it anyway.

// The grids (terrain) before the loose chunks: a scene of many small loose chunks over grid terrain -- the
// island's critters, particles and debris -- then cuts every ray's loose walk off at the ground (pjv_scene.sc).
#define PJV_SCENE_GRIDS_FIRST
#include <pjv_scene.sc>
#include <pjv_camera.sc>      // the engine camera: pjvView*, pjvPrevView*
#include "film_common.sc"

#define FILM_KIND_CAMERA 0   // nearest surface, its material
#define FILM_KIND_BOUNCE 1   // nearest surface, its material; coarse in the distance (seen only indirectly)
#define FILM_KIND_SHADOW 2   // is anything in the way? nothing else is read
#define FILM_KIND_SHADOW_INDIRECT 3   // the same, from a bounce's surface: its light is seen indirectly
#define FILM_KIND_BOUNCE_SHARP 4      // a bounce seen sharply (off a glossy surface, from the camera): exact
#define FILM_KIND_SKY 5      // the sky's rays (sky_trace): nearest surface and its material, within filmTrace's
                             // maxDistance, coarse past FILM_SKY_LOD voxels -- it asks how open the sky is, not
                             // what the far scene looks like
#define FILM_KIND_FAR 6      // the sky probes' rays (sky_probes): is anything in the way between the near rays'
                             // reach (filmSky.x, the query's tMin) and maxDistance? Coarse past FILM_SKY_LOD
#define FILM_KIND_LIGHT 7    // an emitter's shadow ray (gi_spatial): is anything in the way? Exact for its first 16
                             // voxels (the receiver's own surroundings), 4x4x4 bricks past that; its caller stops
                             // it FILM_LIGHT_MARGIN voxels short of the light, so the light's own brick is not in
                             // its way. Exact the whole way cost 1.9 ms on a mall interior at 2560x1440
#define FILM_KIND_SHADOW_THROUGH 8   // the sun's ray carried on past foliage (gbuffer, D14): FILM_KIND_SHADOW's
                                     // question, marched as bricks from the start -- the light left is a few
                                     // tenths at most, and a crown as bricks is a crown
#define FILM_KIND_WATER 10   // the camera's ray carried on through water (gbuffer, film-water D3): nearest surface and its
                              // material BEYOND maxDistance along the same ray (for this kind the argument is where to
                              // start, not a limit) -- the origin never moves: a ray started inside a voxel reads it as a
                              // hit at 0 with no normal (pjv_scene.sc's peel notes)
#define FILM_KIND_SHADOW_WATER 11   // the sun's ray from a surface under water (gbuffer): FILM_KIND_SHADOW's question, but
                                    // see-through voxels are crossed, not in the way (the in-march peel, analytic), and
                                    // FilmHit::water says how far through them it went. Exact: a coarse brick of water
                                    // would be solid
#define FILM_KIND_UNDER 12   // the camera's ray from inside water (gbuffer): FILM_KIND_WATER's, and it stops where it comes
                             // back into water after a gap -- the far wall of a bubble -- to draw it
#define FILM_KIND_PROBE 9   // the probe grid's rays (probe_update): nearest surface and its material within maxDistance,
                            // coarse from the start (FILM_PROBE_START_LOD, FILM_PROBE_FINISH_LOD): probes sit
                            // centimetres apart (docs/plans/probe-lighting.md)
#ifndef FILM_PROBE_START_LOD
#define FILM_PROBE_START_LOD 2   // the probe rays' tree level at their origin (16 finest voxels a node)...
#endif
#ifndef FILM_PROBE_FINISH_LOD
#define FILM_PROBE_FINISH_LOD 3  // ...and past 256 finest voxels
#endif
#define FILM_LIGHT_MARGIN 6.0
#define FILM_STEPS 512u
#ifndef FILM_SKY_LOD
#define FILM_SKY_LOD 16
#endif

// Coarse tracing, by what the ray is for. A distance is in voxels from the ray's origin; past it, a
// non-empty 4^3 brick counts as solid (its material: the first voxel the tree finds in it). 0 = exact.
//
// The cost: a brick is solid where any voxel of it is, so an opening that is not brick-aligned shrinks
// for the rays that light a room through it -- in the material room (a skylight and a window) the
// indirect light came out about a fifth dark against pt-reference. Set both to 0 for exact rays.
#ifndef FILM_BOUNCE_LOD
#define FILM_BOUNCE_LOD 64            // the ray lab's mode 10: bounces see bricks past 64 voxels
#endif
#ifndef FILM_SHADOW_INDIRECT_LOD
#define FILM_SHADOW_INDIRECT_LOD 16
#endif
#ifndef FILM_SHADOW_LOD
#define FILM_SHADOW_LOD 0             // the camera hit's sun: exact
#endif
#ifndef FILM_CAMERA_FOOTPRINT
#define FILM_CAMERA_FOOTPRINT 0       // camera rays coarsen where a node is smaller than a pixel
#endif

struct FilmHit {
    bool  hit;
    float t;          // world units along the (unit) direction
    vec3  normal;     // the face the ray entered; zero when it started inside a voxel
    vec3  albedo;
    vec3  emission;   // radiance
    float glossiness;
    float metallic;
    float transparency;
    float transmission;   // camera rays and the sun's (FILM_KIND_SHADOW): light through it (foliage, D14)
    bool  inside;     // the ray started inside a voxel (the engine reads that as a miss: hit stays false)
    float edge;       // the voxel it stopped at (hit or inside): its edge, world units
    float exit;       // where the ray leaves the box it hit, world units along it (exitT)
    vec4  face;       // camera rays only: the hit face's centre, w = the voxel's edge (0: no hit)
    vec4  rotation;   // camera rays only: the chunk's rotation (the voxel's own axes)
    vec3  previous;   // camera rays, with FILM_MOTION: where the hit point was last frame (its chunk's motion)
    bool  withCamera; // camera rays, with FILM_MOTION: its chunk is drawn where the camera is (a tool in hand:
                      // prevPoses w = 2), so a generated frame keeps it where it is on screen
    float water;      // FILM_KIND_WATER, FILM_KIND_SHADOW_WATER: world units of see-through voxels crossed on the way
    bool  reentered;  // FILM_KIND_UNDER: the hit is water come back to after air (a bubble's far wall)
    uint  header;     // camera and water rays: the voxel hit (or started in): its chunk's header slot...
    ivec3 voxel;      // ...and its cell in the chunk
};

#ifdef FILM_MOTION
// Where world point P, on the chunk in header slot `slot` (now at `position`, turned by `rotation`), was
// last frame: carried through the chunk's own motion (prevPoses, two texels a slot, filled by the host from
// the Scene: voxel_renderer::uploadPoses). A slot with no pose last frame did not move. The voxel
// renderer's previousPoint.
vec3 filmPreviousPoint(vec3 P, uint slot, vec3 position, vec4 rotation) {
    int width = int(textureSize(prevPoses, 0).x);
    int texel = int(slot) * 2;
    ivec2 at = ivec2(texel % width, texel / width);
    if (at.y >= int(textureSize(prevPoses, 0).y)) return P;
    vec4 was = texelFetch(prevPoses, at, 0);
    if (was.w < 0.5) return P;
    vec4 wasRotation = texelFetch(prevPoses, at + ivec2(1, 0), 0);
    vec3 local = (P - position) * pjvRotationFromQuat(rotation);   // row-vector product: R^T (P - position)
    return was.xyz + pjvRotationFromQuat(wasRotation) * local;
}

// Whether the chunk in header slot `slot` moves with the camera (voxel_renderer::WithCamera: prevPoses w = 2).
bool filmWithCamera(uint slot) {
    int width = int(textureSize(prevPoses, 0).x);
    int texel = int(slot) * 2;
    ivec2 at = ivec2(texel % width, texel / width);
    if (at.y >= int(textureSize(prevPoses, 0).y)) return false;
    return texelFetch(prevPoses, at, 0).w > 1.5;
}
#endif

// The RT cores (pjvQueryRTCores, docs/plans/probe-lighting.md D8): every ray but the camera's and the water's finds
// its bricks with the GPU's ray-tracing hardware where it has them. The G-buffer, which casts those, sets 0: its
// camera rays gained nothing at the mall, and a pass mixing kinds at runtime carries both walks.
#ifndef FILM_RT_CORES
#define FILM_RT_CORES 1
#endif

// The material of the voxel at world point `p` in chunk `headerIndex`; false where the chunk has none there.
bool filmChunkMaterialAt(uint headerIndex, vec3 p, out PjvVoxelMaterial material) {
    material = pjvEmptyVoxelMaterial();
    PjvChunkHeader header = pjvHeader(int(headerIndex));
    vec3 local = (p - vec3(header.positionX, header.positionY, header.positionZ)) * pjvRotationFromQuat(header.rotation);   // R^T
    ivec3 voxel = ivec3(floor(local * (float(header.resolution) / header.scale)));
    int res = int(header.resolution);
    if (min(voxel.x, min(voxel.y, voxel.z)) < 0 || max(voxel.x, max(voxel.y, voxel.z)) >= res) return false;
    uint leafOffset;
    if (!pjvProbeTree(header.geometryStartIndex, header.leafStartIndex, header.resolution, voxel, leafOffset)) return false;
    material = pjvFetchVoxelMaterialAtCoord(voxel, headerIndex);
    return true;
}

// Whether world point `p` is inside a water voxel (filmIsWaterMaterial), and that voxel's material: the grids'
// cells first, then up to FILM_POINT_LOOSE loose chunks. For the camera under water (gbuffer.frag): the camera's
// ray reads the voxel it starts in as a miss, and the first box past it as a surface, so it cannot tell.
#define FILM_POINT_LOOSE 64
bool filmPointInWater(vec3 p, out PjvVoxelMaterial material) {
    material = pjvEmptyVoxelMaterial();
    int grids = int(pjvSceneGridCount());
    for (int i = 0; i < grids; i++) {
        PjvGrid g = pjvGetGrid(i);
        vec3 local = transpose(pjvRotationFromQuat(g.rotation)) * (p - g.origin);
        ivec3 cell = ivec3(floor(local / g.cellSize));
        if (min(cell.x, min(cell.y, cell.z)) < 0 || cell.x >= g.dims.x || cell.y >= g.dims.y || cell.z >= g.dims.z) continue;
        uint chunk = pjvCellMapValue(g.cellMapOffset + uint(cell.x + g.dims.x * (cell.y + g.dims.y * cell.z)));
        if (chunk == 0xFFFFFFFFu) continue;
        if (filmChunkMaterialAt(chunk, p, material)) return filmIsWaterMaterial(material.transparency, material.glossiness);
    }
    int loose = min(int(pjvSceneLooseCount()), FILM_POINT_LOOSE);
    for (int i = 0; i < loose; i++)
        if (filmChunkMaterialAt(pjvLooseListValue(uint(i)), p, material)) return filmIsWaterMaterial(material.transparency, material.glossiness);
    return false;
}

// Whether cell `c` of chunk `headerIndex` (its header `header`) is filled. Past the chunk's edge: the cell's centre in
// the world, looked up in the grid cell there (a grid's chunks meet edge to edge); empty where no grid has a chunk.
bool filmCellFilled(uint headerIndex, PjvChunkHeader header, ivec3 c) {
    int res = int(header.resolution);
    uint leafOffset;
    if (min(c.x, min(c.y, c.z)) >= 0 && max(c.x, max(c.y, c.z)) < res)
        return pjvProbeTree(header.geometryStartIndex, header.leafStartIndex, header.resolution, c, leafOffset);
    vec3 p = vec3(header.positionX, header.positionY, header.positionZ) +
             pjvRotationFromQuat(header.rotation) * ((vec3(c) + 0.5) * (header.scale / float(header.resolution)));
    int grids = int(pjvSceneGridCount());
    for (int i = 0; i < grids; i++) {
        PjvGrid g = pjvGetGrid(i);
        vec3 local = transpose(pjvRotationFromQuat(g.rotation)) * (p - g.origin);
        ivec3 cell = ivec3(floor(local / g.cellSize));
        if (min(cell.x, min(cell.y, cell.z)) < 0 || cell.x >= g.dims.x || cell.y >= g.dims.y || cell.z >= g.dims.z) continue;
        uint chunk = pjvCellMapValue(g.cellMapOffset + uint(cell.x + g.dims.x * (cell.y + g.dims.y * cell.z)));
        if (chunk == 0xFFFFFFFFu || chunk == headerIndex) continue;
        PjvChunkHeader other = pjvHeader(int(chunk));
        vec3 o = (p - vec3(other.positionX, other.positionY, other.positionZ)) * pjvRotationFromQuat(other.rotation);
        ivec3 v = ivec3(floor(o * (float(other.resolution) / other.scale)));
        if (min(v.x, min(v.y, v.z)) < 0 || max(v.x, max(v.y, v.z)) >= int(other.resolution)) continue;
        return pjvProbeTree(other.geometryStartIndex, other.leafStartIndex, other.resolution, v, leafOffset);
    }
    return false;
}

// A water voxel's normal from the shape of the water round it, not its face: away from the empty cells near it
// (the gradient of what is filled, over the cells within two of it), turned out of the chunk's axes. Smooth
// across a stepped surface -- waves a voxel high read as slopes, not terraces -- and one for the whole voxel.
// Cells past the chunk's edge are read from the grid cell there (filmCellFilled). `fallback` where nothing round it is
// empty.
vec3 filmWaterNormal(uint headerIndex, ivec3 voxel, vec3 fallback) {
    PjvChunkHeader header = pjvHeader(int(headerIndex));
    vec3 sum = vec3(0.0, 0.0, 0.0);
    for (int dz = -2; dz <= 2; dz += 2)
        for (int dy = -2; dy <= 2; dy += 2)
            for (int dx = -2; dx <= 2; dx += 2) {
                ivec3 d = ivec3(dx, dy, dz);
                ivec3 c = voxel + d;
                if (!filmCellFilled(headerIndex, header, c))
                    sum += vec3(d) * inversesqrt(float(dx * dx + dy * dy + dz * dz) + 1e-6);
            }
    for (int k = 0; k < 8; k++) {   // the cube's corners at one, between the lattice above
        ivec3 d = ivec3((k & 1) != 0 ? 1 : -1, (k & 2) != 0 ? 1 : -1, (k & 4) != 0 ? 1 : -1);
        ivec3 c = voxel + d;
        if (!filmCellFilled(headerIndex, header, c)) sum += vec3(d) * 0.577;
    }
    if (dot(sum, sum) < 1e-6) return fallback;
    return normalize(pjvRotationFromQuat(header.rotation) * sum);
}

// filmTraceCarried: `carried` is the peel a chain of water rays carries from one ask to the next (FILM_KIND_WATER,
// FILM_KIND_UNDER: the same ray, asked again from past where it was handed back; start a chain with pjvNoPeel()).
// Carried, the march's grant goes with it -- how far it may cross in place past another component's bounds -- so
// water overlapping a submarine's chunk is crossed in a few asks, not a voxel an ask. Other kinds leave it alone.
FilmHit filmTraceCarried(vec3 origin, vec3 direction, int kind, float maxDistance, inout PjvPeelAccum carried) {
    PjvRay ray;
    ray.origin = origin;
    ray.direction = direction;
    bool shadow = kind == FILM_KIND_SHADOW || kind == FILM_KIND_SHADOW_INDIRECT || kind == FILM_KIND_FAR || kind == FILM_KIND_LIGHT ||
                  kind == FILM_KIND_SHADOW_THROUGH || kind == FILM_KIND_SHADOW_WATER;
    PjvRayQuery query = shadow ? pjvShadowQuery(FILM_STEPS, maxDistance) : pjvPrimaryQuery(FILM_STEPS);
    if (kind == FILM_KIND_LIGHT) pjvQueryLinearLOD(query, 1u, 16u);
    if (kind == FILM_KIND_SHADOW_THROUGH) pjvQueryLinearLOD(query, 1u, 1u);
    if (kind == FILM_KIND_SKY || kind == FILM_KIND_FAR) {
        query.maxDistance = maxDistance;
        pjvQueryLinearLOD(query, 1u, uint(FILM_SKY_LOD));
    }
    if (kind == FILM_KIND_PROBE) {
        query.maxDistance = maxDistance;
        pjvQueryLinearLOD(query, uint(FILM_PROBE_FINISH_LOD), 256u);
        query.startLOD = uint(FILM_PROBE_START_LOD);
    }
#if FILM_BOUNCE_LOD
    if (kind == FILM_KIND_BOUNCE) pjvQueryLinearLOD(query, 1u, uint(FILM_BOUNCE_LOD));
#endif
#if FILM_SHADOW_INDIRECT_LOD
    if (kind == FILM_KIND_SHADOW_INDIRECT) pjvQueryLinearLOD(query, 1u, uint(FILM_SHADOW_INDIRECT_LOD));
#endif
#if FILM_SHADOW_LOD
    if (kind == FILM_KIND_SHADOW) pjvQueryLinearLOD(query, 1u, uint(FILM_SHADOW_LOD));
#else
    if (kind == FILM_KIND_SHADOW && filmPreset.z > 0.0) pjvQueryLinearLOD(query, 1u, uint(filmPreset.z));   // a preset's
#endif
#if FILM_CAMERA_FOOTPRINT
    // Where one voxel covers one pixel: the target's height over the view's tangent span.
    if (kind == FILM_KIND_CAMERA) pjvQueryLODFootprint(query, uint(passTargetRes.y / (2.0 * pjvViewTanHalfFov())), 2u);
#endif
    // Through water (film-water D3): the march itself passes every see-through voxel and stops at the first solid
    // one (pjv_scene.sc's in-march peel, analytic: no random choice, never given up as too faint), within
    // filmWater.w of where it starts; where another component's bounds overlap, it hands the water back and the
    // caller asks again from past it.
    PjvPeelAccum peel = pjvNoPeel();
#ifdef PJV_SCENE_TRANSPARENCY
    // Water's rays cross water only (filmIsWaterMaterial's glossiness): a jellyfish, a pane of glass, is a surface.
    if (kind == FILM_KIND_WATER || kind == FILM_KIND_UNDER) {
        peel = carried;
        peel.reentered = false;
        peel.enabled = true;
        peel.analytic = true;
        peel.maxLayers = 100000u;
        peel.minTransmittance = 0.0;
        peel.crossGlossiness = 0.85;
        peel.stopAtReentry = kind == FILM_KIND_UNDER;
        query.maxDistance = maxDistance + filmWater.w;
    }
    if (kind == FILM_KIND_SHADOW_WATER) {
        peel.enabled = true;
        peel.analytic = true;
        peel.maxLayers = 100000u;
        peel.minTransmittance = 0.0;
        peel.crossGlossiness = 0.85;
    }
#endif
#if FILM_RT_CORES
    pjvQueryRTCores(query, true);   // the peel (water) keeps the software walk by itself
#endif
    float mediumBefore = peel.mediumLength;
    PjvSceneIntersectData found = pjvRaySceneIntersectFrom(ray, query, kind == FILM_KIND_FAR ? filmSky.x : (kind == FILM_KIND_WATER || kind == FILM_KIND_UNDER ? maxDistance : 0.0), peel);
#ifdef PJV_SCENE_TRANSPARENCY
    if (kind == FILM_KIND_WATER || kind == FILM_KIND_UNDER) carried = peel;
#endif
    FilmHit h;
    h.hit = false;
    h.t = -1.0;
    h.normal = vec3(0.0, 0.0, 0.0);
    h.albedo = vec3(0.0, 0.0, 0.0);
    h.emission = vec3(0.0, 0.0, 0.0);
    h.glossiness = 0.0;
    h.metallic = 0.0;
    h.transparency = 0.0;
    h.transmission = 0.0;
    // Inside: the march found a voxel at the origin (rayT 0, or no face entered: the normal is zero).
    h.inside = found.foundBox.size >= 0.0 && (found.rayT <= 0.0 || dot(found.normal, found.normal) < 0.5);
    h.edge = max(found.foundBox.size, 0.0);
    h.exit = found.exitT;
    h.face = vec4(0.0, 0.0, 0.0, 0.0);
    h.rotation = vec4(0.0, 0.0, 0.0, 1.0);
    h.withCamera = false;
    h.previous = origin + direction * 1.0e4;   // a miss: a point far along the ray (moves with the camera only)
    h.water = peel.mediumLength - mediumBefore;   // this ask's
    h.reentered = peel.reentered;
    h.header = found.headerIndex;
    h.voxel = found.voxelCoord;
    // The sun's ray from a leaf (D14) asks what stopped it, or what it started in: foliage lets some through.
    if ((kind == FILM_KIND_SHADOW || kind == FILM_KIND_SHADOW_THROUGH) && found.foundBox.size >= 0.0) h.transmission = pjvFetchVoxelMaterialFromHit(found).transmission;
    // The engine's own miss test, as every renderer writes it.
    if (found.foundBox.size < 0.0 || found.rayT <= 0.0 || dot(found.normal, found.normal) < 0.5) return h;
    h.hit = true;
    h.t = found.rayT;
    h.normal = found.normal;
    if (!shadow) {
        PjvVoxelMaterial material = pjvFetchVoxelMaterialFromHit(found);
        h.albedo = material.albedo;   // linear: the engine decodes the palette's sRGB (pjv_color.sc)
        h.emission = material.emission;
        // The paths' cap (film_common.sc); the camera ray keeps the real one, for the sun's highlight
        // and the screen-space reflection.
        h.glossiness = kind == FILM_KIND_CAMERA ? material.glossiness : material.glossiness;
        h.metallic = material.metallic;
        h.transparency = material.transparency;
        h.transmission = material.transmission;
    }
    if (kind == FILM_KIND_CAMERA || kind == FILM_KIND_WATER || kind == FILM_KIND_UNDER) {   // (water: what the camera sees through it)
        // What the reconstruction needs to know the whole voxel: its face's centre, its edge, and its
        // chunk's rotation (the voxel's minimum LOCAL corner plus the turned half-diagonal is its centre).
        h.rotation = pjvHeader(int(found.headerIndex)).rotation;
        float edge = found.foundBox.size;
        vec3 centre = found.foundBox.position + pjvRotationFromQuat(h.rotation) * vec3(edge * 0.5, edge * 0.5, edge * 0.5);
        h.face = vec4(centre + normalize(found.normal) * (edge * 0.5), edge);
        h.previous = origin + direction * found.rayT;
#ifdef FILM_MOTION
        PjvChunkHeader header = pjvHeader(int(found.headerIndex));
        h.previous = filmPreviousPoint(h.previous, found.headerIndex, vec3(header.positionX, header.positionY, header.positionZ), h.rotation);
        h.withCamera = filmWithCamera(found.headerIndex);
#endif
    }
    return h;
}

FilmHit filmTrace(vec3 origin, vec3 direction, int kind, float maxDistance) {
    PjvPeelAccum none = pjvNoPeel();
    return filmTraceCarried(origin, direction, kind, maxDistance, none);
}

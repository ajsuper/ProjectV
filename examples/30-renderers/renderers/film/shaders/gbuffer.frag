layout(location = 0) in vec4 v_color0;
layout(location = 4) in vec2 v_texcoord0;
layout(location = 0) out vec4 pjv_FragData[7];

// gbuffer.frag -- pass 1, render resolution: the camera ray and one sun shadow ray, through one
// filmTrace call site. The shadow ray goes straight at the sun's centre, not to a random point of its
// disc: hard shadows, but no noise in the direct light. (The bounces' sun rays, in sample.frag, still
// sample the disc; their light is denoised.)
//
// Each texel is traced through the centre of one of the window pixels it covers (jitterParams: 2x2 of
// them at half scale, in turn), so over four frames every window pixel is sampled exactly, and a still
// view repeats the same four: the resolve settles to them and stays.
//
// The sun's light is not added here: shadow_soft.frag softens the shadow first (a penumbra sized by the
// distance to what casts it), so this pass hands on whether the sun is seen and, if not, how far away the
// blocker is.
//
// Outputs (in the slots the voxel renderer's reconstruction reads them from):
//   0 gPos     xyz the hit, w distance (< 0 sky)
//   1 gNormal  xyz the face's normal, w the sun's blocker: its distance along the shadow ray, -1 none
//   2 gAlbedo  rgb albedo, a the sun's visibility (1 seen, 0 blocked or facing away)
//   3 gDirect  rgb emission; the sky's radiance for a miss. a the material: filmPackMaterial, plus
//              FILM_WATER_BIT for water (RGBA32F, so its seventeen bits are exact)
//   4 gFace    xyz the face's centre, w the voxel's edge (0 sky)
//   5 gRot     the chunk's rotation
//   6 gMotion  xy where the hit was on screen last frame minus where it is now (uv; jitter-free: both are
//              projections of the hit itself), through its chunk's own motion and the camera's -- the motion
//              vectors the resolve reprojects by and the motion blur follows. z 1 where the chunk is drawn
//              where the camera is (a tool in hand), for framegen
//
// Input: prevPoses (resource, slot 0): every chunk's pose last frame (film_trace.sc).

#include <pjv_compat.glsl>
#include <pjv_camera.sc>      // the engine camera: pjvView*, pjvPrevView*
SAMPLER2D(prevPoses, 0);
#define FILM_MOTION
#define PJV_SCENE_TRANSPARENCY   // see-through water (film-water D3): the march peels it
#define FILM_RT_CORES 0   // camera, sun and water rays: the software walk (film_trace.sc)
#include "film_trace.sc"

#define FILM_UNDER_FOG 0.6
#define FILM_UNDER_STEPS 16   // the camera's ray under water: as FILM_WATER_STEPS, more, since where another component's
                              // bounds overlap the water (a submarine's) the march hands the ray back at each of its edges    // how bright the water's own colour is under water: of the sky straight up's radiance
#define FILM_WATER_STEPS 4   // the most times the camera's ray is asked again through water (film-water D3): the march
                             // peels a body of water whole, so more only where other components' bounds overlap it

// Overcast's wet ground (pjvOvercast, sunDir.w): only the material written here changes -- no ray. From
// FILM_WET_FROM of overcast up, every face turned up is damp (darker, a sheen) and puddles open in it,
// more and wider as the cloud thickens: world-space fractal noise over the ground (FILM_PUDDLE_OCTAVES,
// each turned against the last so no axis shows, the finest about a voxel across), a puddle where it passes
// a threshold that falls with the wetness. The edge band is narrow, so the fine octaves fray the shore
// rather than a smooth curve; the same noise above the threshold is the puddle's depth -- a shallow one is
// darker ground showing through and a little rougher, a deep one a still mirror -- and a margin just below
// it is soaked ground around the shore. A puddle has no metal, its glossiness rising through the glossy
// range to FILM_PUDDLE_GLOSS, so the specular passes that draw every glossy surface (reflect.frag, its
// filters, the mirrors' sharp ray) draw it too. Nothing tests for a roof: a covered floor gets puddles as an
// open one does.
#define FILM_WET_FROM       0.35
#define FILM_PUDDLE_SIZE    32.0    // finest voxels across the coarsest octave's noise cell
#define FILM_PUDDLE_OCTAVES 6
#define FILM_PUDDLE_GLOSS   0.97
float filmPuddleNoise(vec2 p) {
    // fBm, in [0, 1] about 0.5. Each octave turned by ~37 degrees and offset, lacunarity 2.03 (not 2: the
    // lattices never line up).
    float sum = 0.0;
    float amplitude = 0.5;
    float norm = 0.0;
    for (int i = 0; i < FILM_PUDDLE_OCTAVES; i++) {
        sum += amplitude * pjvValueNoise(vec3(p.x, 0.0, p.y));
        norm += amplitude;
        p = vec2(0.8 * p.x - 0.6 * p.y, 0.6 * p.x + 0.8 * p.y) * 2.03 + vec2(17.3, 5.9);
        amplitude *= 0.52;
    }
    return 0.5 + 0.5 * sum / norm;
}
void filmWetGround(vec3 x, vec3 n, float finest, inout vec3 albedo, inout float glossiness, inout float metallic) {
    float wet = smoothstep(FILM_WET_FROM, 1.0, pjvOvercast());
    if (wet <= 0.0 || n.y < 0.95) return;
    float noise = filmPuddleNoise(x.xz / (finest * FILM_PUDDLE_SIZE));
    float threshold = mix(0.72, 0.47, wet);
    float puddle = smoothstep(threshold, threshold + 0.012, noise) * wet;
    float depth = smoothstep(threshold, threshold + 0.12, noise);
    float soaked = smoothstep(threshold - 0.06, threshold, noise) * wet;
    // Damp: wet porous ground darkens and takes a sheen; more so by the shore.
    albedo *= mix(1.0, 0.75, wet) * mix(1.0, 0.8, soaked);
    glossiness = max(glossiness, mix(0.3, 0.5, soaked) * wet);
    // The puddle: water over the floor, the floor showing through where it is shallow.
    albedo *= mix(1.0, mix(0.6, 0.3, depth), puddle);
    glossiness = mix(glossiness, mix(0.8, FILM_PUDDLE_GLOSS, depth), puddle);
    metallic *= 1.0 - puddle;
}

void main() {
    vec2 uv = v_texcoord0 + jitterParams.xy * passTargetRes.zw;
    vec3 direction = pjvViewRayDirection(uv, passTargetRes.xy);
    vec3 toSun = normalize(SUN_DIR);

    vec3 origin = pjvViewPosition();
    vec3 rayDir = direction;
    int kind = FILM_KIND_CAMERA;
    vec4 position = vec4(pjvViewPosition() + direction * 1.0e4, -1.0);
    vec3 normal = vec3(0.0, 0.0, 0.0);
    vec3 albedo = vec3(0.0, 0.0, 0.0);
    vec3 direct = pathSkyView(direction);   // the sky, its clouds and the sun
    float material = 0.0;
    vec4 face = vec4(0.0, 0.0, 0.0, 0.0);
    vec4 rotation = vec4(0.0, 0.0, 0.0, 1.0);
    float facing = 0.0;
    float visible = 0.0;
    float blocker = -1.0;
    vec3 previous = pjvPrevViewPosition() + direction * 1.0e4;   // the sky: moves with the camera's turn only
    float withCamera = 0.0;
    // Foliage (D14, filmLook.w > 0): a leaf's sun ray leaves from its voxel's centre, past its own body, so a leaf
    // seen from its shaded side knows whether the sun strikes its far side. The sun's ray then goes on through
    // foliage: each foliage voxel it meets lets some through (filmFoliageThrough) and it carries on from past that
    // voxel, until open sky (the light stands), anything solid (none), too little left, or FILM_FOLIAGE_RAYS rays
    // (none: still in foliage after that many is deep in it). Starting inside a voxel -- another model's, laid
    // over this surface (a plant on the ground), or the next leaf -- is meeting it. (It once stopped at the second
    // foliage voxel and kept half: a column of vines under a cave's roof kept 15% of the sun, never seeing the rock.)
    float finest = 20.0 * filmSettings.y;
    bool leaf = false;
    float travelled = 0.0;   // the sun's rays: from the first one's origin
    int sunRays = filmSettings.x > 1.5 ? (filmLook.w > 0.0 ? FILM_FOLIAGE_RAYS : 1) : 0;
    // See-through water (film-water D2-D3): the camera's ray goes on through water before the sun's is cast, up to
    // FILM_WATER_STEPS boxes or filmWater.w of water, and what it reaches tints the water's albedo.
    int waterRays = filmWater.w > 0.0 ? FILM_WATER_STEPS : 0;
    int rays = 1 + (waterRays > 0 ? FILM_UNDER_STEPS : 0) + sunRays;
    int sun = 0;              // the sun's rays cast so far
    float inWater = 0.0;      // the camera's ray's length in water
    int peeled = 0;
    float waterExit = 0.0;    // where the ray left the last box of water
    float traceFrom = 0.0;    // the water's next ray: the distance its hit must lie beyond
    vec3 waterAlbedo = vec3(0.0, 0.0, 0.0);
    float waterClarity = 1.0;   // film-water D7: the absorption's scale, from the water's transparency
    // Under water (the camera starts inside a water voxel): the camera's ray goes on through the water, and the first
    // thing it meets that is not water -- the bottom, a plant, a hull -- is the surface drawn, faded by the water's
    // length on the way (FilmHit::water, what the march crossed) into the water's own colour, lit by the sky above
    // (FILM_UNDER_FOG). Its sun ray crosses water too (FILM_KIND_SHADOW_WATER), the light tinted by its way down.
    // Past the surface into air, the sky: faded the same. (No refraction, no light from below the surface.)
    vec3 waterCentre = vec3(0.0, 0.0, 0.0);   // the water voxel the camera's ray hit: its centre
    bool under = false;
    float underWater = 0.0;   // world units of water the camera's ray crossed
    PjvPeelAccum waterPeel = pjvNoPeel();   // carried along a chain of water rays (filmTraceCarried)
    PjvVoxelMaterial cameraIn;
    if (waterRays > 0 && filmPointInWater(origin, cameraIn)) {
        under = true;
        waterAlbedo = cameraIn.albedo;
        float murk = 0.3 / max(cameraIn.transparency - 0.3, 0.01);
        waterClarity = murk * murk;
        traceFrom = 0.0;
        kind = FILM_KIND_UNDER;
    }
    for (int i = 0; i < rays; i++) {   // one call site: the camera's ray, through water, then the sun's
        FilmHit hit = filmTraceCarried(origin, rayDir, kind, (kind == FILM_KIND_WATER || kind == FILM_KIND_UNDER) ? traceFrom : 1e30, waterPeel);
        if (kind == FILM_KIND_CAMERA) {
            if (!hit.hit) break;
            normal = dot(hit.normal, hit.normal) > 0.5 ? normalize(hit.normal) : -direction;
            position = vec4(pjvViewPosition() + direction * hit.t, hit.t);
            albedo = hit.albedo;
            direct = hit.emission;
            bool water = filmIsWaterMaterial(hit.transparency, hit.glossiness);
            // Water: one normal a voxel, from the water's shape round it (film_trace.sc's filmWaterNormal), lit as a
            // whole voxel (its sun ray from the face's centre, below): smooth slopes, voxel-sized facets.
            if (water) {
                waterCentre = hit.face.xyz - normal * (hit.face.w * 0.5);   // (normal: still the face's here)
                normal = filmWaterNormal(hit.header, hit.voxel, normal);
            }
            float glossiness = hit.glossiness;
            float metallic = hit.metallic;
            if (!water && hit.transparency <= 0.0) filmWetGround(position.xyz, normal, 20.0 * filmSettings.y, albedo, glossiness, metallic);
            // Every material at least filmPreset.w glossy (the panel's base glossiness): a little specular
            // everywhere -- the sun's highlight, the sky's sheen, and from 0.3 the screen's reflections.
            if (!water) glossiness = max(glossiness, filmPreset.w);
            float transmission = filmLook.w > 0.0 ? hit.transmission : 0.0;
            leaf = transmission >= FILM_LEAF_FROM;
            material = filmPackMaterial(glossiness, metallic) + (water ? FILM_WATER_BIT : 0.0) + filmPackTransmission(transmission);
            face = hit.face;
            rotation = hit.rotation;
            previous = hit.previous;
            withCamera = hit.withCamera ? 1.0 : 0.0;
            facing = dot(normal, toSun);
            if (water && waterRays > 0) {   // on into the water, from just past its face
                waterAlbedo = albedo;
                // D7: cloudier water fades faster -- 1 at the 0.6 the importers and the island use, 36 at 0.35 (white
                // water), 0.2 at 0.95 (clear).
                float murk = 0.3 / max(hit.transparency - 0.3, 0.01);
                waterClarity = murk * murk;
                // The same ray, from the camera, asked for what lies beyond this box (pjvPeelNextTMin's step:
                // just inside it, so the next box's entry, at its exit, still counts).
                inWater = max(hit.exit - hit.t, 0.0);
                waterExit = hit.exit;
                traceFrom = hit.t + max(min(hit.edge * 0.01, inWater * 0.5), max(hit.t, 1.0) * 1.0e-6);
                kind = FILM_KIND_WATER;
                waterPeel = pjvNoPeel();
                continue;
            }
            if (facing <= 0.0 && !leaf) break;
            if (sunRays == 0) break;
            origin = position.xyz + normal * filmSettings.y;
            // A leaf: from its voxel's centre, out past its body (half a diagonal is 0.87 of an edge) along the sun.
            if (leaf && face.w > 0.0) origin = face.xyz - normal * (face.w * 0.5) + toSun * (face.w * 0.95);
            rayDir = toSun;
            kind = FILM_KIND_SHADOW;
            visible = 1.0;
            continue;
        }
        if (kind == FILM_KIND_UNDER) {
            peeled++;
            underWater += hit.water;
            bool hitWater = hit.hit && filmIsWaterMaterial(hit.transparency, hit.glossiness);
            // Water again after air on the way (FILM_KIND_UNDER stops there): the far wall of a bubble, a surface.
            bool bubble = hitWater && hit.reentered;
            if (hitWater && !bubble && peeled < FILM_UNDER_STEPS) {
                // More water (another component's, or past the march's interval): on from past this voxel, which
                // continues the water the ray is in (not a gap to come back from).
                underWater += max(hit.exit - hit.t, 0.0);
                waterPeel.previousExit = max(waterPeel.previousExit, hit.exit);
                waterPeel.inMedium = true;
                traceFrom = hit.t + max(min(hit.edge * 0.01, max(hit.exit - hit.t, 0.0) * 0.5), max(hit.t, 1.0) * 1.0e-6);
                continue;
            }
            vec3 absorb = filmWater.xyz * waterClarity;
            vec3 through = exp(-absorb * underWater);
            vec3 fog = waterAlbedo * pathSkyView(vec3(0.0, 1.0, 0.0)) * FILM_UNDER_FOG;
            if (!hit.hit) {   // up through the surface: the sky, through the water
                direct = direct * through + fog * (vec3(1.0, 1.0, 1.0) - through);
                break;
            }
            if (hitWater && !bubble) {   // still in water after every ray: deep, the water's own colour
                direct = fog;
                break;
            }
            normal = dot(hit.normal, hit.normal) > 0.5 ? normalize(hit.normal) : -direction;
            position = vec4(pjvViewPosition() + direction * hit.t, hit.t);
            albedo = hit.albedo * through;
            direct = hit.emission * through + fog * (vec3(1.0, 1.0, 1.0) - through);
            float transmission = filmLook.w > 0.0 ? hit.transmission : 0.0;
            material = filmPackMaterial(max(hit.glossiness, filmPreset.w), hit.metallic) + filmPackTransmission(transmission);
            if (bubble) {   // silvery (seen from water, air's surface mirrors), rounded by the water's shape round it
                normal = filmWaterNormal(hit.header, hit.voxel, normal);
                albedo = vec3(0.85, 0.9, 0.95) * through;
                direct += pathSkyView(vec3(0.0, 1.0, 0.0)) * 0.35 * through;   // the sheen of the light caught in it
                material = filmPackMaterial(0.5, 0.0);
            }
            face = hit.face;
            rotation = hit.rotation;
            previous = hit.previous;
            withCamera = hit.withCamera ? 1.0 : 0.0;
            facing = dot(normal, toSun);
            if (facing <= 0.0 || sunRays == 0) break;
            origin = position.xyz + normal * filmSettings.y;
            rayDir = toSun;
            kind = FILM_KIND_SHADOW_WATER;
            visible = 1.0;
            continue;
        }
        if (kind == FILM_KIND_WATER) {
            // In water: past its box. Out of it into air and back into water (a stream's far side): on past the
            // gap, which does not count. Anything else is the bottom; nothing, or too far in water, is deep.
            bool deep = true;
            bool done = true;
            vec3 bottom = vec3(0.0, 0.0, 0.0);
            peeled++;
            if (hit.hit && filmIsWaterMaterial(hit.transparency, hit.glossiness)) {
                // More water: its box's length counts (after a gap of air too -- a stream's far side).
                // (Up to its exit: the water the march passed on the way, and this box.)
                inWater += max(hit.exit - waterExit, 0.0);
                waterExit = max(waterExit, hit.exit);
                traceFrom = hit.t + max(min(hit.edge * 0.01, max(hit.exit - hit.t, 0.0) * 0.5), max(hit.t, 1.0) * 1.0e-6);
                done = inWater >= filmWater.w || peeled >= waterRays;
            } else if (hit.hit) {
                inWater += max(hit.t - waterExit, 0.0);   // the water the march passed to reach it
                bottom = hit.albedo;
                deep = inWater >= filmWater.w;
            }
            if (!done) continue;
            // D2, D4, D7: the bottom faded by the way to it in water and by the sun's way down to it; the water's
            // own colour for what the water took.
            vec3 absorb = filmWater.xyz * waterClarity;
            vec3 through = deep ? vec3(0.0, 0.0, 0.0) : exp(-absorb * inWater);
            vec3 down = exp(-absorb * inWater * abs(direction.y));
            albedo = waterAlbedo * (vec3(1.0, 1.0, 1.0) - through) + bottom * through * down;
            if ((facing <= 0.0 && !leaf) || sunRays == 0) break;
            // Per voxel: the sun's ray from the voxel's centre, across any water over it (a step's riser lies under
            // the next voxel's water: lit through it, not shadowed by it).
            origin = waterCentre + normal * (face.w * 0.5);
            rayDir = toSun;
            kind = FILM_KIND_SHADOW_WATER;
            visible = 1.0;
            continue;
        }
        if (kind == FILM_KIND_SHADOW_WATER) {   // the sun's light under water: tinted by its way down, then as any sun ray
            albedo *= exp(-filmWater.xyz * waterClarity * hit.water);
            blocker = hit.hit ? hit.t : -1.0;
            if (hit.hit) visible = 0.0;
            break;
        }
        float t = hit.hit ? hit.t : 0.0;
        if (sun == 0) blocker = hit.hit ? hit.t : -1.0;
        if (!hit.hit && !hit.inside) break;   // open: the light stands
        visible *= filmLook.w > 0.0 ? filmFoliageThrough(hit.transmission, leaf, sun, travelled + t, finest) : 0.0;
        sun++;
        if (visible < FILM_FOLIAGE_LEFT || sun >= sunRays) { visible = 0.0; break; }
        float step = t + max(hit.edge * 1.8, 1.8 * finest);   // on, from past that voxel
        origin += toSun * step;
        travelled += step;
        kind = FILM_KIND_SHADOW_THROUGH;   // on past foliage: as bricks
    }
    pjv_FragData[0] = position;
    pjv_FragData[1] = vec4(normal, blocker);
    pjv_FragData[2] = vec4(albedo, visible);
    pjv_FragData[3] = vec4(direct, material);
    pjv_FragData[4] = face;
    pjv_FragData[5] = rotation;
    bool nowInFront;
    bool thenInFront;
    vec2 now = pjvViewUV(position.xyz, passTargetRes.xy, nowInFront);
    vec2 then = pjvPrevViewUV(previous, passTargetRes.xy, thenInFront);
    pjv_FragData[6] = vec4(thenInFront ? then - now : vec2(0.0, 0.0), withCamera, 0.0);
}

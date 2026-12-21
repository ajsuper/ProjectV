layout(location = 0) in vec4 v_color0;
layout(location = 4) in vec2 v_texcoord0;
layout(location = 0) out vec4 pjv_FragColor;

// =============================================================================
// basic.sc -- the engine's basic renderer (graphics/basic_renderer.h): basic.frag, and
// basic_transparent.frag with PJV_BASIC_TRANSPARENT (a .sc, so the build sees both depend on it).
//
// One primary ray per pixel, straight to the back buffer: the voxel's stored
// colour, lit by one sun with plain N.L and light from the sky so faces turned
// away still read; each face's own normal, or the voxels' smoothed when asked. No shadows, no AO, no anti-aliasing, no history. It is a way
// to see a scene without writing a renderer; the look is BasicRendererOptions',
// uploaded as the pjvBasic* uniforms below.
//
// basic_transparent.frag compiles it with PJV_BASIC_TRANSPARENT, for
// BasicRendererOptions::transparency: the ray sees through transparent voxels
// (the library's peel: each body's tint and absorption, bent at its surface when
// asked), and a transparent surface reflects the sky by Fresnel.
// =============================================================================

#include <pjv_compat.glsl>
#include <pjv_scene.sc>
#include <pjv_camera.sc>      // the engine camera: pjvView*
#include <pjv_color.sc>

uniform vec4 pjvBasicSun;           // xyz: toward the sun, unit length
uniform vec4 pjvBasicSunColour;     // xyz: linear
uniform vec4 pjvBasicAmbientAbove;  // xyz: linear light on a face turned straight up
uniform vec4 pjvBasicAmbientBelow;  // xyz: ... and straight down
uniform vec4 pjvBasicSkyAbove;      // xyz: the sky straight up, sRGB
uniform vec4 pjvBasicSkyBelow;      // xyz: ... and straight down
uniform vec4 pjvBasicShading;       // x: 1 smooth normals (pjvSmoothVoxelNormal), 0 each face's own; y: 1 refraction;
                                    // w: the farthest a ray goes through a body

vec3 sky(vec3 direction) {
    float height = clamp(direction.y * 0.5 + 0.5, 0.0, 1.0);
    return pjvSrgbToLinear(mix(pjvBasicSkyBelow.xyz, pjvBasicSkyAbove.xyz, height * height));
}

// A miss is reported through foundBox.size and rayT rather than a flag. Trust the march's own hit data
// instead of re-intersecting the box: a fresh slab test disagrees by ULPs on boundary-exact hits and calls
// them misses.
bool hit(PjvSceneIntersectData h) { return !(h.foundBox.size < 0.0 || h.rayT <= 0.0 || dot(h.normal, h.normal) < 0.5); }

vec3 surfaceNormal(PjvSceneIntersectData h) {
    vec3 normal = normalize(h.normal);
    if (pjvBasicShading.x > 0.5) normal = pjvSmoothVoxelNormal(h.voxelCoord, h.headerIndex, normal);
    return normal;
}

// What a ray in `direction` sees at `h`: its voxel lit by the sun and the sky, or the sky.
vec3 shade(PjvSceneIntersectData h, vec3 direction) {
    if (!hit(h)) return sky(direction);
    vec3 albedo = pjvFetchVoxelColor(h.foundBox, h.headerIndex);
    vec3 normal = surfaceNormal(h);
    float sun = max(dot(normal, pjvBasicSun.xyz), 0.0);
    vec3 skyLight = mix(pjvBasicAmbientBelow.xyz, pjvBasicAmbientAbove.xyz, normal.y * 0.5 + 0.5);
    return albedo * (pjvBasicSunColour.xyz * sun + skyLight);
}

void main() {
    vec2 resolution = passTargetRes.xy;
    PjvRay ray;
    ray.origin    = pjvViewPosition();
    ray.direction = pjvViewRayDirection(v_texcoord0, resolution);

    // A query carries the march's budget and level-of-detail policy. The march
    // stops at the first hit, so a large budget costs only the rays that need it:
    // the long ones across a streamed world hundreds of metres wide.
    PjvRayQuery rayQuery = pjvPrimaryQuery(1024u);
    rayQuery.maxRaySteps = 1024u;
    rayQuery.startLOD = 0;
    rayQuery.finishLOD = 0;
    rayQuery.distanceToFinishLOD = 100000;

    PjvSceneIntersectData sceneHit = pjvRaySceneIntersect(ray, rayQuery).hit;
    vec3 colour = shade(sceneHit, ray.direction);

#ifdef PJV_BASIC_TRANSPARENT
    // The first surface met is transparent: the sky it reflects (Schlick's Fresnel at its IOR), and what the ray sees
    // through it -- bent once at the surface when asked, then marched on with the library's peel passing every
    // see-through voxel in place (analytic, its layers unbounded, as film's water) to the first solid one. Where another
    // component's bounds overlap the body, the march hands a box of it back and is asked again past it.
    if (hit(sceneHit)) {
        PjvVoxelMaterial body = pjvFetchVoxelMaterialFromHit(sceneHit);
        if (body.transparency > 0.0) {
            vec3 normal = surfaceNormal(sceneHit);
            float cosine = clamp(-dot(ray.direction, normal), 0.0, 1.0);
            float f0 = (body.ior - 1.0) / (body.ior + 1.0);
            f0 = max(f0 * f0, 0.02);
            float fresnel = f0 + (1.0 - f0) * pow(1.0 - cosine, 5.0);
            vec3 reflected = sky(reflect(ray.direction, normal));

            PjvRay through = ray;
            through.origin = ray.origin + ray.direction * sceneHit.rayT;
            if (pjvBasicShading.y > 0.5 && body.ior > 1.0) {
                vec3 bent = refract(ray.direction, normal, 1.0 / body.ior);
                if (dot(bent, bent) > 0.5) through.direction = normalize(bent);
            }
            through.origin += through.direction * (0.01 * max(sceneHit.foundBox.size, 0.0));
            PjvPeelAccum peel = pjvNoPeel();
            peel.enabled = true;
            peel.analytic = true;
            peel.maxLayers = 100000u;
            peel.minTransmittance = 0.0;
            PjvRayQuery query = rayQuery;
            query.maxDistance = pjvBasicShading.w;
            float tMin = 0.0;
            PjvSceneIntersectData behind;
            behind.rayT = -1.0;
            for (int ask = 0; ask < 8; ask++) {
                PjvSceneIntersectData found = pjvRaySceneIntersectFrom(through, query, tMin, peel);
                behind = found;
                if (!hit(found) || found.rayT >= query.maxDistance) { behind.rayT = -1.0; break; }
                if (pjvFetchVoxelMaterialFromHit(found).transparency <= 0.0) break;   // the bottom
                tMin = found.rayT + 0.5 * max(found.exitT - found.rayT, 0.0);   // a box of the body handed back: past it
                behind.rayT = -1.0;
            }
            // The body takes light by its colour (the more, the less of a channel its albedo keeps) and gives back
            // what it scattered in that colour, lit by the sky above and the sun.
            float extinction = body.transmission <= 0.0 ? 0.0 : exp2(body.transmission * 255.0 / 16.0 - 8.0);
            vec3 sigma = extinction * (1.0 - body.albedo) + 1e-4;
            float depth = hit(behind) ? behind.rayT : query.maxDistance;
            vec3 transmittance = exp(-sigma * depth);
            vec3 seen = hit(behind) ? shade(behind, through.direction) : vec3(0.0);
            vec3 light = pjvBasicAmbientAbove.xyz + pjvBasicSunColour.xyz * max(pjvBasicSun.y, 0.0);
            vec3 transmitted = seen * transmittance + body.albedo * light * (1.0 - transmittance) + body.emission;
            colour = mix(transmitted, reflected, fresnel);
        }
    }
#endif

    colour = pjvDisplay(colour, 1.0, gl_FragCoord.xy);   // linear light out to the screen

    pjv_FragColor = vec4(colour, 1.0);
}

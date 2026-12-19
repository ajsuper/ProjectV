// The engine's basic renderer's pixel (shaders/engine/basic.frag), for the compute versions of it the GPU check
// draws (docs/plans/compute-passes.md): basic-compute, and compaction. The colour as basic.frag writes it.
#ifndef GPU_TEST_BASIC_SHADE_SC
#define GPU_TEST_BASIC_SHADE_SC

#include <pjv_scene.sc>
#include <pjv_camera.sc>
#include <pjv_color.sc>

uniform vec4 pjvBasicSun;           // xyz: toward the sun, unit length
uniform vec4 pjvBasicSunColour;     // xyz: linear
uniform vec4 pjvBasicAmbientAbove;  // xyz: linear light on a face turned straight up
uniform vec4 pjvBasicAmbientBelow;  // xyz: ... and straight down
uniform vec4 pjvBasicSkyAbove;      // xyz: the sky straight up, sRGB
uniform vec4 pjvBasicSkyBelow;      // xyz: ... and straight down

vec3 basicSky(vec3 direction) {
    float height = clamp(direction.y * 0.5 + 0.5, 0.0, 1.0);
    return pjvSrgbToLinear(mix(pjvBasicSkyBelow.xyz, pjvBasicSkyAbove.xyz, height * height));
}

vec4 basicShade(ivec2 pixel, vec2 uv) {
    PjvRay ray;
    ray.origin    = pjvViewPosition();
    ray.direction = pjvViewRayDirection(uv, passTargetRes.xy);

    PjvRayQuery rayQuery = pjvPrimaryQuery(1024u);
    rayQuery.maxRaySteps = 1024u;
    rayQuery.startLOD = 0;
    rayQuery.finishLOD = 0;
    rayQuery.distanceToFinishLOD = 100000;

    PjvSceneIntersectData sceneHit = pjvRaySceneIntersect(ray, rayQuery).hit;

    vec3 normal = sceneHit.normal;
    vec3 colour;
    if (sceneHit.foundBox.size < 0.0 || sceneHit.rayT <= 0.0 || dot(normal, normal) < 0.5) {
        colour = basicSky(ray.direction);
    } else {
        vec3 albedo = pjvFetchVoxelColor(sceneHit.foundBox, sceneHit.headerIndex);
        normal = normalize(normal);
        float sun = max(dot(normal, pjvBasicSun.xyz), 0.0);
        vec3 skyLight = mix(pjvBasicAmbientBelow.xyz, pjvBasicAmbientAbove.xyz, normal.y * 0.5 + 0.5);
        colour = albedo * (pjvBasicSunColour.xyz * sun + skyLight);
    }
    return vec4(pjvDisplay(colour, 1.0, vec2(pixel) + 0.5), 1.0);
}

#endif

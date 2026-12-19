layout(location = 0) in vec4 v_color0;
layout(location = 4) in vec2 v_texcoord0;
layout(location = 0) out vec4 pjv_FragColor;

// =============================================================================
// basic.frag -- Hello Voxel's whole renderer.
//
// One primary ray per pixel, straight to the back buffer: the voxel's stored
// colour, lit by one fixed sun with plain N.L and a little light from the sky so
// faces turned away still read. No shadows, no AO, no anti-aliasing, no history.
// It is the engine's basic renderer (shaders/engine/basic.frag) with its look
// written in, as a renderer folder: the starting point for one of your own.
//
// Everything specific to ProjectV is in the two calls below. pjvViewRayDirection
// turns a pixel into a camera ray (pjv_camera.sc), and pjvRaySceneIntersect marches
// it through the voxel scene -- loose chunks or a grid alike (pjv_scene.sc). Both
// are the engine's shader library, which the build puts on the shader compiler's include path.
// =============================================================================

#include <pjv_compat.glsl>
#include <pjv_scene.sc>
#include <pjv_camera.sc>      // the engine camera: pjvView*, pjvPrevView*
#include <pjv_color.sc>

#define SUN normalize(vec3(0.35, 0.85, 0.4))

vec3 sky(vec3 direction) {
    float height = clamp(direction.y * 0.5 + 0.5, 0.0, 1.0);
    return pjvSrgbToLinear(mix(vec3(0.10, 0.11, 0.14), vec3(0.42, 0.55, 0.72), height * height));   // picked as sRGB
}

void main() {
    PjvRay ray;
    ray.origin    = pjvViewPosition();
    ray.direction = pjvViewRayDirection(v_texcoord0, passTargetRes.xy);   // passTargetRes: the engine's, this pass's size

    // A query carries the march's budget and level-of-detail policy. The march
    // stops at the first hit, so a large budget costs only the rays that need it:
    // the long ones across a streamed world hundreds of metres wide.
    PjvRayQuery rayQuery = pjvPrimaryQuery(1024u);
    rayQuery.maxRaySteps = 1024u;
    rayQuery.startLOD = 0;
    rayQuery.finishLOD = 0;
    rayQuery.distanceToFinishLOD = 100000;

    PjvSceneIntersectData sceneHit = pjvRaySceneIntersect(ray, rayQuery).hit;

    // A miss is reported through foundBox.size and rayT rather than a flag. Trust
    // the march's own hit data instead of re-intersecting the box: a fresh slab
    // test disagrees by ULPs on boundary-exact hits and calls them misses.
    vec3 normal = sceneHit.normal;
    vec3 colour;
    if (sceneHit.foundBox.size < 0.0 || sceneHit.rayT <= 0.0 || dot(normal, normal) < 0.5) {
        colour = sky(ray.direction);
    } else {
        vec3 albedo = pjvFetchVoxelColor(sceneHit.foundBox, sceneHit.headerIndex);
        normal = normalize(normal);
        float sun = max(dot(normal, SUN), 0.0);
        float skyLight = 0.3 + 0.1 * normal.y;   // more from above than below
        colour = albedo * (0.75 * sun + skyLight);
    }

    colour = pjvDisplay(colour, 1.0, gl_FragCoord.xy);   // linear light out to the screen

    pjv_FragColor = vec4(colour, 1.0);
}

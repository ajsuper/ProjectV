$input v_color0
$input v_texcoord0

// =============================================================================
// basic_gbuffer.frag -- the basic renderer below full resolution, pass 1 of 2
// (graphics/basic_renderer.h, BasicRendererOptions::renderScale).
//
// basic.frag's ray and light, at the render scale, written as a G-buffer that
// basic_reconstruct.frag rebuilds the window from, voxel by voxel. Besides the lit
// colour it records what the reconstruction needs to know the whole voxel a texel
// saw: its face's centre, its edge and its chunk's rotation.
//
// Outputs (the targets' order in basic_renderer.cpp):
//   0 basicColour  rgb lit colour, linear (the sky's on a miss)
//   1 basicNormal  xyz the face's normal
//   2 basicFace    xyz the face's centre, w the voxel's edge (0: sky)
//   3 basicRot     the chunk's rotation
// =============================================================================

#include <bgfx_shader.sh>
#include <pjv_scene.sc>
#include <pjv_camera.sc>      // the engine camera: pjvView*
#include <pjv_color.sc>

uniform vec4 pjvBasicSun;           // xyz: toward the sun, unit length
uniform vec4 pjvBasicSunColour;     // xyz: linear
uniform vec4 pjvBasicAmbientAbove;  // xyz: linear light on a face turned straight up
uniform vec4 pjvBasicAmbientBelow;  // xyz: ... and straight down
uniform vec4 pjvBasicSkyAbove;      // xyz: the sky straight up, sRGB
uniform vec4 pjvBasicSkyBelow;      // xyz: ... and straight down

vec3 sky(vec3 direction) {
    float height = clamp(direction.y * 0.5 + 0.5, 0.0, 1.0);
    return pjvSrgbToLinear(mix(pjvBasicSkyBelow.xyz, pjvBasicSkyAbove.xyz, height * height));
}

void main() {
    vec2 resolution = passTargetRes.xy;
    PjvRay ray;
    ray.origin    = pjvViewPosition();
    ray.direction = pjvViewRayDirection(v_texcoord0, resolution);

    PjvRayQuery rayQuery = pjvPrimaryQuery(1024u);
    rayQuery.maxRaySteps = 1024u;
    rayQuery.startLOD = 0;
    rayQuery.finishLOD = 0;
    rayQuery.distanceToFinishLOD = 100000;

    PjvSceneIntersectData sceneHit = pjvRaySceneIntersect(ray, rayQuery).hit;

    vec3 normal = sceneHit.normal;
    vec3 colour;
    vec4 face = vec4(0.0, 0.0, 0.0, 0.0);
    vec4 rotation = vec4(0.0, 0.0, 0.0, 1.0);
    if (sceneHit.foundBox.size < 0.0 || sceneHit.rayT <= 0.0 || dot(normal, normal) < 0.5) {
        colour = sky(ray.direction);
        normal = vec3(0.0, 0.0, 0.0);
    } else {
        vec3 albedo = pjvFetchVoxelColor(sceneHit.foundBox, sceneHit.headerIndex);
        normal = normalize(normal);
        float sun = max(dot(normal, pjvBasicSun.xyz), 0.0);
        vec3 skyLight = mix(pjvBasicAmbientBelow.xyz, pjvBasicAmbientAbove.xyz, normal.y * 0.5 + 0.5);
        colour = albedo * (pjvBasicSunColour.xyz * sun + skyLight);
        // The voxel's minimum LOCAL corner plus the turned half-diagonal is its centre.
        float edge = sceneHit.foundBox.size;
        rotation = pjvHeader(int(sceneHit.headerIndex)).rotation;
        vec3 centre = sceneHit.foundBox.position + pjvRotationFromQuat(rotation) * vec3(edge * 0.5, edge * 0.5, edge * 0.5);
        face = vec4(centre + normal * (edge * 0.5), edge);
    }

    gl_FragData[0] = vec4(colour, 1.0);
    gl_FragData[1] = vec4(normal, 0.0);
    gl_FragData[2] = face;
    gl_FragData[3] = rotation;
}

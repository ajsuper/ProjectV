// =============================================================================
// lab.sc -- the transparency lab's one pass, compiled once per variant (lab_v<N>.frag).
//
//   LAB_VARIANT 0  off       PJV_SCENE_TRANSPARENCY not defined: the floor every variant is measured against
//   LAB_VARIANT 1  base      the shader library as it is on main: gate on, the query asks
//   LAB_VARIANT 2  skip      + a layer is a surface, not a voxel (PJV_PEEL_INTERFACE_BUDGET)
//                            + a uniform tile of one see-through material is crossed in one step (PJV_PEEL_TILE_SKIP)
//   LAB_VARIANT 3  lean      skip + the solo interval measured from tMin (PJV_PEEL_SOLO_FROM_TMIN)
//                            + no decoded materials carried through the march (PJV_PEEL_LEAN)
//                            (16 scene-level peel passes, as base: 4 was tried and lost layers)
//   LAB_VARIANT 4  gate      gate on, the query does NOT ask: what compiling it in costs by itself
//   LAB_VARIANT 5  budget    base + layers count surfaces only (no tile skip): what the skip itself buys
//   LAB_VARIANT 6  run       lean + a body's voxels summed and applied once, not per voxel; the same palette
//                            entry recognised without decoding it (PJV_PEEL_RUN)
//   LAB_VARIANT 7  grant     run + the component that won a pass consumes up to the next OTHER component's
//                            content, and ties between components go to the opaque voxel (PJV_PEEL_GRANT)
//   LAB_VARIANT 8  notie     grant without the tie rule (PJV_MAX_PEEL_ITERATIONS 4 was tried here: same binary)
//   LAB_VARIANT 9  fast      notie + a 64^3 region all of one medium crossed in one step (PJV_PEEL_REGION_SKIP)
//
// One primary ray, one sun shadow ray through the same transparency, flat sky. labParams.x picks a view:
//   0 shaded, 1 transmittance (raw, for the check), 2 hit distance / stop reason / layers (raw, for the check),
//   3 stop reason as colours, 4 march steps as a heat map.
// labParams.y > 0.5: rays come from labOrtho* (an orthographic grid the CPU reference repeats exactly).
// =============================================================================

layout(location = 0) in vec4 v_color0;
layout(location = 4) in vec2 v_texcoord0;
layout(location = 0) out vec4 pjv_FragColor;

#include <pjv_compat.glsl>

#if LAB_VARIANT >= 1
#define PJV_SCENE_TRANSPARENCY
#endif
#define PJV_PEEL_CLASSIC   // the variants below choose the peel's parts themselves
#if LAB_VARIANT != 0 && LAB_VARIANT != 4
#define LAB_ASKS 1
#else
#define LAB_ASKS 0
#endif
#if LAB_VARIANT == 5
#define PJV_PEEL_INTERFACE_BUDGET
#endif
#if LAB_VARIANT == 2 || LAB_VARIANT == 3 || LAB_VARIANT >= 6
#define PJV_PEEL_INTERFACE_BUDGET
#define PJV_PEEL_TILE_SKIP
#endif
#if LAB_VARIANT == 3 || LAB_VARIANT >= 6
#define PJV_PEEL_SOLO_FROM_TMIN
#define PJV_PEEL_LEAN
// (4 scene-level passes measured worse for lean: mixed map 9-15% wrong from PJV_STOP_ITERATIONS; 16 kept)
#endif
#if LAB_VARIANT >= 6
#define PJV_PEEL_RUN
#endif
#if LAB_VARIANT >= 7
#define PJV_PEEL_GRANT
#endif
#if LAB_VARIANT == 7
#define PJV_PEEL_TIE_OPAQUE
#endif
#if LAB_VARIANT >= 9
#define PJV_PEEL_REGION_SKIP
#endif
#define PJV_SCENE_MATERIAL

#include <pjv_scene.sc>
#include <pjv_camera.sc>
#include <pjv_color.sc>

uniform vec4 labParams;    // x view, y check rays, z hit-distance scale (check view 2), w shadows on
uniform vec4 labParams2;   // x stochastic primary interfaces, y primary layer budget, z shadow layer budget, w step budget
uniform vec4 labParams3;   // x primary rays' absorption cut-off (transmittance), y shadow rays', z > 0.5: shadow rays opaque (experiment)
uniform vec4 labOrthoO;    // check rays: the grid's centre
uniform vec4 labOrthoU;    //   its full height, along the image's x (times the aspect: its width)
uniform vec4 labOrthoV;    //   its full height, as a vector (up in the image)
uniform vec4 labOrthoD;    //   the rays' direction

#define SUN normalize(vec3(0.35, 0.85, 0.4))

vec3 sky(vec3 direction) {
    float height = clamp(direction.y * 0.5 + 0.5, 0.0, 1.0);
    return pjvSrgbToLinear(mix(vec3(0.10, 0.11, 0.14), vec3(0.42, 0.55, 0.72), height * height));
}

bool isHit(PjvSceneIntersectData h) {
    return !(h.foundBox.size < 0.0 || h.rayT <= 0.0 || dot(h.normal, h.normal) < 0.5);
}

vec3 heat(float x) {
    x = clamp(x, 0.0, 1.0);
    return clamp(vec3(1.5 - abs(4.0 * x - 3.0), 1.5 - abs(4.0 * x - 2.0), 1.5 - abs(4.0 * x - 1.0)), 0.0, 1.0);
}

void main() {
    vec2 uv = v_texcoord0;
    PjvRay ray;
    bool check = labParams.y > 0.5;
    if (check) {
        ray.origin = labOrthoO.xyz + (uv.x - 0.5) * labOrthoU.xyz * (passTargetRes.x / passTargetRes.y) + (0.5 - uv.y) * labOrthoV.xyz;
        ray.direction = normalize(labOrthoD.xyz);
    } else {
        ray.origin = pjvViewPosition();
        ray.direction = pjvViewRayDirection(uv, passTargetRes.xy);
    }

    uint seed = uint(gl_FragCoord.x) * 1973u + uint(gl_FragCoord.y) * 9277u + uint(pjvAnimTime.x * 60.0) * 26699u;

    PjvRayQuery q = pjvPrimaryQuery(uint(labParams2.w));
    q.maxRaySteps = uint(labParams2.w);
#if LAB_ASKS
    pjvQueryTransparency(q, uint(labParams2.y), seed);
    if (labParams2.x < 0.5) q.flags |= PJV_Q_ANALYTIC;
    q.minTransmittance = labParams3.x;
#endif
    pjvQueryWantMaterial(q);

    PjvSceneHit sh = pjvRaySceneIntersect(ray, q);
    bool hit = isHit(sh.hit);

    int view = int(labParams.x + 0.5);
    if (view == 1) {   // raw transmittance; an opaque hit keeps what reached it, a miss what reached the sky
        pjv_FragColor = vec4(clamp(sh.transmittance, 0.0, 1.0), 1.0);
        return;
    }
    if (view == 2) {   // R hit distance / scale (0 = miss), G stop reason / 8, B layers / 64
        float d = hit ? clamp(sh.hit.rayT / labParams.z, 0.0, 1.0) : 0.0;
        pjv_FragColor = vec4(d, float(sh.stopReason) / 8.0, float(sh.layers) / 64.0, 1.0);
        return;
    }
    if (view == 3) {
        vec3 c = vec3(0.0, 0.0, 0.0);
        uint s = sh.stopReason;
        if (s == PJV_STOP_OPAQUE) c = vec3(0.2, 0.2, 0.2);
        else if (s == PJV_STOP_NO_GEOMETRY) c = vec3(0.1, 0.2, 0.5);
        else if (s == PJV_STOP_LAYER_BUDGET) c = vec3(1.0, 0.0, 0.0);
        else if (s == PJV_STOP_ITERATIONS) c = vec3(1.0, 0.0, 1.0);
        else if (s == PJV_STOP_STEPS) c = vec3(1.0, 1.0, 0.0);
        else if (s == PJV_STOP_ABSORBED) c = vec3(0.0, 1.0, 0.0);
        else if (s == PJV_STOP_TMIN_STALL) c = vec3(0.0, 1.0, 1.0);
        else c = vec3(1.0, 1.0, 1.0);
        pjv_FragColor = vec4(pjvLinearToSrgb(c), 1.0);
        return;
    }
    if (view == 4) {
        pjv_FragColor = vec4(heat(float(sh.hit.steps) / 256.0), 1.0);
        return;
    }

    vec3 colour;
    if (!hit) {
        colour = sh.emission + sh.transmittance * sky(ray.direction);
    } else {
        PjvVoxelMaterial m = sh.materialValid ? sh.material : pjvFetchVoxelMaterialFromHit(sh.hit);
        vec3 normal = normalize(sh.hit.normal);
        vec3 position = sh.finalRay.origin + sh.finalRay.direction * sh.hit.rayT;
        vec3 sunLight = vec3(1.0, 1.0, 1.0);
        if (labParams.w > 0.5) {
            PjvRay shadowRay;
            shadowRay.origin = position + normal * 1e-3;
            shadowRay.direction = SUN;
            PjvRayQuery sq = pjvShadowQuery(uint(labParams2.w), 1.0e4);
#if LAB_ASKS
            if (labParams3.z < 0.5) pjvQueryTransparency(sq, uint(labParams2.z), seed);
            sq.minTransmittance = labParams3.y;
#endif
            sunLight = pjvRaySceneTransmittance(shadowRay, sq);
        }
        float sun = max(dot(normal, SUN), 0.0);
        float skyLight = 0.3 + 0.1 * normal.y;
        colour = sh.emission + sh.transmittance * (m.albedo * (0.75 * sun * sunLight + skyLight) + m.emission);
    }
    pjv_FragColor = vec4(pjvDisplay(colour, 1.0, gl_FragCoord.xy), 1.0);
}

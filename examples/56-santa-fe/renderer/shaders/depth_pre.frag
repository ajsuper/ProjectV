layout(location = 0) in vec4 v_color0;
layout(location = 4) in vec2 v_texcoord0;
layout(location = 0) out vec4 pjv_FragData[1];

// =============================================================================
// depth_pre.frag  --  Pass 0 of the mountains renderer: how far each ray may skip.
//
// At an eighth of the window each way (a quarter of the G-buffer's), one camera ray per texel,
// through its centre: how far it went before it hit anything, or that it hit nothing. gbuffer_shade
// starts each of its rays a little short of the nearest of the nine around it, so it does not walk the
// empty cells of every ring in front of the ground again ("beam optimisation").
//
// Conservative where it matters: a silhouette's near side wins the minimum, so a ray that just grazes
// a ridge still starts in front of it. A feature narrower than a pre-pass texel can slip between nine
// rays; the rings keep voxels about three window pixels wide or more, and a pre-pass texel is eight.
//
// The far field is marched the same way when the voxels miss, so its long rays skip ahead too.
//
// Output: x the distance to the hit (1e9: nothing).
// =============================================================================

#include <pjv_compat.glsl>
#define PJV_SCENE_GRIDS_FIRST   // props: many small loose chunks over grid terrain (pjv_scene.sc)
#include <pjv_scene.sc>
#include <pjv_camera.sc>

// The far field too, past the voxels: its rays are the long ones.
SAMPLER2D(farHeight, 0);
SAMPLER2D(farColour, 1);
SAMPLER2D(farState, 2);
SAMPLER2D(farCanopy, 3);
#include <mountains_far.sc>

void main() {
    vec2 res = passTargetRes.xy;
    PjvRay ray;
    ray.origin = pjvViewPosition();
    ray.direction = pjvViewRayDirection(v_texcoord0, res);
    PjvRayQuery rq = pjvPrimaryQuery(100u);
    rq.maxRaySteps = 768u;
    // Props too: ring 0's trees are props, and a camera ray must not start behind one.
    rq.startLOD = 0;
    rq.finishLOD = 2u;
    rq.distanceToFinishLOD = 10000u;
    PjvSceneIntersectData found = pjvRaySceneIntersect(ray, rq).hit;
    bool hit = !(found.foundBox.size < 0.0 || found.rayT <= 0.0 || dot(found.normal, found.normal) < 0.5);
    float t = hit ? found.rayT : 1e9;
    if (!hit) {
        float tFar;
        int ring;
        // The crowns too (at this pass's coarser footprint, which only makes them rounder): a camera ray must
        // not start beyond a tree top in front of the ground it would have hit.
        mtnLodBase = 0.0;
        mtnLodSlope = 2.0 * pjvViewTanHalfFov() / res.y;
        if (mtnFarMarch(ray.origin, ray.direction, mtnLeaveVoxels(ray.origin, ray.direction), 2.0e5, true, tFar, ring)) t = tFar;
    }
    pjv_FragData[0] = vec4(t, 0.0, 0.0, 1.0);
}

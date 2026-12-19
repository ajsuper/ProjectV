// ray_bench.sc -- the ray-query bench (docs/plans/ray-queries.md, R5): one kind of ray a pass, so the gallery's
// --bench times each apart. RAY_BENCH_KIND 0 casts the camera's rays, 1 a shadow ray to the sun from each hit,
// 2 a bounce in a cosine-weighted direction from each hit. The *_rt.comp shaders are the same asking for the RT
// cores (pjvQueryRTCores; the ray-bench-rq folder): their .rt.spv variants, on a device with ray queries.
#include <pjv_compat.glsl>
#include <pjv_scene.sc>
#include <pjv_camera.sc>

uniform vec4 frameCount;   // x: the frame
uniform vec4 sunDir;       // xyz: towards the sun

#if RAY_BENCH_KIND == 0
PJV_OUTPUT(0, rgba32f, s_hit);      // the hit's position, its distance (-1: none)
PJV_OUTPUT(1, rgba16f, s_normal);   // its normal
#else
SAMPLER2D(gHit, 0);
SAMPLER2D(gNormal, 1);
PJV_OUTPUT(0, rgba16f, s_out);      // shadow: x 1 lit, 0 not; bounce: x the hit's distance (-1: none)
#endif

uint rayBenchHash(uint x) {
    x ^= x >> 16u; x *= 0x7feb352du; x ^= x >> 15u; x *= 0x846ca68bu; x ^= x >> 16u;
    return x;
}

void main() {
    ivec2 pixel;
    vec2 uv;
    if (!pjvComputePixel(pixel, uv)) return;
    vec2 res = passTargetRes.xy;
    PjvRay ray;
#if RAY_BENCH_KIND == 0
    ray.origin = pjvViewPosition();
    ray.direction = pjvViewRayDirection(uv, res);
    PjvRayQuery q = pjvPrimaryQuery(256u);
    q.startLOD = 0u;
    q.finishLOD = 0u;
    q.distanceToFinishLOD = 10000u;
#ifdef RAY_BENCH_RT
    pjvQueryRTCores(q, true);
#endif
    PjvSceneIntersectData found = pjvRaySceneIntersect(ray, q).hit;
    bool hit = found.foundBox.size > 0.0 && found.rayT > 0.0 && dot(found.normal, found.normal) > 0.5;
    imageStore(s_hit, pixel, hit ? vec4(ray.origin + ray.direction * found.rayT, found.rayT) : vec4(0.0, 0.0, 0.0, -1.0));
    imageStore(s_normal, pixel, vec4(hit ? normalize(found.normal) : vec3(0.0, 0.0, 0.0), 0.0));
#else
    vec4 at = texelFetch(gHit, pixel, 0);
    vec3 n = texelFetch(gNormal, pixel, 0).xyz;
    if (at.w < 0.0) {
        imageStore(s_out, pixel, vec4(-1.0, 0.0, 0.0, 0.0));
        return;
    }
    ray.origin = at.xyz + n * 0.05;
#if RAY_BENCH_KIND == 1
    ray.direction = normalize(sunDir.xyz);
    PjvRayQuery q = pjvShadowQuery(128u, 10000.0);
#else
    uint seed = rayBenchHash(uint(pixel.x) * 1973u + uint(pixel.y) * 9277u + uint(frameCount.x) * 26699u);
    float u1 = float(seed & 0xFFFFu) / 65536.0, u2 = float(seed >> 16u) / 65536.0;
    vec3 t = abs(n.y) < 0.9 ? normalize(cross(n, vec3(0.0, 1.0, 0.0))) : vec3(1.0, 0.0, 0.0);
    vec3 b = cross(n, t);
    float r = sqrt(u1), phi = 6.2831853 * u2;
    ray.direction = normalize(t * (r * cos(phi)) + b * (r * sin(phi)) + n * sqrt(max(1.0 - u1, 0.0)));
    PjvRayQuery q = pjvBounceQuery(128u);
#endif
#ifdef RAY_BENCH_RT
    pjvQueryRTCores(q, true);
#endif
    PjvSceneIntersectData found = pjvRaySceneIntersect(ray, q).hit;
    bool blocked = found.foundBox.size > 0.0 && found.rayT >= 0.0;
#if RAY_BENCH_KIND == 1
    imageStore(s_out, pixel, vec4(blocked ? 0.0 : 1.0, 0.0, 0.0, 0.0));
#else
    imageStore(s_out, pixel, vec4(blocked ? found.rayT : -1.0, 0.0, 0.0, 0.0));
#endif
#endif
}

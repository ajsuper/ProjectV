$input v_color0
$input v_texcoord0

// sky_trace.frag -- pass 2, render resolution: the sky's light on each texel, one ray every other frame.
//
// A checkerboard: half the texels trace each frame, the other half the next (skyRaw.a -1: no sample this
// frame), halving the pass's cost; sky_accumulate keeps a texel's history through its off frame, and the
// filters fill a texel with no history yet from its neighbours.
//
// A cosine-weighted direction about the face's normal (a low-discrepancy pair per texel, turned each
// frame), traced at most filmSky.x and coarse past FILM_SKY_LOD voxels (film_trace.sc's FILM_KIND_SKY): the
// question is how open the sky is round this point, not what the far scene looks like. What comes back
// is radiance along the ray, so the mean over many frames, times the albedo, is the diffuse light -- the
// cosine is in the sampling:
//
//   * a miss: the sky's radiance in that direction (pathSky) -- bluer from the zenith, brighter towards the
//     horizon and the sun. The sky light keeps its colour and its direction, not only its amount.
//   * a hit: what that surface sends back -- its emission, and the ground bounce (D6b): its albedo under the
//     sun, if the sun reaches it. Where the hit is on screen and the G-buffer saw that same point, the
//     G-buffer's sun visibility says; elsewhere (behind something, off screen) it counts as half lit
//     (FILM_BOUNCE_UNSEEN). One bounce, never more: no ray leaves the hit.
//   * past filmSky.x with nothing in the way: open, the sky.
//
// filmSky.w off: the open sky, unoccluded, no ray (the A/B for what the tracing buys).
//
// Inputs: 0-6 the G-buffer (gPos 0, gNormal 1, gAlbedo 2). Output: skyRaw -- rgb the radiance, a the
// bounce's share of its luminance (view 5); a -1 where this texel traced nothing this frame.

#include <bgfx_shader.sh>
#include <pjv_camera.sc>
#include <pjv_random.sc>      // pjvHash23
#include "film_trace.sc"

SAMPLER2D(gPos, 0);
SAMPLER2D(gNormal, 1);
SAMPLER2D(gAlbedo, 2);

#define FILM_BOUNCE_UNSEEN 0.5   // the sun's share at a bounce the G-buffer did not see

void main() {
    ivec2 p = ivec2(gl_FragCoord.xy);
    vec4 surface = texelFetch(gPos, p, 0);
    if (surface.w < 0.0) {
        gl_FragColor = vec4(0.0, 0.0, 0.0, 0.0);
        return;
    }
    if (((p.x + p.y + int(mod(frameCount.x, 2.0))) & 1) != 0 && filmJitter.w < 0.5) {
        gl_FragColor = vec4(0.0, 0.0, 0.0, -1.0);   // not this texel's frame
        return;
    }
    vec3 N = normalize(texelFetch(gNormal, p, 0).xyz);
    vec3 P = surface.xyz;

    // Cosine-weighted about N, from a hash of the texel and the frame: white noise, so neighbours' errors are
    // unrelated and the filters average them out. (A per-texel offset stepped by a shared sequence made each
    // texel's directions a shifted copy of its neighbours', and what the history had not yet averaged lined
    // up into stripes.)
    float frame = mod(frameCount.x, 65536.0);
    vec2 u = pjvHash23(vec3(vec2(p) + 0.5, frame + 0.5));
    float r = sqrt(u.x);
    float phi = 2.0 * FILM_PI * u.y;
    vec3 T, B;
    filmBasis(N, T, B);
    vec3 dir = normalize(T * (r * cos(phi)) + B * (r * sin(phi)) + N * sqrt(max(1.0 - u.x, 0.0)));

    if (filmSky.w < 0.5) {
        gl_FragColor = vec4(pathSky(dir), 0.0);
        return;
    }

    vec3 radiance = pathSky(dir);
    float bounce = 0.0;
    int rays = min(int(filmSettings.x), 1);   // a uniform bound: one call site, not unrolled
    for (int i = 0; i < rays; i++) {
        FilmHit hit = filmTrace(P + N * filmSettings.y, dir, FILM_KIND_SKY, filmSky.x);
        if (!hit.hit) break;
        vec3 Q = P + N * filmSettings.y + dir * hit.t;
        vec3 n = dot(hit.normal, hit.normal) > 0.5 ? normalize(hit.normal) : -dir;
        // The sun at the hit: the G-buffer's, where it saw this point.
        float sun = FILM_BOUNCE_UNSEEN;
        bool inFront;
        vec2 uv = filmWorldToUV(Q, pjvViewPosition(), pjvViewDirection(), passTargetRes.xy, inFront);
        if (inFront && uv.x >= 0.0 && uv.y >= 0.0 && uv.x < 1.0 && uv.y < 1.0) {
            ivec2 q = ivec2(uv * passTargetRes.xy);
            vec4 seen = texelFetch(gPos, q, 0);
            if (seen.w >= 0.0 && length(seen.xyz - Q) < 0.02 * seen.w + 40.0 * filmSettings.y)
                sun = texelFetch(gAlbedo, q, 0).a;
        }
        vec3 sunLight = SUN_COLOR * max(dot(n, normalize(SUN_DIR)), 0.0);
        vec3 bounced = hit.albedo * (1.0 / FILM_PI) * sunLight * sun * filmSky.z;
        radiance = hit.emission + bounced;
        bounce = filmLum(bounced);
    }
    gl_FragColor = vec4(radiance, filmLum(radiance) > 1e-6 ? bounce / filmLum(radiance) : 0.0);
}

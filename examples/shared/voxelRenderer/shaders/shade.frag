layout(location = 0) in vec4 v_color0;
layout(location = 4) in vec2 v_texcoord0;
layout(location = 0) out vec4 pjv_FragColor;

// =============================================================================
// shade.frag -- pass 3, at render resolution. Lights the frame.
//
//   colour = albedo * ( sun * N.L * shadow  +  indirect(N) * AO )  +  emission,  then fog.
//
// The indirect light is the GI probes' (grr_gi.sc, probes.frag) where the grid reaches, the sky ambient
// beyond it. The probes are a metre or so apart, so the AO adds what they are too coarse to see: the
// contact scale whole, the wide one lightly (with no GI it stands in for it, and darkens more).
//
// The AO is filtered 5x5 with weights [1 2 2 2 1] on each axis, over taps on the same surface (depth and
// normal both close), so a crate's AO does not bleed onto the wall behind it. Those weights give each of
// ao.frag's 16 rotations (a 4x4 pattern) exactly equal weight, so its pattern cancels wherever the window
// lies on one surface, and the window's soft edge hides its own shape. The hard shadow is averaged over a
// small same-surface ring for the same reason: magnified, a binary shadow would stair-step in the signal
// itself, where no reconstruction can reach it.
//
// Inputs: FBO 1 (G-buffer, slots 0..5; the sun visibility is gNormal.w), FBO 2 (AO, slot 6), FBO 13
// (the GI probes, slot 7).
// Output (FBO 3): linear HDR.
// =============================================================================

#include <pjv_compat.glsl>
#include <pjv_camera.sc>      // the engine camera: pjvView*, pjvPrevView*
#include <grr_common.sc>

SAMPLER2D(gPos,    0);
SAMPLER2D(gNormal, 1);
SAMPLER2D(gAlbedo, 2);
SAMPLER2D(gMotion, 3);
SAMPLER2D(aoRaw,   6);
SAMPLER2D(giPacked, 7);
#include <grr_gi.sc>

#include <pjv_engine.sc>   // passTargetRes, passInputRes: engine-set
uniform vec4 renderParams;   // x = shadows, y = AO, w = debug view (2 AO only, 3 sun visibility, 4 motion, 7 GI only)

#define SHADOW_RING_TAPS   8
#define SHADOW_RING_PIXELS 1.25
#define DEPTH_TOLERANCE    0.04
// How much the wide scale darkens. Below 1 so an enclosed space is dim rather than black -- the light
// that real bounce would carry in is what this lacks, and leaving some of the ambient is its stand-in.
#define WIDE_AO_STRENGTH   0.85
// ...and with the GI, which sees enclosure itself at the probes' scale.
#define WIDE_AO_WITH_GI    0.35
// A small sheen at grazing angles, the one view-dependent term: without anything that changes as you
// move, a lit scene reads as painted cardboard.
#define SHEEN_STRENGTH     0.05

// Whether the texel at uv is on this pixel's surface (depth and normal close); its sun visibility, if so.
bool sameSurface(float depth, vec3 normal, vec2 uv, out float sunSeen) {
    sunSeen = 0.0;
    float d = texture2D(gPos, uv).w;
    if (d < 0.0 || abs(d - depth) > depth * DEPTH_TOLERANCE + lightParams.w) return false;
    vec4 n = texture2D(gNormal, uv);
    sunSeen = n.w;
    return dot(n.xyz, normal) > 0.8;
}

void main() {
    vec4 pos = texture2D(gPos, v_texcoord0);
    vec4 albedoE = texture2D(gAlbedo, v_texcoord0);
    vec3 view = normalize(pos.xyz - pjvViewPosition());
    if (pos.w < 0.0) {
        // Sky: its colour is in gAlbedo. Fogged at a long distance so the horizon and the far
        // geometry in front of it meet at the same colour.
        vec3 dir = grrCameraRay(v_texcoord0, passTargetRes.xy, pjvViewDirection());
        pjv_FragColor = vec4(grrApplyFog(albedoE.rgb, pjvViewPosition(), dir, 1.0e5), 1.0);
        return;
    }
    float depth = pos.w;
    vec4 normalSun = texture2D(gNormal, v_texcoord0);
    vec3 normal = normalize(normalSun.xyz);
    vec2 light = vec2(normalSun.w, dot(normal, normalize(sunDir.xyz)));   // sun visibility, n . sun
    vec2 texel = passTargetRes.zw;

    // AO: 5x5, [1 2 2 2 1] on each axis, centred on the pixel, same surface only.
    vec2 centre = (floor(v_texcoord0 * passTargetRes.xy) + 0.5) * texel;
    vec2 ao = vec2(0.0, 0.0);
    float aoWeight = 0.0;
    for (int j = -2; j <= 2; j++)
        for (int i = -2; i <= 2; i++) {
            vec2 uv = centre + vec2(float(i), float(j)) * texel;
            float unused;
            if (!sameSurface(depth, normal, uv, unused)) continue;
            float w = (abs(i) == 2 ? 1.0 : 2.0) * (abs(j) == 2 ? 1.0 : 2.0);
            ao += texture2D(aoRaw, uv).rg * w;
            aoWeight += w;
        }
    ao = aoWeight > 0.0 ? ao / aoWeight : texture2D(aoRaw, v_texcoord0).rg;
    // (ao.frag sets each scale's response; no squaring here.)
    bool gi = giParams.x > 0.5;
    float occlusion = ao.x * mix(1.0, ao.y, gi ? WIDE_AO_WITH_GI : WIDE_AO_STRENGTH);

    // Sun visibility: a ring, divided by the whole ring, so a tap on another surface counts as unlit and
    // a lone voxel is not brighter than a wall in the same light.
    float visibility = light.x;
    for (int k = 0; k < SHADOW_RING_TAPS; k++) {
        float a = (float(k) + 0.5) * (6.2831853 / float(SHADOW_RING_TAPS));
        vec2 uv = v_texcoord0 + vec2(cos(a), sin(a)) * SHADOW_RING_PIXELS * texel;
        uv = (floor(uv * passTargetRes.xy) + 0.5) * texel;   // a G-buffer value, not a blend of two
        float seen;
        if (sameSurface(depth, normal, uv, seen)) visibility += seen;
    }
    visibility /= float(SHADOW_RING_TAPS + 1);

    vec3 albedo = albedoE.rgb;
    vec3 sun = grrSunColor();
    vec3 direct = sun * (max(light.y, 0.0) * visibility / GRR_PI);
    float giWeight = 0.0;
    vec3 indirect = gi ? giIrradiance(pos.xyz, normal, giWeight) : vec3(0.0, 0.0, 0.0);
    vec3 ambient = mix(grrAmbient(normal), indirect, giWeight) * occlusion;
    if (renderParams.w > 6.5 && renderParams.w < 7.5) {           // debug: the indirect light alone, on white
        pjv_FragColor = vec4(ambient, 1.0);
        return;
    }

    // Fresnel-gated sun sheen: nearly nothing head-on, a rim at grazing angles, only where the sun is.
    vec3 H = normalize(sunDir.xyz - view);
    float fresnel = 0.04 + 0.96 * pow(1.0 - clamp(dot(normal, -view), 0.0, 1.0), 5.0);
    vec3 sheen = sun * (SHEEN_STRENGTH * fresnel * pow(max(dot(normal, H), 0.0), 48.0) *
                        max(light.y, 0.0) * visibility);

    vec3 colour = albedo * (direct + ambient) + sheen + albedo * albedoE.a;

    if (renderParams.w > 3.5 && renderParams.w < 4.5) {           // debug: screen motion, red x green y, 10 px = 1
        vec2 m = abs(texture2D(gMotion, v_texcoord0).xy * passTargetRes.xy) * 0.1;
        pjv_FragColor = vec4(m, 0.0, 1.0);
        return;
    }
    if (renderParams.w > 4.5 && renderParams.w < 6.5) {           // debug: raw contact (5) / wide (6) AO, unblurred
        float raw = renderParams.w < 5.5 ? texture2D(aoRaw, centre).r : texture2D(aoRaw, centre).g;
        pjv_FragColor = vec4(raw, raw, raw, 1.0);
        return;
    }

    if (renderParams.w > 2.5 && renderParams.w < 3.5) {           // debug: raw sun visibility
        pjv_FragColor = vec4(light.x, light.x, light.x, 1.0);
        return;
    }
    if (renderParams.w > 1.5 && renderParams.w < 2.5) {           // debug: the AO alone
        pjv_FragColor = vec4(vec3(occlusion, occlusion, occlusion), 1.0);
        return;
    }
    pjv_FragColor = vec4(grrApplyFog(colour, pjvViewPosition(), view, depth), 1.0);
}

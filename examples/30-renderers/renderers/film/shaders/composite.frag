layout(location = 0) in vec4 v_color0;
layout(location = 4) in vec2 v_texcoord0;
layout(location = 0) out vec4 pjv_FragData[2];

// composite.frag -- pass 6, render resolution: the light before the sun. The direct light here is the
// G-buffer's emission (the sky's radiance where the camera saw sky); the sun joins in ao_apply, its shadow
// softened. The indirect is the sky's light (sky_filter2: occluded, coloured by direction, the ground
// bounce in it), times the diffuse albedo, plus the same light times the specular lobe's directional albedo
// (pjvSpecularAlbedo): the sky as a glossy surface's rough reflection, so metal and polish are not black
// where the sun is not. On glossier surfaces reflect.frag's screen-space reflection takes over from it
// (its alpha: how far; plan D12).
//
// The views (G): 4 hands on the sky's light before the albedo, 5 the ground bounce's share of it (grey), as
// the indirect light.
//
// Inputs, each bound by itself (resourceTexturesIDs): 0 skyFinal (sky_filter2), 1 skyAccPos (w: the
// bounce's share), 2 gPos, 3 gNormal, 4 gAlbedo, 5 gDirect, 6 reflectSpatial (reflect.frag, blurred by reflect_spatial),
// 7 the emitters' light (di_accumulate, then sky_filter's strides 1, 2 and 4).
// Outputs: litDirect, litIndirect.

#include <pjv_compat.glsl>
#include <pjv_camera.sc>      // the engine camera: pjvView*, pjvPrevView*
#include "film_common.sc"

SAMPLER2D(skyFinal, 0);
SAMPLER2D(skyAccPos, 1);
SAMPLER2D(gPos, 2);
SAMPLER2D(gNormal, 3);
SAMPLER2D(gAlbedo, 4);
SAMPLER2D(gDirect, 5);
SAMPLER2D(reflection, 6);
SAMPLER2D(emitterLight, 7);

void main() {
    ivec2 q = ivec2(gl_FragCoord.xy);
    vec4 surface = texelFetch(gPos, q, 0);
    vec4 direct = texelFetch(gDirect, q, 0);
    if (surface.w < 0.0) {
        pjv_FragData[0] = vec4(direct.rgb, 1.0);
        pjv_FragData[1] = vec4(0.0, 0.0, 0.0, 1.0);
        return;
    }
    vec3 N = normalize(texelFetch(gNormal, q, 0).xyz);
    vec3 albedo = texelFetch(gAlbedo, q, 0).rgb;
    vec2 mat = filmUnpackMaterial(direct.a);
    vec3 V = normalize(pjvViewPosition() - surface.xyz);
    vec3 sky = texelFetch(skyFinal, q, 0).rgb;
    PjvBsdf bsdf = pjvBsdf(albedo, mat.x, mat.y);
    vec4 reflected = texelFetch(reflection, q, 0);
    vec3 specular = mix(pjvSpecularAlbedo(bsdf, max(dot(N, V), 0.0)) * sky, reflected.rgb, reflected.a);
    vec3 emitted = texelFetch(emitterLight, q, 0).rgb;   // the emitters' light (di_accumulate, filtered)
    vec3 indirect = bsdf.diffuseAlbedo * (sky + emitted) + specular;
    if (filmView(FILM_VIEW_SKY)) indirect = sky;
    else if (filmView(FILM_VIEW_BOUNCE)) {
        float share = texelFetch(skyAccPos, q, 0).w;
        indirect = vec3(share, share, share);
    }
    pjv_FragData[0] = vec4(direct.rgb, 1.0);
    pjv_FragData[1] = vec4(indirect, 1.0);
}

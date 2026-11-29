// di_light.sc -- the emitter list's lights (film_emitters.h; plan D13), for di_sample and gi_spatial: drawing one
// in proportion to its power, placing it through its chunk's live pose, and what it gives a point unshadowed.
//
// A light is one emissive voxel: its chunk's header row, its local position and palette slot, which of its six
// faces are exposed, and its alias-table entry. Two RGBA32F texels in the `emitters` texture, which the
// includer declares (bgfx's HLSL translation takes no sampler as an argument). Needs pjv_scene.sc (the
// headers and the palette) and film_common.sc.
//
// A DI reservoir holds just a light's index: the light is where it is, so a neighbour's choice is judged from
// here directly -- no reconnection, no Jacobian. Its point on the light is the centre of its exposed face that
// faces this point most.

#ifndef FILM_DI_LIGHT_SC
#define FILM_DI_LIGHT_SC

uniform vec4 filmLights;   // x the lights' count (0: none, DI off), y their total power, z candidates a texel, w -

struct FilmLight {
    vec3  centre;
    vec3  emission;   // radiance
    float edge;
    mat3  R;          // the chunk's rotation: its faces' normals are R's columns, signed
    uint  faces;      // bit i: face i exposed (-x +x -y +y -z +z, in the chunk's frame)
    float power;
};

ivec2 filmLightTexel(int index, int k) {
    int width = int(textureSize(emitters, 0).x);
    int t = index * 2 + k;
    return ivec2(t % width, t / width);
}

// A light drawn in proportion to its power: column floor(u n), kept with its probability, else its alias.
int filmLightPick(float u) {
    float n = filmLights.x;
    float column = min(floor(u * n), n - 1.0);
    vec4 entry = texelFetch(emitters, filmLightTexel(int(column), 1), 0);
    return fract(u * n) < entry.x ? int(column) : int(entry.y);
}

FilmLight filmLightAt(int index) {
    vec4 a = texelFetch(emitters, filmLightTexel(index, 0), 0);
    vec4 b = texelFetch(emitters, filmLightTexel(index, 1), 0);
    PjvChunkHeader h = pjvHeader(int(a.x));
    FilmLight l;
    l.R = pjvRotationFromQuat(h.rotation);
    l.edge = h.scale / float(max(h.resolution, 1u));
    float xy = a.y;
    vec3 v = vec3(mod(xy, 1024.0), floor(xy / 1024.0), a.z);
    l.centre = l.R * ((v + 0.5) * l.edge) + vec3(h.positionX, h.positionY, h.positionZ);
    float packed = a.w;
    uint slot = uint(mod(packed, 256.0));
    l.faces = uint(floor(packed / 256.0));
    l.emission = pjvDecodeMaterial(pjvMaterialPaletteTexel(slot + h.paletteOffset)).emission;
    l.power = b.z;
    return l;
}

// Face i's outward normal, in the world.
vec3 filmLightFaceNormal(FilmLight l, int i) {
    vec3 axis = i < 2 ? l.R[0] : (i < 4 ? l.R[1] : l.R[2]);
    return (i & 1) == 1 ? axis : -axis;
}

// What the light gives point (P, N), unshadowed, as the sky's estimate is kept: the integral of L cos / pi over
// the light's solid angle (the composite multiplies by the albedo). The voxel's projected area towards P is
// its exposed faces' areas times their cosines; over the squared distance, the solid angle.
vec3 filmLightContribution(FilmLight l, vec3 P, vec3 N) {
    vec3 toLight = l.centre - P;
    float d2 = max(dot(toLight, toLight), 0.25 * l.edge * l.edge);
    vec3 w = toLight * inversesqrt(d2);
    float cosHere = dot(N, w);
    if (cosHere <= 0.0) return vec3(0.0, 0.0, 0.0);
    float projected = 0.0;
    for (int i = 0; i < 6; i++)
        if (((l.faces >> uint(i)) & 1u) != 0u) projected += max(dot(filmLightFaceNormal(l, i), -w), 0.0);
    return l.emission * (projected * l.edge * l.edge / d2) * (cosHere / FILM_PI);
}

// The point a shadow ray aims at: the centre of the exposed face that faces P most.
vec3 filmLightTarget(FilmLight l, vec3 P) {
    vec3 w = normalize(P - l.centre);
    float best = -2.0;
    vec3 n = w;
    for (int i = 0; i < 6; i++) {
        if (((l.faces >> uint(i)) & 1u) == 0u) continue;
        vec3 f = filmLightFaceNormal(l, i);
        float c = dot(f, w);
        if (c > best) { best = c; n = f; }
    }
    return l.centre + n * (0.5 * l.edge);
}

#endif

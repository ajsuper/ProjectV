// di_light.sc -- the emitter list's lights (film_emitters.h; plan D13), for di_sample and gi_spatial: drawing one
// in proportion to its power, placing it through its chunk's live pose, and what it gives a point unshadowed.
//
// A light is a brick's worth of emissive voxels of one palette entry (film_emitters.h): its chunk's header row,
// their centroid and palette slot, how many of their faces are exposed towards each axis, and its alias-table
// entry. Three RGBA32F texels in the `emitters` texture, which the includer declares (bgfx's HLSL translation
// takes no sampler as an argument). Needs pjv_scene.sc (the headers and the palette) and film_common.sc.
//
// A DI reservoir holds just a light's index: the light is where it is, so a neighbour's choice is judged from
// here directly -- no reconnection, no Jacobian. A shadow ray aims at its centroid, moved half a voxel out of the
// face that faces this point most.

#ifndef FILM_DI_LIGHT_SC
#define FILM_DI_LIGHT_SC

uniform vec4 filmLights;   // x the lights' count (0: none, DI off), y their total power, z candidates a texel, w the
                           // least light a light may give a point to be drawn there (filmLightTargetAt)

struct FilmLight {
    vec3  centre;     // the merged voxels' centroid
    vec3  emission;   // radiance
    float edge;       // one voxel's
    mat3  R;          // the chunk's rotation: its faces' normals are R's columns, signed
    vec3  facesNeg;   // exposed faces towards -x, -y, -z (in the chunk's frame)
    vec3  facesPos;   // ... and towards +x, +y, +z
    float hold;       // the nearest the light is taken to be, in voxels: half the brick it was merged over
    float power;
};

ivec2 filmLightTexel(int index, int k) {
    int width = int(textureSize(emitters, 0).x);
    int t = index * 3 + k;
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
    vec4 c = texelFetch(emitters, filmLightTexel(index, 2), 0);
    PjvChunkHeader h = pjvHeader(int(a.x));
    FilmLight l;
    l.R = pjvRotationFromQuat(h.rotation);
    l.edge = h.scale / float(max(h.resolution, 1u));
    vec3 v = vec3(mod(a.y, 4096.0), floor(a.y / 4096.0), a.z) * 0.25;   // quarter voxels
    l.centre = l.R * (v * l.edge) + vec3(h.positionX, h.positionY, h.positionZ);
    l.emission = pjvDecodeMaterial(pjvMaterialPaletteTexel(uint(a.w) + h.paletteOffset)).emission;
    float faceScale = max(mod(c.w, 2048.0), 1.0);   // a light of more than 64 faces a side stores them over a scale
    l.facesNeg = vec3(mod(c.x, 65.0), mod(c.y, 65.0), mod(c.z, 65.0)) * faceScale;
    l.facesPos = vec3(floor(c.x / 65.0), floor(c.y / 65.0), floor(c.z / 65.0)) * faceScale;
    l.hold = max(2.0, 0.5 * floor(c.w / 2048.0));   // half its brick, in voxels (2 at the default 4)
    l.power = b.z;
    return l;
}


// The light's projected area towards direction `out` (from the light), in voxel faces: each axis' exposed faces
// on the side that faces `out`, times its cosine.
float filmLightProjected(FilmLight l, vec3 towards) {
    vec3 local = towards * l.R;   // into the chunk's frame (R^T towards)
    vec3 faces = mix(l.facesNeg, l.facesPos, step(vec3(0.0, 0.0, 0.0), local));
    return dot(faces, abs(local));
}

// What the light gives point (P, N), unshadowed, as the sky's estimate is kept: the integral of L cos / pi over
// the light's solid angle (the composite multiplies by the albedo) -- its projected area over the squared
// distance (held to a brick's size: the merge's own extent).
vec3 filmLightContribution(FilmLight l, vec3 P, vec3 N) {
    vec3 toLight = l.centre - P;
    float d2 = max(dot(toLight, toLight), l.hold * l.hold * l.edge * l.edge);
    vec3 w = toLight * inversesqrt(d2);
    float cosHere = dot(N, w);
    if (cosHere <= 0.0) return vec3(0.0, 0.0, 0.0);
    return l.emission * (filmLightProjected(l, -w) * l.edge * l.edge / d2) * (cosHere / FILM_PI);
}

// The target ReSTIR DI draws a light by at P: the luminance of its light there unshadowed -- 0 under filmLights.w
// (a share of the sun's: film.h's DI_FLOOR). On the island 6399 glowing mushrooms in caves were drawn for every
// sunlit texel, each a long shadow ray through the ground, for light that could not show (1.25 ms at 2560x1440).
float filmLightTargetAt(FilmLight l, vec3 P, vec3 N) {
    float target = filmLum(filmLightContribution(l, P, N));
    return target < filmLights.w ? 0.0 : target;
}

// The point a shadow ray aims at: the centroid, half a voxel out along the axis that faces P most.
vec3 filmLightTarget(FilmLight l, vec3 P) {
    vec3 local = normalize(P - l.centre) * l.R;
    vec3 a = abs(local);
    vec3 axis = a.x >= a.y && a.x >= a.z ? vec3(sign(local.x), 0.0, 0.0)
              : (a.y >= a.z ? vec3(0.0, sign(local.y), 0.0) : vec3(0.0, 0.0, sign(local.z)));
    return l.centre + (l.R * axis) * (0.5 * l.edge);
}

#endif

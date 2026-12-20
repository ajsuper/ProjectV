// shape.sc -- the animated shape, in a 128^3 frame (its centre at 64) scaled to the box (anim_classify.comp, anim_cells.comp; animate.comp for --bench). main.cpp has the same in C++ for
// --headless-check; keep the two alike.
#define GPU_SHAPE_CENTRE vec3(64.0, 64.0, 64.0)
#define GPU_SHAPE_COLOURS 8u
// The most the distance changes a unit: 1 for the spheres, plus the wobble's gradient, at most 5 * |(0.15, 0.13,
// 0.17)| = 1.3; the smooth minimum adds nothing. anim_classify.comp settles a block (animate.comp a brick) from its
// centre with it.
#define GPU_SHAPE_STEEPEST 2.5

float gpuSmoothMin(float a, float b, float k) {
    float h = clamp(0.5 + 0.5 * (b - a) / k, 0.0, 1.0);
    return mix(b, a, h) - k * h * (1.0 - h);
}

// Signed distance, in voxels: below 0 is solid.
float gpuShape(vec3 p, float t) {
    vec3 q = p - GPU_SHAPE_CENTRE;
    float wobble = 5.0 * sin(0.15 * q.x + 2.0 * t) * sin(0.13 * q.y - 1.5 * t) * sin(0.17 * q.z + t);
    float d = length(q) - (34.0 + wobble);
    for (int k = 0; k < 3; k++) {
        float a = 0.8 * t + float(k) * 2.0944;
        vec3 c = vec3(44.0 * cos(a), 18.0 * sin(1.3 * t + float(k)), 44.0 * sin(a));
        d = gpuSmoothMin(d, length(q - c) - 11.0, 10.0);
    }
    return d;
}

// The material offset of a brick at `p`: bands of colour up the shape, climbing with time.
uint gpuShapeMaterial(vec3 p, float t) {
    float band = fract(p.y / 128.0 * 1.5 - 0.12 * t);
    return min(uint(band * float(GPU_SHAPE_COLOURS)), GPU_SHAPE_COLOURS - 1u);
}

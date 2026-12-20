// pjv_compat.glsl -- the shaders' dialect: GLSL 4.50 for Vulkan, with the spellings they kept from bgfx
// (docs/plans/vulkan-backend.md, D4, V2, V7).
//
// What every shader includes: the macros the shaders use (SAMPLER2D, mul, texture2D, ...), with the binding
// numbers the Vulkan backend reads (V2.4): one set; stage s's combined image sampler at binding 2 + s; the
// uniform blocks at 0 (vertex) and 1 (fragment), which glslang's relaxed rules make of the loose `uniform`
// declarations. A shader declares its own inputs and outputs, with locations, and the predefined uniforms
// it reads (u_viewProj, u_model, ...), before including this file (docs/reference/shader-library.md).
//
// BGFX_SHADER_LANGUAGE_GLSL stays set, for a renderer's shader written for bgfx that tests it.
#ifndef PJV_COMPAT_GLSL
#define PJV_COMPAT_GLSL 1

#define BGFX_SHADER_LANGUAGE_GLSL 450

#define BRANCH
#define LOOP
#define UNROLL
#define EARLY_DEPTH_STENCIL
#define ARRAY_BEGIN(_type, _name, _count) _type _name[_count] = _type[](
#define ARRAY_END() )

#define CONST(_x) const _x
#define atan2(_x, _y) atan(_x, _y)
#define mul(_a, _b) ((_a) * (_b))
#define saturate(_x) clamp(_x, 0.0, 1.0)
#define countbits(_x) uint(bitCount(_x))   // HLSL's, which the shaders call directly

// Stage s of a draw: one combined image sampler at binding 2 + s.
#define PJV_STAGE_BINDING(_reg) layout(binding = 2 + (_reg))
#define SAMPLER2D(_name, _reg)            PJV_STAGE_BINDING(_reg) uniform sampler2D _name
#define SAMPLER3D(_name, _reg)            PJV_STAGE_BINDING(_reg) uniform sampler3D _name
#define SAMPLERCUBE(_name, _reg)          PJV_STAGE_BINDING(_reg) uniform samplerCube _name
#define SAMPLER2DSHADOW(_name, _reg)      PJV_STAGE_BINDING(_reg) uniform sampler2DShadow _name
#define SAMPLER2DARRAY(_name, _reg)       PJV_STAGE_BINDING(_reg) uniform sampler2DArray _name
#define SAMPLER2DARRAYSHADOW(_name, _reg) PJV_STAGE_BINDING(_reg) uniform sampler2DArrayShadow _name
#define ISAMPLER2D(_name, _reg)           PJV_STAGE_BINDING(_reg) uniform isampler2D _name
#define USAMPLER2D(_name, _reg)           PJV_STAGE_BINDING(_reg) uniform usampler2D _name
#define ISAMPLER3D(_name, _reg)           PJV_STAGE_BINDING(_reg) uniform isampler3D _name
#define USAMPLER3D(_name, _reg)           PJV_STAGE_BINDING(_reg) uniform usampler3D _name
#define ISAMPLER2DARRAY(_name, _reg)      PJV_STAGE_BINDING(_reg) uniform isampler2DArray _name
#define USAMPLER2DARRAY(_name, _reg)      PJV_STAGE_BINDING(_reg) uniform usampler2DArray _name

// A compute pass (docs/plans/compute-passes.md): output i of its framebuffer at binding 18 + i, written with
// imageStore; storage buffer i at binding 26 + i. The format names the texture's (rgba8, rgba16f, rgba32f,
// r32ui, ...: GLSL's image formats).
#define PJV_OUTPUT(_slot, _format, _name)  layout(binding = 18 + (_slot), _format) uniform writeonly image2D _name
#define PJV_UOUTPUT(_slot, _format, _name) layout(binding = 18 + (_slot), _format) uniform writeonly uimage2D _name
#define PJV_IOUTPUT(_slot, _format, _name) layout(binding = 18 + (_slot), _format) uniform writeonly iimage2D _name
#define PJV_BUFFER(_slot)                  layout(std430, binding = 26 + (_slot)) buffer
// The ray scene (docs/plans/ray-queries.md, a prototype): a top-level acceleration structure at binding 34, in a
// shader that starts with `#extension GL_EXT_ray_query : require`.
#define PJV_RAY_SCENE(_name)               layout(binding = 34) uniform accelerationStructureEXT _name

#if defined(PJV_STAGE_COMPUTE)
// The workgroup: 8x8 unless the shader defines PJV_GROUP_SIZE_X (and _Y, _Z; each 1 when not given) before
// including this (docs/plans/gpu-compute.md, G3). The engine reads it back from the SPIR-V: a renderer folder's
// pass covers its output (passTargetRes) in groups of that size, and invocations past its edge return.
#ifdef PJV_GROUP_SIZE_X
#ifndef PJV_GROUP_SIZE_Y
#define PJV_GROUP_SIZE_Y 1
#endif
#ifndef PJV_GROUP_SIZE_Z
#define PJV_GROUP_SIZE_Z 1
#endif
#else
#define PJV_GROUP_SIZE_X 8
#define PJV_GROUP_SIZE_Y 8
#define PJV_GROUP_SIZE_Z 1
#endif
layout(local_size_x = PJV_GROUP_SIZE_X, local_size_y = PJV_GROUP_SIZE_Y, local_size_z = PJV_GROUP_SIZE_Z) in;
#endif

#define texture2D(_sampler, _coord)                         texture(_sampler, _coord)
#define texture2DArray(_sampler, _coord)                    texture(_sampler, _coord)
#define texture3D(_sampler, _coord)                         texture(_sampler, _coord)
#define textureCube(_sampler, _coord)                       texture(_sampler, _coord)
#define texture2DLod(_sampler, _coord, _lod)                textureLod(_sampler, _coord, _lod)
#define texture2DLodOffset(_sampler, _coord, _lod, _offset) textureLodOffset(_sampler, _coord, _lod, _offset)
#define texture2DBias(_sampler, _coord, _bias)              texture(_sampler, _coord, _bias)
#define textureCubeBias(_sampler, _coord, _bias)            texture(_sampler, _coord, _bias)

vec3 instMul(vec3 _vec, mat3 _mtx) { return _vec * _mtx; }
vec3 instMul(mat3 _mtx, vec3 _vec) { return _mtx * _vec; }
vec4 instMul(vec4 _vec, mat4 _mtx) { return _vec * _mtx; }
vec4 instMul(mat4 _mtx, vec4 _vec) { return _mtx * _vec; }

float rcp(float _a) { return 1.0 / _a; }
vec2  rcp(vec2  _a) { return vec2(1.0) / _a; }
vec3  rcp(vec3  _a) { return vec3(1.0) / _a; }
vec4  rcp(vec4  _a) { return vec4(1.0) / _a; }

vec2  vec2_splat(float _x) { return vec2(_x); }
vec3  vec3_splat(float _x) { return vec3(_x); }
vec4  vec4_splat(float _x) { return vec4(_x); }
uvec2 uvec2_splat(uint _x) { return uvec2(_x); }
uvec3 uvec3_splat(uint _x) { return uvec3(_x); }
uvec4 uvec4_splat(uint _x) { return uvec4(_x); }

mat4 mtxFromRows(vec4 _0, vec4 _1, vec4 _2, vec4 _3) { return transpose(mat4(_0, _1, _2, _3)); }
mat4 mtxFromCols(vec4 _0, vec4 _1, vec4 _2, vec4 _3) { return mat4(_0, _1, _2, _3); }
mat3 mtxFromRows(vec3 _0, vec3 _1, vec3 _2) { return transpose(mat3(_0, _1, _2)); }
mat3 mtxFromCols(vec3 _0, vec3 _1, vec3 _2) { return mat3(_0, _1, _2); }
#define mtxFromRows3(_0, _1, _2)     transpose(mat3(_0, _1, _2))
#define mtxFromRows4(_0, _1, _2, _3) transpose(mat4(_0, _1, _2, _3))
#define mtxFromCols3(_0, _1, _2)     mat3(_0, _1, _2)
#define mtxFromCols4(_0, _1, _2, _3) mat4(_0, _1, _2, _3)

#endif // PJV_COMPAT_GLSL

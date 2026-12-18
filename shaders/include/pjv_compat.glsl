// pjv_compat.glsl -- bgfx's shader dialect on GLSL 4.50 for Vulkan (docs/plans/vulkan-backend.md, D4, V2).
//
// What `#include <bgfx_shader.sh>` reaches when projv_glslc compiles a shader: the macros the shaders
// use, as bgfx's own GLSL branch defines them, with the binding numbers the Vulkan backend reads (V2.4):
// one set; stage s's combined image sampler at binding 2 + s; the uniform blocks at 0 (vertex) and 1
// (fragment), which glslang's relaxed rules make of the loose `uniform` declarations. projv_glslc
// declares the stage's inputs and outputs and the bgfx uniforms a shader uses, before this file.
//
// BGFX_SHADER_LANGUAGE_GLSL is set, so a library file's `#if BGFX_SHADER_LANGUAGE_GLSL` branch is the one
// compiled here too; PJV_COMPAT_GLSL tells this compiler apart from bgfx's OpenGL one where they differ
// (a sampler's binding).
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

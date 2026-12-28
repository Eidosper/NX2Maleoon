#version 460
#extension GL_KHR_shader_subgroup_basic : require
#extension GL_KHR_shader_subgroup_shuffle : require
#extension GL_KHR_shader_subgroup_shuffle_relative : require
#extension GL_EXT_texture_shadow_lod : require
#define cbr(cb, off) cb[min((off) >> 4, uint(cb.length() - 1))][((off) >> 2) & 3u]
uint as_u(float x) { return floatBitsToUint(x); }
uint as_u(uint x) { return x; }
uint as_u(int x) { return uint(x); }
float as_f(uint x) { return uintBitsToFloat(x); }
float as_f(int x) { return intBitsToFloat(x); }
float as_f(float x) { return x; }
float saturate(float x) { return isnan(x) ? 0.0f : clamp(x, 0.0f, 1.0f); }
vec2 saturate(vec2 x) { return vec2(saturate(x.x), saturate(x.y)); }
uint shfr32(uint lo, uint hi, uint n) { n &= 31u; return n == 0u ? lo : (lo >> n) | (hi << (32u - n)); }
uint shfl32(uint lo, uint hi, uint n) { n &= 31u; return n == 0u ? hi : (hi << n) | (lo >> (32u - n)); }
float h2fn(uint h) { return unpackHalf2x16(h).x; }
vec2 hxn(uint v, uint swz) { if (swz == 1u) return vec2(uintBitsToFloat(v)); vec2 h = unpackHalf2x16(v); return swz == 2u ? h.xx : (swz == 3u ? h.yy : h); }
#define h2f h2fn
#define unpack_h2 unpackHalf2x16
#define hx hxn
#define fmin min
#define fmax max
#define saturate(x) clamp((x), 0.0f, 1.0f)
layout(std140, set = 1, binding = 3) uniform CB3 { uvec4 cb3[16]; };
layout(std140, set = 1, binding = 19) uniform Tint { vec4 ltint[2]; };
layout(set = 1, binding = 32) uniform sampler2D t0;
ivec3 tsize0(int l) { return ivec3(textureSize(t0, l), 1); }
layout(location = 1) in vec4 v1;
layout(location = 0) out vec4 c0;
void main() {
  uint r0 = 0u;
  uint r1 = 0u;
  uint r2 = 0u;
  uint r3 = 0u;
  uint r4 = 0u;
  uint r5 = 0u;
  uint r6 = 0u;
  uint r7 = 0u;
  uint r8 = 0u;
  uint r9 = 0u;
  uint r10 = 0u;
  do {
    r7 = cb3[0][0];
    r6 = as_u(gl_FragCoord[3]);
    r8 = cb3[0][1];
    r4 = as_u(v1[0] * gl_FragCoord.w);
    r9 = cb3[0][2];
    r0 = as_u(v1[1] * gl_FragCoord.w);
    r10 = cb3[0][3];
    r5 = floatBitsToUint((1.0f / uintBitsToFloat(r6)));
    r4 = floatBitsToUint((uintBitsToFloat(r5) * uintBitsToFloat(r4)));
    r5 = floatBitsToUint((uintBitsToFloat(r5) * uintBitsToFloat(r0)));
    { vec4 t = texture(t0, vec2(uintBitsToFloat(r4), uintBitsToFloat(r5)));
      r0 = as_u(t[0]);
      r1 = as_u(t[1]);
      r2 = as_u(t[2]);
      r3 = as_u(t[3]);
    }
    r0 = floatBitsToUint(fma(uintBitsToFloat(r0), uintBitsToFloat(r7), uintBitsToFloat(cb3[1][0])));
    r1 = floatBitsToUint(fma(uintBitsToFloat(r1), uintBitsToFloat(r8), uintBitsToFloat(cb3[1][1])));
    r2 = floatBitsToUint(fma(uintBitsToFloat(r2), uintBitsToFloat(r9), uintBitsToFloat(cb3[1][2])));
    r3 = floatBitsToUint(saturate(fma(uintBitsToFloat(r3), uintBitsToFloat(r10), uintBitsToFloat(cb3[1][3]))));
    break;
  } while (false);
  c0[0] = as_f(r0);
  c0[1] = as_f(r1);
  c0[2] = as_f(r2);
  c0[3] = as_f(r3);
  if (ltint[0].w > 0.0f) { vec3 g = c0.rgb; float l = dot(g, vec3(0.299f, 0.587f, 0.114f));
    c0.rgb = mix(g, ltint[0].rgb * pow(l, ltint[1].w) + ltint[1].rgb * l, ltint[0].w); }
}

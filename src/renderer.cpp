#include "renderer.h"

#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/type_ptr.hpp>

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdio>

namespace {
// The occlusion for this fragment, from the AO passes' pixel or a
// neighbour's: the one whose depth is this fragment's. Where two surfaces
// share a pixel (an edge drawn multisampled, a crease, parts that overlap)
// the AO passes kept only one of them, and the other one's fragments would
// take its occlusion: a light or dark seam along every contact.
#define CC_AO_FOR_FRAGMENT                                                   \
  "uniform int uAOOn;\n"                                                     \
  "uniform sampler2D uAO;\n"                                                 \
  "uniform sampler2D uAODepth;\n"                                            \
  "float aoForFragment(float viewZ) {\n"                                     \
  "  ivec2 size = textureSize(uAO, 0);\n"                                    \
  "  ivec2 p = clamp(ivec2(gl_FragCoord.xy), ivec2(0), size - 1);\n"         \
  "  float best = abs(texelFetch(uAODepth, p, 0).r - viewZ);\n"              \
  "  float ao = texelFetch(uAO, p, 0).r;\n"                                  \
  "  for (int y = -1; y <= 1; ++y) {\n"                                      \
  "    for (int x = -1; x <= 1; ++x) {\n"                                    \
  "      ivec2 q = clamp(p + ivec2(x, y), ivec2(0), size - 1);\n"            \
  "      float z = texelFetch(uAODepth, q, 0).r;\n"                          \
  "      if (z == 0.0) continue;\n"                                          \
  "      float d = abs(z - viewZ);\n"                                        \
  "      if (d < best) { best = d; ao = texelFetch(uAO, q, 0).r; }\n"        \
  "    }\n"                                                                  \
  "  }\n"                                                                    \
  "  return ao;\n"                                                           \
  "}\n"

// An animated model: each vertex follows up to four matrices of the pose
// (the palette: a float texture, 4 texels a matrix, 1024 matrices a row).
#define CC_SKIN                                                                         \
  "layout(location = 2) in vec4 aSlots;\n"                                              \
  "layout(location = 3) in vec4 aWeights;\n"                                            \
  "uniform int uSkinOn;\n"                                                              \
  "uniform sampler2D uPalette;\n"                                                       \
  "mat4 paletteAt(float f) {\n"                                                         \
  "  int i = int(f + 0.5);\n"                                                           \
  "  ivec2 b = ivec2((i % 1024) * 4, i / 1024);\n"                                      \
  "  return mat4(texelFetch(uPalette, b, 0), texelFetch(uPalette, b + ivec2(1, 0), 0),\n" \
  "              texelFetch(uPalette, b + ivec2(2, 0), 0), texelFetch(uPalette, b + ivec2(3, 0), 0));\n" \
  "}\n"                                                                                 \
  "mat4 skinMatrix() {\n"                                                               \
  "  if (uSkinOn == 0) return mat4(1.0);\n"                                             \
  "  float ws = aWeights.x + aWeights.y + aWeights.z + aWeights.w;\n"                   \
  "  if (ws < 1e-6) return mat4(1.0);\n"                                                \
  "  mat4 m = aWeights.x * paletteAt(aSlots.x);\n"                                      \
  "  if (aWeights.y > 0.0) m += aWeights.y * paletteAt(aSlots.y);\n"                    \
  "  if (aWeights.z > 0.0) m += aWeights.z * paletteAt(aSlots.z);\n"                    \
  "  if (aWeights.w > 0.0) m += aWeights.w * paletteAt(aSlots.w);\n"                    \
  "  return m;\n"                                                                       \
  "}\n"

// The surface's material (a run of triangles drawn with one): its color and
// picture (sRGB texture, read linear), as linear RGB. A masked picture's
// holes aren't drawn. uMatOn 0: no material (the view's own grey).
#define CC_MATERIAL                                             \
  "in vec2 vUv;\n"                                              \
  "uniform int uMatOn;\n"                                       \
  "uniform vec4 uMatColor;\n"                                   \
  "uniform int uMatTexOn;\n"                                    \
  "uniform sampler2D uMatTex;\n"                                \
  "uniform float uMatCutoff;\n"                                 \
  "vec3 materialColor() {\n"                                    \
  "  vec4 c = uMatColor;\n"                                     \
  "  if (uMatTexOn != 0) {\n"                                   \
  "    vec4 t = texture(uMatTex, vUv);\n"                       \
  "    if (t.a < uMatCutoff) discard;\n"                        \
  "    c *= t;\n"                                               \
  "  }\n"                                                       \
  "  return c.rgb;\n"                                           \
  "}\n"

// Clay: a matte light grey, lit by a key light from the upper left, a soft
// fill and a rim — reads the shape without any color.
const char* kSolidVs = R"GLSL(#version 330 core
layout(location = 0) in vec3 aPos;
layout(location = 1) in vec3 aNrm;
layout(location = 4) in vec2 aUv;
)GLSL" CC_SKIN R"GLSL(
uniform mat4 uView, uProj;
out vec3 vN;
out vec3 vViewPos;
out vec2 vUv;
void main() {
  mat4 S = skinMatrix();
  vN = mat3(S) * aNrm;
  vUv = aUv;
  vec4 vp = uView * (S * vec4(aPos, 1.0));
  vViewPos = vp.xyz;
  gl_Position = uProj * vp;
}
)GLSL";

// uMatcapOn: the surface's look read from a matcap (a picture of a lit
// sphere) at the normal as seen along the view ray, so it doesn't stretch
// towards the edges of a perspective view.
const char* kSolidFs = R"GLSL(#version 330 core
in vec3 vN;
in vec3 vViewPos;
uniform mat4 uView;
uniform vec3 uBase;
uniform float uTint;
uniform int uMatcapOn;
uniform sampler2D uMatcap;
)GLSL" CC_AO_FOR_FRAGMENT CC_MATERIAL R"GLSL(
out vec4 oColor;
vec2 matcapUv(vec3 nv) {
  vec3 I = normalize(-vViewPos);  // to the eye
  float a = 1.0 / (1.0 + max(I.z, 1e-4));
  float b = -I.x * I.y * a;
  vec3 b1 = vec3(1.0 - I.x * I.x * a, b, -I.x);
  vec3 b2 = vec3(b, 1.0 - I.y * I.y * a, -I.y);
  vec2 uv = vec2(dot(b1, nv), dot(b2, nv)) * 0.496 + 0.5;
  return vec2(uv.x, 1.0 - uv.y);  // (the picture's rows top to bottom)
}
void main() {
  float vViewZ = vViewPos.z;
  vec3 n = normalize(vN);
  if (!gl_FrontFacing) n = -n;
  vec3 nv = normalize(mat3(uView) * n);
  // A material's color as shown on screen (Clay's grey is one too).
  vec3 base = uMatOn != 0 ? pow(materialColor(), vec3(1.0 / 2.2)) : uBase;
  if (uMatcapOn != 0) {
    vec3 m = texture(uMatcap, matcapUv(nv)).rgb;
    if (uMatOn != 0) m *= base;  // (tinted, as Blender's solid view does)
    if (uAOOn != 0) m *= pow(aoForFragment(vViewZ), 2.0);
    if (!gl_FrontFacing) m *= 0.55;
    oColor = vec4(mix(m, vec3(1.0), uTint), 1.0);
    return;
  }
  vec3 key = normalize(vec3(-0.45, 0.65, 0.62));
  vec3 fill = normalize(vec3(0.70, -0.15, 0.50));
  float wrap = max((dot(nv, key) + 0.30) / 1.30, 0.0);
  float f = max(dot(nv, fill), 0.0);
  float hemi = 0.5 + 0.5 * n.y;
  float rim = pow(1.0 - max(nv.z, 0.0), 3.0);
  vec3 h = normalize(key + vec3(0.0, 0.0, 1.0));
  float spec = pow(max(dot(nv, h), 0.0), 48.0) * 0.10;
  float l = 0.16 + 0.12 * hemi + 0.58 * wrap + 0.12 * f + 0.16 * rim;
  if (uAOOn != 0) {
    float ao = pow(aoForFragment(vViewZ), 2.0);  // (deepened: reads at a glance)
    l *= ao;
    spec *= ao;
  }
  vec3 c = base * l + spec;
  if (!gl_FrontFacing) c *= 0.55;
  c = mix(c, vec3(1.0), uTint);
  oColor = vec4(c, 1.0);
}
)GLSL";

const char* kFlatVs = R"GLSL(#version 330 core
layout(location = 0) in vec3 aPos;
)GLSL" CC_SKIN R"GLSL(
uniform mat4 uView, uProj;
void main() { gl_Position = uProj * uView * (skinMatrix() * vec4(aPos, 1.0)); }
)GLSL";

const char* kFlatFs = R"GLSL(#version 330 core
uniform vec4 uColor;
out vec4 oColor;
void main() { oColor = uColor; }
)GLSL";

// The UV view: points in UV space (stored with V down, the picture's rows)
// placed on the picture with V up; `uXf`: scale (xy) and offset (zw) to clip space.
const char* kUvLineVs = R"GLSL(#version 330 core
layout(location = 0) in vec2 aUv;
uniform vec4 uXf;
void main() { gl_Position = vec4(vec2(aUv.x, 1.0 - aUv.y) * uXf.xy + uXf.zw, 0.0, 1.0); }
)GLSL";

// The picture over the 0..1 square (sRGB: read linear, shown as it is).
const char* kUvPictureVs = R"GLSL(#version 330 core
uniform vec4 uXf;
out vec2 vTex;
void main() {
  vec2 c = vec2((gl_VertexID & 1) == 0 ? 0.0 : 1.0, (gl_VertexID & 2) == 0 ? 0.0 : 1.0);
  vTex = vec2(c.x, 1.0 - c.y);
  gl_Position = vec4(c * uXf.xy + uXf.zw, 0.0, 1.0);
}
)GLSL";

const char* kUvPictureFs = R"GLSL(#version 330 core
uniform sampler2D uTex;
uniform float uFade;
in vec2 vTex;
out vec4 oColor;
void main() {
  vec4 t = texture(uTex, vTex);
  oColor = vec4(pow(t.rgb, vec3(1.0 / 2.2)), t.a * uFade);
}
)GLSL";

// The floor: one big quad, lines worked out per pixel (anti-aliased by
// their screen width), every tenth stronger, fading out with distance.
const char* kGridVs = R"GLSL(#version 330 core
uniform mat4 uView, uProj;
uniform vec3 uCenter;
uniform float uExtent;
out vec3 vW;
void main() {
  vec2 c = vec2((gl_VertexID & 1) == 0 ? -1.0 : 1.0, (gl_VertexID & 2) == 0 ? -1.0 : 1.0);
  vW = vec3(uCenter.x + c.x * uExtent, uCenter.y, uCenter.z + c.y * uExtent);
  gl_Position = uProj * uView * vec4(vW, 1.0);
}
)GLSL";

const char* kGridFs = R"GLSL(#version 330 core
in vec3 vW;
uniform float uStep;
uniform vec3 uCenter;
uniform float uFade;
uniform int uLines;
uniform int uShadowOn;
uniform sampler2D uShadow;
uniform mat4 uLightViewProj;
uniform float uShadowTexel;
uniform float uShadowReach;
out vec4 oColor;
// How much of the sun this point of the floor sees (a soft 5x5 look-up).
float sunSeen(vec3 p) {
  vec4 lc = uLightViewProj * vec4(p, 1.0);
  vec3 s = lc.xyz / lc.w * 0.5 + 0.5;
  if (s.x <= 0.0 || s.x >= 1.0 || s.y <= 0.0 || s.y >= 1.0 || s.z >= 1.0) return 1.0;
  float lit = 0.0;
  for (int y = -2; y <= 2; ++y) {
    for (int x = -2; x <= 2; ++x) {
      lit += s.z - uShadowTexel * 2.0 <= texture(uShadow, s.xy + vec2(x, y) * uShadowTexel * 1.5).r ? 1.0 : 0.0;
    }
  }
  return lit / 25.0;
}
float lines(vec2 p) {
  vec2 d = fwidth(p);
  vec2 g = abs(fract(p - 0.5) - 0.5) / max(d, vec2(1e-6));
  return 1.0 - min(min(g.x, g.y), 1.0);
}
void main() {
  float minor = lines(vW.xz / uStep);
  float major = lines(vW.xz / (uStep * 10.0));
  vec2 ad = abs(vW.xz) / max(fwidth(vW.xz), vec2(1e-6));
  float axis = 1.0 - min(min(ad.x, ad.y), 1.0);
  float a = max(max(minor * 0.10, major * 0.20), axis * 0.38);
  float fade = 1.0 - smoothstep(uFade * 0.35, uFade, length(vW.xz - uCenter.xz));
  float lines = uLines != 0 ? a * fade : 0.0;
  // The model's shadow: the floor darkened, fading away from the model.
  float shade = 0.0;
  if (uShadowOn != 0) {
    shade = (1.0 - sunSeen(vW)) * 0.55 * (1.0 - smoothstep(uShadowReach * 0.5, uShadowReach, length(vW.xz - uCenter.xz)));
  }
  float total = lines + shade * (1.0 - lines);
  if (total <= 0.002) discard;
  oColor = vec4(vec3(0.85) * lines / total, total);
}
)GLSL";

// Render: one sun (with its shadow map) and the sky, in linear light with
// a filmic curve. The sun stays put in the world; turn the model to see it
// from the other side.
const char* kLitVs = R"GLSL(#version 330 core
layout(location = 0) in vec3 aPos;
layout(location = 1) in vec3 aNrm;
layout(location = 4) in vec2 aUv;
)GLSL" CC_SKIN R"GLSL(
uniform mat4 uView, uProj, uLightViewProj;
out vec3 vW;
out vec3 vN;
out vec4 vLightClip;
out float vViewZ;
out vec2 vUv;
void main() {
  mat4 S = skinMatrix();
  vW = (S * vec4(aPos, 1.0)).xyz;
  vN = mat3(S) * aNrm;
  vUv = aUv;
  vLightClip = uLightViewProj * vec4(vW, 1.0);
  vec4 vp = uView * vec4(vW, 1.0);
  vViewZ = vp.z;
  gl_Position = uProj * vp;
}
)GLSL";

const char* kLitFs = R"GLSL(#version 330 core
in vec3 vW;
in vec3 vN;
in vec4 vLightClip;
in float vViewZ;
uniform vec3 uSun;
uniform vec3 uCamPos;
uniform sampler2D uShadow;
uniform float uShadowTexel;
uniform float uTint;
)GLSL" CC_AO_FOR_FRAGMENT CC_MATERIAL R"GLSL(
out vec4 oColor;
float sunSeen(vec3 n, vec3 l) {
  vec3 p = vLightClip.xyz / vLightClip.w * 0.5 + 0.5;
  if (p.x <= 0.0 || p.x >= 1.0 || p.y <= 0.0 || p.y >= 1.0 || p.z >= 1.0) return 1.0;
  float bias = uShadowTexel * (1.5 + 3.0 * (1.0 - max(dot(n, l), 0.0)));
  float lit = 0.0;
  for (int y = -1; y <= 1; ++y) {
    for (int x = -1; x <= 1; ++x) lit += p.z - bias <= texture(uShadow, p.xy + vec2(x, y) * uShadowTexel).r ? 1.0 : 0.0;
  }
  return lit / 9.0;
}
vec3 aces(vec3 x) { return clamp((x * (2.51 * x + 0.03)) / (x * (2.43 * x + 0.59) + 0.14), 0.0, 1.0); }
void main() {
  vec3 N = normalize(vN);
  if (!gl_FrontFacing) N = -N;
  vec3 V = normalize(uCamPos - vW);
  vec3 L = normalize(uSun);
  vec3 H = normalize(L + V);
  float ndl = max(dot(N, L), 0.0);
  float sun = ndl > 0.0 ? sunSeen(N, L) : 0.0;
  float ao = uAOOn != 0 ? pow(aoForFragment(vViewZ), 1.6) : 1.0;
  vec3 albedo = uMatOn != 0 ? materialColor() : vec3(0.45);
  vec3 sky = mix(vec3(0.05), vec3(0.30), N.y * 0.5 + 0.5);
  float spec = pow(max(dot(N, H), 0.0), 60.0) * 0.35 * ndl * sun;
  float rim = pow(1.0 - max(dot(N, V), 0.0), 5.0) * 0.10;
  vec3 c = albedo * (ndl * sun * 1.6 + sky * ao) + vec3(spec) + vec3(rim * ao);
  c = pow(aces(c), vec3(1.0 / 2.2));
  if (!gl_FrontFacing) c *= 0.6;
  oColor = vec4(mix(c, vec3(1.0), uTint), 1.0);
}
)GLSL";

// Ambient occlusion: view normals and depth, then the horizons round each
// pixel (GTAO), then an 8x8 blur that keeps to each surface.
const char* kGeomVs = R"GLSL(#version 330 core
layout(location = 0) in vec3 aPos;
layout(location = 1) in vec3 aNrm;
)GLSL" CC_SKIN R"GLSL(
uniform mat4 uView, uProj;
out vec3 vViewPos;
out vec3 vViewN;
void main() {
  mat4 S = skinMatrix();
  vec4 vp = uView * (S * vec4(aPos, 1.0));
  vViewPos = vp.xyz;
  vViewN = mat3(uView) * (mat3(S) * aNrm);
  gl_Position = uProj * vp;
}
)GLSL";

const char* kGeomFs = R"GLSL(#version 330 core
in vec3 vViewPos;
in vec3 vViewN;
// The normal and the depth in two textures: the occlusion's many samples
// read only the depth, a quarter of the bytes.
layout(location = 0) out vec4 oNormal;
layout(location = 1) out float oDepth;
void main() {
  vec3 n = normalize(vViewN);
  if (!gl_FrontFacing) n = -n;
  oNormal = vec4(n, 1.0);
  oDepth = vViewPos.z;
}
)GLSL";

// The view position of a pixel from its depth: the ray through it, scaled
// to that depth. For a perspective or an orthographic projection the ray's
// x and y over its z are affine in the pixel's uv, so three pairs of numbers
// (from the CPU, see rayCoefficients) stand in for the inverse projection.
#define CC_VIEW_POS                                                          \
  "uniform vec2 uRayO, uRayX, uRayY;\n"                                      \
  "vec3 viewPos(vec2 uv, float z) {\n"                                       \
  "  return z * vec3(uRayO + uv.x * uRayX + uv.y * uRayY, 1.0);\n"           \
  "}\n"

const char* kFullscreenVs = R"GLSL(#version 330 core
out vec2 vUv;
void main() {
  vec2 p = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2);
  vUv = p;
  gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
)GLSL";

const char* kSsaoFs = R"GLSL(#version 330 core
in vec2 vUv;
uniform sampler2D uNormal;
uniform sampler2D uDepth;
uniform mat4 uProj;
uniform float uRadius;
out vec4 oColor;
)GLSL" CC_VIEW_POS R"GLSL(
// Ground-truth AO (Jimenez et al. 2016; Blender's Eevee does the same): in
// a few slices through the view ray, the highest the geometry rises on
// either side (the horizons), and the light the hemisphere over the normal
// gets between them, integrated exactly (cosine-weighted). The occlusion
// peaks right in a crease and falls off as it should, instead of a soft
// valley from random samples.
const int kSlices = 4;
const int kSteps = 8;  // per side
const float PI = 3.14159265;
void main() {
  ivec2 size = textureSize(uDepth, 0);
  ivec2 pix = ivec2(gl_FragCoord.xy);
  float z0 = texelFetch(uDepth, pix, 0).r;
  if (z0 == 0.0) {
    oColor = vec4(1.0);
    return;
  }
  vec3 P = viewPos((vec2(pix) + 0.5) / vec2(size), z0);
  vec3 N = normalize(texelFetch(uNormal, pix, 0).xyz);
  vec3 V = normalize(-P);
  // The reach in pixels at this depth.
  float persp = uProj[3][3] == 1.0 ? 1.0 : -P.z;
  float rPix = uRadius * uProj[1][1] * 0.5 * float(size.y) / persp;
  if (rPix < 1.0) {
    oColor = vec4(1.0);
    return;
  }
  rPix = min(rPix, float(size.y) * 0.25);
  // A turn of the slices and a step offset per pixel, from a 4x4 pattern
  // (Bayer order): the blur's 4x4 window holds each once and evens it out.
  const float bayer[16] = float[16](0.0, 8.0, 2.0, 10.0, 12.0, 4.0, 14.0, 6.0,
                                    3.0, 11.0, 1.0, 9.0, 15.0, 7.0, 13.0, 5.0);
  ivec2 cell = pix & 3;
  float b = bayer[cell.y * 4 + cell.x];
  float turn = (b + 0.5) / 16.0;
  float jitter = fract(b * 0.618034 + 0.25);
  float falloffRange = uRadius * 0.6;
  // A skin over the tangent plane that occludes nothing: where parts
  // overlap or touch, the depth flickers between surfaces a hair apart
  // from pixel to pixel, and a neighbour that rises a hair isn't a wall.
  // Half a pixel at this depth, or a hundredth of the reach.
  float pixW = persp * 2.0 / (uProj[1][1] * float(size.y));
  float skin = max(pixW * 0.5, uRadius * 0.01);
  float visibility = 0.0;
  for (int sl = 0; sl < kSlices; ++sl) {
    float phi = (float(sl) + turn) * PI / float(kSlices);
    vec2 omega = vec2(cos(phi), sin(phi));
    vec3 dirV = vec3(omega, 0.0);
    vec3 orthoDir = dirV - dot(dirV, V) * V;
    vec3 axis = normalize(cross(orthoDir, V));
    vec3 projN = N - axis * dot(N, axis);
    float projLen = length(projN);
    if (projLen < 1e-4) continue;
    float cosN = clamp(dot(projN, V) / projLen, 0.0, 1.0);
    float n = sign(dot(orthoDir, projN)) * acos(cosN);
    float low0 = cos(n + PI * 0.5), low1 = cos(n - PI * 0.5);
    float hc0 = low0, hc1 = low1;
    for (int st = 0; st < kSteps; ++st) {
      float s = (float(st) + jitter) / float(kSteps);
      s = s * s;  // denser near the pixel: creases and contacts
      vec2 off = omega * max(s * rPix, float(st) + 1.0);
      for (int side = 0; side < 2; ++side) {
        vec2 q = vec2(pix) + 0.5 + (side == 0 ? off : -off);
        if (q.x < 0.0 || q.y < 0.0 || q.x >= float(size.x) || q.y >= float(size.y)) continue;
        float z = texelFetch(uDepth, ivec2(q), 0).r;
        if (z == 0.0) continue;
        vec3 d = viewPos(q / vec2(size), z) - P;
        float dist = length(d);
        if (dist < 1e-6) continue;
        // Past the reach it counts for nothing: what stands far in front
        // isn't touching, and casts no halo round its outline.
        float w = clamp((uRadius - dist) / falloffRange, 0.0, 1.0);
        // Nor what rises only a little over the plane: the facets of a
        // curved surface (its normals smooth, its depth faceted) would shade
        // each other in bands. A tenth of a radian and up counts.
        float h = dot(d, N);
        w *= smoothstep(skin, skin * 2.0, h) * smoothstep(0.05, 0.15, h / dist);
        float shc = dot(d / dist, V);
        if (side == 0) hc0 = max(hc0, mix(low0, shc, w));
        else hc1 = max(hc1, mix(low1, shc, w));
      }
    }
    float h0 = -acos(clamp(hc1, -1.0, 1.0));
    float h1 = acos(clamp(hc0, -1.0, 1.0));
    h0 = n + clamp(h0 - n, -PI * 0.5, PI * 0.5);
    h1 = n + clamp(h1 - n, -PI * 0.5, PI * 0.5);
    float a0 = (cosN + 2.0 * h0 * sin(n) - cos(2.0 * h0 - n)) * 0.25;
    float a1 = (cosN + 2.0 * h1 * sin(n) - cos(2.0 * h1 - n)) * 0.25;
    visibility += projLen * (a0 + a1);
  }
  oColor = vec4(clamp(visibility / float(kSlices), 0.0, 1.0));
}
)GLSL";

const char* kBlurFs = R"GLSL(#version 330 core
in vec2 vUv;
uniform sampler2D uSrc;   // the raw occlusion
uniform sampler2D uNormal;  // view normals
uniform sampler2D uDepth;   // view depth
out vec4 oColor;
uniform mat4 uProj;
)GLSL" CC_VIEW_POS R"GLSL(
// The 4x4 window of the occlusion's pattern, whole pixels (no filtering:
// each of the 16 turns counted once), only from the pixel's own surface: a
// neighbour counts as far as it lies in this pixel's plane, within about a
// pixel. A face is smoothed over its whole width (seen edge-on too), while
// an edge, a crease or a silhouette stays as sharp as the model draws it.
void main() {
  ivec2 p = ivec2(gl_FragCoord.xy);
  ivec2 size = textureSize(uSrc, 0);
  float z0 = texelFetch(uDepth, p, 0).r;
  if (z0 == 0.0) {
    oColor = vec4(1.0);
    return;
  }
  vec3 n = normalize(texelFetch(uNormal, p, 0).xyz);
  vec3 P = viewPos((vec2(p) + 0.5) / vec2(size), z0);
  // One pixel's width at this depth.
  float pix = (uProj[3][3] == 1.0 ? 1.0 : abs(z0)) * 2.0 / (uProj[1][1] * float(size.y));
  // The weights' scales, as factors: exp(-x*x) for the plane and the depth.
  float kPlane = 1.0 / (pix * 1.5), kDepth = 1.0 / (pix * 4.0);
  // 8x8: each turn of the pattern four times, so that a strip along a
  // crease, a couple of pixels wide, still holds all of them.
  float sum = 0.0, wsum = 0.0;
  // And whatever lies near in depth, whatever its normal: for a pixel on
  // its own (a sliver, or where overlapping parts fight over the pixel and
  // this pass got the other one) its neighbours' value, not its own.
  float any = 0.0, anyW = 0.0;
  for (int y = -4; y < 4; ++y) {
    for (int x = -4; x < 4; ++x) {
      ivec2 q = clamp(p + ivec2(x, y), ivec2(0), size - 1);
      float zq = texelFetch(uDepth, q, 0).r;
      if (zq == 0.0) continue;
      vec3 Q = viewPos((vec2(q) + 0.5) / vec2(size), zq);
      float ao = texelFetch(uSrc, q, 0).r;
      float d = dot(n, Q - P) * kPlane;
      // (The normals were written normalized.)
      float w = exp(-d * d) * max(dot(n, texelFetch(uNormal, q, 0).xyz), 0.0);
      sum += ao * w;
      wsum += w;
      float dz = (zq - z0) * kDepth;
      float w2 = exp(-dz * dz);
      any += ao * w2;
      anyW += w2;
    }
  }
  float own = wsum > 1e-4 ? sum / wsum : texelFetch(uSrc, p, 0).r;
  float near = anyW > 1e-4 ? any / anyW : own;
  // Fewer than about six of the 64 on this pixel's surface: on its own.
  oColor = vec4(mix(near, own, smoothstep(3.0, 8.0, wsum)));
}
)GLSL";

constexpr int kShadowSize = 2048;
constexpr GLenum kDrawFramebufferBinding = 0x8CA6;  // GL_DRAW_FRAMEBUFFER_BINDING


// From the upper front right (yaw 35, 50 degrees above the horizon), as Expanse's default sun.
glm::vec3 sunDirection() {
  const float yaw = glm::radians(35.0f), pitch = glm::radians(50.0f);
  return glm::vec3(std::cos(pitch) * std::sin(yaw), std::sin(pitch), std::cos(pitch) * std::cos(yaw));
}

GLuint compile(GLenum type, const char* src) {
  GLuint s = glx::CreateShader(type);
  glx::ShaderSource(s, 1, &src, nullptr);
  glx::CompileShader(s);
  GLint ok = 0;
  glx::GetShaderiv(s, GL_COMPILE_STATUS, &ok);
  if (!ok) {
    char log[2048];
    glx::GetShaderInfoLog(s, sizeof log, nullptr, log);
    std::fprintf(stderr, "shader: %s\n", log);
  }
  return s;
}

GLuint program(const char* vs, const char* fs) {
  GLuint p = glx::CreateProgram();
  GLuint a = compile(GL_VERTEX_SHADER, vs), b = compile(GL_FRAGMENT_SHADER, fs);
  glx::AttachShader(p, a);
  glx::AttachShader(p, b);
  glx::LinkProgram(p);
  glx::DeleteShader(a);
  glx::DeleteShader(b);
  GLint ok = 0;
  glx::GetProgramiv(p, GL_LINK_STATUS, &ok);
  if (!ok) {
    char log[2048];
    glx::GetProgramInfoLog(p, sizeof log, nullptr, log);
    std::fprintf(stderr, "program: %s\n", log);
    glx::DeleteProgram(p);
    return 0;
  }
  return p;
}

// Whether the mesh drawn now is posed (its palette on texture unit 4): set
// by Renderer::draw, read by every program as it's set up.
bool gSkinOn = false;
constexpr int kPaletteUnit = 4;
constexpr int kMatcapUnit = 5;
constexpr int kMaterialUnit = 6;

void setMatrices(GLuint prog, const glm::mat4& view, const glm::mat4& proj) {
  glx::UniformMatrix4fv(glx::GetUniformLocation(prog, "uView"), 1, GL_FALSE, glm::value_ptr(view));
  glx::UniformMatrix4fv(glx::GetUniformLocation(prog, "uProj"), 1, GL_FALSE, glm::value_ptr(proj));
  const GLint on = glx::GetUniformLocation(prog, "uSkinOn");
  if (on >= 0) {
    glx::Uniform1i(on, gSkinOn ? 1 : 0);
    glx::Uniform1i(glx::GetUniformLocation(prog, "uPalette"), kPaletteUnit);
  }
}

GLint uloc(GLuint prog, const char* name) { return glx::GetUniformLocation(prog, name); }

// `matProg`: a program with CC_MATERIAL, drawn run by run with each run's
// material (0: the parts whole, no materials; a program that has them gets
// them off).
void drawParts(const GpuMesh& m, GLenum mode, int solo, GLint tintLoc, int highlight, GLuint matProg = 0) {
  GLint on = -1, color = -1, texOn = -1, cutoff = -1;
  if (matProg) {
    on = uloc(matProg, "uMatOn");
    color = uloc(matProg, "uMatColor");
    texOn = uloc(matProg, "uMatTexOn");
    cutoff = uloc(matProg, "uMatCutoff");
  }
  const bool materials = matProg && m.hasMaterials();
  auto draw = [&](uint32_t first, uint32_t count) {
    glDrawElements(mode, static_cast<GLsizei>(count), GL_UNSIGNED_INT,
                   reinterpret_cast<const void*>(static_cast<uintptr_t>(first) * sizeof(uint32_t)));
  };
  if (on >= 0) glx::Uniform1i(on, 0);
  for (size_t i = 0; i < m.parts.size(); ++i) {
    if (solo >= 0 && static_cast<int>(i) != solo) continue;
    if (tintLoc >= 0) glx::Uniform1f(tintLoc, static_cast<int>(i) == highlight ? 0.22f : 0.0f);
    const RenderMesh::Part& p = m.parts[i];
    if (!materials || p.groups.empty()) {
      if (on >= 0) glx::Uniform1i(on, 0);
      draw(p.firstIndex, p.indexCount);
      continue;
    }
    for (const RenderMesh::Group& g : p.groups) {
      const GpuMesh::Material* mat =
          g.material >= 0 && g.material < static_cast<int32_t>(m.materials.size()) ? &m.materials[g.material] : nullptr;
      glx::Uniform1i(on, mat ? 1 : 0);
      if (mat) {
        glx::Uniform4fv(color, 1, glm::value_ptr(mat->color));
        glx::Uniform1i(texOn, mat->texture && m.uvVbo ? 1 : 0);
        glx::Uniform1f(cutoff, mat->alphaCutoff);
        glx::ActiveTexture(GL_TEXTURE0 + kMaterialUnit);
        glBindTexture(GL_TEXTURE_2D, mat->texture);
        glx::ActiveTexture(GL_TEXTURE0);
      }
      draw(g.firstIndex, g.indexCount);
    }
  }
  if (on >= 0) glx::Uniform1i(on, 0);
}

// The wireframe: the polygons' edges (after the triangles in the index buffer).
// `only` >= 0: that part alone.
void drawEdges(const GpuMesh& m, int solo, int only = -1) {
  for (size_t i = 0; i < m.parts.size(); ++i) {
    if (solo >= 0 && static_cast<int>(i) != solo) continue;
    if (only >= 0 && static_cast<int>(i) != only) continue;
    const RenderMesh::Part& p = m.parts[i];
    if (p.edgeCount == 0) continue;
    glDrawElements(GL_LINES, static_cast<GLsizei>(p.edgeCount), GL_UNSIGNED_INT,
                   reinterpret_cast<const void*>((m.indexCount + p.firstEdge) * sizeof(uint32_t)));
  }
}
}  // namespace

void GpuMesh::release() {
  if (vao) glx::DeleteVertexArrays(1, &vao);
  if (vbo) glx::DeleteBuffers(1, &vbo);
  if (ebo) glx::DeleteBuffers(1, &ebo);
  if (skinVbo) glx::DeleteBuffers(1, &skinVbo);
  if (uvVbo) glx::DeleteBuffers(1, &uvVbo);
  if (uvVao) glx::DeleteVertexArrays(1, &uvVao);
  if (uvEbo) glx::DeleteBuffers(1, &uvEbo);
  if (!textures.empty()) glDeleteTextures(static_cast<GLsizei>(textures.size()), textures.data());
  vao = vbo = ebo = skinVbo = uvVbo = uvVao = uvEbo = 0;
  textures.clear();
  materials.clear();
  parts.clear();
  vertexCount = indexCount = 0;
}

static uint64_t nextMeshSerial() {
  static uint64_t serials = 0;
  return ++serials;
}

void uploadMesh(const RenderMesh& mesh, GpuMesh& out) {
  out.release();
  if (mesh.empty()) return;
  glx::GenVertexArrays(1, &out.vao);
  glx::GenBuffers(1, &out.vbo);
  glx::GenBuffers(1, &out.ebo);
  glx::BindVertexArray(out.vao);
  glx::BindBuffer(GL_ARRAY_BUFFER, out.vbo);
  glx::BufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(mesh.vertices.size() * sizeof(float)), mesh.vertices.data(),
                  GL_STATIC_DRAW);
  glx::BindBuffer(GL_ELEMENT_ARRAY_BUFFER, out.ebo);
  // The triangles, then the wireframe's lines.
  const size_t triBytes = mesh.indices.size() * sizeof(uint32_t), edgeBytes = mesh.edges.size() * sizeof(uint32_t);
  glx::BufferData(GL_ELEMENT_ARRAY_BUFFER, static_cast<GLsizeiptr>(triBytes + edgeBytes), nullptr, GL_STATIC_DRAW);
  glx::BufferSubData(GL_ELEMENT_ARRAY_BUFFER, 0, static_cast<GLsizeiptr>(triBytes), mesh.indices.data());
  if (edgeBytes) {
    glx::BufferSubData(GL_ELEMENT_ARRAY_BUFFER, static_cast<GLintptr>(triBytes), static_cast<GLsizeiptr>(edgeBytes),
                       mesh.edges.data());
  }
  glx::EnableVertexAttribArray(0);
  glx::VertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 6 * sizeof(float), nullptr);
  glx::EnableVertexAttribArray(1);
  glx::VertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 6 * sizeof(float), reinterpret_cast<const void*>(3 * sizeof(float)));
  // Animated: each vertex's 4 slots (as floats) and weights, one after the other.
  const size_t nv = mesh.vertices.size() / 6;
  if (mesh.skinSlots.size() == nv * 4 && mesh.skinWeights.size() == nv * 4) {
    const size_t slotBytes = nv * 4 * sizeof(uint16_t), weightBytes = nv * 4 * sizeof(float);
    glx::GenBuffers(1, &out.skinVbo);
    glx::BindBuffer(GL_ARRAY_BUFFER, out.skinVbo);
    glx::BufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(slotBytes + weightBytes), nullptr, GL_STATIC_DRAW);
    glx::BufferSubData(GL_ARRAY_BUFFER, 0, static_cast<GLsizeiptr>(slotBytes), mesh.skinSlots.data());
    glx::BufferSubData(GL_ARRAY_BUFFER, static_cast<GLintptr>(slotBytes), static_cast<GLsizeiptr>(weightBytes),
                       mesh.skinWeights.data());
    glx::EnableVertexAttribArray(2);
    glx::VertexAttribPointer(2, 4, GL_UNSIGNED_SHORT, GL_FALSE, 0, nullptr);
    glx::EnableVertexAttribArray(3);
    glx::VertexAttribPointer(3, 4, GL_FLOAT, GL_FALSE, 0, reinterpret_cast<const void*>(slotBytes));
  }
  // Materials (and the UV view): the texture coordinates, and each picture as
  // a texture (sRGB, mipmapped, repeating).
  if (!mesh.uvs.empty() && mesh.uvs.size() == nv * 2) {
    glx::GenBuffers(1, &out.uvVbo);
    glx::BindBuffer(GL_ARRAY_BUFFER, out.uvVbo);
    glx::BufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(mesh.uvs.size() * sizeof(float)), mesh.uvs.data(),
                    GL_STATIC_DRAW);
    glx::EnableVertexAttribArray(4);
    glx::VertexAttribPointer(4, 2, GL_FLOAT, GL_FALSE, 0, nullptr);
  }
  glx::BindVertexArray(0);
  // The UV layout: the coordinates as positions, its lines' indices.
  if (out.uvVbo && !mesh.uvEdges.empty()) {
    glx::GenVertexArrays(1, &out.uvVao);
    glx::GenBuffers(1, &out.uvEbo);
    glx::BindVertexArray(out.uvVao);
    glx::BindBuffer(GL_ARRAY_BUFFER, out.uvVbo);
    glx::EnableVertexAttribArray(0);
    glx::VertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, nullptr);
    glx::BindBuffer(GL_ELEMENT_ARRAY_BUFFER, out.uvEbo);
    glx::BufferData(GL_ELEMENT_ARRAY_BUFFER, static_cast<GLsizeiptr>(mesh.uvEdges.size() * sizeof(uint32_t)),
                    mesh.uvEdges.data(), GL_STATIC_DRAW);
    glx::BindVertexArray(0);
  }
  if (!mesh.materials.empty()) {
    out.textures.assign(mesh.textures.size(), 0);
    if (out.uvVbo) {
      glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
      for (size_t i = 0; i < mesh.textures.size(); ++i) {
        const TextureImage* t = mesh.textures[i].get();
        if (!t || t->width <= 0 || t->height <= 0) continue;
        glGenTextures(1, &out.textures[i]);
        glBindTexture(GL_TEXTURE_2D, out.textures[i]);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_SRGB8_ALPHA8, t->width, t->height, 0, GL_RGBA, GL_UNSIGNED_BYTE,
                     t->rgba.data());
        glx::GenerateMipmap(GL_TEXTURE_2D);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
      }
      glBindTexture(GL_TEXTURE_2D, 0);
    }
    out.materials.reserve(mesh.materials.size());
    for (const Material& m : mesh.materials) {
      GpuMesh::Material g;
      g.color = m.color;
      g.texture = m.texture >= 0 && m.texture < static_cast<int>(out.textures.size()) ? out.textures[m.texture] : 0;
      g.alphaCutoff = m.alphaCutoff;
      out.materials.push_back(g);
    }
  }
  out.parts = mesh.parts;
  out.min = mesh.min;
  out.max = mesh.max;
  out.vertexCount = mesh.vertices.size() / 6;
  out.indexCount = mesh.indices.size();
  out.serial = nextMeshSerial();
}

namespace {
// A quarter turn about X: Z up -> Y up (x, y, z) -> (x, z, -y), or back.
glm::vec3 quarterTurnX(glm::vec3 v, bool zToY) { return zToY ? glm::vec3(v.x, v.z, -v.y) : glm::vec3(v.x, -v.z, v.y); }
void turnBox(glm::vec3& mn, glm::vec3& mx, bool zToY) {
  const glm::vec3 a = quarterTurnX(mn, zToY), b = quarterTurnX(mx, zToY);
  mn = glm::min(a, b);
  mx = glm::max(a, b);
}
}  // namespace

void turnMeshUp(RenderMesh& m, bool zToY) {
  float* f = m.vertices.data();
  for (size_t i = 0; i < m.vertices.size() / 3; ++i, f += 3) {
    const glm::vec3 v = quarterTurnX(glm::vec3(f[0], f[1], f[2]), zToY);
    f[0] = v.x, f[1] = v.y, f[2] = v.z;
  }
  if (!m.empty()) turnBox(m.min, m.max, zToY);
  for (auto& p : m.parts) turnBox(p.min, p.max, zToY);
}

void turnMeshUp(GpuMesh& m, bool zToY) {
  if (!m.valid() || m.vertexCount == 0) return;
  const size_t floats = m.vertexCount * 6;
  const GLsizeiptr bytes = static_cast<GLsizeiptr>(floats * sizeof(float));
  glx::BindBuffer(GL_ARRAY_BUFFER, m.vbo);
  if (glx::GetBufferSubData) {
    // Copied out and back: a mapping read on the CPU would move the buffer
    // out of video memory, and a big model drew at a few frames a second
    // until the driver brought it back (tens of seconds).
    std::vector<float> v(floats);
    glx::GetBufferSubData(GL_ARRAY_BUFFER, 0, bytes, v.data());
    for (size_t i = 0; i < floats; i += 3) {
      const glm::vec3 p = quarterTurnX(glm::vec3(v[i], v[i + 1], v[i + 2]), zToY);
      v[i] = p.x, v[i + 1] = p.y, v[i + 2] = p.z;
    }
    glx::BufferData(GL_ARRAY_BUFFER, bytes, v.data(), GL_STATIC_DRAW);
  } else if (glx::MapBufferRange && glx::UnmapBuffer) {
    auto* f = static_cast<float*>(glx::MapBufferRange(GL_ARRAY_BUFFER, 0, bytes, GL_MAP_READ_BIT | GL_MAP_WRITE_BIT));
    if (!f) {
      glx::BindBuffer(GL_ARRAY_BUFFER, 0);
      return;
    }
    for (size_t i = 0; i < floats; i += 3, f += 3) {
      const glm::vec3 p = quarterTurnX(glm::vec3(f[0], f[1], f[2]), zToY);
      f[0] = p.x, f[1] = p.y, f[2] = p.z;
    }
    glx::UnmapBuffer(GL_ARRAY_BUFFER);
  } else {
    glx::BindBuffer(GL_ARRAY_BUFFER, 0);
    return;
  }
  glx::BindBuffer(GL_ARRAY_BUFFER, 0);
  turnBox(m.min, m.max, zToY);
  for (auto& p : m.parts) turnBox(p.min, p.max, zToY);
  m.serial = nextMeshSerial();  // (the shadow map and the picture are made again)
}

bool RenderTarget::resize(int w, int h, int samples) {
  w = std::max(w, 1);
  h = std::max(h, 1);
  if (w == w_ && h == h_ && samples == samples_ && fbo_) return true;
  release();
  w_ = w, h_ = h, samples_ = samples;
  GLint maxSamples = 0;
  glGetIntegerv(GL_MAX_SAMPLES, &maxSamples);
  const int s = std::min(samples, static_cast<int>(maxSamples));
  glx::GenFramebuffers(1, &msFbo_);
  glx::BindFramebuffer(GL_FRAMEBUFFER, msFbo_);
  glx::GenRenderbuffers(1, &msColor_);
  glx::BindRenderbuffer(GL_RENDERBUFFER, msColor_);
  glx::RenderbufferStorageMultisample(GL_RENDERBUFFER, s, GL_RGBA8, w, h);
  glx::FramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, msColor_);
  glx::GenRenderbuffers(1, &msDepth_);
  glx::BindRenderbuffer(GL_RENDERBUFFER, msDepth_);
  glx::RenderbufferStorageMultisample(GL_RENDERBUFFER, s, GL_DEPTH_COMPONENT24, w, h);
  glx::FramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, msDepth_);
  const bool msOk = glx::CheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;

  glGenTextures(1, &colorTex_);
  glBindTexture(GL_TEXTURE_2D, colorTex_);
  glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  glx::GenFramebuffers(1, &fbo_);
  glx::BindFramebuffer(GL_FRAMEBUFFER, fbo_);
  glx::FramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, colorTex_, 0);
  const bool ok = glx::CheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
  glx::BindFramebuffer(GL_FRAMEBUFFER, 0);
  return msOk && ok;
}

void RenderTarget::bind() {
  glx::BindFramebuffer(GL_FRAMEBUFFER, msFbo_);
  glViewport(0, 0, w_, h_);
}

void RenderTarget::resolve() {
  glx::BindFramebuffer(GL_READ_FRAMEBUFFER, msFbo_);
  glx::BindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo_);
  glx::BlitFramebuffer(0, 0, w_, h_, 0, 0, w_, h_, GL_COLOR_BUFFER_BIT, GL_NEAREST);
  glx::BindFramebuffer(GL_FRAMEBUFFER, 0);
}

void RenderTarget::read(std::vector<uint8_t>& rgba) {
  rgba.resize(static_cast<size_t>(w_) * h_ * 4);
  glx::BindFramebuffer(GL_FRAMEBUFFER, fbo_);
  glPixelStorei(GL_PACK_ALIGNMENT, 1);
  glReadPixels(0, 0, w_, h_, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
  glx::BindFramebuffer(GL_FRAMEBUFFER, 0);
  const size_t row = static_cast<size_t>(w_) * 4;
  std::vector<uint8_t> tmp(row);
  for (int y = 0; y < h_ / 2; ++y) {
    uint8_t* a = rgba.data() + y * row;
    uint8_t* b = rgba.data() + (h_ - 1 - y) * row;
    std::copy(a, a + row, tmp.data());
    std::copy(b, b + row, a);
    std::copy(tmp.begin(), tmp.end(), b);
  }
}

void RenderTarget::release() {
  if (msFbo_) glx::DeleteFramebuffers(1, &msFbo_);
  if (fbo_) glx::DeleteFramebuffers(1, &fbo_);
  if (msColor_) glx::DeleteRenderbuffers(1, &msColor_);
  if (msDepth_) glx::DeleteRenderbuffers(1, &msDepth_);
  if (colorTex_) glDeleteTextures(1, &colorTex_);
  msFbo_ = fbo_ = msColor_ = msDepth_ = colorTex_ = 0;
  w_ = h_ = samples_ = 0;
}

bool Renderer::init() {
  solid_ = program(kSolidVs, kSolidFs);
  flat_ = program(kFlatVs, kFlatFs);
  grid_ = program(kGridVs, kGridFs);
  lit_ = program(kLitVs, kLitFs);
  geom_ = program(kGeomVs, kGeomFs);
  ssao_ = program(kFullscreenVs, kSsaoFs);
  blur_ = program(kFullscreenVs, kBlurFs);
  uvLine_ = program(kUvLineVs, kFlatFs);
  uvPicture_ = program(kUvPictureVs, kUvPictureFs);
  glx::GenVertexArrays(1, &emptyVao_);
  // Samplers: 1 the shadow map, 2 the occlusion, 3 its depth.
  for (GLuint prog : {solid_, lit_, grid_}) {
    glx::UseProgram(prog);
    glx::Uniform1i(uloc(prog, "uShadow"), 1);
    glx::Uniform1i(uloc(prog, "uAO"), 2);
    glx::Uniform1i(uloc(prog, "uAODepth"), 3);
    const GLint matTex = uloc(prog, "uMatTex");
    if (matTex >= 0) glx::Uniform1i(matTex, kMaterialUnit);
  }
  glx::UseProgram(ssao_);
  glx::Uniform1i(uloc(ssao_, "uDepth"), 0);
  glx::Uniform1i(uloc(ssao_, "uNormal"), 1);
  glx::UseProgram(blur_);
  glx::Uniform1i(uloc(blur_, "uSrc"), 0);
  glx::Uniform1i(uloc(blur_, "uNormal"), 1);
  glx::Uniform1i(uloc(blur_, "uDepth"), 2);
  glx::UseProgram(0);
  return solid_ && flat_ && grid_ && lit_ && geom_ && ssao_ && blur_;
}

void Renderer::shutdown() {
  thumbTarget_.release();
  releasePass(aoGeom_);
  releasePass(aoRaw_);
  releasePass(aoBlur_);
  if (shadowFbo_) glx::DeleteFramebuffers(1, &shadowFbo_);
  if (shadowTex_) glDeleteTextures(1, &shadowTex_);
  shadowFbo_ = shadowTex_ = 0;
  if (paletteTex_) glDeleteTextures(1, &paletteTex_);
  paletteTex_ = 0;
  paletteW_ = paletteH_ = 0;
  for (GLuint* prog : {&solid_, &flat_, &grid_, &lit_, &geom_, &ssao_, &blur_, &uvLine_, &uvPicture_}) {
    if (*prog) glx::DeleteProgram(*prog);
    *prog = 0;
  }
  if (uvGridVao_) glx::DeleteVertexArrays(1, &uvGridVao_);
  if (uvGridVbo_) glx::DeleteBuffers(1, &uvGridVbo_);
  uvGridVao_ = uvGridVbo_ = 0;
  if (emptyVao_) glx::DeleteVertexArrays(1, &emptyVao_);
  emptyVao_ = 0;
}

namespace {
// A texture for an offscreen pass: an 8-bit one filtered, float ones not.
GLuint passTexture(GLenum format, int w, int h) {
  const bool oneChannel = format == GL_R8 || format == GL_R32F || format == GL_R16F;
  const bool r8 = format == GL_R8;
  GLuint tex = 0;
  glGenTextures(1, &tex);
  glBindTexture(GL_TEXTURE_2D, tex);
  glTexImage2D(GL_TEXTURE_2D, 0, format, w, h, 0, oneChannel ? GL_RED : GL_RGBA, r8 ? GL_UNSIGNED_BYTE : GL_FLOAT,
               nullptr);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, r8 ? GL_LINEAR : GL_NEAREST);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, r8 ? GL_LINEAR : GL_NEAREST);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  return tex;
}

// The view ray through a pixel, over its z, as uRayO + uv.x uRayX + uv.y
// uRayY (CC_VIEW_POS): the inverse projection of the pixel's NDC point.
// For a perspective or an orthographic projection that point's z doesn't
// change across the screen, so the ratio is affine in uv.
void rayCoefficients(const glm::mat4& proj, glm::vec2& o, glm::vec2& x, glm::vec2& y) {
  const glm::mat4 inv = glm::inverse(proj);
  auto ray = [&](float u, float v) {
    const glm::vec4 p = inv * glm::vec4(u * 2.0f - 1.0f, v * 2.0f - 1.0f, 1.0f, 1.0f);
    return glm::vec2(p.x, p.y) / p.z;
  };
  o = ray(0.0f, 0.0f);
  x = ray(1.0f, 0.0f) - o;
  y = ray(0.0f, 1.0f) - o;
}

void setRay(GLuint prog, const glm::vec2& o, const glm::vec2& x, const glm::vec2& y) {
  glx::Uniform2fv(uloc(prog, "uRayO"), 1, glm::value_ptr(o));
  glx::Uniform2fv(uloc(prog, "uRayX"), 1, glm::value_ptr(x));
  glx::Uniform2fv(uloc(prog, "uRayY"), 1, glm::value_ptr(y));
}
}  // namespace

bool Renderer::ensurePass(Pass& t, int w, int h, GLenum format, bool depth, GLenum format2) {
  if (t.fbo && t.w == w && t.h == h) return true;
  releasePass(t);
  t.w = w, t.h = h;
  t.color = passTexture(format, w, h);
  glx::GenFramebuffers(1, &t.fbo);
  glx::BindFramebuffer(GL_FRAMEBUFFER, t.fbo);
  glx::FramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t.color, 0);
  if (format2) {
    t.color2 = passTexture(format2, w, h);
    glx::FramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_2D, t.color2, 0);
    const GLenum both[2] = {GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1};
    glx::DrawBuffers(2, both);
  }
  if (depth) {
    glx::GenRenderbuffers(1, &t.depth);
    glx::BindRenderbuffer(GL_RENDERBUFFER, t.depth);
    glx::RenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, w, h);
    glx::FramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, t.depth);
  }
  const bool ok = glx::CheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
  if (!ok) releasePass(t);
  return ok;
}

void Renderer::releasePass(Pass& t) {
  if (t.fbo) glx::DeleteFramebuffers(1, &t.fbo);
  if (t.color) glDeleteTextures(1, &t.color);
  if (t.color2) glDeleteTextures(1, &t.color2);
  if (t.depth) glx::DeleteRenderbuffers(1, &t.depth);
  t = Pass();
}

void Renderer::drawAo(const GpuMesh& m, const ViewParams& p, int w, int h) {
  // Normals in half floats (unit vectors: plenty), the depth in full ones.
  if (!ensurePass(aoGeom_, w, h, GL_RGBA16F, true, GL_R32F) || !ensurePass(aoRaw_, w, h, GL_R8, false) ||
      !ensurePass(aoBlur_, w, h, GL_R8, false)) {
    return;
  }
  glx::BindFramebuffer(GL_FRAMEBUFFER, aoGeom_.fbo);
  glViewport(0, 0, w, h);
  glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
  glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
  glEnable(GL_DEPTH_TEST);
  glx::UseProgram(geom_);
  setMatrices(geom_, p.view, p.proj);
  glx::BindVertexArray(m.vao);
  drawParts(m, GL_TRIANGLES, p.soloPart, -1, -1);

  glDisable(GL_DEPTH_TEST);
  glx::BindVertexArray(emptyVao_);
  glx::BindFramebuffer(GL_FRAMEBUFFER, aoRaw_.fbo);
  glx::UseProgram(ssao_);
  glx::UniformMatrix4fv(uloc(ssao_, "uProj"), 1, GL_FALSE, glm::value_ptr(p.proj));
  glm::vec2 rayO, rayX, rayY;
  rayCoefficients(p.proj, rayO, rayX, rayY);
  setRay(ssao_, rayO, rayX, rayY);
  // An eighth of the model: creases, contacts and holes, not the whole shape.
  glx::Uniform1f(uloc(ssao_, "uRadius"), std::max(m.radius() * 0.12f, 1e-6f));
  glx::ActiveTexture(GL_TEXTURE0);
  glBindTexture(GL_TEXTURE_2D, aoGeom_.color2);
  glx::ActiveTexture(GL_TEXTURE1);
  glBindTexture(GL_TEXTURE_2D, aoGeom_.color);
  glDrawArrays(GL_TRIANGLES, 0, 3);

  glx::BindFramebuffer(GL_FRAMEBUFFER, aoBlur_.fbo);
  glx::UseProgram(blur_);
  glx::UniformMatrix4fv(uloc(blur_, "uProj"), 1, GL_FALSE, glm::value_ptr(p.proj));
  setRay(blur_, rayO, rayX, rayY);
  // Unit 1 still holds the normals.
  glx::ActiveTexture(GL_TEXTURE2);
  glBindTexture(GL_TEXTURE_2D, aoGeom_.color2);
  glx::ActiveTexture(GL_TEXTURE0);
  glBindTexture(GL_TEXTURE_2D, aoRaw_.color);
  glDrawArrays(GL_TRIANGLES, 0, 3);
  for (GLenum unit : {GL_TEXTURE2, GL_TEXTURE1, GL_TEXTURE0}) {
    glx::ActiveTexture(unit);
    glBindTexture(GL_TEXTURE_2D, 0);
  }
}

void Renderer::updateShadowMap(const GpuMesh& m, const ViewParams& p) {
  if (!shadowFbo_) {
    glGenTextures(1, &shadowTex_);
    glBindTexture(GL_TEXTURE_2D, shadowTex_);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT24, kShadowSize, kShadowSize, 0, GL_DEPTH_COMPONENT, GL_FLOAT,
                 nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glx::GenFramebuffers(1, &shadowFbo_);
    glx::BindFramebuffer(GL_FRAMEBUFFER, shadowFbo_);
    glx::FramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, shadowTex_, 0);
    glDrawBuffer(GL_NONE);
    glReadBuffer(GL_NONE);
  }
  const uint64_t pose = gSkinOn ? p.poseSerial : 0;
  if (shadowSerial_ == m.serial && shadowSolo_ == p.soloPart && shadowFloor_ == p.floorY && shadowPose_ == pose) return;
  shadowSerial_ = m.serial, shadowSolo_ = p.soloPart, shadowFloor_ = p.floorY, shadowPose_ = pose;
  // An ortho box around the model, wide enough for its shadow on the floor.
  const glm::vec3 sun = sunDirection();
  const glm::vec3 c = m.center();
  const float r = std::max(m.radius(), 1e-6f) * 1.8f;
  lightViewProj_ = glm::ortho(-r, r, -r, r, 0.0f, 4.0f * r) * glm::lookAt(c + sun * (2.0f * r), c, glm::vec3(0, 1, 0));
  glx::BindFramebuffer(GL_FRAMEBUFFER, shadowFbo_);
  glViewport(0, 0, kShadowSize, kShadowSize);
  glEnable(GL_DEPTH_TEST);
  glClear(GL_DEPTH_BUFFER_BIT);
  glEnable(GL_POLYGON_OFFSET_FILL);
  glPolygonOffset(1.5f, 3.0f);
  glx::UseProgram(flat_);
  setMatrices(flat_, glm::mat4(1.0f), lightViewProj_);
  glx::BindVertexArray(m.vao);
  drawParts(m, GL_TRIANGLES, p.soloPart, -1, -1);
  glDisable(GL_POLYGON_OFFSET_FILL);
}

void Renderer::drawGrid(const ViewParams& p, bool lines, bool shadow) {
  glx::UseProgram(grid_);
  setMatrices(grid_, p.view, p.proj);
  const glm::vec3 center(0.0f, p.floorY, 0.0f);
  const float extent = p.gridStep * 400.0f;
  glx::Uniform3fv(glx::GetUniformLocation(grid_, "uCenter"), 1, glm::value_ptr(center));
  glx::Uniform1f(glx::GetUniformLocation(grid_, "uExtent"), extent);
  glx::Uniform1f(glx::GetUniformLocation(grid_, "uStep"), p.gridStep);
  glx::Uniform1f(glx::GetUniformLocation(grid_, "uFade"), p.gridStep * 60.0f);
  glx::Uniform1i(uloc(grid_, "uLines"), lines ? 1 : 0);
  glx::Uniform1i(uloc(grid_, "uShadowOn"), shadow ? 1 : 0);
  if (shadow) {
    glx::UniformMatrix4fv(uloc(grid_, "uLightViewProj"), 1, GL_FALSE, glm::value_ptr(lightViewProj_));
    glx::Uniform1f(uloc(grid_, "uShadowTexel"), 1.0f / kShadowSize);
    glx::Uniform1f(uloc(grid_, "uShadowReach"), p.gridStep * 40.0f);
    glx::ActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, shadowTex_);
    glx::ActiveTexture(GL_TEXTURE0);
  }
  glEnable(GL_BLEND);
  glx::BlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
  glDepthMask(GL_FALSE);
  glx::BindVertexArray(emptyVao_);
  glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
  glDepthMask(GL_TRUE);
  glDisable(GL_BLEND);
}

bool Renderer::uploadPalette(const GpuMesh& m, const ViewParams& p) {
  if (!m.skinVbo || !p.palette || p.paletteSize <= 0) return false;
  const int n = p.paletteSize;
  const int w = std::min(n, 1024) * 4, h = (n + 1023) / 1024;
  if (!paletteTex_) {
    glGenTextures(1, &paletteTex_);
    glBindTexture(GL_TEXTURE_2D, paletteTex_);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
  }
  glx::ActiveTexture(GL_TEXTURE0 + kPaletteUnit);
  glBindTexture(GL_TEXTURE_2D, paletteTex_);
  if (w != paletteW_ || h != paletteH_) {
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32F, w, h, 0, GL_RGBA, GL_FLOAT, nullptr);
    paletteW_ = w, paletteH_ = h;
  }
  glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
  // Full rows of 1024 matrices, then the rest.
  const float* data = glm::value_ptr(p.palette[0]);
  const int full = n / 1024, rest = n % 1024;
  if (full) glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 4096, full, GL_RGBA, GL_FLOAT, data);
  if (rest) glTexSubImage2D(GL_TEXTURE_2D, 0, 0, full, rest * 4, 1, GL_RGBA, GL_FLOAT, data + static_cast<size_t>(full) * 1024 * 16);
  glx::ActiveTexture(GL_TEXTURE0);
  return true;
}

void Renderer::drawUv(const GpuMesh& m, const UvViewParams& p) {
  glDisable(GL_DEPTH_TEST);
  glDisable(GL_CULL_FACE);
  glClearColor(0.035f, 0.035f, 0.035f, 1.0f);
  glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
  if (!uvLine_) return;
  const float sx = 2.0f * p.scale / std::max(p.width, 1), sy = 2.0f * p.scale / std::max(p.height, 1);
  const float xf[4] = {sx, sy, -p.center.x * sx, -p.center.y * sy};
  glEnable(GL_BLEND);
  glx::BlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);

  // The grid: what's in view, in UV space as stored (V down). A quad for the
  // 0..1 square first, then lines: halves, quarters... as many as fit apart,
  // the tiles' borders stronger.
  const float halfW = p.width * 0.5f / p.scale, halfH = p.height * 0.5f / p.scale;
  const float u0 = p.center.x - halfW, u1 = p.center.x + halfW;
  const float v0 = p.center.y - halfH, v1 = p.center.y + halfH;  // (V up)
  float step = 1.0f;
  while (step * 0.5f * p.scale >= 18.0f && step > 1.0f / 4096.0f) step *= 0.5f;
  std::vector<float> pts = {0, 1, 1, 1, 0, 0, 1, 0};  // the square (a strip: V up 0,0 1,0 0,1 1,1)
  std::vector<float> minor, major;
  auto lines = [&](float step, std::vector<float>& out, size_t limit) {
    for (float u = std::floor(u0 / step) * step; u <= u1 && out.size() < limit; u += step) {
      out.insert(out.end(), {u, 1.0f - v0, u, 1.0f - v1});
    }
    for (float v = std::floor(v0 / step) * step; v <= v1 && out.size() < limit * 2; v += step) {
      out.insert(out.end(), {u0, 1.0f - v, u1, 1.0f - v});
    }
  };
  if (step < 1.0f) lines(step, minor, 4000);
  lines(1.0f, major, 400);
  const size_t minorAt = pts.size() / 2, majorAt = minorAt + minor.size() / 2;
  pts.insert(pts.end(), minor.begin(), minor.end());
  pts.insert(pts.end(), major.begin(), major.end());
  if (!uvGridVao_) {
    glx::GenVertexArrays(1, &uvGridVao_);
    glx::GenBuffers(1, &uvGridVbo_);
    glx::BindVertexArray(uvGridVao_);
    glx::BindBuffer(GL_ARRAY_BUFFER, uvGridVbo_);
    glx::EnableVertexAttribArray(0);
    glx::VertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, nullptr);
  }
  glx::BindVertexArray(uvGridVao_);
  glx::BindBuffer(GL_ARRAY_BUFFER, uvGridVbo_);
  glx::BufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(pts.size() * sizeof(float)), pts.data(), GL_STREAM_DRAW);
  glx::UseProgram(uvLine_);
  glx::Uniform4fv(uloc(uvLine_, "uXf"), 1, xf);
  const GLint color = uloc(uvLine_, "uColor");
  auto setColor = [&](float r, float g, float b, float a) {
    const float c[4] = {r, g, b, a};
    glx::Uniform4fv(color, 1, c);
  };
  setColor(0.075f, 0.075f, 0.075f, 1.0f);
  glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
  if (!minor.empty()) {
    setColor(1.0f, 1.0f, 1.0f, 0.05f);
    glDrawArrays(GL_LINES, static_cast<GLint>(minorAt), static_cast<GLsizei>(minor.size() / 2));
  }
  setColor(1.0f, 1.0f, 1.0f, 0.13f);
  glDrawArrays(GL_LINES, static_cast<GLint>(majorAt), static_cast<GLsizei>(major.size() / 2));

  // The picture over the square.
  if (p.texture && uvPicture_) {
    glx::UseProgram(uvPicture_);
    glx::Uniform4fv(uloc(uvPicture_, "uXf"), 1, xf);
    glx::Uniform1i(uloc(uvPicture_, "uTex"), 0);
    glx::Uniform1f(uloc(uvPicture_, "uFade"), 0.85f);
    glx::ActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, p.texture);
    glx::BindVertexArray(emptyVao_);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glBindTexture(GL_TEXTURE_2D, 0);
  }

  // The wireframe, part by part: one lit up, or only one.
  if (m.hasUvLayout()) {
    glx::UseProgram(uvLine_);
    glx::Uniform4fv(uloc(uvLine_, "uXf"), 1, xf);
    glx::BindVertexArray(m.uvVao);
    auto drawPart = [&](const RenderMesh::Part& part) {
      if (part.uvEdgeCount == 0) return;
      glDrawElements(GL_LINES, static_cast<GLsizei>(part.uvEdgeCount), GL_UNSIGNED_INT,
                     reinterpret_cast<const void*>(static_cast<uintptr_t>(part.firstUvEdge) * sizeof(uint32_t)));
    };
    const int n = static_cast<int>(m.parts.size());
    const int lit = p.soloPart >= 0 ? -1 : p.highlightPart;
    setColor(0.86f, 0.86f, 0.86f, lit >= 0 ? 0.22f : (p.texture ? 0.75f : 0.6f));
    for (int i = 0; i < n; ++i) {
      if ((p.soloPart >= 0 && i != p.soloPart) || i == lit) continue;
      drawPart(m.parts[i]);
    }
    if (lit >= 0 && lit < n) {
      setColor(1.0f, 0.62f, 0.22f, 0.95f);
      drawPart(m.parts[lit]);
    }
  }
  glx::BindVertexArray(0);
  glx::UseProgram(0);
  glDisable(GL_BLEND);
}

void Renderer::draw(const GpuMesh& m, const ViewParams& p) {
  gSkinOn = uploadPalette(m, p);
  const bool render = p.shading == Shading::Render && m.valid();
  const bool aoOn = m.valid() && (render || (p.ao && (p.shading == Shading::Solid || p.shading == Shading::SolidWire)));
  GLint vp[4], fbo = 0;
  glGetIntegerv(GL_VIEWPORT, vp);
  if (render || aoOn) {
    // The passes draw elsewhere; then back to the caller's framebuffer.
    glGetIntegerv(kDrawFramebufferBinding, &fbo);
    if (render) updateShadowMap(m, p);
    if (aoOn) drawAo(m, p, vp[2], vp[3]);
    glx::BindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(fbo));
    glViewport(vp[0], vp[1], vp[2], vp[3]);
  }
  auto bindAo = [&](GLuint prog) {
    glx::Uniform1i(uloc(prog, "uAOOn"), aoOn && aoBlur_.color && aoGeom_.color2 ? 1 : 0);
    glx::ActiveTexture(GL_TEXTURE2);
    glBindTexture(GL_TEXTURE_2D, aoOn ? aoBlur_.color : 0);
    glx::ActiveTexture(GL_TEXTURE3);
    glBindTexture(GL_TEXTURE_2D, aoOn ? aoGeom_.color2 : 0);
    glx::ActiveTexture(GL_TEXTURE0);
  };
  glClearColor(p.background.r, p.background.g, p.background.b, p.clearAlpha ? 0.0f : 1.0f);
  glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
  glEnable(GL_DEPTH_TEST);
  glDepthFunc(GL_LEQUAL);
  glDisable(GL_CULL_FACE);
  glDisable(GL_BLEND);
  if (m.valid()) {
    glx::BindVertexArray(m.vao);
    const bool solid = p.shading == Shading::Solid || p.shading == Shading::SolidWire;
    if (render) {
      glx::UseProgram(lit_);
      setMatrices(lit_, p.view, p.proj);
      glx::UniformMatrix4fv(uloc(lit_, "uLightViewProj"), 1, GL_FALSE, glm::value_ptr(lightViewProj_));
      const glm::vec3 sun = sunDirection();
      const glm::vec3 eye = glm::vec3(glm::inverse(p.view)[3]);
      glx::Uniform3fv(uloc(lit_, "uSun"), 1, glm::value_ptr(sun));
      glx::Uniform3fv(uloc(lit_, "uCamPos"), 1, glm::value_ptr(eye));
      glx::Uniform1f(uloc(lit_, "uShadowTexel"), 1.0f / kShadowSize);
      bindAo(lit_);
      glx::ActiveTexture(GL_TEXTURE1);
      glBindTexture(GL_TEXTURE_2D, shadowTex_);
      glx::ActiveTexture(GL_TEXTURE0);
      drawParts(m, GL_TRIANGLES, p.soloPart, uloc(lit_, "uTint"), p.highlightPart, p.materials ? lit_ : 0);
    } else if (solid) {
      glx::UseProgram(solid_);
      setMatrices(solid_, p.view, p.proj);
      bindAo(solid_);
      const glm::vec3 base(0.78f);
      glx::Uniform3fv(glx::GetUniformLocation(solid_, "uBase"), 1, glm::value_ptr(base));
      glx::Uniform1i(uloc(solid_, "uMatcapOn"), p.matcap ? 1 : 0);
      glx::Uniform1i(uloc(solid_, "uMatcap"), kMatcapUnit);
      glx::ActiveTexture(GL_TEXTURE0 + kMatcapUnit);
      glBindTexture(GL_TEXTURE_2D, p.matcap);
      glx::ActiveTexture(GL_TEXTURE0);
      glEnable(GL_POLYGON_OFFSET_FILL);
      glPolygonOffset(1.0f, 1.0f);
      drawParts(m, GL_TRIANGLES, p.soloPart, glx::GetUniformLocation(solid_, "uTint"), p.highlightPart,
                p.materials ? solid_ : 0);
      glDisable(GL_POLYGON_OFFSET_FILL);
    } else {
      // Hidden lines / points: the surface into depth only.
      glx::UseProgram(flat_);
      setMatrices(flat_, p.view, p.proj);
      glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
      glEnable(GL_POLYGON_OFFSET_FILL);
      glPolygonOffset(1.0f, 1.0f);
      drawParts(m, GL_TRIANGLES, p.soloPart, -1, -1);
      glDisable(GL_POLYGON_OFFSET_FILL);
      glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    }
    if (p.shading != Shading::Solid && !render) {
      glx::UseProgram(flat_);
      setMatrices(flat_, p.view, p.proj);
      const GLint colorLoc = glx::GetUniformLocation(flat_, "uColor");
      glEnable(GL_BLEND);
      glx::BlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
      glDepthMask(GL_FALSE);
      const glm::vec4 color = p.shading == Shading::SolidWire ? glm::vec4(0.05f, 0.05f, 0.05f, 0.55f)
                              : p.shading == Shading::Wire    ? glm::vec4(0.86f, 0.86f, 0.86f, 0.85f)
                                                              : glm::vec4(0.90f, 0.90f, 0.90f, 0.90f);
      glx::Uniform4fv(colorLoc, 1, glm::value_ptr(color));
      if (p.shading == Shading::Points) {
        glPointSize(2.0f);
        drawParts(m, GL_POINTS, p.soloPart, -1, -1);
      } else {
        drawEdges(m, p.soloPart);  // (the file's polygons: quads stay quads)
      }
      if (p.highlightPart >= 0 && p.shading != Shading::SolidWire) {
        // The hovered part stands out in the line views too.
        const glm::vec4 hi(1.0f, 1.0f, 1.0f, 1.0f);
        glx::Uniform4fv(colorLoc, 1, glm::value_ptr(hi));
        if (p.shading == Shading::Points) {
          glPolygonMode(GL_FRONT_AND_BACK, GL_POINT);
          drawParts(m, GL_TRIANGLES, p.highlightPart, -1, -1);
          glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
        } else {
          drawEdges(m, p.soloPart, p.highlightPart);
        }
      }
      glDepthMask(GL_TRUE);
      glDisable(GL_BLEND);
    }
    glx::BindVertexArray(0);
  }
  if (p.grid || render) drawGrid(p, p.grid, render);
  glx::UseProgram(0);
  gSkinOn = false;
  for (GLenum unit : {GLenum(GL_TEXTURE1), GLenum(GL_TEXTURE2), GLenum(GL_TEXTURE3), GLenum(GL_TEXTURE0 + kPaletteUnit),
                      GLenum(GL_TEXTURE0 + kMatcapUnit), GLenum(GL_TEXTURE0 + kMaterialUnit)}) {
    glx::ActiveTexture(unit);
    glBindTexture(GL_TEXTURE_2D, 0);
  }
  glx::ActiveTexture(GL_TEXTURE0);
  glDisable(GL_DEPTH_TEST);
}

bool Renderer::thumbnail(const GpuMesh& m, int size, std::vector<uint8_t>& rgba, GLuint matcap) {
  if (!m.valid() || !thumbTarget_.resize(size, size, 8)) return false;
  // From the front right, a little above; orthographic, fit to the
  // model's outline on screen.
  const float yaw = glm::radians(38.0f), pitch = glm::radians(24.0f);
  const glm::vec3 dir(std::cos(pitch) * std::sin(yaw), std::sin(pitch), std::cos(pitch) * std::cos(yaw));
  const glm::vec3 c = m.center();
  const float r = std::max(m.radius(), 1e-6f);
  const glm::mat4 view = glm::lookAt(c + dir * r * 4.0f, c, glm::vec3(0, 1, 0));
  glm::vec3 lo(FLT_MAX), hi(-FLT_MAX);
  for (int i = 0; i < 8; ++i) {
    const glm::vec3 corner((i & 1) ? m.max.x : m.min.x, (i & 2) ? m.max.y : m.min.y, (i & 4) ? m.max.z : m.min.z);
    const glm::vec3 v = glm::vec3(view * glm::vec4(corner, 1.0f));
    lo = glm::min(lo, v);
    hi = glm::max(hi, v);
  }
  const glm::vec2 mid((lo.x + hi.x) * 0.5f, (lo.y + hi.y) * 0.5f);
  const float half = std::max(hi.x - lo.x, hi.y - lo.y) * 0.5f * 1.10f + 1e-6f;
  const glm::mat4 proj = glm::ortho(mid.x - half, mid.x + half, mid.y - half, mid.y + half, -hi.z - r, -lo.z + r);
  ViewParams p;
  p.view = view;
  p.proj = proj;
  p.grid = false;
  p.background = glm::vec3(0.0f);
  p.clearAlpha = true;
  p.matcap = matcap;
  GLint prevViewport[4];
  glGetIntegerv(GL_VIEWPORT, prevViewport);
  thumbTarget_.bind();
  draw(m, p);
  thumbTarget_.resolve();
  thumbTarget_.read(rgba);
  glViewport(prevViewport[0], prevViewport[1], prevViewport[2], prevViewport[3]);
  return true;
}

bool Renderer::snapshot(const GpuMesh& m, const ViewParams& view, int size, std::vector<uint8_t>& rgba) {
  if (!m.valid() || !thumbTarget_.resize(size, size, 8)) return false;
  ViewParams p = view;
  p.grid = false;
  p.background = glm::vec3(0.0f);
  p.clearAlpha = true;
  GLint prevViewport[4];
  glGetIntegerv(GL_VIEWPORT, prevViewport);
  thumbTarget_.bind();
  draw(m, p);
  thumbTarget_.resolve();
  thumbTarget_.read(rgba);
  glViewport(prevViewport[0], prevViewport[1], prevViewport[2], prevViewport[3]);
  return true;
}

float niceGridStep(float radius) {
  const float target = std::max(radius, 1e-6f) / 4.0f;
  const float p = std::pow(10.0f, std::floor(std::log10(target)));
  const float m = target / p;
  return p * (m < 1.5f ? 1.0f : m < 3.5f ? 2.0f : m < 7.5f ? 5.0f : 10.0f);
}

#pragma once

#include "gl_loader.h"

#include <glm/glm.hpp>

#include <cstdint>
#include <vector>

#include "model_loader.h"

// A RenderMesh on the GPU.
struct GpuMesh {
  GLuint vao = 0, vbo = 0, ebo = 0;
  GLuint skinVbo = 0;  // an animated model's slots and weights (0: it doesn't move)
  GLuint uvVbo = 0;    // texture coordinates (0: none loaded)
  // The UV layout's wireframe (RenderMesh::uvEdges): drawn flat in UV space
  // from its own vertex array (0: none).
  GLuint uvVao = 0, uvEbo = 0;
  bool hasUvLayout() const { return uvVao != 0; }
  // The model's materials (empty: none), their pictures as textures.
  struct Material {
    glm::vec4 color{1.0f};  // linear
    GLuint texture = 0;
    float alphaCutoff = -1.0f;
  };
  std::vector<Material> materials;
  std::vector<GLuint> textures;
  bool hasMaterials() const { return !materials.empty(); }
  std::vector<RenderMesh::Part> parts;
  glm::vec3 min{0.0f}, max{0.0f};
  size_t vertexCount = 0, indexCount = 0;
  uint64_t serial = 0;  // a new one each upload (GL may hand the same names out again)
  bool valid() const { return vao != 0; }
  glm::vec3 center() const { return (min + max) * 0.5f; }
  float radius() const { return glm::length(max - min) * 0.5f; }
  void release();
};
void uploadMesh(const RenderMesh& mesh, GpuMesh& out);
// The mesh turned a quarter about X in place: a Z-up model stands up in
// this Y-up view (zToY), or back. Bounds follow; a new serial.
void turnMeshUp(GpuMesh& m, bool zToY);
// The same before it's uploaded (on any thread: a big model's turn costs
// the GPU nothing).
void turnMeshUp(RenderMesh& m, bool zToY);

// An offscreen picture: drawn multisampled, resolved into a texture that
// ImGui shows (or that's read back for a thumbnail).
class RenderTarget {
 public:
  ~RenderTarget() { release(); }
  // (Re)made at this size; a no-op when it already is.
  bool resize(int w, int h, int samples);
  void bind();     // draw into it
  void resolve();  // multisampled -> texture
  GLuint texture() const { return colorTex_; }
  int width() const { return w_; }
  int height() const { return h_; }
  // The resolved picture, rows top to bottom, RGBA.
  void read(std::vector<uint8_t>& rgba);
  void release();

 private:
  GLuint msFbo_ = 0, msColor_ = 0, msDepth_ = 0;
  GLuint fbo_ = 0, colorTex_ = 0;
  int w_ = 0, h_ = 0, samples_ = 0;
};

// (Saved by number: new ones go at the end.) Render: a sun with shadows on
// the model and the floor, the sky's light, ambient occlusion.
enum class Shading { Solid, SolidWire, Wire, Points, Render };

struct ViewParams {
  glm::mat4 view{1.0f}, proj{1.0f};
  Shading shading = Shading::Solid;
  bool grid = true;
  float floorY = 0.0f;   // the grid's height (under the model)
  float gridStep = 1.0f;  // a cell
  int highlightPart = -1;  // drawn lighter
  int soloPart = -1;       // only this one drawn
  bool ao = false;  // ambient occlusion in the solid views (Render has it always)
  GLuint matcap = 0;  // the solid views' look from this matcap (0: the built-in Clay lighting)
  // The model's materials' colors and pictures (when it has any): over Clay
  // and Render, tinting a matcap.
  bool materials = false;
  glm::vec3 background{0.06f};
  bool clearAlpha = false;  // transparent background (thumbnails)
  // An animated model's pose: its slots' matrices (null: the rest pose), and
  // a number that changes with them (the shadow is made again).
  const glm::mat4* palette = nullptr;
  int paletteSize = 0;
  uint64_t poseSerial = 0;
};

// The UV view: the 0..1 square (V up) shown around `center`, `scale` pixels
// a unit, on a picture `width` x `height`.
struct UvViewParams {
  glm::vec2 center{0.5f};
  float scale = 256.0f;
  int width = 1, height = 1;
  int highlightPart = -1;  // the others dimmer
  int soloPart = -1;       // only this one
  GLuint texture = 0;      // a picture under the square (0: none)
};

class Renderer {
 public:
  bool init();
  void shutdown();
  // Draws into the bound framebuffer (viewport already set).
  void draw(const GpuMesh& mesh, const ViewParams& p);
  // The mesh's UV layout: background, grid, the picture, the wireframe.
  void drawUv(const GpuMesh& mesh, const UvViewParams& p);
  // The model fit into a square picture from the 3/4 view, background
  // transparent. Rows top to bottom. `matcap`: its look (0: Clay).
  bool thumbnail(const GpuMesh& mesh, int size, std::vector<uint8_t>& rgba, GLuint matcap = 0);
  // The model as `view` draws it, into a square picture (no grid, background
  // transparent; Render keeps the shadow under it). Rows top to bottom.
  bool snapshot(const GpuMesh& mesh, const ViewParams& view, int size, std::vector<uint8_t>& rgba);

 private:
  // An offscreen buffer of one or two textures (+ depth) for the AO passes.
  struct Pass {
    GLuint fbo = 0, color = 0, color2 = 0, depth = 0;
    int w = 0, h = 0;
  };
  bool ensurePass(Pass& t, int w, int h, GLenum format, bool depth, GLenum format2 = 0);
  void releasePass(Pass& t);
  void drawGrid(const ViewParams& p, bool lines, bool shadow);
  // Normals (aoGeom_.color) and depth (aoGeom_.color2), occlusion, a blur:
  // aoBlur_.color holds the result.
  void drawAo(const GpuMesh& m, const ViewParams& p, int w, int h);
  // Depth seen from the sun; made again only when the mesh or the floor changes.
  void updateShadowMap(const GpuMesh& m, const ViewParams& p);

  GLuint solid_ = 0, flat_ = 0, grid_ = 0;
  GLuint lit_ = 0, geom_ = 0, ssao_ = 0, blur_ = 0;
  Pass aoGeom_, aoRaw_, aoBlur_;
  GLuint shadowFbo_ = 0, shadowTex_ = 0;
  glm::mat4 lightViewProj_{1.0f};
  uint64_t shadowSerial_ = 0, shadowPose_ = 0;
  GLuint paletteTex_ = 0;
  int paletteW_ = 0, paletteH_ = 0;
  // The pose's matrices into paletteTex_ (bound on unit 4); false: none (rest pose).
  bool uploadPalette(const GpuMesh& m, const ViewParams& p);
  int shadowSolo_ = -2;
  float shadowFloor_ = 0.0f;
  GLuint gridVao_ = 0, gridVbo_ = 0;
  GLuint uvLine_ = 0, uvPicture_ = 0;    // the UV view's programs
  GLuint uvGridVao_ = 0, uvGridVbo_ = 0;  // its grid lines, made each draw
  GLuint emptyVao_ = 0;
  GLsizei gridVerts_ = 0;
  RenderTarget thumbTarget_;
};

// A grid step that suits a model of this size: 1, 2 or 5 x a power of ten.
float niceGridStep(float radius);

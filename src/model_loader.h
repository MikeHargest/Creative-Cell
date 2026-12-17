#pragma once

#include <glm/glm.hpp>
#include <glm/gtc/type_precision.hpp>

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "animation.h"

// One mesh of a file (an FBX / glTF node's mesh, an OBJ object or group),
// already placed in the file's world, Y up. FBX and glTF come in meters;
// OBJ and STL as they are (they have no unit).
struct SubMesh {
  std::string name;
  std::vector<glm::vec3> positions;
  std::vector<uint32_t> indices;  // 3 per triangle
  // One normal per triangle corner (in `indices` order) when the file has
  // them; empty — buildRenderMesh works them out (auto smooth).
  std::vector<glm::vec3> cornerNormals;
  // The file's polygon edges, 2 position indices each (a quad: its 4 sides,
  // not the diagonal it was cut along). Empty: the triangles' own edges
  // (STL, glTF keep nothing else).
  std::vector<uint32_t> edges;
  // Animated files: per position, the rig's slots it follows (up to 4) and
  // how much each. Empty when the model doesn't move.
  std::vector<glm::u16vec4> skinSlots;
  std::vector<glm::vec4> skinWeights;
};

struct Model {
  std::vector<SubMesh> meshes;
  int materials = 0;
  bool metric = false;  // units are meters (FBX, glTF)
  std::shared_ptr<Rig> rig;  // its animation (loaded when asked for); null: none
  size_t triangleCount() const;
  size_t vertexCount() const;
};

// Asked now and then while a file loads (from the loading thread): true
// gives up — the load fails with kCancelled. FBX and OBJ listen; the others
// are quick.
using CancelFn = std::function<bool()>;
extern const char* const kCancelled;

// Reads an OBJ, STL, FBX, glTF or GLB file. False with a message when it
// can't be read or holds no triangles. An FBX is read from the disk as it
// is parsed (never whole in memory).
// `animation`: its animation too (FBX, glTF), in `out.rig` (the viewer
// wants it; the library's analysis doesn't).
bool loadModel(const std::string& utf8Path, Model& out, std::string& error, const CancelFn& cancel = {},
               bool animation = false);
// The same from bytes already read; `lowerExt` with the dot (".fbx").
// `sourcePath` lets a .gltf find its .bin files (empty: embedded only).
bool loadModelFromMemory(const std::string& data, const std::string& lowerExt, Model& out, std::string& error,
                         const std::filesystem::path& sourcePath = {}, const CancelFn& cancel = {},
                         bool animation = false);

// The extensions loadModel reads, lower case with the dot.
bool isModelExtension(const std::string& lowerExt);

// What the GPU draws: per-vertex position and normal, interleaved
// (6 floats), indexed; each mesh of the model a range of the indices.
struct RenderMesh {
  struct Part {
    std::string name;
    uint32_t firstIndex = 0, indexCount = 0;
    uint32_t firstEdge = 0, edgeCount = 0;  // in `edges` (2 per line)
    glm::vec3 min{0.0f}, max{0.0f};
  };
  std::vector<float> vertices;
  std::vector<uint32_t> indices;
  std::vector<uint32_t> edges;  // the wireframe: the polygons' edges, each once, as lines
  // An animated model: per vertex, 4 rig slots and their weights. Empty: still.
  std::vector<uint16_t> skinSlots;
  std::vector<float> skinWeights;
  std::vector<Part> parts;
  glm::vec3 min{0.0f}, max{0.0f};
  bool empty() const { return indices.empty(); }
};

// Splits vertices where normals differ, so hard edges stay hard. Meshes
// without normals get them from the faces: smooth across bends under
// `smoothAngleDeg`, a clean break above it.
// `withEdges` false: no wireframe (a thumbnail or the stats need none; on a
// big mesh it is a good part of the time).
RenderMesh buildRenderMesh(const Model& model, float smoothAngleDeg = 40.0f, bool withEdges = true);

// Several models laid out together, as if on a table: each stands on the
// floor (its lowest point at y = 0), left to right with a gap, in rows that
// come forward (+z) once a row is as wide as the whole is meant to be (about
// square, a little wider than deep); the whole centered on the origin. Sizes
// stay true. Each model becomes one part, named `names[i]`. `meshes` is
// emptied as it goes (their memory moves into the result).
RenderMesh layoutOnTable(std::vector<RenderMesh>& meshes, const std::vector<std::string>& names);

// What the library keeps about a file (from the loaded model).
struct ModelStats {
  int64_t triangles = 0, vertices = 0;
  int parts = 0, materials = 0;
  glm::vec3 size{0.0f};
  bool metric = false;
};
ModelStats modelStats(const Model& model, const RenderMesh& mesh);

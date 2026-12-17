// Checks of the core without a window: the loaders (files written to a
// temp folder), the render mesh, the library (a fresh database) and the
// folder scan. Prints FAIL lines; exit code 1 if any.
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>

#include "jobs.h"
#include "library.h"
#include "model_loader.h"
#include "scanner.h"
#include "util.h"

namespace {
int g_checks = 0, g_failed = 0;

void check(bool ok, const char* what) {
  ++g_checks;
  if (!ok) {
    ++g_failed;
    std::printf("FAIL: %s\n", what);
  }
}

void write(const std::filesystem::path& p, const std::string& text) {
  std::filesystem::create_directories(p.parent_path());
  std::ofstream f(p, std::ios::binary);
  f << text;
}

// A unit cube as OBJ: 8 vertices, 6 quads (12 triangles), two objects.
const char* kCubeObj = R"(# cube
mtllib cube.mtl
o Top
v -1 -1 -1
v 1 -1 -1
v 1 1 -1
v -1 1 -1
v -1 -1 1
v 1 -1 1
v 1 1 1
v -1 1 1
usemtl grey
f 1 2 3 4
f 5 8 7 6
f 1 5 6 2
o Bottom
f 2 6 7 3
f 3 7 8 4
f 5 1 4 8
)";

// One triangle as glTF with the buffer inline (base64): positions only.
std::string triangleGltf() {
  // 3 vec3 floats = 36 bytes: (0,0,0) (1,0,0) (0,1,0)
  const unsigned char bytes[36] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x80, 0x3f, 0, 0, 0, 0, 0, 0, 0, 0,
                                   0, 0, 0, 0, 0, 0, 0x80, 0x3f, 0, 0, 0, 0};
  static const char* b64 = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string enc;
  for (int i = 0; i < 36; i += 3) {
    const unsigned v = (bytes[i] << 16) | (bytes[i + 1] << 8) | bytes[i + 2];
    enc += b64[(v >> 18) & 63];
    enc += b64[(v >> 12) & 63];
    enc += b64[(v >> 6) & 63];
    enc += b64[v & 63];
  }
  return R"({"asset":{"version":"2.0"},"scene":0,"scenes":[{"nodes":[0]}],
"nodes":[{"name":"Tri","mesh":0,"translation":[0,2,0]}],
"meshes":[{"primitives":[{"attributes":{"POSITION":0}}]}],
"buffers":[{"byteLength":36,"uri":"data:application/octet-stream;base64,)" +
         enc + R"("}],
"bufferViews":[{"buffer":0,"byteLength":36}],
"accessors":[{"bufferView":0,"componentType":5126,"count":3,"type":"VEC3","min":[0,0,0],"max":[1,1,0]}]})";
}

std::string base64(const std::string& bytes) {
  static const char* b64 = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string enc;
  for (size_t i = 0; i < bytes.size(); i += 3) {
    unsigned v = static_cast<unsigned char>(bytes[i]) << 16;
    if (i + 1 < bytes.size()) v |= static_cast<unsigned char>(bytes[i + 1]) << 8;
    if (i + 2 < bytes.size()) v |= static_cast<unsigned char>(bytes[i + 2]);
    enc += b64[(v >> 18) & 63];
    enc += b64[(v >> 12) & 63];
    enc += i + 1 < bytes.size() ? b64[(v >> 6) & 63] : '=';
    enc += i + 2 < bytes.size() ? b64[v & 63] : '=';
  }
  return enc;
}

// An animated glTF: "Arm" (no mesh) slides from x 0 to x 2 over a second;
// its child "Tri" (a triangle, 2 up) rides along.
std::string animatedGltf() {
  std::string buf;
  auto put = [&](std::initializer_list<float> fs) {
    for (float f : fs) buf.append(reinterpret_cast<const char*>(&f), 4);
  };
  put({0, 0, 0, 1, 0, 0, 0, 1, 0});  // positions: 36 bytes
  put({0, 1});                       // times: 8
  put({0, 0, 0, 2, 0, 0});           // translations: 24
  return R"({"asset":{"version":"2.0"},"scene":0,"scenes":[{"nodes":[0]}],
"nodes":[{"name":"Arm","children":[1]},{"name":"Tri","mesh":0,"translation":[0,2,0]}],
"meshes":[{"primitives":[{"attributes":{"POSITION":0}}]}],
"animations":[{"name":"Slide","samplers":[{"input":1,"output":2,"interpolation":"LINEAR"}],
  "channels":[{"sampler":0,"target":{"node":0,"path":"translation"}}]}],
"buffers":[{"byteLength":68,"uri":"data:application/octet-stream;base64,)" +
         base64(buf) + R"("}],
"bufferViews":[{"buffer":0,"byteLength":36},{"buffer":0,"byteOffset":36,"byteLength":8},{"buffer":0,"byteOffset":44,"byteLength":24}],
"accessors":[{"bufferView":0,"componentType":5126,"count":3,"type":"VEC3","min":[0,0,0],"max":[1,1,0]},
  {"bufferView":1,"componentType":5126,"count":2,"type":"SCALAR","min":[0],"max":[1]},
  {"bufferView":2,"componentType":5126,"count":2,"type":"VEC3"}]})";
}

std::string binaryStl() {
  std::string s(80, '\0');
  const uint32_t n = 1;
  s.append(reinterpret_cast<const char*>(&n), 4);
  const float tri[12] = {0, 0, 1, 0, 0, 0, 2, 0, 0, 0, 3, 0};
  s.append(reinterpret_cast<const char*>(tri), 48);
  s.append(2, '\0');
  return s;
}
}  // namespace

int main() {
  const std::filesystem::path root = std::filesystem::temp_directory_path() / L"cc_selftest";
  std::error_code ec;
  std::filesystem::remove_all(root, ec);
  const std::filesystem::path models = root / L"models";
  // A folder name with Cyrillic in it: paths must survive as UTF-8.
  const std::filesystem::path sub = models / L"папка";
  write(models / L"cube.obj", kCubeObj);
  write(sub / L"tri.gltf", triangleGltf());
  write(root / L"anim" / L"anim.gltf", animatedGltf());  // (outside the scanned folder)
  write(models / L"tri.stl", binaryStl());
  write(models / L"notes.txt", "not a model");
  write(models / L".hidden" / L"skip.obj", kCubeObj);

  // --- loaders ---
  {
    Model m;
    std::string err;
    check(loadModel(pathU8(models / L"cube.obj"), m, err), "OBJ loads");
    check(m.meshes.size() == 2, "OBJ: two objects");
    check(m.triangleCount() == 12, "OBJ: 12 triangles");
    check(m.meshes.size() == 2 && m.meshes[0].name == "Top" && m.meshes[1].name == "Bottom", "OBJ: object names");
    check(m.materials == 1, "OBJ: one material");
    RenderMesh rm = buildRenderMesh(m);
    check(rm.indices.size() == 36, "render mesh: 36 indices");
    // A cube's corners split by the auto smooth: 3 normals each = 24 vertices.
    check(rm.vertices.size() / 6 == 24, "render mesh: hard edges split (24 vertices)");
    check(rm.parts.size() == 2, "render mesh: two parts");
    check(rm.min == glm::vec3(-1) && rm.max == glm::vec3(1), "render mesh: bounds");
    // The wireframe: the quads' sides only, no diagonals (each side along one axis).
    bool sidesOnly = !rm.edges.empty() && rm.edges.size() % 2 == 0;
    for (size_t k = 0; sidesOnly && k + 1 < rm.edges.size(); k += 2) {
      const float* a = &rm.vertices[rm.edges[k] * 6];
      const float* b = &rm.vertices[rm.edges[k + 1] * 6];
      int differ = 0;
      for (int c = 0; c < 3; ++c) differ += a[c] != b[c] ? 1 : 0;
      sidesOnly = differ == 1;
    }
    check(sidesOnly, "render mesh: wireframe of the quads, no diagonals");
    {
      // A triangle-only file: the triangles' edges, each once.
      Model t;
      std::string e2;
      loadModel(pathU8(models / L"tri.stl"), t, e2);
      check(buildRenderMesh(t).edges.size() == 6, "render mesh: a triangle's 3 edges");
    }
    ModelStats st = modelStats(m, rm);
    check(st.size == glm::vec3(2), "stats: size 2x2x2");
  }
  {
    Model m;
    std::string err;
    check(loadModel(pathU8(sub / L"tri.gltf"), m, err), ("glTF loads: " + err).c_str());
    check(m.triangleCount() == 1 && m.metric, "glTF: one triangle, meters");
    check(!m.meshes.empty() && m.meshes[0].name == "Tri", "glTF: node name");
    check(!m.meshes.empty() && m.meshes[0].positions[0].y == 2.0f, "glTF: node translation applied");
  }
  {
    // Animation: the clip, the rig, and the pose at a time.
    Model still, m;
    std::string err;
    check(loadModel(pathU8(root / L"anim" / L"anim.gltf"), still, err) && !still.rig, "anim: not asked for, not loaded");
    check(loadModel(pathU8(root / L"anim" / L"anim.gltf"), m, err, {}, true), ("anim: loads: " + err).c_str());
    check(m.rig && m.rig->clips.size() == 1 && m.rig->clips[0].name == "Slide", "anim: one clip, named");
    check(m.rig && std::abs(m.rig->clips[0].duration - 1.0f) < 1e-5f, "anim: a second long");
    check(m.rig && m.rig->clips[0].keyTimes.size() == 2, "anim: its two keys");
    const RenderMesh rm = buildRenderMesh(m);
    check(rm.skinSlots.size() == rm.vertices.size() / 6 * 4, "anim: every vertex has its slots");
    if (m.rig && !m.meshes.empty() && !m.meshes[0].skinSlots.empty()) {
      std::vector<glm::mat4> pal;
      const int slot = m.meshes[0].skinSlots[1].x;
      evaluateRig(*m.rig, 0, 0.0f, pal);
      const glm::vec3 rest = m.meshes[0].positions[1];  // (1,2,0)
      const glm::vec3 at0 = glm::vec3(pal[slot] * glm::vec4(rest, 1.0f));
      check(glm::length(at0 - rest) < 1e-5f, "anim: at the start, the rest pose");
      evaluateRig(*m.rig, 0, 0.5f, pal);
      const glm::vec3 half = glm::vec3(pal[slot] * glm::vec4(rest, 1.0f));
      check(glm::length(half - glm::vec3(2, 2, 0)) < 1e-5f, "anim: halfway, the child rode along its parent");
      evaluateRig(*m.rig, 0, 5.0f, pal);
      const glm::vec3 past = glm::vec3(pal[slot] * glm::vec4(rest, 1.0f));
      check(glm::length(past - glm::vec3(3, 2, 0)) < 1e-5f, "anim: past the end, the last key");
    } else {
      check(false, "anim: the mesh follows a slot");
    }
  }
  {
    // The other formats, from bytes.
    auto load = [](const std::string& data, const char* ext, Model& m) {
      std::string err;
      const bool ok = loadModelFromMemory(data, ext, m, err);
      if (!ok) std::printf("  (%s: %s)\n", ext, err.c_str());
      return ok;
    };
    const char* cubeV = "-1 -1 -1\n1 -1 -1\n1 1 -1\n-1 1 -1\n-1 -1 1\n1 -1 1\n1 1 1\n-1 1 1\n";
    const char* cubeF = "4 0 3 2 1\n4 4 5 6 7\n4 0 1 5 4\n4 1 2 6 5\n4 2 3 7 6\n4 3 0 4 7\n";
    Model m;
    check(load(std::string("ply\nformat ascii 1.0\ncomment cube\nelement vertex 8\nproperty float x\nproperty float y\n"
                           "property float z\nelement face 6\nproperty list uchar int vertex_indices\nend_header\n") +
                   cubeV + cubeF,
               ".ply", m) &&
              m.triangleCount() == 12 && m.meshes[0].edges.size() == 48,
          "PLY (ASCII): a cube of quads");
    {
      std::string b = "ply\r\nformat binary_little_endian 1.0\r\nelement vertex 3\r\nproperty float x\r\nproperty float y\r\n"
                      "property float z\r\nproperty uchar red\r\nelement face 1\r\nproperty list uchar uint vertex_indices\r\nend_header\n";
      const float v[9] = {0, 0, 0, 1, 0, 0, 0, 1, 0};
      for (int i = 0; i < 3; ++i) {
        b.append(reinterpret_cast<const char*>(v + i * 3), 12);
        b += '\x7f';
      }
      b += '\x03';
      for (uint32_t i : {0u, 1u, 2u}) b.append(reinterpret_cast<const char*>(&i), 4);
      Model t;
      check(load(b, ".ply", t) && t.triangleCount() == 1 && t.meshes[0].positions[1] == glm::vec3(1, 0, 0),
            "PLY (binary): a triangle, past a color");
    }
    Model off;
    check(load(std::string("OFF\n# a cube\n8 6 12\n") + cubeV + cubeF, ".off", off) && off.triangleCount() == 12,
          "OFF: a cube of quads");
    {
      // 3DS: a quad as two triangles; the diagonal's flag off.
      auto chunk = [](uint16_t id, const std::string& body) {
        std::string c(6, '\0');
        const uint32_t len = static_cast<uint32_t>(6 + body.size());
        std::memcpy(c.data(), &id, 2);
        std::memcpy(c.data() + 2, &len, 4);
        return c + body;
      };
      std::string verts(2, '\0');
      verts[0] = 4;
      const float q[12] = {0, 0, 0, 1, 0, 0, 1, 1, 0, 0, 1, 0};
      verts.append(reinterpret_cast<const char*>(q), sizeof q);
      std::string faces(2, '\0');
      faces[0] = 2;
      const uint16_t f[8] = {0, 1, 2, 6, 0, 2, 3, 3};
      faces.append(reinterpret_cast<const char*>(f), sizeof f);
      const std::string file =
          chunk(0x4D4D, chunk(0x3D3D, chunk(0x4000, std::string("Quad", 5) + chunk(0x4100, chunk(0x4110, verts) +
                                                                                             chunk(0x4120, faces)))));
      Model t;
      check(load(file, ".3ds", t) && t.triangleCount() == 2 && t.meshes[0].name == "Quad" &&
                t.meshes[0].edges.size() == 8,
            "3DS: a named quad, its 4 sides");
    }
    {
      // 3MF: a stored zip; a triangle placed through a component and the build.
      const std::string model =
          "<?xml version=\"1.0\"?><model unit=\"millimeter\" xmlns=\"http://schemas.microsoft.com/3dmanufacturing/core/2015/02\">"
          "<resources><object id=\"1\" name=\"Tri &amp; co\" type=\"model\"><mesh><vertices><vertex x=\"0\" y=\"0\" z=\"0\"/>"
          "<vertex x=\"1\" y=\"0\" z=\"0\"/><vertex x=\"0\" y=\"1\" z=\"0\"/></vertices><triangles>"
          "<triangle v1=\"0\" v2=\"1\" v3=\"2\"/></triangles></mesh></object>"
          "<object id=\"2\"><components><component objectid=\"1\" transform=\"1 0 0 0 1 0 0 0 1 10 0 0\"/></components></object>"
          "</resources><build><item objectid=\"2\" transform=\"1 0 0 0 1 0 0 0 1 0 0 5\"/></build></model>";
      const std::string name = "3D/3dmodel.model";
      auto u16 = [](uint16_t v) { return std::string(reinterpret_cast<const char*>(&v), 2); };
      auto u32 = [](uint32_t v) { return std::string(reinterpret_cast<const char*>(&v), 4); };
      const uint32_t size = static_cast<uint32_t>(model.size());
      std::string zip = u32(0x04034b50) + u16(10) + u16(0) + u16(0) + u16(0) + u16(0) + u32(0) + u32(size) + u32(size) +
                        u16(static_cast<uint16_t>(name.size())) + u16(0) + name + model;
      const uint32_t cd = static_cast<uint32_t>(zip.size());
      zip += u32(0x02014b50) + u16(20) + u16(10) + u16(0) + u16(0) + u16(0) + u16(0) + u32(0) + u32(size) + u32(size) +
             u16(static_cast<uint16_t>(name.size())) + u16(0) + u16(0) + u16(0) + u16(0) + u32(0) + u32(0) + name;
      const uint32_t cdSize = static_cast<uint32_t>(zip.size()) - cd;
      zip += u32(0x06054b50) + u16(0) + u16(0) + u16(1) + u16(1) + u32(cdSize) + u32(cd) + u16(0);
      Model t;
      check(load(zip, ".3mf", t) && t.triangleCount() == 1 && t.meshes[0].name == "Tri & co" &&
                t.meshes[0].positions[1] == glm::vec3(11, 0, 5),
            "3MF: a component in the build, placed");
    }
    {
      Model t;
      check(load("<?xml version=\"1.0\"?><amf unit=\"millimeter\"><object id=\"0\"><metadata type=\"name\">Wedge</metadata>"
                 "<mesh><vertices><vertex><coordinates><x>0</x><y>0</y><z>0</z></coordinates></vertex>"
                 "<vertex><coordinates><x>2</x><y>0</y><z>0</z></coordinates></vertex>"
                 "<vertex><coordinates><x>0</x><y>3</y><z>0</z></coordinates></vertex></vertices>"
                 "<volume><triangle><v1>0</v1><v2>1</v2><v3>2</v3></triangle></volume></mesh></object></amf>",
                 ".amf", t) &&
                t.triangleCount() == 1 && t.meshes[0].name == "Wedge" && t.meshes[0].positions[2] == glm::vec3(0, 3, 0),
            "AMF: a named triangle");
    }
    {
      // COLLADA: centimeters, Z up; a quad raised 100 cm by its node.
      Model t;
      const bool ok = load(
          "<?xml version=\"1.0\"?><COLLADA xmlns=\"http://www.collada.org/2005/11/COLLADASchema\" version=\"1.4.1\">"
          "<asset><unit meter=\"0.01\" name=\"centimeter\"/><up_axis>Z_UP</up_axis></asset>"
          "<library_geometries><geometry id=\"g\" name=\"Plane\"><mesh>"
          "<source id=\"pos\"><float_array id=\"pa\" count=\"12\">0 0 0 100 0 0 100 100 0 0 100 0</float_array>"
          "<technique_common><accessor source=\"#pa\" count=\"4\" stride=\"3\"/></technique_common></source>"
          "<vertices id=\"v\"><input semantic=\"POSITION\" source=\"#pos\"/></vertices>"
          "<polylist count=\"1\"><input semantic=\"VERTEX\" source=\"#v\" offset=\"0\"/><input semantic=\"NORMAL\" source=\"#n\" offset=\"1\"/>"
          "<vcount>4</vcount><p>0 0 1 0 2 0 3 0</p></polylist></mesh></geometry></library_geometries>"
          "<library_visual_scenes><visual_scene id=\"s\"><node id=\"n\" name=\"Floor\"><translate>0 0 100</translate>"
          "<instance_geometry url=\"#g\"/></node></visual_scene></library_visual_scenes>"
          "<scene><instance_visual_scene url=\"#s\"/></scene></COLLADA>",
          ".dae", t);
      check(ok && t.triangleCount() == 2 && t.meshes[0].name == "Floor" && t.meshes[0].edges.size() == 8 && t.metric,
            "COLLADA: a named quad, meters");
      check(ok && glm::length(t.meshes[0].positions[2] - glm::vec3(1, 1, -1)) < 1e-5f,
            "COLLADA: centimeters and Z up turned into meters, Y up");
    }
    check(isModelExtension(".3mf") && isModelExtension(".ply") && isModelExtension(".dae"), "new formats are models");
    {
      // STEP: a cylinder (r 1 mm, h 2 mm) with a seam, two caps.
      const std::string step =
          "ISO-10303-21;\nHEADER;\nFILE_DESCRIPTION((''),'2;1');\nFILE_NAME('cyl','',(''),(''),'','','');\n"
          "FILE_SCHEMA(('AUTOMOTIVE_DESIGN'));\nENDSEC;\nDATA;\n"
          "#1=CARTESIAN_POINT('',(0.,0.,0.));\n#2=DIRECTION('',(0.,0.,1.));\n#3=DIRECTION('',(1.,0.,0.));\n"
          "#4=AXIS2_PLACEMENT_3D('',#1,#2,#3);\n#5=CARTESIAN_POINT('',(0.,0.,2.));\n#6=AXIS2_PLACEMENT_3D('',#5,#2,#3);\n"
          "#10=CARTESIAN_POINT('',(1.,0.,0.));\n#11=CARTESIAN_POINT('',(1.,0.,2.));\n"
          "#12=VERTEX_POINT('',#10);\n#13=VERTEX_POINT('',#11);\n"
          "#20=CIRCLE('',#4,1.);\n#21=CIRCLE('',#6,1.);\n#22=VECTOR('',#2,1.);\n#23=LINE('',#10,#22);\n"
          "#30=EDGE_CURVE('',#12,#12,#20,.T.);\n#31=EDGE_CURVE('',#13,#13,#21,.T.);\n#32=EDGE_CURVE('',#12,#13,#23,.T.);\n"
          "#40=CYLINDRICAL_SURFACE('',#4,1.);\n#41=PLANE('',#4);\n#42=PLANE('',#6);\n"
          "#50=ORIENTED_EDGE('',*,*,#30,.T.);\n#51=ORIENTED_EDGE('',*,*,#32,.T.);\n#52=ORIENTED_EDGE('',*,*,#31,.F.);\n"
          "#53=ORIENTED_EDGE('',*,*,#32,.F.);\n#54=EDGE_LOOP('',(#50,#51,#52,#53));\n#55=FACE_OUTER_BOUND('',#54,.T.);\n"
          "#56=ADVANCED_FACE('',(#55),#40,.T.);\n"
          "#60=ORIENTED_EDGE('',*,*,#30,.F.);\n#61=EDGE_LOOP('',(#60));\n#62=FACE_OUTER_BOUND('',#61,.T.);\n"
          "#63=ADVANCED_FACE('',(#62),#41,.F.);\n"
          "#64=ORIENTED_EDGE('',*,*,#31,.T.);\n#65=EDGE_LOOP('',(#64));\n#66=FACE_OUTER_BOUND('',#65,.T.);\n"
          "#67=ADVANCED_FACE('',(#66),#42,.T.);\n"
          "#70=CLOSED_SHELL('',(#56,#63,#67));\n#71=MANIFOLD_SOLID_BREP('Cyl',#70);\n"
          "#80=( LENGTH_UNIT() NAMED_UNIT(*) SI_UNIT(.MILLI.,.METRE.) );\n"
          "#81=( NAMED_UNIT(*) PLANE_ANGLE_UNIT() SI_UNIT($,.RADIAN.) );\n"
          "#82=( GEOMETRIC_REPRESENTATION_CONTEXT(3) GLOBAL_UNIT_ASSIGNED_CONTEXT((#80,#81)) REPRESENTATION_CONTEXT('','') );\n"
          "#83=ADVANCED_BREP_SHAPE_REPRESENTATION('',(#71,#4),#82);\n"
          "ENDSEC;\nEND-ISO-10303-21;\n";
      Model t;
      const bool ok = load(step, ".step", t);
      check(ok && t.metric && t.meshes.size() == 1 && t.meshes[0].name == "Cyl", "STEP: a named solid, meters");
      if (ok && !t.meshes.empty()) {
        const SubMesh& c = t.meshes[0];
        glm::vec3 lo(1e9f), hi(-1e9f);
        for (uint32_t i : c.indices) lo = glm::min(lo, c.positions[i]), hi = glm::max(hi, c.positions[i]);
        check(glm::length(lo - glm::vec3(-0.001f, 0.0f, -0.001f)) < 1e-6f && glm::length(hi - glm::vec3(0.001f, 0.002f, 0.001f)) < 1e-6f,
              "STEP: millimeters to meters, Z up to Y up");
        // Closed: every side of every triangle has one neighbor across it.
        std::map<std::pair<uint32_t, uint32_t>, int> sides;
        double volume = 0.0;
        for (size_t k = 0; k + 2 < c.indices.size(); k += 3) {
          for (int e = 0; e < 3; ++e) {
            const uint32_t a = c.indices[k + e], b = c.indices[k + (e + 1) % 3];
            ++sides[{std::min(a, b), std::max(a, b)}];
          }
          const glm::dvec3 p0(c.positions[c.indices[k]]), p1(c.positions[c.indices[k + 1]]), p2(c.positions[c.indices[k + 2]]);
          volume += glm::dot(p0, glm::cross(p1, p2)) / 6.0;
        }
        bool closed = true;
        for (const auto& [s, n] : sides) closed = closed && n == 2;
        check(closed, "STEP: the faces meet without cracks");
        const double want = 3.14159265 * 1e-6 * 2e-3;
        check(volume > 0.97 * want && volume < 1.0001 * want, "STEP: faces outward, the volume of the cylinder");
        check(!c.edges.empty() && c.cornerNormals.size() == c.indices.size(), "STEP: its edges and normals");
      }
    }
  }
  {
    Model m;
    std::string err;
    check(loadModel(pathU8(models / L"tri.stl"), m, err), "STL loads");
    check(m.triangleCount() == 1 && m.vertexCount() == 3, "STL: one triangle");
  }
  {
    Model m;
    std::string err;
    check(!loadModel(pathU8(models / L"notes.txt"), m, err), "a text file isn't a model");
  }

  // --- scan ---
  const std::vector<FileEntry> files = scanFolder(pathU8(models));
  check(files.size() == 3, "scan: three models, .txt and .hidden skipped");

  // --- library ---
  {
    Library lib;
    std::string err;
    check(lib.open(root / L"lib.db", err), "library opens");
    const int64_t f = lib.addFolder(pathU8(models));
    check(f > 0, "folder added");
    check(lib.addFolder(pathU8(sub)) == f, "a subfolder of a watched one is that one");
    Library::SyncResult r = lib.syncFolder(f, files);
    check(r.added == 3 && lib.assets().size() == 3, "sync: three added");
    r = lib.syncFolder(f, files);
    check(r.added == 0 && r.changed == 0 && r.missing == 0, "sync again: nothing new");
    std::vector<FileEntry> fewer(files.begin(), files.end() - 1);
    r = lib.syncFolder(f, fewer);
    check(r.missing == 1, "sync: a gone file is missing");
    r = lib.syncFolder(f, files);
    int missing = 0;
    for (const Asset& a : lib.assets()) missing += a.missing;
    check(missing == 0, "sync: found again");
    const int64_t id = lib.assets()[0].id;
    check(lib.assets()[0].needsAnalysis(), "new asset needs analysis");
    ModelStats st;
    st.triangles = 12;
    lib.setAnalysis(id, st, lib.assets()[0].mtime);
    check(!lib.find(id)->needsAnalysis() && lib.find(id)->triangles == 12, "analysis stored");
    const int64_t c = lib.createCollection("Props");
    lib.addToCollection(c, {id});
    check(lib.inCollection(c, id) && lib.collectionSize(c) == 1, "collection membership");
    lib.setHidden({id}, true);
    check(lib.collectionSize(c) == 0, "hidden asset not counted");
    lib.setHidden({id}, false);
    lib.setSetting("ui.tile", "200");
    lib.close();

    Library again;
    check(again.open(root / L"lib.db", err), "library reopens");
    check(again.assets().size() == 3, "assets persisted");
    check(again.find(id) && again.find(id)->triangles == 12, "analysis persisted");
    check(again.inCollection(c, id), "collection persisted");
    check(again.settingInt("ui.tile", 0) == 200, "setting persisted");
    bool cyrillic = false;
    for (const Asset& a : again.assets()) cyrillic |= a.path.find("\xD0\xBF\xD0\xB0\xD0\xBF\xD0\xBA\xD0\xB0") != std::string::npos;
    check(cyrillic, "UTF-8 path kept");
    again.removeFolder(f);
    check(again.assets().empty() && again.folders().empty(), "folder removed with its assets");
  }

  // --- excluded folders ---
  {
    Library lib;
    std::string err;
    check(lib.open(root / L"excl.db", err), "exclude: library opens");
    const int64_t f = lib.addFolder(pathU8(models));
    lib.syncFolder(f, files);
    const size_t before = lib.assets().size();
    const int gone = lib.excludeFolder(pathU8(sub));
    check(gone >= 1 && lib.assets().size() == before - gone, "exclude: its models leave the library");
    check(lib.isExcluded(pathU8(sub / L"x.obj")) && !lib.isExcluded(pathU8(models / L"x.obj")), "exclude: inside it, not beside it");
    lib.syncFolder(f, files);
    check(lib.assets().size() == before - gone, "exclude: a scan doesn't bring them back");
    const std::vector<std::string> skip = lib.excludedFolders();
    check(scanFolder(pathU8(models), nullptr, &skip).size() == files.size() - gone, "exclude: the scanner skips it");
    lib.close();
    Library again;
    check(again.open(root / L"excl.db", err) && again.excludedFolders().size() == 1, "exclude: persisted");
    again.includeFolder(again.excludedFolders()[0]);
    again.syncFolder(f, files);
    check(again.assets().size() == before, "exclude: included again, they're back");
  }

  // --- sets and collections outlive their models leaving the library ---
  {
    Library lib;
    std::string err;
    check(lib.open(root / L"keep.db", err), "keep: library opens");
    int64_t f = lib.addFolder(pathU8(models));
    lib.syncFolder(f, files);
    const std::string path = lib.assets()[0].path;
    const int64_t s = lib.createSet("Parts");
    const int64_t c = lib.createCollection("Shelf");
    lib.addToSet(s, {lib.assets()[0].id});
    lib.addToCollection(c, {lib.assets()[0].id});
    lib.removeFolder(f);
    check(lib.setSize(s) == 0 && lib.collectionSize(c) == 0, "keep: folder gone, set and collection empty");
    check(lib.setItemsGone(s).size() == 1 && lib.setItemsGone(s)[0].path == path, "keep: the set kept its file");
    lib.close();
    Library again;
    check(again.open(root / L"keep.db", err), "keep: library reopens");
    f = again.addFolder(pathU8(models));
    again.syncFolder(f, files);
    const Asset* back = again.findByPath(path);
    check(back && again.inSet(s, back->id) && again.inCollection(c, back->id),
          "keep: folder added again, its model back in the set and the collection");
    check(again.setItemsGone(s).empty(), "keep: nothing gone once it's back");
    // Hidden and shown again: the same.
    again.excludeFolder(pathU8(models));
    check(again.setSize(s) == 0, "keep: hidden, out of the set");
    again.includeFolder(again.excludedFolders()[0]);
    again.syncFolder(f, files);
    back = again.findByPath(path);
    check(back && again.inSet(s, back->id), "keep: shown again, back in the set");
  }

  // --- a set laid out on a table ---
  {
    Model cube;
    std::string err;
    loadModel(pathU8(models / L"cube.obj"), cube, err);  // (-1..1)
    std::vector<RenderMesh> ms;
    for (int i = 0; i < 7; ++i) ms.push_back(buildRenderMesh(cube));
    const size_t oneIdx = ms[0].indices.size();
    const RenderMesh t = layoutOnTable(ms, {"a", "b", "c", "d", "e", "f", "g"});
    check(t.parts.size() == 7 && t.parts[0].name == "a", "table: one part per model, named");
    check(t.indices.size() == oneIdx * 7, "table: every model's triangles");
    check(std::abs(t.min.y) < 1e-5f, "table: models stand on the floor");
    bool apart = true;
    for (size_t i = 0; i < t.parts.size(); ++i) {
      for (size_t j = i + 1; j < t.parts.size(); ++j) {
        const RenderMesh::Part &p = t.parts[i], &q = t.parts[j];
        const bool overlap = p.min.x < q.max.x - 1e-4f && q.min.x < p.max.x - 1e-4f && p.min.z < q.max.z - 1e-4f &&
                             q.min.z < p.max.z - 1e-4f;
        apart &= !overlap;
      }
    }
    check(apart, "table: no two models overlap");
    check(t.parts[1].min.x > t.parts[0].min.x && std::abs(t.parts[1].min.z - t.parts[0].min.z) < 1e-4f,
          "table: left to right in a row");
    check(t.max.z - t.min.z > 2.0f + 1e-3f, "table: seven cubes take more than one row");
    check(std::abs((t.min.x + t.max.x) * 0.5f) < 1e-3f && std::abs((t.min.z + t.max.z) * 0.5f) < 1e-3f,
          "table: centered on the origin");
    check(ms.empty(), "table: the inputs are used up");
  }

  // --- sets ---
  {
    Library lib;
    std::string err;
    check(lib.open(root / L"sets.db", err), "sets: library opens");
    const int64_t f = lib.addFolder(pathU8(models));
    lib.syncFolder(f, files);
    const int64_t a = lib.findByPath(files[0].path)->id, b = lib.findByPath(files[1].path)->id;
    const int64_t bolts = lib.createSet("Bolts");
    lib.addToSet(bolts, {a, b});
    check(lib.setSize(bolts) == 2 && lib.inSet(bolts, a) && lib.inSet(bolts, b), "sets: two models in a set");
    check(lib.setsOf(a).size() == 1 && lib.setsOf(a)[0] == bolts, "sets: a model knows its sets");
    const int64_t hs = lib.createCollection("Hard surface");
    lib.addSetToCollection(hs, bolts);
    check(lib.setInCollection(hs, bolts) && lib.setsInCollection(hs).size() == 1, "sets: a set in a collection");
    check(lib.collectionSize(hs) == 1, "sets: a set counts as one item of its collection");
    lib.setHidden({b}, true);
    check(lib.setSize(bolts) == 1, "sets: a removed model isn't counted");
    lib.setHidden({b}, false);
    lib.renameSet(bolts, "M6 bolts");
    lib.close();
    Library again;
    check(again.open(root / L"sets.db", err), "sets: library reopens");
    check(again.findSet(bolts) && again.findSet(bolts)->name == "M6 bolts", "sets: name persisted");
    check(again.setSize(bolts) == 2 && again.setInCollection(hs, bolts), "sets: members and collection persisted");
    again.forget({a});
    check(again.setSize(bolts) == 1, "sets: a forgotten model leaves its sets");
    // A set always lives in a collection.
    check(!again.removeSetFromCollection(hs, bolts) && again.setInCollection(hs, bolts),
          "sets: a set can't leave its last collection");
    const int64_t shelf = again.createCollection("Shelf");
    again.addSetToCollection(shelf, bolts);
    check(again.removeSetFromCollection(hs, bolts) && !again.setInCollection(hs, bolts),
          "sets: it can leave one when it's in another");
    again.addSetToCollection(hs, bolts);
    again.deleteCollection(hs);
    check(again.findSet(bolts) != nullptr, "sets: deleting a collection keeps its sets that are elsewhere too");
    const int64_t loose = again.createSet("Loose");
    check(again.adoptLooseSets("Sets") == 1 && again.collectionCountOfSet(loose) == 1,
          "sets: a set in no collection is put in one");
    again.deleteCollection(shelf);
    check(!again.findSet(bolts) && again.find(b) != nullptr,
          "sets: a collection deleted takes the sets only it had (models stay)");
    check(again.findSet(loose) != nullptr, "sets: sets in other collections stay");
    again.deleteSet(loose);
    check(!again.findSet(loose), "sets: deleting a set");
  }

  // --- a missing file found again (relink) ---
  {
    Library lib;
    std::string err;
    check(lib.open(root / L"relink.db", err), "relink: library opens");
    const int64_t f = lib.addFolder(pathU8(models));
    lib.syncFolder(f, files);
    const int64_t c = lib.createCollection("Kept");
    // The entry follows the file: a path the library doesn't know.
    const int64_t a = lib.findByPath(files[0].path)->id;
    lib.addToCollection(c, {a});
    lib.setMissing(a, true);
    const std::string moved = pathU8(root / L"moved" / u8(files[0].path).filename());
    FileEntry fe = files[0];
    fe.path = moved;
    check(lib.relink(a, fe) == a, "relink: the same entry");
    check(lib.find(a) && !lib.find(a)->missing && lib.find(a)->path == normalizePath(moved), "relink: new path, not missing");
    check(lib.findByPath(normalizePath(moved)) && lib.findByPath(normalizePath(moved))->id == a, "relink: found by its new path");
    check(!lib.findByPath(files[0].path), "relink: the old path is gone");
    check(lib.inCollection(c, a), "relink: collections kept");
    // The file is in the library already (a scan found it at its new place): one entry.
    const int64_t b = lib.findByPath(files[1].path)->id;
    lib.addToCollection(c, {b});
    lib.setMissing(b, true);
    FileEntry copy = files[1];
    copy.path = pathU8(root / L"moved2" / u8(files[1].path).filename());
    const int64_t found = lib.addFile(copy);
    const size_t before = lib.assets().size();
    check(lib.relink(b, copy) == found, "relink to a known file: that entry");
    check(!lib.find(b) && lib.assets().size() == before - 1, "relink to a known file: the old entry goes");
    check(lib.inCollection(c, found), "relink to a known file: collections move over");
    lib.close();
    Library again;
    check(again.open(root / L"relink.db", err), "relink: library reopens");
    check(again.find(a) && again.find(a)->path == normalizePath(moved), "relink: new path persisted");
    check(!again.find(b) && again.inCollection(c, found), "relink: merge persisted");
  }

  // --- jobs ---
  {
    Jobs jobs(2);
    std::atomic<int> sum{0};
    for (int i = 1; i <= 100; ++i) jobs.run([&sum, i] { sum += i; });
    while (jobs.busy() > 0) std::this_thread::yield();
    check(sum == 5050, "jobs run");
    int onMain = 0;
    jobs.run([&jobs, &onMain] { jobs.post([&onMain] { onMain = 1; }); });
    while (jobs.busy() > 0) std::this_thread::yield();
    jobs.drainMain(100.0);
    check(onMain == 1, "post reaches the main thread");
  }

  // --- file fingerprints: from the path (the app) = from the bytes (Explorer's handler) ---
  {
    auto fromBytes = [](const std::string& d) {
      const size_t n = std::min(d.size(), kFingerprintSpan);
      return contentFingerprint(d.size(), d.data(), n, d.data() + d.size() - n, n);
    };
    std::string small = "solid tiny\nendsolid\n";
    std::string big(3 * kFingerprintSpan + 123, '\0');
    for (size_t i = 0; i < big.size(); ++i) big[i] = static_cast<char>((i * 2654435761u) >> 13);
    write(root / L"fp" / L"small.stl", small);
    write(root / L"fp" / L"big.bin", big);
    const uint64_t fs = fileFingerprint(root / L"fp" / L"small.stl"), fb = fileFingerprint(root / L"fp" / L"big.bin");
    check(fs != 0 && fs == fromBytes(small), "fingerprint: a small file, path = bytes");
    check(fb != 0 && fb == fromBytes(big), "fingerprint: a big file, path = bytes");
    std::string changed = big;
    changed[changed.size() - 5] ^= 1;  // (in its last bytes)
    check(fromBytes(changed) != fb, "fingerprint: a change at the end tells");
    check(fileFingerprint(root / L"fp" / L"none") == 0, "fingerprint: no file, 0");
    check(thumbRefFile(L"D:/x", 0xabcull).filename() == L"0000000000000abc", "fingerprint: ref name");
  }

  std::filesystem::remove_all(root, ec);
  std::printf("%d checks, %d failed\n", g_checks, g_failed);
  return g_failed ? 1 : 0;
}

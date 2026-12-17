#include "model_loader.h"

#include <algorithm>
#include <cfloat>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <new>
#include <unordered_map>

#include <windows.h>

#include <glm/gtc/type_ptr.hpp>

#include "formats.h"
#include "ufbx/ufbx.h"

#define CGLTF_IMPLEMENTATION
#include "cgltf/cgltf.h"

namespace {
bool readFile(const std::filesystem::path& path, std::string& data) {
  std::ifstream f(path, std::ios::binary);
  if (!f) return false;
  f.seekg(0, std::ios::end);
  const std::streamoff size = f.tellg();
  if (size < 0) return false;
  data.resize(static_cast<size_t>(size));
  f.seekg(0);
  return static_cast<bool>(f.read(data.data(), size)) || size == 0;
}

std::string lowerExt(const std::filesystem::path& p) {
  std::string ext = p.extension().u8string();
  std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return ext;
}

bool isSpace(char c) { return c == ' ' || c == '\t' || c == '\r'; }

// The number at `q` (spaces skipped), `q` moved past it; 0 when there is
// none (the word is skipped). from_chars: several times strtof's speed, and
// no locale.
float parseFloat(const char*& q, const char* end) {
  while (q < end && (isSpace(*q) || *q == '\n')) ++q;
  if (q < end && *q == '+') ++q;
  float v = 0.0f;
  const std::from_chars_result r = std::from_chars(q, end, v);
  if (r.ec == std::errc::invalid_argument) {
    while (q < end && !isSpace(*q) && *q != '\n') ++q;
    return 0.0f;
  }
  q = r.ptr;
  return r.ec == std::errc() ? v : 0.0f;  // (out of range: a denormal, near enough 0)
}

long parseLong(const char*& q, const char* end, bool& ok) {
  if (q < end && *q == '+') ++q;
  long v = 0;
  const std::from_chars_result r = std::from_chars(q, end, v);
  ok = r.ec == std::errc();
  if (r.ptr != q) q = r.ptr;
  return v;
}

// --- OBJ: one mesh per "o" / "g"; normals kept when every face has them ---
bool loadObj(const std::string& s, Model& out, const CancelFn& cancel) {
  std::vector<glm::vec3> pos, nrm;
  std::unordered_map<std::string, int> materials;
  std::vector<long> face, faceN;
  // Each mesh indexes the file's positions (compacted per mesh at the end).
  struct Raw {
    std::string name;
    std::vector<uint32_t> idx;
    std::vector<int32_t> nidx;  // per corner, -1 when the face has none
    std::vector<uint32_t> edges;  // the faces' sides (file position indices), 2 each
  };
  std::vector<Raw> raws;
  auto begin = [&](std::string name) {
    if (!raws.empty() && raws.back().idx.empty()) {
      if (!name.empty()) raws.back().name = std::move(name);
      return;
    }
    raws.push_back({std::move(name), {}, {}, {}});
  };
  const char* p = s.c_str();
  const char* end = p + s.size();
  uint32_t lines = 0;
  while (p < end) {
    if ((++lines & 0xFFFF) == 0 && cancel && cancel()) return false;
    const char* lineEnd = static_cast<const char*>(std::memchr(p, '\n', end - p));
    if (!lineEnd) lineEnd = end;
    while (p < lineEnd && isSpace(*p)) ++p;
    const ptrdiff_t len = lineEnd - p;
    if (len > 2 && p[0] == 'v' && isSpace(p[1])) {
      const char* q = p + 2;
      float v[3];
      for (float& x : v) x = parseFloat(q, lineEnd);
      pos.emplace_back(v[0], v[1], v[2]);
    } else if (len > 3 && p[0] == 'v' && p[1] == 'n' && isSpace(p[2])) {
      const char* q = p + 3;
      float v[3];
      for (float& x : v) x = parseFloat(q, lineEnd);
      nrm.emplace_back(v[0], v[1], v[2]);
    } else if (len > 2 && (p[0] == 'o' || p[0] == 'g') && isSpace(p[1])) {
      const char* q = p + 2;
      const char* e = lineEnd;
      while (e > q && isSpace(e[-1])) --e;
      begin(std::string(q, e));
    } else if (len > 7 && std::strncmp(p, "usemtl", 6) == 0 && isSpace(p[6])) {
      const char* q = p + 7;
      const char* e = lineEnd;
      while (e > q && isSpace(e[-1])) --e;
      materials.emplace(std::string(q, e), 0);
    } else if (len > 2 && p[0] == 'f' && isSpace(p[1])) {
      // "f 1 2 3", "f 1/1 2/2", "f 1//1", "f 1/1/1", "f -3 -2 -1".
      face.clear();
      faceN.clear();
      const char* q = p + 2;
      while (q < lineEnd) {
        while (q < lineEnd && isSpace(*q)) ++q;
        if (q >= lineEnd) break;
        bool ok = false;
        const long idx = parseLong(q, lineEnd, ok);
        if (!ok) break;
        face.push_back(idx < 0 ? static_cast<long>(pos.size()) + idx : idx - 1);
        long n = -1;
        if (q < lineEnd && *q == '/') {
          ++q;
          if (q < lineEnd && *q != '/') parseLong(q, lineEnd, ok);  // texture coordinate: not needed
          if (q < lineEnd && *q == '/') {
            ++q;
            const long ni = parseLong(q, lineEnd, ok);
            if (ok) n = ni < 0 ? static_cast<long>(nrm.size()) + ni : ni - 1;
          }
        }
        faceN.push_back(n);
        while (q < lineEnd && !isSpace(*q)) ++q;
      }
      if (raws.empty()) begin("");
      Raw& r = raws.back();
      const long np = static_cast<long>(pos.size()), nn = static_cast<long>(nrm.size());
      // Its sides, as the file has them (the fan below cuts it into triangles).
      if (face.size() >= 3) {
        for (size_t k = 0; k < face.size(); ++k) {
          const long a = face[k], b = face[(k + 1) % face.size()];
          if (a >= 0 && a < np && b >= 0 && b < np && a != b) {
            r.edges.push_back(static_cast<uint32_t>(a));
            r.edges.push_back(static_cast<uint32_t>(b));
          }
        }
      }
      for (size_t k = 2; k < face.size(); ++k) {
        const size_t c[3] = {0, k - 1, k};
        bool ok = true;
        for (size_t i : c) ok &= face[i] >= 0 && face[i] < np;
        if (!ok) continue;  // forward references are rare; dropped
        for (size_t i : c) {
          r.idx.push_back(static_cast<uint32_t>(face[i]));
          r.nidx.push_back(faceN[i] >= 0 && faceN[i] < nn ? static_cast<int32_t>(faceN[i]) : -1);
        }
      }
    }
    p = lineEnd + 1;
  }
  out.materials = static_cast<int>(materials.size());
  // Positions compacted per mesh: each mesh holds only what it uses.
  std::vector<uint32_t> remap(pos.size(), UINT32_MAX);
  for (Raw& r : raws) {
    if (r.idx.empty()) continue;
    SubMesh m;
    m.name = r.name;
    std::vector<uint32_t> used;
    for (uint32_t& i : r.idx) {
      if (remap[i] == UINT32_MAX) {
        remap[i] = static_cast<uint32_t>(m.positions.size());
        m.positions.push_back(pos[i]);
        used.push_back(i);
      }
      m.indices.push_back(remap[i]);
    }
    // (a side's ends are corners of its face's triangles, so remapped; a
    // face dropped for a bad index can leave one out: skipped)
    m.edges.reserve(r.edges.size());
    for (size_t k = 0; k + 1 < r.edges.size(); k += 2) {
      const uint32_t a = remap[r.edges[k]], b = remap[r.edges[k + 1]];
      if (a != UINT32_MAX && b != UINT32_MAX) m.edges.push_back(a), m.edges.push_back(b);
    }
    for (uint32_t i : used) remap[i] = UINT32_MAX;
    const bool allNormals = std::all_of(r.nidx.begin(), r.nidx.end(), [](int32_t n) { return n >= 0; });
    if (allNormals) {
      m.cornerNormals.reserve(r.nidx.size());
      for (int32_t n : r.nidx) m.cornerNormals.push_back(nrm[n]);
    }
    out.meshes.push_back(std::move(m));
  }
  return true;
}

// --- STL: one mesh, positions welded where they are equal ---
bool loadStl(const std::string& s, Model& out, const CancelFn& cancel) {
  SubMesh m;
  std::vector<glm::vec3> corners;
  uint32_t count = 0;
  if (s.size() >= 84) std::memcpy(&count, s.data() + 80, 4);
  const bool binary = s.size() >= 84 && 84 + static_cast<uint64_t>(count) * 50 == s.size();
  if (binary) {
    corners.reserve(static_cast<size_t>(count) * 3);
    for (uint32_t t = 0; t < count; ++t) {
      if ((t & 0xFFFFF) == 0 && cancel && cancel()) return false;
      const char* rec = s.data() + 84 + static_cast<size_t>(t) * 50 + 12;  // past the normal
      for (int k = 0; k < 3; ++k) {
        float v[3];
        std::memcpy(v, rec + k * 12, 12);
        corners.emplace_back(v[0], v[1], v[2]);
      }
    }
  } else {
    // ASCII: every "vertex x y z", three to a facet.
    const char* p = s.c_str();
    const char* end = p + s.size();
    size_t seen = 0;
    while ((p = std::strstr(p, "vertex")) != nullptr) {
      if ((++seen & 0xFFFFF) == 0 && cancel && cancel()) return false;
      const char* q = p + 6;
      float v[3];
      for (float& x : v) x = parseFloat(q, end);
      corners.emplace_back(v[0], v[1], v[2]);
      p = q;
    }
    corners.resize(corners.size() / 3 * 3);
  }
  // Welded by their bits in a flat table (open addressing: slots hold a
  // position's number) — a node-per-entry map was most of a big file's time.
  // Positions come out in the order they're first seen, as before.
  auto hash = [](const glm::vec3& v) {
    uint32_t b[3];
    std::memcpy(b, &v, 12);
    uint64_t h = (uint64_t(b[0]) * 0x9E3779B97F4A7C15ull) ^ (uint64_t(b[1]) * 0xC2B2AE3D27D4EB4Full) ^
                 (uint64_t(b[2]) * 0x165667B19E3779F9ull);
    h ^= h >> 31;
    h *= 0xBF58476D1CE4E5B9ull;
    return h ^ (h >> 29);
  };
  auto same = [](const glm::vec3& a, const glm::vec3& b) { return std::memcmp(&a, &b, 12) == 0; };
  size_t cap = 1024;
  while (cap < corners.size() / 2) cap <<= 1;  // (a closed mesh has ~1/6 as many positions as corners)
  std::vector<uint32_t> table(cap, UINT32_MAX);
  m.indices.reserve(corners.size());
  m.positions.reserve(corners.size() / 5);
  size_t done = 0;
  for (const glm::vec3& c : corners) {
    if ((++done & 0xFFFFF) == 0 && cancel && cancel()) return false;
    size_t slot = hash(c) & (cap - 1);
    while (table[slot] != UINT32_MAX && !same(m.positions[table[slot]], c)) slot = (slot + 1) & (cap - 1);
    if (table[slot] == UINT32_MAX) {
      table[slot] = static_cast<uint32_t>(m.positions.size());
      m.positions.push_back(c);
      if (m.positions.size() * 10 > cap * 7) {  // over 70% full: twice the size, filled again
        cap <<= 1;
        table.assign(cap, UINT32_MAX);
        for (uint32_t i = 0; i < m.positions.size(); ++i) {
          size_t s = hash(m.positions[i]) & (cap - 1);
          while (table[s] != UINT32_MAX) s = (s + 1) & (cap - 1);
          table[s] = i;
        }
        m.indices.push_back(static_cast<uint32_t>(m.positions.size() - 1));
        continue;
      }
    }
    m.indices.push_back(table[slot]);
  }
  if (!m.indices.empty()) out.meshes.push_back(std::move(m));
  return true;
}

// --- FBX through ufbx: every mesh where its node puts it, meters, Y up.
// Animation and embedded files (textures packed in) are skipped: a viewer
// doesn't need them, and they can be most of the file. (ufbx keeps its
// numbers as floats: UFBX_REAL_IS_FLOAT, half the memory of doubles.) ---
ufbx_progress_result fbxProgress(void* user, const ufbx_progress*) {
  const CancelFn& cancel = *static_cast<const CancelFn*>(user);
  return cancel() ? UFBX_PROGRESS_CANCEL : UFBX_PROGRESS_CONTINUE;
}

ufbx_load_opts fbxOptions(const CancelFn& cancel, bool animation) {
  ufbx_load_opts opts = {};
  opts.target_axes = ufbx_axes_right_handed_y_up;
  opts.target_unit_meters = 1.0f;
  opts.space_conversion = UFBX_SPACE_CONVERSION_MODIFY_GEOMETRY;
  opts.generate_missing_normals = true;
  opts.ignore_animation = !animation;
  // (so a node's world is its parents' times its own TRS: what the rig composes)
  if (animation) opts.inherit_mode_handling = UFBX_INHERIT_MODE_HANDLING_COMPENSATE;
  opts.ignore_embedded = true;
  opts.read_buffer_size = 4u << 20;  // (the default 16 KB reads a big file slowly)
  if (cancel) {
    opts.progress_cb.fn = fbxProgress;
    opts.progress_cb.user = const_cast<CancelFn*>(&cancel);
    opts.progress_interval_hint = 8u << 20;
  }
  return opts;
}

glm::mat4 toGlm(const ufbx_matrix& m) {
  return glm::mat4(glm::vec4(m.m00, m.m10, m.m20, 0.0f), glm::vec4(m.m01, m.m11, m.m21, 0.0f),
                   glm::vec4(m.m02, m.m12, m.m22, 0.0f), glm::vec4(m.m03, m.m13, m.m23, 1.0f));
}
glm::vec3 toGlm(const ufbx_vec3& v) { return glm::vec3(v.x, v.y, v.z); }
glm::quat toGlm(const ufbx_quat& q) { return glm::quat(static_cast<float>(q.w), q.x, q.y, q.z); }

// The scene's node tree and its animations (baked to keys). `index`: a
// node's typed id -> its place in the rig (parents first). Null when nothing moves.
std::shared_ptr<Rig> fbxRig(const ufbx_scene* scene, std::vector<int>& index) {
  if (scene->anim_stacks.count == 0) return nullptr;
  auto rig = std::make_shared<Rig>();
  if (scene->settings.frames_per_second > 0.0) rig->fps = static_cast<float>(scene->settings.frames_per_second);
  std::vector<const ufbx_node*> order(scene->nodes.data, scene->nodes.data + scene->nodes.count);
  std::stable_sort(order.begin(), order.end(),
                   [](const ufbx_node* a, const ufbx_node* b) { return a->node_depth < b->node_depth; });
  index.assign(scene->nodes.count, -1);
  for (const ufbx_node* n : order) {
    index[n->typed_id] = static_cast<int>(rig->nodes.size());
    AnimNode an;
    an.name.assign(n->name.data, n->name.length);
    an.parent = n->parent ? index[n->parent->typed_id] : -1;
    an.t = toGlm(n->local_transform.translation);
    an.r = toGlm(n->local_transform.rotation);
    an.s = toGlm(n->local_transform.scale);
    rig->nodes.push_back(std::move(an));
  }
  std::vector<AnimClip> still;  // clips where nothing moves (a leftover take): only if there's nothing else
  for (size_t si = 0; si < scene->anim_stacks.count; ++si) {
    const ufbx_anim_stack* stack = scene->anim_stacks.data[si];
    ufbx_bake_opts bo = {};
    bo.trim_start_time = true;
    bo.resample_rate = rig->fps;
    ufbx_error berr;
    ufbx_baked_anim* baked = ufbx_bake_anim(scene, stack->anim, &bo, &berr);
    if (!baked) continue;
    AnimClip clip;
    clip.name.assign(stack->name.data, stack->name.length);
    clip.duration = static_cast<float>(baked->playback_duration > 0.0 ? baked->playback_duration
                                                                      : baked->key_time_max - baked->key_time_min);
    std::vector<float> allTimes;
    for (size_t k = 0; k < baked->nodes.count; ++k) {
      const ufbx_baked_node& bn = baked->nodes.data[k];
      if (bn.typed_id >= index.size() || index[bn.typed_id] < 0) continue;
      AnimTrack tr;
      tr.node = index[bn.typed_id];
      bool moves = false;
      if (!bn.constant_translation) {
        for (const ufbx_baked_vec3& key : bn.translation_keys) {
          tr.tTimes.push_back(static_cast<float>(key.time));
          tr.tValues.push_back(toGlm(key.value));
          if (key.flags & UFBX_BAKED_KEY_KEYFRAME) clip.keyTimes.push_back(static_cast<float>(key.time));
          allTimes.push_back(static_cast<float>(key.time));
        }
        moves = true;
      }
      if (!bn.constant_rotation) {
        for (const ufbx_baked_quat& key : bn.rotation_keys) {
          tr.rTimes.push_back(static_cast<float>(key.time));
          tr.rValues.push_back(toGlm(key.value));
          if (key.flags & UFBX_BAKED_KEY_KEYFRAME) clip.keyTimes.push_back(static_cast<float>(key.time));
          allTimes.push_back(static_cast<float>(key.time));
        }
        moves = true;
      }
      if (!bn.constant_scale) {
        for (const ufbx_baked_vec3& key : bn.scale_keys) {
          tr.sTimes.push_back(static_cast<float>(key.time));
          tr.sValues.push_back(toGlm(key.value));
          if (key.flags & UFBX_BAKED_KEY_KEYFRAME) clip.keyTimes.push_back(static_cast<float>(key.time));
          allTimes.push_back(static_cast<float>(key.time));
        }
        moves = true;
      }
      // (a constant channel that isn't the rest value: one key holds it)
      if (bn.constant_translation && bn.translation_keys.count) {
        tr.tTimes.push_back(0.0f), tr.tValues.push_back(toGlm(bn.translation_keys.data[0].value));
      }
      if (bn.constant_rotation && bn.rotation_keys.count) {
        tr.rTimes.push_back(0.0f), tr.rValues.push_back(toGlm(bn.rotation_keys.data[0].value));
      }
      if (bn.constant_scale && bn.scale_keys.count) {
        tr.sTimes.push_back(0.0f), tr.sValues.push_back(toGlm(bn.scale_keys.data[0].value));
      }
      (void)moves;
      clip.tracks.push_back(std::move(tr));
    }
    ufbx_free_baked_anim(baked);
    if (clip.keyTimes.empty()) clip.keyTimes = allTimes;  // (no flags: every baked key)
    finishClip(clip);
    if (clip.duration > 1e-4f && !clip.tracks.empty()) (allTimes.empty() ? still : rig->clips).push_back(std::move(clip));
  }
  if (rig->clips.empty()) rig->clips = std::move(still);
  if (rig->clips.empty()) return nullptr;
  return rig;
}

// The scene's meshes into `out`; the scene freed.
bool fbxScene(ufbx_scene* scene, const ufbx_error& err, Model& out, std::string& error, bool animation) {
  if (!scene) {
    error = err.type == UFBX_ERROR_CANCELLED
                ? kCancelled
                : std::string("Couldn't read the FBX: ") + std::string(err.description.data, err.description.length);
    return false;
  }
  out.materials = static_cast<int>(scene->materials.count);
  out.metric = true;
  std::vector<int> rigIndex;
  if (animation) out.rig = fbxRig(scene, rigIndex);
  Rig* rig = out.rig.get();
  std::vector<uint32_t> tri;
  for (size_t i = 0; i < scene->nodes.count; ++i) {
    const ufbx_node* node = scene->nodes.data[i];
    const ufbx_mesh* mesh = node->mesh;
    if (!mesh || mesh->faces.count == 0) continue;
    const ufbx_matrix& m = node->geometry_to_world;
    const ufbx_matrix nm = ufbx_matrix_for_normals(&m);
    const double det = m.m00 * (m.m11 * m.m22 - m.m12 * m.m21) - m.m01 * (m.m10 * m.m22 - m.m12 * m.m20) +
                       m.m02 * (m.m10 * m.m21 - m.m11 * m.m20);
    SubMesh sm;
    sm.name.assign(node->name.data, node->name.length);
    sm.positions.reserve(mesh->vertices.count);
    for (size_t v = 0; v < mesh->vertices.count; ++v) {
      const ufbx_vec3 p = ufbx_transform_position(&m, mesh->vertices.data[v]);
      sm.positions.emplace_back(static_cast<float>(p.x), static_cast<float>(p.y), static_cast<float>(p.z));
    }
    const bool normals = mesh->vertex_normal.exists;
    tri.resize(mesh->max_face_triangles * 3);
    for (size_t f = 0; f < mesh->faces.count; ++f) {
      // The face's sides, as the file has them (then cut into triangles).
      const ufbx_face face = mesh->faces.data[f];
      if (face.num_indices >= 3) {
        for (uint32_t k = 0; k < face.num_indices; ++k) {
          const uint32_t a = mesh->vertex_indices.data[face.index_begin + k];
          const uint32_t b = mesh->vertex_indices.data[face.index_begin + (k + 1) % face.num_indices];
          if (a != b) sm.edges.push_back(a), sm.edges.push_back(b);
        }
      }
      const uint32_t n = ufbx_triangulate_face(tri.data(), tri.size(), mesh, mesh->faces.data[f]);
      for (uint32_t t = 0; t < n; ++t) {
        uint32_t c[3] = {tri[t * 3], tri[t * 3 + 1], tri[t * 3 + 2]};
        if (det < 0.0) std::swap(c[1], c[2]);
        for (uint32_t k : c) {
          sm.indices.push_back(mesh->vertex_indices.data[k]);
          if (normals) {
            ufbx_vec3 nv = ufbx_transform_direction(&nm, ufbx_get_vertex_vec3(&mesh->vertex_normal, k));
            glm::vec3 g(static_cast<float>(nv.x), static_cast<float>(nv.y), static_cast<float>(nv.z));
            const float l = glm::length(g);
            sm.cornerNormals.push_back(l > 1e-20f ? g / l : glm::vec3(0, 1, 0));
          }
        }
      }
    }
    if (rig && !sm.indices.empty()) {
      // What its vertices follow: its skin's bones, or the node it hangs on.
      // (A slot's matrix maps the rest pose's world to the posed one.)
      const glm::mat4 restInv = glm::inverse(toGlm(m));
      const size_t nv = sm.positions.size();
      sm.skinSlots.assign(nv, glm::u16vec4(0));
      sm.skinWeights.assign(nv, glm::vec4(0.0f));
      const ufbx_skin_deformer* skin = mesh->skin_deformers.count ? mesh->skin_deformers.data[0] : nullptr;
      bool skinned = false;
      if (skin && skin->clusters.count && skin->vertices.count >= nv && rig->slots.size() + skin->clusters.count < 65535) {
        const uint16_t first = static_cast<uint16_t>(rig->slots.size());
        for (size_t c = 0; c < skin->clusters.count; ++c) {
          const ufbx_skin_cluster* cl = skin->clusters.data[c];
          AnimSlot s;
          s.node = cl->bone_node ? rigIndex[cl->bone_node->typed_id] : -1;
          s.bind = toGlm(cl->geometry_to_bone) * restInv;
          rig->slots.push_back(s);
        }
        for (size_t v = 0; v < nv; ++v) {
          const ufbx_skin_vertex& sv = skin->vertices.data[v];
          glm::vec4 w(0.0f);
          glm::u16vec4 s(0);
          // (ufbx keeps each vertex's weights heaviest first)
          for (uint32_t k = 0; k < sv.num_weights && k < 4; ++k) {
            const ufbx_skin_weight& sw = skin->weights.data[sv.weight_begin + k];
            s[k] = static_cast<uint16_t>(first + sw.cluster_index);
            w[k] = static_cast<float>(sw.weight);
          }
          const float sum = w.x + w.y + w.z + w.w;
          sm.skinSlots[v] = s;
          sm.skinWeights[v] = sum > 1e-6f ? w / sum : glm::vec4(0.0f);  // (unweighted: stays put)
        }
        skinned = true;
      }
      if (!skinned && rig->slots.size() < 65535) {
        AnimSlot s;
        s.node = rigIndex[node->typed_id];
        s.bind = toGlm(node->geometry_to_node) * restInv;
        const uint16_t slot = static_cast<uint16_t>(rig->slots.size());
        rig->slots.push_back(s);
        sm.skinSlots.assign(nv, glm::u16vec4(slot, 0, 0, 0));
        sm.skinWeights.assign(nv, glm::vec4(1.0f, 0.0f, 0.0f, 0.0f));
      }
    }
    if (!sm.indices.empty()) out.meshes.push_back(std::move(sm));
  }
  ufbx_free_scene(scene);
  return true;
}

bool loadFbx(const std::string& s, Model& out, std::string& error, const CancelFn& cancel, bool animation) {
  const ufbx_load_opts opts = fbxOptions(cancel, animation);
  ufbx_error err;
  return fbxScene(ufbx_load_memory(s.data(), s.size(), &opts, &err), err, out, error, animation);
}

bool loadFbxFile(const std::string& utf8Path, Model& out, std::string& error, const CancelFn& cancel, bool animation) {
  const ufbx_load_opts opts = fbxOptions(cancel, animation);
  ufbx_error err;
  return fbxScene(ufbx_load_file_len(utf8Path.data(), utf8Path.size(), &opts, &err), err, out, error, animation);
}

// --- glTF / GLB through cgltf: files opened with wide paths (non-ASCII
// folders), meshes placed by their nodes ---
cgltf_result gltfRead(const cgltf_memory_options*, const cgltf_file_options*, const char* path, cgltf_size* size,
                      void** data) {
  std::string bytes;
  if (!readFile(std::filesystem::u8path(path), bytes)) return cgltf_result_file_not_found;
  void* mem = std::malloc(bytes.size() ? bytes.size() : 1);
  if (!mem) return cgltf_result_out_of_memory;
  std::memcpy(mem, bytes.data(), bytes.size());
  *size = bytes.size();
  *data = mem;
  return cgltf_result_success;
}

void gltfRelease(const cgltf_memory_options*, const cgltf_file_options*, void* data) { std::free(data); }

// The file's node tree and animations; `index`: a node's place in data->nodes
// -> its place in the rig (parents first). Null when nothing moves.
std::shared_ptr<Rig> gltfRig(const cgltf_data* data, std::vector<int>& index) {
  if (data->animations_count == 0 || data->nodes_count == 0) return nullptr;
  auto rig = std::make_shared<Rig>();
  const size_t n = data->nodes_count;
  std::vector<int> depth(n, 0);
  for (size_t i = 0; i < n; ++i) {
    for (const cgltf_node* p = data->nodes[i].parent; p && depth[i] < 1000; p = p->parent) ++depth[i];
  }
  std::vector<size_t> order(n);
  for (size_t i = 0; i < n; ++i) order[i] = i;
  std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) { return depth[a] < depth[b]; });
  index.assign(n, -1);
  for (size_t i : order) {
    const cgltf_node& nd = data->nodes[i];
    index[i] = static_cast<int>(rig->nodes.size());
    AnimNode an;
    an.name = nd.name ? nd.name : "";
    an.parent = nd.parent ? index[cgltf_node_index(data, nd.parent)] : -1;
    if (nd.has_matrix) {
      const glm::mat4 m = glm::make_mat4(nd.matrix);
      an.t = glm::vec3(m[3]);
      an.s = glm::vec3(glm::length(glm::vec3(m[0])), glm::length(glm::vec3(m[1])), glm::length(glm::vec3(m[2])));
      glm::mat3 r(glm::vec3(m[0]) / std::max(an.s.x, 1e-20f), glm::vec3(m[1]) / std::max(an.s.y, 1e-20f),
                  glm::vec3(m[2]) / std::max(an.s.z, 1e-20f));
      an.r = glm::quat_cast(r);
    } else {
      if (nd.has_translation) an.t = glm::vec3(nd.translation[0], nd.translation[1], nd.translation[2]);
      if (nd.has_rotation) an.r = glm::quat(nd.rotation[3], nd.rotation[0], nd.rotation[1], nd.rotation[2]);
      if (nd.has_scale) an.s = glm::vec3(nd.scale[0], nd.scale[1], nd.scale[2]);
    }
    rig->nodes.push_back(std::move(an));
  }
  for (size_t ai = 0; ai < data->animations_count; ++ai) {
    const cgltf_animation& a = data->animations[ai];
    AnimClip clip;
    clip.name = a.name && *a.name ? a.name : "Animation " + std::to_string(ai + 1);
    std::vector<int> trackOf(n, -1);
    for (size_t ci = 0; ci < a.channels_count; ++ci) {
      const cgltf_animation_channel& ch = a.channels[ci];
      if (!ch.target_node || !ch.sampler || !ch.sampler->input || !ch.sampler->output) continue;
      const int comps = ch.target_path == cgltf_animation_path_type_rotation ? 4
                        : ch.target_path == cgltf_animation_path_type_translation ||
                                ch.target_path == cgltf_animation_path_type_scale
                            ? 3
                            : 0;
      if (!comps) continue;  // (morph weights: not shown)
      const size_t ni = cgltf_node_index(data, ch.target_node);
      if (ni >= n) continue;
      if (trackOf[ni] < 0) {
        trackOf[ni] = static_cast<int>(clip.tracks.size());
        clip.tracks.emplace_back();
        clip.tracks.back().node = index[ni];
      }
      AnimTrack& tr = clip.tracks[trackOf[ni]];
      const cgltf_accessor* in = ch.sampler->input;
      const cgltf_accessor* outA = ch.sampler->output;
      const bool cubic = ch.sampler->interpolation == cgltf_interpolation_type_cubic_spline;
      const bool step = ch.sampler->interpolation == cgltf_interpolation_type_step;
      std::vector<float> times(in->count);
      for (size_t k = 0; k < in->count; ++k) cgltf_accessor_read_float(in, k, &times[k], 1);
      for (size_t k = 0; k < times.size(); ++k) {
        float v[4] = {0, 0, 0, 1};
        // (a cubic spline keeps in-tangent, value, out-tangent: the value is the middle one)
        const size_t at = cubic ? k * 3 + 1 : k;
        if (at >= outA->count) break;
        cgltf_accessor_read_float(outA, at, v, comps);
        clip.keyTimes.push_back(times[k]);
        if (comps == 4) {
          tr.rTimes.push_back(times[k]);
          tr.rValues.push_back(glm::normalize(glm::quat(v[3], v[0], v[1], v[2])));
          tr.rStep = step;
        } else if (ch.target_path == cgltf_animation_path_type_translation) {
          tr.tTimes.push_back(times[k]);
          tr.tValues.emplace_back(v[0], v[1], v[2]);
          tr.tStep = step;
        } else {
          tr.sTimes.push_back(times[k]);
          tr.sValues.emplace_back(v[0], v[1], v[2]);
          tr.sStep = step;
        }
      }
    }
    finishClip(clip);
    if (clip.duration > 1e-4f && !clip.tracks.empty()) rig->clips.push_back(std::move(clip));
  }
  if (rig->clips.empty()) return nullptr;
  return rig;
}

void gltfNode(const cgltf_data* data, const cgltf_node* node, Model& out, int& draco, const std::vector<int>& rigIndex) {
  if (node->mesh) {
    float w[16];
    cgltf_node_transform_world(node, w);
    const glm::mat4 world = glm::make_mat4(w);
    const glm::mat3 nm = glm::transpose(glm::inverse(glm::mat3(world)));
    const bool flip = glm::determinant(glm::mat3(world)) < 0.0f;
    SubMesh sm;
    sm.name = node->name ? node->name : (node->mesh->name ? node->mesh->name : "");
    bool allNormals = true;
    std::vector<glm::vec3> normals;
    // Animated: the slots its vertices follow — its skin's joints, or its node.
    Rig* rig = out.rig.get();
    uint16_t firstSlot = 0;
    bool skinned = false;
    if (rig) {
      const glm::mat4 restInv = glm::inverse(world);
      const cgltf_skin* skin = node->skin;
      firstSlot = static_cast<uint16_t>(std::min<size_t>(rig->slots.size(), 65535));
      if (skin && skin->joints_count && rig->slots.size() + skin->joints_count < 65535) {
        for (size_t j = 0; j < skin->joints_count; ++j) {
          glm::mat4 ibm(1.0f);
          if (skin->inverse_bind_matrices) cgltf_accessor_read_float(skin->inverse_bind_matrices, j, &ibm[0][0], 16);
          AnimSlot s;
          const size_t ji = cgltf_node_index(data, skin->joints[j]);
          s.node = ji < rigIndex.size() ? rigIndex[ji] : -1;
          s.bind = ibm * restInv;
          rig->slots.push_back(s);
        }
        skinned = true;
      } else if (rig->slots.size() < 65535) {
        AnimSlot s;
        const size_t ni = cgltf_node_index(data, node);
        s.node = ni < rigIndex.size() ? rigIndex[ni] : -1;
        s.bind = restInv;
        rig->slots.push_back(s);
      } else {
        rig = nullptr;
      }
    }
    for (cgltf_size pi = 0; pi < node->mesh->primitives_count; ++pi) {
      const cgltf_primitive& prim = node->mesh->primitives[pi];
      if (prim.has_draco_mesh_compression) {
        ++draco;
        continue;
      }
      if (prim.type != cgltf_primitive_type_triangles) continue;
      const cgltf_accessor* pa = cgltf_find_accessor(&prim, cgltf_attribute_type_position, 0);
      if (!pa || (!pa->buffer_view && !pa->is_sparse)) continue;
      const cgltf_accessor* na = cgltf_find_accessor(&prim, cgltf_attribute_type_normal, 0);
      const uint32_t base = static_cast<uint32_t>(sm.positions.size());
      if (rig) {
        const cgltf_accessor* ja = skinned ? cgltf_find_accessor(&prim, cgltf_attribute_type_joints, 0) : nullptr;
        const cgltf_accessor* wa = skinned ? cgltf_find_accessor(&prim, cgltf_attribute_type_weights, 0) : nullptr;
        const size_t joints = skinned ? node->skin->joints_count : 0;
        for (cgltf_size v = 0; v < pa->count; ++v) {
          glm::u16vec4 s(firstSlot, 0, 0, 0);
          glm::vec4 wt(1.0f, 0.0f, 0.0f, 0.0f);
          if (ja && wa) {
            cgltf_uint j[4] = {0, 0, 0, 0};
            float f[4] = {0, 0, 0, 0};
            cgltf_accessor_read_uint(ja, v, j, 4);
            cgltf_accessor_read_float(wa, v, f, 4);
            for (int k = 0; k < 4; ++k) {
              s[k] = static_cast<uint16_t>(firstSlot + (j[k] < joints ? j[k] : 0));
              wt[k] = j[k] < joints ? f[k] : 0.0f;
            }
            const float sum = wt.x + wt.y + wt.z + wt.w;
            wt = sum > 1e-6f ? wt / sum : glm::vec4(0.0f);
          } else if (skinned) {
            wt = glm::vec4(0.0f);  // (a primitive without weights: stays put)
          }
          sm.skinSlots.push_back(s);
          sm.skinWeights.push_back(wt);
        }
      }
      for (cgltf_size v = 0; v < pa->count; ++v) {
        float p[3] = {0, 0, 0};
        cgltf_accessor_read_float(pa, v, p, 3);
        sm.positions.push_back(glm::vec3(world * glm::vec4(p[0], p[1], p[2], 1.0f)));
        if (na) {
          float n[3] = {0, 1, 0};
          cgltf_accessor_read_float(na, v, n, 3);
          glm::vec3 g = nm * glm::vec3(n[0], n[1], n[2]);
          const float l = glm::length(g);
          normals.push_back(l > 1e-20f ? g / l : glm::vec3(0, 1, 0));
        } else {
          normals.emplace_back(0.0f);
        }
      }
      allNormals &= na != nullptr;
      const cgltf_size n = prim.indices ? prim.indices->count : pa->count;
      for (cgltf_size t = 0; t + 2 < n; t += 3) {
        uint32_t c[3];
        for (int k = 0; k < 3; ++k) {
          c[k] = base + static_cast<uint32_t>(prim.indices ? cgltf_accessor_read_index(prim.indices, t + k) : t + k);
        }
        if (flip) std::swap(c[1], c[2]);
        const uint32_t limit = static_cast<uint32_t>(sm.positions.size());
        if (c[0] >= limit || c[1] >= limit || c[2] >= limit) continue;
        sm.indices.insert(sm.indices.end(), c, c + 3);
      }
    }
    if (allNormals) {
      sm.cornerNormals.reserve(sm.indices.size());
      for (uint32_t i : sm.indices) sm.cornerNormals.push_back(normals[i]);
    }
    if (!sm.indices.empty()) out.meshes.push_back(std::move(sm));
  }
  for (cgltf_size i = 0; i < node->children_count; ++i) gltfNode(data, node->children[i], out, draco, rigIndex);
}

// `path` locates external buffers (.bin); empty — only embedded ones (GLB,
// data: URIs) can be read.
bool loadGltf(const std::string& bytes, const std::filesystem::path& path, Model& out, std::string& error,
              bool animation) {
  cgltf_options opts = {};
  opts.file.read = gltfRead;
  opts.file.release = gltfRelease;
  cgltf_data* data = nullptr;
  if (cgltf_parse(&opts, bytes.data(), bytes.size(), &data) != cgltf_result_success) {
    error = "Couldn't read the glTF.";
    return false;
  }
  if (cgltf_load_buffers(&opts, data, path.empty() ? "" : path.u8string().c_str()) != cgltf_result_success) {
    cgltf_free(data);
    error = "The glTF's buffers (.bin) are missing or broken.";
    return false;
  }
  out.materials = static_cast<int>(data->materials_count);
  out.metric = true;
  int draco = 0;
  std::vector<int> rigIndex;
  if (animation) out.rig = gltfRig(data, rigIndex);
  const cgltf_scene* scene = data->scene ? data->scene : (data->scenes_count ? &data->scenes[0] : nullptr);
  if (scene) {
    for (cgltf_size i = 0; i < scene->nodes_count; ++i) gltfNode(data, scene->nodes[i], out, draco, rigIndex);
  } else {
    for (cgltf_size i = 0; i < data->nodes_count; ++i) {
      if (!data->nodes[i].parent) gltfNode(data, &data->nodes[i], out, draco, rigIndex);
    }
  }
  cgltf_free(data);
  if (out.meshes.empty() && draco) {
    error = "Draco-compressed glTF isn't supported yet.";
    return false;
  }
  return true;
}

// Area-weighted face normals spread to corners, kept apart across bends
// sharper than the angle (auto smooth).
std::vector<glm::vec3> smoothCornerNormals(const SubMesh& m, float angleDeg) {
  const size_t triCount = m.indices.size() / 3;
  std::vector<glm::vec3> face(triCount);
  for (size_t t = 0; t < triCount; ++t) {
    const glm::vec3& a = m.positions[m.indices[t * 3]];
    const glm::vec3& b = m.positions[m.indices[t * 3 + 1]];
    const glm::vec3& c = m.positions[m.indices[t * 3 + 2]];
    face[t] = glm::cross(b - a, c - a);  // length = 2 * area
  }
  // Faces round each vertex (CSR).
  std::vector<uint32_t> start(m.positions.size() + 1, 0), ring(m.indices.size());
  for (uint32_t v : m.indices) ++start[v + 1];
  for (size_t i = 1; i < start.size(); ++i) start[i] += start[i - 1];
  std::vector<uint32_t> fill(start.begin(), start.end() - 1);
  for (size_t i = 0; i < m.indices.size(); ++i) ring[fill[m.indices[i]]++] = static_cast<uint32_t>(i / 3);
  const float cosLimit = std::cos(glm::radians(angleDeg));
  std::vector<glm::vec3> out(m.indices.size());
  for (size_t i = 0; i < m.indices.size(); ++i) {
    const uint32_t v = m.indices[i];
    const glm::vec3& own = face[i / 3];
    const float ownLen = glm::length(own);
    glm::vec3 sum(0.0f);
    for (uint32_t k = start[v]; k < start[v + 1]; ++k) {
      const glm::vec3& f = face[ring[k]];
      const float fl = glm::length(f);
      if (ownLen <= 0.0f || fl <= 0.0f) continue;
      if (glm::dot(own, f) >= cosLimit * ownLen * fl) sum += f;
    }
    const float l = glm::length(sum);
    out[i] = l > 0.0f ? sum / l : (ownLen > 0.0f ? own / ownLen : glm::vec3(0, 1, 0));
  }
  return out;
}
}  // namespace

size_t Model::triangleCount() const {
  size_t n = 0;
  for (const SubMesh& m : meshes) n += m.indices.size() / 3;
  return n;
}

size_t Model::vertexCount() const {
  size_t n = 0;
  for (const SubMesh& m : meshes) n += m.positions.size();
  return n;
}

bool isModelExtension(const std::string& e) {
  return e == ".obj" || e == ".fbx" || e == ".gltf" || e == ".glb" || e == ".stl" || e == ".ply" ||
         e == ".3mf" || e == ".dae" || e == ".3ds" || e == ".amf" || e == ".off" || e == ".step" || e == ".stp";
}

namespace {
// What every loader's result must pass.
bool checkModel(Model& out, std::string& error) {
  for (const SubMesh& m : out.meshes) {
    for (const glm::vec3& p : m.positions) {
      if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z)) {
        error = "The file has broken vertex coordinates.";
        return false;
      }
    }
  }
  if (out.triangleCount() == 0) {
    error = "No triangles found in the file.";
    return false;
  }
  return true;
}
}  // namespace

const char* const kCancelled = "Cancelled.";

namespace {
// Loading takes several times the file's size in memory (measured: 4.5-8x
// for STL, with the render mesh built after). A file that wouldn't fit in the
// free RAM isn't started: past that Windows swaps, and the whole machine
// freezes until the process is killed.
bool fitsInMemory(uint64_t fileBytes) {
  constexpr uint64_t kFactor = 8;
  MEMORYSTATUSEX ms = {};
  ms.dwLength = sizeof ms;
  if (!GlobalMemoryStatusEx(&ms)) return true;
  return fileBytes * kFactor <= ms.ullAvailPhys / 10 * 8;  // up to 80% of what's free
}
}  // namespace

static bool loadModelUnchecked(const std::string& utf8Path, Model& out, std::string& error, const CancelFn& cancel,
                               bool animation);

bool loadModel(const std::string& utf8Path, Model& out, std::string& error, const CancelFn& cancel, bool animation) {
  try {
    return loadModelUnchecked(utf8Path, out, error, cancel, animation);
  } catch (const std::bad_alloc&) {
    out = Model();
    error = "Not enough memory to open this file.";
    return false;
  }
}

static bool loadModelUnchecked(const std::string& utf8Path, Model& out, std::string& error, const CancelFn& cancel,
                               bool animation) {
  out = Model();
  const std::filesystem::path path = std::filesystem::u8path(utf8Path);
  {
    std::error_code ec;
    const uint64_t bytes = std::filesystem::file_size(path, ec);
    if (!ec && !fitsInMemory(bytes)) {
      error = "The file is too big for the free memory (needs about " + std::to_string(bytes * 8 >> 20) +
              " MB). Close other programs and try again.";
      return false;
    }
  }
  if (lowerExt(path) == ".fbx") {
    if (!std::filesystem::exists(path)) {
      error = "Couldn't read the file.";
      return false;
    }
    return loadFbxFile(utf8Path, out, error, cancel, animation) && checkModel(out, error);
  }
  std::string data;
  if (!readFile(path, data)) {
    error = "Couldn't read the file.";
    return false;
  }
  return loadModelFromMemory(data, lowerExt(path), out, error, path, cancel, animation);
}

bool loadModelFromMemory(const std::string& data, const std::string& ext, Model& out, std::string& error,
                         const std::filesystem::path& sourcePath, const CancelFn& cancel, bool animation) {
  out = Model();
  if (ext == ".gltf" || ext == ".glb") {
    if (!loadGltf(data, sourcePath, out, error, animation)) return false;
  } else if (ext == ".obj") {
    if (!loadObj(data, out, cancel)) {
      error = kCancelled;
      return false;
    }
  } else if (ext == ".stl") {
    if (!loadStl(data, out, cancel)) {
      error = kCancelled;
      return false;
    }
  } else if (ext == ".fbx") {
    if (!loadFbx(data, out, error, cancel, animation)) return false;
  } else if (ext == ".ply") {
    if (!loadPly(data, out, error, cancel)) return false;
  } else if (ext == ".off") {
    if (!loadOff(data, out, error, cancel)) return false;
  } else if (ext == ".3ds") {
    if (!load3ds(data, out, error, cancel)) return false;
  } else if (ext == ".3mf") {
    if (!load3mf(data, out, error, cancel)) return false;
  } else if (ext == ".amf") {
    if (!loadAmf(data, out, error, cancel)) return false;
  } else if (ext == ".step" || ext == ".stp") {
    if (!loadStep(data, out, error, cancel)) return false;
  } else if (ext == ".dae") {
    if (!loadDae(data, out, error, cancel)) return false;
  } else {
    error = "Unsupported format.";
    return false;
  }
  return checkModel(out, error);
}

RenderMesh buildRenderMesh(const Model& model, float smoothAngleDeg, bool withEdges) {
  RenderMesh rm;
  rm.min = glm::vec3(FLT_MAX);
  rm.max = glm::vec3(-FLT_MAX);
  size_t corners = 0;
  for (const SubMesh& m : model.meshes) corners += m.indices.size();
  rm.indices.reserve(corners);
  rm.vertices.reserve(corners * 6 / 2);
  std::vector<uint32_t> head, next;
  // Animated: each vertex carries its position's slots (a mesh without them: weight 0, stays put).
  const bool skinned = model.rig && !model.rig->empty() &&
                       std::any_of(model.meshes.begin(), model.meshes.end(),
                                   [](const SubMesh& m) { return !m.skinSlots.empty(); });
  for (const SubMesh& m : model.meshes) {
    const bool hasSkin = skinned && m.skinSlots.size() == m.positions.size() && m.skinWeights.size() == m.positions.size();
    const std::vector<glm::vec3> computed =
        m.cornerNormals.size() == m.indices.size() ? std::vector<glm::vec3>() : smoothCornerNormals(m, smoothAngleDeg);
    const std::vector<glm::vec3>& normals = computed.empty() ? m.cornerNormals : computed;
    RenderMesh::Part part;
    part.name = m.name;
    part.firstIndex = static_cast<uint32_t>(rm.indices.size());
    part.min = glm::vec3(FLT_MAX);
    part.max = glm::vec3(-FLT_MAX);
    // One output vertex per (position, normal): corners of a position are
    // chained from head[position]; equal normals share the vertex.
    head.assign(m.positions.size(), UINT32_MAX);
    next.clear();
    const uint32_t base = static_cast<uint32_t>(rm.vertices.size() / 6);
    for (size_t i = 0; i < m.indices.size(); ++i) {
      const uint32_t p = m.indices[i];
      const glm::vec3& n = normals[i];
      uint32_t found = UINT32_MAX;
      for (uint32_t v = head[p]; v != UINT32_MAX; v = next[v]) {
        const float* q = &rm.vertices[(base + v) * 6 + 3];
        if (q[0] == n.x && q[1] == n.y && q[2] == n.z) {
          found = v;
          break;
        }
      }
      if (found == UINT32_MAX) {
        found = static_cast<uint32_t>(next.size());
        next.push_back(head[p]);
        head[p] = found;
        const glm::vec3& pos = m.positions[p];
        rm.vertices.insert(rm.vertices.end(), {pos.x, pos.y, pos.z, n.x, n.y, n.z});
        if (skinned) {
          const glm::u16vec4 sl = hasSkin ? m.skinSlots[p] : glm::u16vec4(0);
          const glm::vec4 w = hasSkin ? m.skinWeights[p] : glm::vec4(0.0f);
          rm.skinSlots.insert(rm.skinSlots.end(), {sl.x, sl.y, sl.z, sl.w});
          rm.skinWeights.insert(rm.skinWeights.end(), {w.x, w.y, w.z, w.w});
        }
        part.min = glm::min(part.min, pos);
        part.max = glm::max(part.max, pos);
      }
      rm.indices.push_back(base + found);
    }
    part.indexCount = static_cast<uint32_t>(rm.indices.size()) - part.firstIndex;
    if (part.indexCount == 0) continue;
    // The wireframe: the file's polygon sides (or the triangles' when it has
    // none), each once — between positions, drawn from a vertex of each.
    part.firstEdge = static_cast<uint32_t>(rm.edges.size());
    if (withEdges) {
      // (sorted and made unique: quicker than a hash set on big meshes)
      std::vector<uint64_t> keys;
      const bool polys = !m.edges.empty();
      keys.reserve(polys ? m.edges.size() / 2 : m.indices.size());
      auto add = [&](uint32_t a, uint32_t b) {
        if (a == b || a >= head.size() || b >= head.size() || head[a] == UINT32_MAX || head[b] == UINT32_MAX) return;
        keys.push_back(a < b ? (uint64_t(a) << 32 | b) : (uint64_t(b) << 32 | a));
      };
      if (polys) {
        for (size_t k = 0; k + 1 < m.edges.size(); k += 2) add(m.edges[k], m.edges[k + 1]);
      } else {
        for (size_t t = 0; t + 2 < m.indices.size(); t += 3) {
          add(m.indices[t], m.indices[t + 1]);
          add(m.indices[t + 1], m.indices[t + 2]);
          add(m.indices[t + 2], m.indices[t]);
        }
      }
      std::sort(keys.begin(), keys.end());
      keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
      rm.edges.reserve(rm.edges.size() + keys.size() * 2);
      for (uint64_t k : keys) {
        rm.edges.push_back(base + head[static_cast<uint32_t>(k >> 32)]);
        rm.edges.push_back(base + head[static_cast<uint32_t>(k)]);
      }
    }
    part.edgeCount = static_cast<uint32_t>(rm.edges.size()) - part.firstEdge;
    rm.min = glm::min(rm.min, part.min);
    rm.max = glm::max(rm.max, part.max);
    rm.parts.push_back(std::move(part));
  }
  if (rm.parts.empty()) rm.min = rm.max = glm::vec3(0.0f);
  return rm;
}

RenderMesh layoutOnTable(std::vector<RenderMesh>& meshes, const std::vector<std::string>& names) {
  RenderMesh out;
  out.min = out.max = glm::vec3(0.0f);
  const size_t n = meshes.size();
  if (n == 0) return out;
  // Footprints on the floor (x by z) and the gap: a quarter of a typical model.
  std::vector<float> fx(n), fz(n), spans;
  float area = 0.0f, widest = 0.0f;
  for (size_t i = 0; i < n; ++i) {
    const glm::vec3 s = meshes[i].empty() ? glm::vec3(0.0f) : meshes[i].max - meshes[i].min;
    fx[i] = std::max(s.x, 0.0f);
    fz[i] = std::max(s.z, 0.0f);
    spans.push_back(std::max(fx[i], fz[i]));
    widest = std::max(widest, fx[i]);
  }
  std::vector<float> sorted = spans;
  std::nth_element(sorted.begin(), sorted.begin() + n / 2, sorted.end());
  const float typical = std::max(sorted[n / 2], 1e-6f);
  const float gap = typical * 0.25f;
  for (size_t i = 0; i < n; ++i) area += (fx[i] + gap) * (fz[i] + gap);
  const float rowWidth = std::max(widest, std::sqrt(area) * 1.3f);
  // Places: left to right, a new row (forward) when this one is full.
  std::vector<glm::vec3> offset(n);
  float x = 0.0f, z = 0.0f, rowDepth = 0.0f, totalW = 0.0f;
  for (size_t i = 0; i < n; ++i) {
    if (x > 0.0f && x + fx[i] > rowWidth) {
      z += rowDepth + gap;
      x = 0.0f;
      rowDepth = 0.0f;
    }
    const glm::vec3 mn = meshes[i].empty() ? glm::vec3(0.0f) : meshes[i].min;
    offset[i] = glm::vec3(x - mn.x, -mn.y, z - mn.z);
    totalW = std::max(totalW, x + fx[i]);
    x += fx[i] + gap;
    rowDepth = std::max(rowDepth, fz[i]);
  }
  const float totalD = z + rowDepth;
  const glm::vec3 center(totalW * 0.5f, 0.0f, totalD * 0.5f);
  // One mesh of them all; each model one part.
  size_t vtx = 0, idx = 0;
  for (const RenderMesh& m : meshes) vtx += m.vertices.size(), idx += m.indices.size();
  out.vertices.reserve(vtx);
  out.indices.reserve(idx);
  out.min = glm::vec3(FLT_MAX);
  out.max = glm::vec3(-FLT_MAX);
  for (size_t i = 0; i < n; ++i) {
    RenderMesh& m = meshes[i];
    if (m.empty()) continue;
    const glm::vec3 d = offset[i] - center;
    const uint32_t base = static_cast<uint32_t>(out.vertices.size() / 6);
    RenderMesh::Part part;
    part.name = i < names.size() ? names[i] : std::string();
    part.firstIndex = static_cast<uint32_t>(out.indices.size());
    part.indexCount = static_cast<uint32_t>(m.indices.size());
    part.firstEdge = static_cast<uint32_t>(out.edges.size());
    part.edgeCount = static_cast<uint32_t>(m.edges.size());
    for (uint32_t k : m.edges) out.edges.push_back(base + k);
    part.min = m.min + d;
    part.max = m.max + d;
    for (size_t v = 0; v < m.vertices.size(); v += 6) {
      out.vertices.insert(out.vertices.end(),
                          {m.vertices[v] + d.x, m.vertices[v + 1] + d.y, m.vertices[v + 2] + d.z, m.vertices[v + 3],
                           m.vertices[v + 4], m.vertices[v + 5]});
    }
    for (uint32_t k : m.indices) out.indices.push_back(base + k);
    out.min = glm::min(out.min, part.min);
    out.max = glm::max(out.max, part.max);
    out.parts.push_back(std::move(part));
    m = RenderMesh();  // (its memory goes now)
  }
  if (out.parts.empty()) out.min = out.max = glm::vec3(0.0f);
  meshes.clear();
  return out;
}

ModelStats modelStats(const Model& model, const RenderMesh& mesh) {
  ModelStats s;
  s.triangles = static_cast<int64_t>(model.triangleCount());
  s.vertices = static_cast<int64_t>(model.vertexCount());
  s.parts = static_cast<int>(model.meshes.size());
  s.materials = model.materials;
  s.size = mesh.max - mesh.min;
  s.metric = model.metric;
  return s;
}

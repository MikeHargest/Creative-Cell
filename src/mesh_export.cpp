#include "mesh_export.h"

#include <glm/glm.hpp>

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <unordered_map>

#include "util.h"

namespace {

// Positions welded by their bits: per position, the first one with the same
// bits (a flat table, open addressing).
std::vector<uint32_t> weldByBits(const std::vector<glm::vec3>& positions) {
  auto hash = [](const glm::vec3& v) {
    uint32_t b[3];
    std::memcpy(b, &v, 12);
    uint64_t h = (uint64_t(b[0]) * 0x9E3779B97F4A7C15ull) ^ (uint64_t(b[1]) * 0xC2B2AE3D27D4EB4Full) ^
                 (uint64_t(b[2]) * 0x165667B19E3779F9ull);
    h ^= h >> 31;
    h *= 0xBF58476D1CE4E5B9ull;
    return h ^ (h >> 29);
  };
  size_t cap = 1024;
  while (cap < positions.size() * 2) cap <<= 1;  // (at most half full)
  std::vector<uint32_t> table(cap, UINT32_MAX);
  std::vector<uint32_t> canon(positions.size());
  for (uint32_t i = 0; i < positions.size(); ++i) {
    size_t slot = hash(positions[i]) & (cap - 1);
    while (table[slot] != UINT32_MAX && std::memcmp(&positions[table[slot]], &positions[i], 12) != 0) {
      slot = (slot + 1) & (cap - 1);
    }
    if (table[slot] == UINT32_MAX) table[slot] = i;
    canon[i] = table[slot];
  }
  return canon;
}

uint32_t findRoot(std::vector<uint32_t>& parent, uint32_t x) {
  while (parent[x] != x) {
    parent[x] = parent[parent[x]];  // (halving the path as it goes)
    x = parent[x];
  }
  return x;
}

std::string jsonEscape(const std::string& s) {
  std::string out;
  for (const unsigned char c : s) {
    if (c == '"' || c == '\\') {
      out += '\\';
      out += static_cast<char>(c);
    } else if (c < 0x20) {
      char buf[8];
      std::snprintf(buf, sizeof buf, "\\u%04x", c);
      out += buf;
    } else {
      out += static_cast<char>(c);
    }
  }
  return out;
}

template <typename T>
void append(std::string& bin, const std::vector<T>& v) {
  bin.append(reinterpret_cast<const char*>(v.data()), v.size() * sizeof(T));
}

bool writeAll(const std::filesystem::path& file, const std::string& a, const std::string& b, std::string& error) {
  std::ofstream f(file, std::ios::binary | std::ios::trunc);
  if (f) {
    f.write(a.data(), static_cast<std::streamsize>(a.size()));
    f.write(b.data(), static_cast<std::streamsize>(b.size()));
  }
  if (f) f.close();
  if (!f) {
    std::error_code ec;
    std::filesystem::remove(file, ec);
    error = "Couldn't write " + pathU8(file.filename());
    return false;
  }
  return true;
}

}  // namespace

std::vector<SubMesh> splitLooseParts(const SubMesh& mesh, const std::string& name, size_t maxParts, bool& tooMany,
                                     size_t& count) {
  tooMany = false;
  count = 0;
  std::vector<SubMesh> parts;
  const size_t triCount = mesh.indices.size() / 3;
  if (triCount == 0) return parts;
  const std::vector<uint32_t> canon = weldByBits(mesh.positions);
  std::vector<uint32_t> parent(mesh.positions.size());
  for (uint32_t i = 0; i < parent.size(); ++i) parent[i] = i;
  for (size_t t = 0; t < triCount; ++t) {
    const uint32_t a = findRoot(parent, canon[mesh.indices[t * 3]]);
    for (int k = 1; k < 3; ++k) {
      const uint32_t b = findRoot(parent, canon[mesh.indices[t * 3 + k]]);
      if (a != b) parent[b] = a;
    }
  }
  // Each triangle's part, numbered in the order the parts are first met.
  std::vector<uint32_t> partOfRoot(mesh.positions.size(), UINT32_MAX);
  std::vector<uint32_t> triPart(triCount);
  for (size_t t = 0; t < triCount; ++t) {
    const uint32_t r = findRoot(parent, canon[mesh.indices[t * 3]]);
    if (partOfRoot[r] == UINT32_MAX) partOfRoot[r] = static_cast<uint32_t>(count++);
    triPart[t] = partOfRoot[r];
  }
  if (count > maxParts) {
    tooMany = true;
    return parts;
  }
  parts.resize(count);
  const int digits = count < 100 ? 2 : count < 1000 ? 3 : 4;
  for (size_t i = 0; i < count; ++i) {
    char num[16];
    std::snprintf(num, sizeof num, "%0*zu", digits, i + 1);
    parts[i].name = name + " " + num;
  }
  // A position goes to the part of the triangles that use it (one part:
  // they're joined through it).
  const bool normals = mesh.cornerNormals.size() == mesh.indices.size();
  std::vector<uint32_t> remap(mesh.positions.size(), UINT32_MAX);
  for (size_t t = 0; t < triCount; ++t) {
    SubMesh& p = parts[triPart[t]];
    for (int k = 0; k < 3; ++k) {
      const uint32_t v = mesh.indices[t * 3 + k];
      if (remap[v] == UINT32_MAX) {
        remap[v] = static_cast<uint32_t>(p.positions.size());
        p.positions.push_back(mesh.positions[v]);
      }
      p.indices.push_back(remap[v]);
      if (normals) p.cornerNormals.push_back(mesh.cornerNormals[t * 3 + k]);
    }
  }
  return parts;
}

bool writeGlb(const std::filesystem::path& file, const SubMesh& mesh, std::string& error) {
  if (mesh.indices.empty()) {
    error = "Nothing to write";
    return false;
  }
  // The vertices: a position, or (with normals) a position with one normal:
  // a corner whose normal differs from the others' there is a vertex of its own.
  std::vector<glm::vec3> pos, nrm;
  std::vector<uint32_t> idx;
  idx.reserve(mesh.indices.size());
  const bool normals = mesh.cornerNormals.size() == mesh.indices.size();
  if (!normals) {
    pos = mesh.positions;
    idx = mesh.indices;
  } else {
    struct Key {
      uint32_t p, n[3];
      bool operator==(const Key& o) const { return p == o.p && n[0] == o.n[0] && n[1] == o.n[1] && n[2] == o.n[2]; }
    };
    struct KeyHash {
      size_t operator()(const Key& k) const {
        uint64_t h = k.p * 0x9E3779B97F4A7C15ull;
        for (uint32_t x : k.n) h = (h ^ x) * 0xBF58476D1CE4E5B9ull;
        return static_cast<size_t>(h ^ (h >> 31));
      }
    };
    std::unordered_map<Key, uint32_t, KeyHash> seen;
    seen.reserve(mesh.positions.size() * 2);
    for (size_t c = 0; c < mesh.indices.size(); ++c) {
      glm::vec3 n = mesh.cornerNormals[c];
      const float len = glm::length(n);
      n = len > 1e-12f && std::isfinite(len) ? n / len : glm::vec3(0.0f, 1.0f, 0.0f);
      Key k{mesh.indices[c], {}};
      std::memcpy(k.n, &n, 12);
      const auto [it, added] = seen.emplace(k, static_cast<uint32_t>(pos.size()));
      if (added) {
        pos.push_back(mesh.positions[mesh.indices[c]]);
        nrm.push_back(n);
      }
      idx.push_back(it->second);
    }
  }
  glm::vec3 mn(FLT_MAX), mx(-FLT_MAX);
  for (const glm::vec3& p : pos) {
    mn = glm::min(mn, p);
    mx = glm::max(mx, p);
  }
  // The binary chunk: positions, normals, indices (each a multiple of 4 bytes).
  std::string bin;
  append(bin, pos);
  const size_t nrmOffset = bin.size();
  append(bin, nrm);
  const size_t idxOffset = bin.size();
  append(bin, idx);
  const std::string name = jsonEscape(mesh.name);
  char buf[4096];
  std::string json = "{\"asset\":{\"version\":\"2.0\",\"generator\":\"Creative Cell\"},\"scene\":0,"
                     "\"scenes\":[{\"nodes\":[0]}],";
  json += "\"nodes\":[{\"mesh\":0,\"name\":\"" + name + "\"}],";
  json += "\"meshes\":[{\"name\":\"" + name + "\",\"primitives\":[{\"attributes\":{\"POSITION\":0";
  if (normals) json += ",\"NORMAL\":1";
  std::snprintf(buf, sizeof buf, "},\"indices\":%d,\"mode\":4}]}],", normals ? 2 : 1);
  json += buf;
  std::snprintf(buf, sizeof buf, "\"buffers\":[{\"byteLength\":%zu}],\"bufferViews\":[", bin.size());
  json += buf;
  std::snprintf(buf, sizeof buf, "{\"buffer\":0,\"byteOffset\":0,\"byteLength\":%zu,\"target\":34962}",
                pos.size() * 12);
  json += buf;
  if (normals) {
    std::snprintf(buf, sizeof buf, ",{\"buffer\":0,\"byteOffset\":%zu,\"byteLength\":%zu,\"target\":34962}",
                  nrmOffset, nrm.size() * 12);
    json += buf;
  }
  std::snprintf(buf, sizeof buf, ",{\"buffer\":0,\"byteOffset\":%zu,\"byteLength\":%zu,\"target\":34963}],",
                idxOffset, idx.size() * 4);
  json += buf;
  std::snprintf(buf, sizeof buf,
                "\"accessors\":[{\"bufferView\":0,\"componentType\":5126,\"count\":%zu,\"type\":\"VEC3\","
                "\"min\":[%.9g,%.9g,%.9g],\"max\":[%.9g,%.9g,%.9g]}",
                pos.size(), mn.x, mn.y, mn.z, mx.x, mx.y, mx.z);
  json += buf;
  if (normals) {
    std::snprintf(buf, sizeof buf, ",{\"bufferView\":1,\"componentType\":5126,\"count\":%zu,\"type\":\"VEC3\"}",
                  nrm.size());
    json += buf;
  }
  std::snprintf(buf, sizeof buf, ",{\"bufferView\":%d,\"componentType\":5125,\"count\":%zu,\"type\":\"SCALAR\"}]}",
                normals ? 2 : 1, idx.size());
  json += buf;
  while (json.size() % 4) json += ' ';
  // The header and the two chunks' headers.
  auto u32 = [](std::string& s, uint32_t v) { s.append(reinterpret_cast<const char*>(&v), 4); };
  std::string head;
  u32(head, 0x46546C67);  // "glTF"
  u32(head, 2);
  u32(head, static_cast<uint32_t>(12 + 8 + json.size() + 8 + bin.size()));
  u32(head, static_cast<uint32_t>(json.size()));
  u32(head, 0x4E4F534A);  // "JSON"
  head += json;
  u32(head, static_cast<uint32_t>(bin.size()));
  u32(head, 0x004E4942);  // "BIN"
  return writeAll(file, head, bin, error);
}

bool writeStl(const std::filesystem::path& file, const SubMesh& mesh, std::string& error) {
  const size_t triCount = mesh.indices.size() / 3;
  if (triCount == 0) {
    error = "Nothing to write";
    return false;
  }
  std::string head(80, ' ');
  const char* note = "Creative Cell part";  // (not "solid": that's how ASCII ones start)
  std::memcpy(head.data(), note, std::strlen(note));
  const uint32_t n = static_cast<uint32_t>(triCount);
  head.append(reinterpret_cast<const char*>(&n), 4);
  std::string body(triCount * 50, '\0');
  for (size_t t = 0; t < triCount; ++t) {
    const glm::vec3 a = mesh.positions[mesh.indices[t * 3]], b = mesh.positions[mesh.indices[t * 3 + 1]],
                    c = mesh.positions[mesh.indices[t * 3 + 2]];
    glm::vec3 nrm = glm::cross(b - a, c - a);
    const float len = glm::length(nrm);
    nrm = len > 0.0f && std::isfinite(len) ? nrm / len : glm::vec3(0.0f);
    char* rec = body.data() + t * 50;
    std::memcpy(rec, &nrm, 12);
    std::memcpy(rec + 12, &a, 12);
    std::memcpy(rec + 24, &b, 12);
    std::memcpy(rec + 36, &c, 12);
  }
  return writeAll(file, head, body, error);
}

std::string fileNameFor(const std::string& name, const std::string& fallback) {
  std::string out;
  for (const unsigned char c : name) {
    if (c < 0x20 || std::strchr("\\/:*?\"<>|", c)) out += '_';
    else out += static_cast<char>(c);
  }
  // Not too long (whole UTF-8 characters), no dots or spaces at the ends.
  if (out.size() > 80) {
    size_t cut = 80;
    while (cut > 0 && (static_cast<unsigned char>(out[cut]) & 0xC0) == 0x80) --cut;
    out.resize(cut);
  }
  while (!out.empty() && (out.back() == ' ' || out.back() == '.')) out.pop_back();
  while (!out.empty() && (out.front() == ' ' || out.front() == '.')) out.erase(out.begin());
  return out.empty() ? fallback : out;
}

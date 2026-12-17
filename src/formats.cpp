#include "formats.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstring>
#include <memory>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

#include <glm/gtc/matrix_transform.hpp>

#include "ufbx/ufbx.h"

namespace {
using sv = std::string_view;

// Every so often (a counter's low bits): has the load been called off?
bool stop(const CancelFn& cancel, size_t& tick) { return (++tick & 0x3FFF) == 0 && cancel && cancel(); }

// --- Numbers in text ---
const char* skipBlank(const char* p, const char* e) {
  while (p < e && static_cast<unsigned char>(*p) <= ' ') ++p;
  return p;
}

// The next number (blanks before it skipped); false at the end or at a word.
bool readNumber(const char*& p, const char* e, double& v) {
  p = skipBlank(p, e);
  if (p >= e) return false;
  const char* s = p + (*p == '+' ? 1 : 0);
  const auto r = std::from_chars(s, e, v);
  if (r.ec == std::errc::invalid_argument) return false;
  if (r.ec == std::errc::result_out_of_range) v = 0.0;  // (a denormal or a huge exponent)
  p = r.ptr;
  return true;
}

bool readFloat(const char*& p, const char* e, float& v) {
  double d = 0.0;
  if (!readNumber(p, e, d)) return false;
  v = static_cast<float>(d);
  return true;
}

float toFloat(sv s) {
  const char* p = s.data();
  float v = 0.0f;
  readFloat(p, s.data() + s.size(), v);
  return v;
}

long long toInt(sv s, long long fallback = -1) {
  const char* p = skipBlank(s.data(), s.data() + s.size());
  const char* e = s.data() + s.size();
  if (p < e && *p == '+') ++p;
  long long v = 0;
  const auto r = std::from_chars(p, e, v);
  return r.ec == std::errc() ? v : fallback;
}

std::vector<float> floatList(sv s) {
  std::vector<float> out;
  out.reserve(s.size() / 6);
  const char* p = s.data();
  const char* e = p + s.size();
  float v;
  while (readFloat(p, e, v)) out.push_back(v);
  return out;
}

std::vector<uint32_t> indexList(sv s) {
  std::vector<uint32_t> out;
  out.reserve(s.size() / 3);
  const char* p = s.data();
  const char* e = p + s.size();
  for (;;) {
    p = skipBlank(p, e);
    if (p >= e) break;
    long long v = 0;
    const auto r = std::from_chars(p, e, v);
    if (r.ec != std::errc()) break;
    out.push_back(v < 0 ? UINT32_MAX : static_cast<uint32_t>(v));
    p = r.ptr;
  }
  return out;
}

std::vector<sv> words(sv line) {
  std::vector<sv> out;
  size_t i = 0;
  while (i < line.size()) {
    while (i < line.size() && static_cast<unsigned char>(line[i]) <= ' ') ++i;
    const size_t start = i;
    while (i < line.size() && static_cast<unsigned char>(line[i]) > ' ') ++i;
    if (i > start) out.push_back(line.substr(start, i - start));
  }
  return out;
}

std::string lowerCopy(sv s) {
  std::string out(s);
  std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return out;
}

// --- Faces ---
// A polygon, cut into a fan of triangles; its sides go into the edges (the
// wireframe shows the polygon, not the cuts). Bad corners drop the face.
struct FaceSink {
  SubMesh& m;
  bool anyPolygon = false;
  void add(const uint32_t* v, size_t n) {
    if (n < 3) return;
    const size_t count = m.positions.size();
    for (size_t i = 0; i < n; ++i) {
      if (v[i] >= count) return;
    }
    for (size_t i = 1; i + 1 < n; ++i) m.indices.insert(m.indices.end(), {v[0], v[i], v[i + 1]});
    for (size_t i = 0; i < n; ++i) m.edges.insert(m.edges.end(), {v[i], v[(i + 1) % n]});
    if (n > 3) anyPolygon = true;
  }
  // Triangles only: the triangles' own edges will do.
  void finish() {
    if (!anyPolygon) std::vector<uint32_t>().swap(m.edges);
  }
};

// =====================================================================
// PLY (Stanford): ASCII or binary, any element layout; vertices x y z
// (normals nx ny nz when there), faces as index lists.
// =====================================================================
enum class PlyType { I8, U8, I16, U16, I32, U32, F32, F64, Bad };

PlyType plyType(sv s) {
  if (s == "char" || s == "int8") return PlyType::I8;
  if (s == "uchar" || s == "uint8") return PlyType::U8;
  if (s == "short" || s == "int16") return PlyType::I16;
  if (s == "ushort" || s == "uint16") return PlyType::U16;
  if (s == "int" || s == "int32") return PlyType::I32;
  if (s == "uint" || s == "uint32") return PlyType::U32;
  if (s == "float" || s == "float32") return PlyType::F32;
  if (s == "double" || s == "float64") return PlyType::F64;
  return PlyType::Bad;
}

size_t plySize(PlyType t) {
  switch (t) {
    case PlyType::I8: case PlyType::U8: return 1;
    case PlyType::I16: case PlyType::U16: return 2;
    case PlyType::I32: case PlyType::U32: case PlyType::F32: return 4;
    case PlyType::F64: return 8;
    default: return 0;
  }
}

struct PlyProp {
  sv name;
  PlyType type = PlyType::Bad;
  bool list = false;
  PlyType countType = PlyType::Bad;
};

struct PlyElement {
  sv name;
  uint64_t count = 0;
  std::vector<PlyProp> props;
};

// Reads values one after another, whatever the encoding.
struct PlyReader {
  const char* p;
  const char* e;
  int format;  // 0 ASCII, 1 little endian, 2 big endian
  bool ok = true;

  double get(PlyType t) {
    if (format == 0) {
      double v = 0.0;
      if (!readNumber(p, e, v)) ok = false;
      return v;
    }
    const size_t n = plySize(t);
    if (n == 0 || static_cast<size_t>(e - p) < n) {
      ok = false;
      return 0.0;
    }
    unsigned char b[8];
    std::memcpy(b, p, n);
    p += n;
    if (format == 2) std::reverse(b, b + n);
    switch (t) {
      case PlyType::I8: return static_cast<int8_t>(b[0]);
      case PlyType::U8: return b[0];
      case PlyType::I16: { int16_t v; std::memcpy(&v, b, 2); return v; }
      case PlyType::U16: { uint16_t v; std::memcpy(&v, b, 2); return v; }
      case PlyType::I32: { int32_t v; std::memcpy(&v, b, 4); return v; }
      case PlyType::U32: { uint32_t v; std::memcpy(&v, b, 4); return v; }
      case PlyType::F32: { float v; std::memcpy(&v, b, 4); return v; }
      case PlyType::F64: { double v; std::memcpy(&v, b, 8); return v; }
      default: ok = false; return 0.0;
    }
  }
};
}  // namespace

bool loadPly(const std::string& s, Model& out, std::string& error, const CancelFn& cancel) {
  if (s.compare(0, 3, "ply") != 0) {
    error = "Not a PLY file.";
    return false;
  }
  int format = -1;
  std::vector<PlyElement> elements;
  size_t pos = 0;
  bool header = false;
  while (pos < s.size()) {
    size_t nl = s.find('\n', pos);
    if (nl == std::string::npos) nl = s.size();
    const std::vector<sv> w = words(sv(s.data() + pos, nl - pos));
    pos = nl + 1;
    if (w.empty()) continue;
    if (w[0] == "format" && w.size() >= 2) {
      format = w[1] == "ascii" ? 0 : w[1] == "binary_little_endian" ? 1 : w[1] == "binary_big_endian" ? 2 : -1;
    } else if (w[0] == "element" && w.size() >= 3) {
      PlyElement el;
      el.name = w[1];
      el.count = static_cast<uint64_t>(std::max(0ll, toInt(w[2], 0)));
      elements.push_back(el);
    } else if (w[0] == "property" && w.size() >= 3 && !elements.empty()) {
      PlyProp pr;
      if (w[1] == "list" && w.size() >= 5) {
        pr.list = true;
        pr.countType = plyType(w[2]);
        pr.type = plyType(w[3]);
        pr.name = w[4];
      } else {
        pr.type = plyType(w[1]);
        pr.name = w[2];
      }
      elements.back().props.push_back(pr);
    } else if (w[0] == "end_header") {
      header = true;
      break;
    }
  }
  if (!header || format < 0) {
    error = "This PLY file's header can't be read.";
    return false;
  }
  SubMesh m;
  FaceSink faces{m};
  std::vector<glm::vec3> normals;
  bool hasNormals = false;
  PlyReader r{s.data() + std::min(pos, s.size()), s.data() + s.size(), format};
  size_t tick = 0;
  std::vector<uint32_t> poly;
  for (const PlyElement& el : elements) {
    const bool isVertex = el.name == "vertex";
    const bool isFace = el.name == "face";
    int ix = -1, iy = -1, iz = -1, inx = -1, iny = -1, inz = -1, iFace = -1;
    for (int i = 0; i < static_cast<int>(el.props.size()); ++i) {
      const sv n = el.props[i].name;
      if (n == "x") ix = i;
      if (n == "y") iy = i;
      if (n == "z") iz = i;
      if (n == "nx") inx = i;
      if (n == "ny") iny = i;
      if (n == "nz") inz = i;
      if (el.props[i].list && (n == "vertex_indices" || n == "vertex_index" || iFace < 0)) iFace = i;
    }
    if (isVertex) {
      hasNormals = inx >= 0 && iny >= 0 && inz >= 0;
      const uint64_t room = s.size() / 3;  // (a count past what the file can hold is a lie)
      m.positions.reserve(static_cast<size_t>(std::min(el.count, room)));
      if (hasNormals) normals.reserve(static_cast<size_t>(std::min(el.count, room)));
    }
    for (uint64_t k = 0; k < el.count && r.ok; ++k) {
      if (stop(cancel, tick)) {
        error = kCancelled;
        return false;
      }
      double v[6] = {};
      poly.clear();
      for (int i = 0; i < static_cast<int>(el.props.size()); ++i) {
        const PlyProp& pr = el.props[i];
        if (pr.list) {
          const double n = r.get(pr.countType);
          if (!r.ok || n < 0 || n > 1e6) {
            r.ok = false;
            break;
          }
          for (int j = 0; j < static_cast<int>(n); ++j) {
            const double idx = r.get(pr.type);
            if (isFace && i == iFace) poly.push_back(idx < 0 ? UINT32_MAX : static_cast<uint32_t>(idx));
          }
        } else {
          const double x = r.get(pr.type);
          if (i == ix) v[0] = x;
          if (i == iy) v[1] = x;
          if (i == iz) v[2] = x;
          if (i == inx) v[3] = x;
          if (i == iny) v[4] = x;
          if (i == inz) v[5] = x;
        }
      }
      if (!r.ok) break;
      if (isVertex) {
        m.positions.emplace_back(static_cast<float>(v[0]), static_cast<float>(v[1]), static_cast<float>(v[2]));
        if (hasNormals) normals.emplace_back(static_cast<float>(v[3]), static_cast<float>(v[4]), static_cast<float>(v[5]));
      } else if (isFace) {
        faces.add(poly.data(), poly.size());
      }
    }
    if (!r.ok) break;  // (cut short: keep what was read)
  }
  faces.finish();
  // The file's normals, if every one of them is a direction.
  if (hasNormals && normals.size() == m.positions.size()) {
    bool good = true;
    for (glm::vec3& n : normals) {
      const float l = glm::length(n);
      if (!(l > 1e-6f) || !std::isfinite(l)) {
        good = false;
        break;
      }
      n /= l;
    }
    if (good) {
      m.cornerNormals.reserve(m.indices.size());
      for (uint32_t i : m.indices) m.cornerNormals.push_back(normals[i]);
    }
  }
  if (m.indices.empty() && !m.positions.empty()) {
    error = "This PLY file is a point cloud (no faces): nothing to show.";
    return false;
  }
  if (!m.indices.empty()) out.meshes.push_back(std::move(m));
  return true;
}

// =====================================================================
// OFF (Object File Format): "OFF", counts, vertex lines, face lines.
// =====================================================================
bool loadOff(const std::string& s, Model& out, std::string& error, const CancelFn& cancel) {
  size_t pos = 0;
  // The next line with something on it, '#' comments taken off.
  auto nextLine = [&](std::vector<sv>& w) {
    while (pos < s.size()) {
      size_t nl = s.find('\n', pos);
      if (nl == std::string::npos) nl = s.size();
      sv line(s.data() + pos, nl - pos);
      pos = nl + 1;
      const size_t hash = line.find('#');
      if (hash != sv::npos) line = line.substr(0, hash);
      w = words(line);
      if (!w.empty()) return true;
    }
    return false;
  };
  std::vector<sv> w;
  if (!nextLine(w) || w[0].find("OFF") == sv::npos) {
    error = "Not an OFF file.";
    return false;
  }
  if (w.size() >= 2 && w[1] == "BINARY") {
    error = "Binary OFF files aren't supported.";
    return false;
  }
  if (w[0].find("4") != sv::npos || w[0].find("n") != sv::npos) {
    error = "Only 3D OFF files are supported.";
    return false;
  }
  w.erase(w.begin());
  if (w.empty() && !nextLine(w)) {
    error = "This OFF file is empty.";
    return false;
  }
  const long long nv = toInt(w[0], -1);
  const long long nf = w.size() >= 2 ? toInt(w[1], -1) : -1;
  if (nv < 0 || nf < 0) {
    error = "This OFF file's counts can't be read.";
    return false;
  }
  SubMesh m;
  FaceSink faces{m};
  m.positions.reserve(static_cast<size_t>(std::min<long long>(nv, s.size() / 6)));
  size_t tick = 0;
  for (long long i = 0; i < nv && nextLine(w); ++i) {
    if (stop(cancel, tick)) {
      error = kCancelled;
      return false;
    }
    glm::vec3 p(0.0f);
    for (int k = 0; k < 3 && k < static_cast<int>(w.size()); ++k) p[k] = toFloat(w[k]);
    m.positions.push_back(p);
  }
  std::vector<uint32_t> poly;
  for (long long i = 0; i < nf && nextLine(w); ++i) {
    if (stop(cancel, tick)) {
      error = kCancelled;
      return false;
    }
    const long long n = toInt(w[0], 0);
    if (n < 3 || n + 1 > static_cast<long long>(w.size())) continue;
    poly.clear();
    for (long long k = 1; k <= n; ++k) {
      const long long v = toInt(w[static_cast<size_t>(k)], -1);
      poly.push_back(v < 0 ? UINT32_MAX : static_cast<uint32_t>(v));
    }
    faces.add(poly.data(), poly.size());
  }
  faces.finish();
  if (!m.indices.empty()) out.meshes.push_back(std::move(m));
  return true;
}

// =====================================================================
// 3DS (3D Studio): chunks; each object's triangle mesh, already in world
// space. The faces' edge flags say which sides are drawn (a quad's
// diagonal is hidden): those are the wireframe's edges.
// =====================================================================
namespace {
uint16_t le16(const unsigned char* p) { return static_cast<uint16_t>(p[0] | p[1] << 8); }
uint32_t le32(const unsigned char* p) {
  return static_cast<uint32_t>(p[0]) | static_cast<uint32_t>(p[1]) << 8 | static_cast<uint32_t>(p[2]) << 16 |
         static_cast<uint32_t>(p[3]) << 24;
}
uint64_t le64(const unsigned char* p) { return le32(p) | static_cast<uint64_t>(le32(p + 4)) << 32; }

struct Reader3ds {
  Model& out;
  const CancelFn& cancel;
  size_t tick = 0;
  bool cancelled = false;

  void trimesh(const unsigned char* p, const unsigned char* e, const std::string& name) {
    SubMesh m;
    m.name = name;
    bool partialEdges = false;
    while (p + 6 <= e && !cancelled) {
      const uint16_t id = le16(p);
      const uint32_t len = le32(p + 2);
      if (len < 6 || len > static_cast<size_t>(e - p)) break;
      const unsigned char* b = p + 6;
      const unsigned char* be = p + len;
      if (id == 0x4110 && be - b >= 2) {  // vertices
        const size_t n = std::min<size_t>(le16(b), static_cast<size_t>(be - b - 2) / 12);
        m.positions.reserve(n);
        for (size_t i = 0; i < n; ++i) {
          float v[3];
          std::memcpy(v, b + 2 + i * 12, 12);
          m.positions.emplace_back(v[0], v[1], v[2]);
        }
      } else if (id == 0x4120 && be - b >= 2) {  // faces: a b c flags
        const size_t n = std::min<size_t>(le16(b), static_cast<size_t>(be - b - 2) / 8);
        m.indices.reserve(n * 3);
        m.edges.reserve(n * 4);
        for (size_t i = 0; i < n; ++i) {
          if (stop(cancel, tick)) {
            cancelled = true;
            return;
          }
          const unsigned char* f = b + 2 + i * 8;
          const uint32_t a = le16(f), bb = le16(f + 2), c = le16(f + 4);
          const uint16_t flags = le16(f + 6);
          if (a >= m.positions.size() || bb >= m.positions.size() || c >= m.positions.size()) continue;
          m.indices.insert(m.indices.end(), {a, bb, c});
          // (bit 2: AB visible, bit 1: BC, bit 0: CA)
          if (flags & 4) m.edges.insert(m.edges.end(), {a, bb});
          if (flags & 2) m.edges.insert(m.edges.end(), {bb, c});
          if (flags & 1) m.edges.insert(m.edges.end(), {c, a});
          if ((flags & 7) != 0 && (flags & 7) != 7) partialEdges = true;
        }
      }
      p = be;
    }
    // Flags that hide nothing (or everything): plain triangles.
    if (!partialEdges) std::vector<uint32_t>().swap(m.edges);
    if (!m.indices.empty()) out.meshes.push_back(std::move(m));
  }

  void walk(const unsigned char* p, const unsigned char* e, const std::string& name) {
    while (p + 6 <= e && !cancelled) {
      const uint16_t id = le16(p);
      uint32_t len = le32(p + 2);
      if (len < 6) break;
      if (len > static_cast<size_t>(e - p)) len = static_cast<uint32_t>(e - p);  // (cut short: what's there)
      const unsigned char* b = p + 6;
      const unsigned char* be = p + len;
      if (id == 0x4D4D || id == 0x3D3D) {
        walk(b, be, name);
      } else if (id == 0x4000) {  // a named object
        const unsigned char* z = std::find(b, be, static_cast<unsigned char>(0));
        const std::string objName(reinterpret_cast<const char*>(b), static_cast<size_t>(z - b));
        if (z < be) walk(z + 1, be, objName);
      } else if (id == 0x4100) {
        trimesh(b, be, name);
      }
      p = be;
    }
  }
};
}  // namespace

bool load3ds(const std::string& s, Model& out, std::string& error, const CancelFn& cancel) {
  const auto* p = reinterpret_cast<const unsigned char*>(s.data());
  if (s.size() < 6 || le16(p) != 0x4D4D) {
    error = "Not a 3DS file.";
    return false;
  }
  Reader3ds r{out, cancel};
  r.walk(p, p + s.size(), "");
  if (r.cancelled) {
    error = kCancelled;
    return false;
  }
  return true;
}

// =====================================================================
// ZIP (3MF, zipped AMF): the central directory, stored or deflated
// entries (the inflater is ufbx's), ZIP64 too.
// =====================================================================
namespace {
struct ZipEntry {
  std::string name;  // lower case, no leading '/'
  uint16_t method = 0;
  uint64_t packed = 0, size = 0, local = 0;
};

bool zipList(const std::string& z, std::vector<ZipEntry>& out) {
  const auto* d = reinterpret_cast<const unsigned char*>(z.data());
  const size_t n = z.size();
  if (n < 22) return false;
  size_t eocd = std::string::npos;
  for (size_t i = n - 22 + 1; i-- > (n > 22 + 65535 ? n - 22 - 65535 : 0);) {
    if (le32(d + i) == 0x06054b50) {
      eocd = i;
      break;
    }
  }
  if (eocd == std::string::npos) return false;
  uint64_t count = le16(d + eocd + 10);
  uint64_t cdOffset = le32(d + eocd + 16);
  if ((cdOffset == 0xFFFFFFFFu || count == 0xFFFF) && eocd >= 20 && le32(d + eocd - 20) == 0x07064b50) {
    const uint64_t z64 = le64(d + eocd - 20 + 8);
    if (z64 + 56 <= n && le32(d + z64) == 0x06064b50) {
      count = le64(d + z64 + 32);
      cdOffset = le64(d + z64 + 48);
    }
  }
  uint64_t p = cdOffset;
  for (uint64_t i = 0; i < count; ++i) {
    if (p + 46 > n || le32(d + p) != 0x02014b50) return !out.empty();
    ZipEntry e;
    e.method = le16(d + p + 10);
    e.packed = le32(d + p + 20);
    e.size = le32(d + p + 24);
    const uint16_t nameLen = le16(d + p + 28), extraLen = le16(d + p + 30), commentLen = le16(d + p + 32);
    e.local = le32(d + p + 42);
    if (p + 46 + nameLen + extraLen > n) return !out.empty();
    e.name = lowerCopy(sv(z.data() + p + 46, nameLen));
    std::replace(e.name.begin(), e.name.end(), '\\', '/');
    while (!e.name.empty() && e.name[0] == '/') e.name.erase(0, 1);
    // ZIP64 sizes and offset, in that order, for the fields that overflowed.
    for (uint64_t x = p + 46 + nameLen; x + 4 <= p + 46 + nameLen + extraLen;) {
      const uint16_t id = le16(d + x), len = le16(d + x + 2);
      if (id == 0x0001) {
        uint64_t f = x + 4;
        const uint64_t fe = f + len;
        if (e.size == 0xFFFFFFFFu && f + 8 <= fe) e.size = le64(d + f), f += 8;
        if (e.packed == 0xFFFFFFFFu && f + 8 <= fe) e.packed = le64(d + f), f += 8;
        if (e.local == 0xFFFFFFFFu && f + 8 <= fe) e.local = le64(d + f), f += 8;
      }
      x += 4 + len;
    }
    out.push_back(std::move(e));
    p += 46 + nameLen + extraLen + commentLen;
  }
  return true;
}

bool zipRead(const std::string& z, const ZipEntry& e, std::string& data) {
  const auto* d = reinterpret_cast<const unsigned char*>(z.data());
  if (e.local + 30 > z.size() || le32(d + e.local) != 0x04034b50) return false;
  const uint64_t start = e.local + 30 + le16(d + e.local + 26) + le16(d + e.local + 28);
  if (start > z.size() || e.packed > z.size() - start) return false;
  if (e.method == 0) {
    data.assign(z.data() + start, static_cast<size_t>(e.packed));
    return true;
  }
  if (e.method != 8) return false;
  data.resize(static_cast<size_t>(e.size));
  ufbx_inflate_input in = {};
  in.total_size = static_cast<size_t>(e.packed);
  in.data = z.data() + start;
  in.data_size = static_cast<size_t>(e.packed);
  in.no_header = true;
  in.no_checksum = true;
  auto retain = std::make_unique<ufbx_inflate_retain>();
  retain->initialized = false;
  const ptrdiff_t got = ufbx_inflate(data.data(), data.size(), &in, retain.get());
  return got == static_cast<ptrdiff_t>(e.size);
}

// =====================================================================
// XML: a small reader that calls open / close / text as it goes (names
// without their namespace prefix; values as they are, entities left in).
// =====================================================================
struct XmlAttr {
  sv name, value;
};

sv localName(sv n) {
  const size_t c = n.rfind(':');
  return c == sv::npos ? n : n.substr(c + 1);
}

sv attrOf(const std::vector<XmlAttr>& a, sv name) {
  for (const XmlAttr& x : a) {
    if (x.name == name) return x.value;
  }
  return {};
}

bool blank(char c) { return static_cast<unsigned char>(c) <= ' '; }

// &amp; and friends, &#...; as UTF-8.
std::string xmlText(sv s) {
  std::string out;
  out.reserve(s.size());
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] != '&') {
      out += s[i];
      continue;
    }
    const size_t semi = s.find(';', i);
    if (semi == sv::npos) {
      out += s[i];
      continue;
    }
    const sv ent = s.substr(i + 1, semi - i - 1);
    uint32_t cp = 0;
    if (ent == "amp") cp = '&';
    else if (ent == "lt") cp = '<';
    else if (ent == "gt") cp = '>';
    else if (ent == "quot") cp = '"';
    else if (ent == "apos") cp = '\'';
    else if (ent.size() > 1 && ent[0] == '#') {
      const bool hex = ent[1] == 'x' || ent[1] == 'X';
      const sv digits = ent.substr(hex ? 2 : 1);
      std::from_chars(digits.data(), digits.data() + digits.size(), cp, hex ? 16 : 10);
    }
    if (cp == 0) {
      out += s[i];
      continue;
    }
    if (cp < 0x80) out += static_cast<char>(cp);
    else if (cp < 0x800) out += static_cast<char>(0xC0 | cp >> 6), out += static_cast<char>(0x80 | (cp & 0x3F));
    else if (cp < 0x10000)
      out += static_cast<char>(0xE0 | cp >> 12), out += static_cast<char>(0x80 | (cp >> 6 & 0x3F)),
          out += static_cast<char>(0x80 | (cp & 0x3F));
    else
      out += static_cast<char>(0xF0 | cp >> 18), out += static_cast<char>(0x80 | (cp >> 12 & 0x3F)),
          out += static_cast<char>(0x80 | (cp >> 6 & 0x3F)), out += static_cast<char>(0x80 | (cp & 0x3F));
    i = semi;
  }
  return out;
}

// False when cancelled. Broken markup ends the reading where it breaks.
template <class Handler>
bool parseXml(sv d, Handler& h, const CancelFn& cancel) {
  size_t i = 0;
  const size_t n = d.size();
  if (n >= 3 && d.compare(0, 3, "\xEF\xBB\xBF") == 0) i = 3;
  std::vector<XmlAttr> attrs;
  size_t tick = 0;
  while (i < n) {
    const size_t lt = d.find('<', i);
    if (lt == sv::npos) {
      h.text(d.substr(i));
      break;
    }
    if (lt > i) h.text(d.substr(i, lt - i));
    if (stop(cancel, tick)) return false;
    if (d.compare(lt, 4, "<!--") == 0) {
      const size_t e = d.find("-->", lt + 4);
      if (e == sv::npos) break;
      i = e + 3;
    } else if (d.compare(lt, 9, "<![CDATA[") == 0) {
      const size_t e = d.find("]]>", lt + 9);
      if (e == sv::npos) break;
      h.text(d.substr(lt + 9, e - lt - 9));
      i = e + 3;
    } else if (lt + 1 < n && d[lt + 1] == '?') {
      const size_t e = d.find("?>", lt + 2);
      if (e == sv::npos) break;
      i = e + 2;
    } else if (lt + 1 < n && d[lt + 1] == '!') {  // DOCTYPE (with its [...] part)
      size_t p = lt + 2;
      int depth = 0;
      while (p < n && (d[p] != '>' || depth > 0)) {
        if (d[p] == '[') ++depth;
        if (d[p] == ']') --depth;
        ++p;
      }
      i = p + 1;
    } else if (lt + 1 < n && d[lt + 1] == '/') {
      const size_t e = d.find('>', lt + 2);
      if (e == sv::npos) break;
      sv name = d.substr(lt + 2, e - lt - 2);
      while (!name.empty() && blank(name.back())) name.remove_suffix(1);
      h.close(localName(name));
      i = e + 1;
    } else {
      size_t p = lt + 1;
      while (p < n && !blank(d[p]) && d[p] != '/' && d[p] != '>') ++p;
      const sv name = localName(d.substr(lt + 1, p - lt - 1));
      attrs.clear();
      bool selfClosing = false;
      bool broken = false;
      for (;;) {
        while (p < n && blank(d[p])) ++p;
        if (p >= n) {
          broken = true;
          break;
        }
        if (d[p] == '>') break;
        if (d[p] == '/') {
          selfClosing = true;
          while (p < n && d[p] != '>') ++p;
          break;
        }
        const size_t ns = p;
        while (p < n && !blank(d[p]) && d[p] != '=' && d[p] != '>' && d[p] != '/') ++p;
        const sv an = d.substr(ns, p - ns);
        while (p < n && blank(d[p])) ++p;
        if (p < n && d[p] == '=') {
          ++p;
          while (p < n && blank(d[p])) ++p;
          if (p < n && (d[p] == '"' || d[p] == '\'')) {
            const char q = d[p];
            const size_t ve = d.find(q, p + 1);
            if (ve == sv::npos) {
              broken = true;
              break;
            }
            attrs.push_back({localName(an), d.substr(p + 1, ve - p - 1)});
            p = ve + 1;
          }
        } else if (an.empty()) {
          ++p;  // (a stray character)
        }
      }
      if (broken) break;
      h.open(name, attrs);
      if (selfClosing) h.close(name);
      i = p + 1;
    }
  }
  return true;
}

// A row-vector 4x3 matrix ("m00 m01 m02 m10 ... m32", 3MF) as glm's.
glm::mat4 rowMatrix(sv s) {
  const std::vector<float> v = floatList(s);
  glm::mat4 m(1.0f);
  if (v.size() < 12) return m;
  for (int i = 0; i < 4; ++i) {
    for (int j = 0; j < 3; ++j) m[i][j] = v[i * 3 + j];
  }
  return m;
}

glm::vec3 apply(const glm::mat4& m, const glm::vec3& p) { return glm::vec3(m * glm::vec4(p, 1.0f)); }
}  // namespace

// =====================================================================
// 3MF: a zip of XML parts. Objects are meshes or groups of other objects
// (components, maybe in other parts: the production extension); the
// build places them.
// =====================================================================
namespace {
struct Mf3Object {
  std::string name;
  std::vector<glm::vec3> positions;
  std::vector<uint32_t> triangles;
  struct Component {
    std::string key;
    glm::mat4 transform;
  };
  std::vector<Component> components;
  bool support = false;
};

std::string partKey(sv part, sv id) { return std::string(part) + "#" + std::string(id); }

std::string partName(sv path) {
  std::string p = lowerCopy(path);
  std::replace(p.begin(), p.end(), '\\', '/');
  while (!p.empty() && p[0] == '/') p.erase(0, 1);
  return p;
}

struct Mf3Reader {
  std::unordered_map<std::string, Mf3Object>& objects;
  std::string part;
  bool root = false;
  std::vector<Mf3Object::Component> build;
  std::vector<std::string> wanted;  // other parts the components name
  Mf3Object* cur = nullptr;
  bool inBuild = false;

  std::string keyOf(const std::vector<XmlAttr>& a) {
    const sv path = attrOf(a, "path");
    const std::string p = path.empty() ? part : partName(path);
    if (p != part) wanted.push_back(p);
    return partKey(p, attrOf(a, "objectid"));
  }

  void open(sv name, const std::vector<XmlAttr>& a) {
    if (name == "vertex") {
      if (cur) {
        cur->positions.emplace_back(toFloat(attrOf(a, "x")), toFloat(attrOf(a, "y")), toFloat(attrOf(a, "z")));
      }
    } else if (name == "triangle") {
      if (cur) {
        const long long v1 = toInt(attrOf(a, "v1")), v2 = toInt(attrOf(a, "v2")), v3 = toInt(attrOf(a, "v3"));
        if (v1 >= 0 && v2 >= 0 && v3 >= 0) {
          cur->triangles.insert(cur->triangles.end(),
                                {static_cast<uint32_t>(v1), static_cast<uint32_t>(v2), static_cast<uint32_t>(v3)});
        }
      }
    } else if (name == "object") {
      cur = &objects[partKey(part, attrOf(a, "id"))];
      cur->name = xmlText(attrOf(a, "name"));
      const sv type = attrOf(a, "type");
      cur->support = type == "support" || type == "solidsupport";
    } else if (name == "component") {
      if (cur) cur->components.push_back({keyOf(a), rowMatrix(attrOf(a, "transform"))});
    } else if (name == "build") {
      inBuild = true;
    } else if (name == "item") {
      if (inBuild && root) build.push_back({keyOf(a), rowMatrix(attrOf(a, "transform"))});
    }
  }
  void close(sv name) {
    if (name == "object") cur = nullptr;
    if (name == "build") inBuild = false;
  }
  void text(sv) {}
};

struct Mf3Builder {
  std::unordered_map<std::string, Mf3Object>& objects;
  Model& out;
  void emit(const std::string& key, const glm::mat4& m, const std::string& parentName, int depth) {
    if (depth > 32) return;
    const auto it = objects.find(key);
    if (it == objects.end() || it->second.support) return;
    const Mf3Object& o = it->second;
    const std::string name = o.name.empty() ? parentName : o.name;
    if (!o.triangles.empty()) {
      SubMesh sm;
      sm.name = name;
      sm.positions.reserve(o.positions.size());
      for (const glm::vec3& p : o.positions) sm.positions.push_back(apply(m, p));
      sm.indices.reserve(o.triangles.size());
      const size_t n = o.positions.size();
      const bool mirrored = glm::determinant(glm::mat3(m)) < 0.0f;  // (inside out: turn the faces back)
      for (size_t i = 0; i + 2 < o.triangles.size(); i += 3) {
        if (o.triangles[i] < n && o.triangles[i + 1] < n && o.triangles[i + 2] < n) {
          sm.indices.insert(sm.indices.end(), {o.triangles[i], o.triangles[i + (mirrored ? 2 : 1)],
                                               o.triangles[i + (mirrored ? 1 : 2)]});
        }
      }
      if (!sm.indices.empty()) out.meshes.push_back(std::move(sm));
    }
    for (const Mf3Object::Component& c : o.components) emit(c.key, m * c.transform, name, depth + 1);
  }
};
}  // namespace

bool load3mf(const std::string& z, Model& out, std::string& error, const CancelFn& cancel) {
  std::vector<ZipEntry> entries;
  if (!zipList(z, entries)) {
    error = "Not a 3MF file (it isn't a zip archive).";
    return false;
  }
  auto find = [&](const std::string& name) -> const ZipEntry* {
    for (const ZipEntry& e : entries) {
      if (e.name == name) return &e;
    }
    return nullptr;
  };
  // The model part: as the package's relationships say, or where it usually is.
  std::string rootPart;
  if (const ZipEntry* rels = find("_rels/.rels")) {
    std::string xml;
    if (zipRead(z, *rels, xml)) {
      struct Rels {
        std::string target;
        void open(sv name, const std::vector<XmlAttr>& a) {
          if (name == "Relationship" && target.empty() && attrOf(a, "Type").find("3dmodel") != sv::npos) {
            target = partName(attrOf(a, "Target"));
          }
        }
        void close(sv) {}
        void text(sv) {}
      } rh;
      parseXml(xml, rh, {});
      rootPart = rh.target;
    }
  }
  if (rootPart.empty() || !find(rootPart)) rootPart = "3d/3dmodel.model";
  if (!find(rootPart)) {
    for (const ZipEntry& e : entries) {
      if (e.name.size() > 6 && e.name.compare(e.name.size() - 6, 6, ".model") == 0) {
        rootPart = e.name;
        break;
      }
    }
  }
  if (!find(rootPart)) {
    error = "This 3MF file has no model in it (a sliced plate holds only G-code).";
    return false;
  }
  std::unordered_map<std::string, Mf3Object> objects;
  std::vector<Mf3Object::Component> build;
  std::unordered_set<std::string> done;
  std::vector<std::string> todo{rootPart};
  while (!todo.empty()) {
    const std::string part = todo.back();
    todo.pop_back();
    if (!done.insert(part).second) continue;
    const ZipEntry* e = find(part);
    if (!e) continue;
    std::string xml;
    if (!zipRead(z, *e, xml)) {
      error = "A part of this 3MF file can't be unpacked.";
      return false;
    }
    Mf3Reader r{objects, part, part == rootPart};
    if (!parseXml(xml, r, cancel)) {
      error = kCancelled;
      return false;
    }
    if (r.root) build = std::move(r.build);
    for (std::string& w : r.wanted) todo.push_back(std::move(w));
  }
  Mf3Builder b{objects, out};
  if (!build.empty()) {
    for (const Mf3Object::Component& item : build) b.emit(item.key, item.transform, "Object", 0);
  } else {  // (no build: every object nothing else holds)
    std::unordered_set<std::string> held;
    for (const auto& [key, o] : objects) {
      for (const Mf3Object::Component& c : o.components) held.insert(c.key);
    }
    for (const auto& [key, o] : objects) {
      if (!held.count(key)) b.emit(key, glm::mat4(1.0f), "Object", 0);
    }
  }
  return true;
}

// =====================================================================
// AMF (Additive Manufacturing File): XML (maybe zipped); each object's
// vertices and its volumes' triangles.
// =====================================================================
namespace {
struct AmfReader {
  Model& out;
  SubMesh m;
  bool inObject = false, nameMeta = false;
  sv leaf;
  glm::vec3 v{0.0f};
  int64_t tri[3] = {-1, -1, -1};

  void open(sv name, const std::vector<XmlAttr>& a) {
    leaf = name;
    if (name == "object") {
      inObject = true;
      m = SubMesh();
    } else if (name == "vertex") {
      v = glm::vec3(0.0f);
    } else if (name == "triangle") {
      tri[0] = tri[1] = tri[2] = -1;
    } else if (name == "metadata") {
      nameMeta = attrOf(a, "type") == "name";
    }
  }
  void close(sv name) {
    leaf = {};
    if (name == "vertex" && inObject) {
      m.positions.push_back(v);
    } else if (name == "triangle" && inObject) {
      const int64_t n = static_cast<int64_t>(m.positions.size());
      if (tri[0] >= 0 && tri[1] >= 0 && tri[2] >= 0 && tri[0] < n && tri[1] < n && tri[2] < n) {
        m.indices.insert(m.indices.end(), {static_cast<uint32_t>(tri[0]), static_cast<uint32_t>(tri[1]),
                                           static_cast<uint32_t>(tri[2])});
      }
    } else if (name == "object") {
      inObject = false;
      if (!m.indices.empty()) out.meshes.push_back(std::move(m));
    } else if (name == "metadata") {
      nameMeta = false;
    }
  }
  void text(sv t) {
    if (!inObject || leaf.empty()) return;
    if (leaf == "x") v.x = toFloat(t);
    else if (leaf == "y") v.y = toFloat(t);
    else if (leaf == "z") v.z = toFloat(t);
    else if (leaf == "v1") tri[0] = toInt(t);
    else if (leaf == "v2") tri[1] = toInt(t);
    else if (leaf == "v3") tri[2] = toInt(t);
    else if (leaf == "metadata" && nameMeta && m.name.empty()) {
      const std::string s = xmlText(t);
      const size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n");
      if (a != std::string::npos) m.name = s.substr(a, b - a + 1);
    }
  }
};
}  // namespace

bool loadAmf(const std::string& s, Model& out, std::string& error, const CancelFn& cancel) {
  std::string unzipped;
  const std::string* xml = &s;
  if (s.compare(0, 2, "PK") == 0) {
    std::vector<ZipEntry> entries;
    if (!zipList(s, entries) || entries.empty()) {
      error = "This AMF archive can't be read.";
      return false;
    }
    const ZipEntry* pick = &entries[0];
    for (const ZipEntry& e : entries) {
      if (e.name.size() > 4 && e.name.compare(e.name.size() - 4, 4, ".amf") == 0) pick = &e;
    }
    if (!zipRead(s, *pick, unzipped)) {
      error = "This AMF archive can't be unpacked.";
      return false;
    }
    xml = &unzipped;
  }
  AmfReader r{out};
  if (!parseXml(*xml, r, cancel)) {
    error = kCancelled;
    return false;
  }
  return true;
}

// =====================================================================
// COLLADA (.dae): XML read into a tree; the visual scene's nodes place
// the geometries (and skinned ones, at their bind shape). Polygons keep
// their sides for the wireframe. Meters, Y up.
// =====================================================================
namespace {
struct XNode {
  sv name;
  std::vector<XmlAttr> attrs;
  sv text;
  std::vector<uint32_t> kids;
  sv attr(sv n) const { return attrOf(attrs, n); }
};

struct XTree {
  std::vector<XNode> nodes;
  std::unordered_map<sv, uint32_t> ids;
  std::vector<uint32_t> stack;

  void open(sv name, const std::vector<XmlAttr>& a) {
    const uint32_t i = static_cast<uint32_t>(nodes.size());
    nodes.push_back({name, a, {}, {}});
    if (!stack.empty()) nodes[stack.back()].kids.push_back(i);
    stack.push_back(i);
    const sv id = attrOf(a, "id");
    if (!id.empty()) ids.emplace(id, i);
  }
  void close(sv) {
    if (!stack.empty()) stack.pop_back();
  }
  void text(sv t) {
    if (stack.empty()) return;
    XNode& n = nodes[stack.back()];
    if (!n.text.empty()) return;
    for (char c : t) {
      if (!blank(c)) {
        n.text = t;
        return;
      }
    }
  }

  const XNode* child(const XNode& n, sv name) const {
    for (uint32_t k : n.kids) {
      if (nodes[k].name == name) return &nodes[k];
    }
    return nullptr;
  }
  const XNode* byUrl(sv url) const {
    if (!url.empty() && url[0] == '#') url.remove_prefix(1);
    const auto it = ids.find(url);
    return it == ids.end() ? nullptr : &nodes[it->second];
  }
};

struct DaeReader {
  const XTree& t;
  Model& out;
  const CancelFn& cancel;
  size_t tick = 0;
  bool cancelled = false;
  glm::mat4 fix{1.0f};  // unit and up axis: to meters, Y up
  std::unordered_map<const XNode*, SubMesh> geometries;

  // The positions source behind a primitive's VERTEX input.
  const XNode* positionSource(sv vertexUrl) const {
    const XNode* v = t.byUrl(vertexUrl);
    if (!v) return nullptr;
    if (v->name == "source") return v;
    for (uint32_t k : v->kids) {
      const XNode& in = t.nodes[k];
      if (in.name == "input" && in.attr("semantic") == "POSITION") return t.byUrl(in.attr("source"));
    }
    return nullptr;
  }

  // A geometry's mesh in its own space (built once).
  const SubMesh& geometry(const XNode& g) {
    auto it = geometries.find(&g);
    if (it != geometries.end()) return it->second;
    SubMesh& m = geometries[&g];
    m.name = xmlText(g.attr("name").empty() ? g.attr("id") : g.attr("name"));
    const XNode* mesh = t.child(g, "mesh");
    if (!mesh) return m;
    FaceSink faces{m};
    std::unordered_map<const XNode*, uint32_t> base;  // where each source's points start
    std::vector<uint32_t> poly;
    for (uint32_t k : mesh->kids) {
      const XNode& prim = t.nodes[k];
      const sv kind = prim.name;
      if (kind != "triangles" && kind != "polylist" && kind != "polygons" && kind != "trifans" &&
          kind != "tristrips") {
        continue;
      }
      if (stop(cancel, tick)) {
        cancelled = true;
        return m;
      }
      uint32_t stride = 1, vertexOffset = 0;
      const XNode* src = nullptr;
      for (uint32_t c : prim.kids) {
        const XNode& in = t.nodes[c];
        if (in.name != "input") continue;
        const long long off = std::max(0ll, toInt(in.attr("offset"), 0));
        stride = std::max<uint32_t>(stride, static_cast<uint32_t>(off) + 1);
        if (in.attr("semantic") == "VERTEX") {
          vertexOffset = static_cast<uint32_t>(off);
          src = positionSource(in.attr("source"));
        }
      }
      if (!src) continue;
      auto [bit, fresh] = base.emplace(src, static_cast<uint32_t>(m.positions.size()));
      if (fresh) {
        const XNode* arr = t.child(*src, "float_array");
        if (!arr) continue;
        const std::vector<float> f = floatList(arr->text);
        uint32_t step = 3;
        if (const XNode* tc = t.child(*src, "technique_common")) {
          if (const XNode* acc = t.child(*tc, "accessor")) {
            step = static_cast<uint32_t>(std::max(3ll, toInt(acc->attr("stride"), 3)));
          }
        }
        for (size_t i = 0; i + 2 < f.size(); i += step) m.positions.emplace_back(f[i], f[i + 1], f[i + 2]);
      }
      const uint32_t b = bit->second;
      auto corner = [&](const std::vector<uint32_t>& p, size_t v) -> uint32_t {
        const size_t at = v * stride + vertexOffset;
        return at < p.size() && p[at] != UINT32_MAX ? p[at] + b : UINT32_MAX;
      };
      if (kind == "triangles" || kind == "polylist") {
        const XNode* pn = t.child(prim, "p");
        if (!pn) continue;
        const std::vector<uint32_t> p = indexList(pn->text);
        const size_t corners = p.size() / stride;
        std::vector<uint32_t> counts;
        if (kind == "polylist") {
          if (const XNode* vc = t.child(prim, "vcount")) counts = indexList(vc->text);
        } else {
          counts.assign(corners / 3, 3);
        }
        size_t v = 0;
        for (uint32_t n : counts) {
          if (v + n > corners) break;
          poly.clear();
          for (uint32_t j = 0; j < n; ++j) poly.push_back(corner(p, v + j));
          faces.add(poly.data(), poly.size());
          v += n;
        }
      } else {
        // One <p> per polygon, fan or strip (a <ph>'s outer <p>; its holes are left out).
        for (uint32_t c : prim.kids) {
          const XNode* pn = &t.nodes[c];
          if (pn->name == "ph") pn = t.child(*pn, "p");
          if (!pn || pn->name != "p") continue;
          const std::vector<uint32_t> p = indexList(pn->text);
          const size_t n = p.size() / stride;
          if (kind == "polygons") {
            poly.clear();
            for (size_t j = 0; j < n; ++j) poly.push_back(corner(p, j));
            faces.add(poly.data(), poly.size());
          } else {
            for (size_t j = 2; j < n; ++j) {
              uint32_t tri[3];
              if (kind == "trifans") tri[0] = corner(p, 0), tri[1] = corner(p, j - 1), tri[2] = corner(p, j);
              else if (j % 2 == 0) tri[0] = corner(p, j - 2), tri[1] = corner(p, j - 1), tri[2] = corner(p, j);
              else tri[0] = corner(p, j - 1), tri[1] = corner(p, j - 2), tri[2] = corner(p, j);
              faces.add(tri, 3);
            }
          }
        }
      }
    }
    faces.finish();
    return m;
  }

  void place(const XNode& g, const glm::mat4& world, const std::string& nodeName) {
    const SubMesh& src = geometry(g);
    if (src.indices.empty() || cancelled) return;
    SubMesh m = src;
    if (!nodeName.empty()) m.name = nodeName;
    const glm::mat4 full = fix * world;
    for (glm::vec3& p : m.positions) p = apply(full, p);
    // A mirroring transform turns the faces inside out: turn them back.
    if (glm::determinant(glm::mat3(full)) < 0.0f) {
      for (size_t i = 0; i + 2 < m.indices.size(); i += 3) std::swap(m.indices[i + 1], m.indices[i + 2]);
    }
    out.meshes.push_back(std::move(m));
  }

  static glm::mat4 localMatrix(const XTree& t, const XNode& n) {
    glm::mat4 m(1.0f);
    for (uint32_t k : n.kids) {
      const XNode& c = t.nodes[k];
      if (c.name == "matrix") {
        const std::vector<float> v = floatList(c.text);
        if (v.size() >= 16) {
          glm::mat4 r;
          for (int row = 0; row < 4; ++row) {
            for (int col = 0; col < 4; ++col) r[col][row] = v[row * 4 + col];
          }
          m *= r;
        }
      } else if (c.name == "translate") {
        const std::vector<float> v = floatList(c.text);
        if (v.size() >= 3) m = glm::translate(m, glm::vec3(v[0], v[1], v[2]));
      } else if (c.name == "rotate") {
        const std::vector<float> v = floatList(c.text);
        if (v.size() >= 4 && glm::length(glm::vec3(v[0], v[1], v[2])) > 1e-6f) {
          m = glm::rotate(m, glm::radians(v[3]), glm::normalize(glm::vec3(v[0], v[1], v[2])));
        }
      } else if (c.name == "scale") {
        const std::vector<float> v = floatList(c.text);
        if (v.size() >= 3) m = glm::scale(m, glm::vec3(v[0], v[1], v[2]));
      }
    }
    return m;
  }

  void visit(const XNode& n, const glm::mat4& parent, int depth) {
    if (depth > 64 || cancelled) return;
    const glm::mat4 world = parent * localMatrix(t, n);
    const std::string name = xmlText(n.attr("name").empty() ? n.attr("id") : n.attr("name"));
    for (uint32_t k : n.kids) {
      const XNode& c = t.nodes[k];
      if (c.name == "node") {
        visit(c, world, depth + 1);
      } else if (c.name == "instance_node") {
        if (const XNode* target = t.byUrl(c.attr("url"))) visit(*target, world, depth + 1);
      } else if (c.name == "instance_geometry") {
        if (const XNode* g = t.byUrl(c.attr("url"))) place(*g, world, name);
      } else if (c.name == "instance_controller") {
        const XNode* ctrl = t.byUrl(c.attr("url"));
        if (!ctrl) continue;
        // A skin: its mesh at the bind shape. A morph: its base mesh.
        if (const XNode* skin = t.child(*ctrl, "skin")) {
          glm::mat4 bind(1.0f);
          if (const XNode* bsm = t.child(*skin, "bind_shape_matrix")) {
            const std::vector<float> v = floatList(bsm->text);
            if (v.size() >= 16) {
              for (int row = 0; row < 4; ++row) {
                for (int col = 0; col < 4; ++col) bind[col][row] = v[row * 4 + col];
              }
            }
          }
          const XNode* g = t.byUrl(skin->attr("source"));
          if (g && g->name == "controller") {  // (a skin over a morph)
            if (const XNode* morph = t.child(*g, "morph")) g = t.byUrl(morph->attr("source"));
          }
          if (g && g->name == "geometry") place(*g, world * bind, name);
        } else if (const XNode* morph = t.child(*ctrl, "morph")) {
          if (const XNode* g = t.byUrl(morph->attr("source"))) place(*g, world, name);
        }
      }
    }
  }
};
}  // namespace

bool loadDae(const std::string& s, Model& out, std::string& error, const CancelFn& cancel) {
  XTree t;
  t.nodes.reserve(1024);
  if (!parseXml(s, t, cancel)) {
    error = kCancelled;
    return false;
  }
  if (t.nodes.empty() || t.nodes[0].name != "COLLADA") {
    error = "Not a COLLADA file.";
    return false;
  }
  const XNode& root = t.nodes[0];
  DaeReader r{t, out, cancel};
  float unit = 1.0f;
  char up = 'Y';
  if (const XNode* asset = t.child(root, "asset")) {
    if (const XNode* u = t.child(*asset, "unit")) {
      const float m = toFloat(u->attr("meter"));
      if (m > 0.0f && std::isfinite(m)) unit = m;
    }
    if (const XNode* a = t.child(*asset, "up_axis")) {
      if (a->text.find('Z') != sv::npos) up = 'Z';
      if (a->text.find('X') != sv::npos) up = 'X';
    }
  }
  glm::mat4 axis(1.0f);
  if (up == 'Z') axis = glm::mat4(glm::vec4(1, 0, 0, 0), glm::vec4(0, 0, -1, 0), glm::vec4(0, 1, 0, 0), glm::vec4(0, 0, 0, 1));
  if (up == 'X') axis = glm::mat4(glm::vec4(0, 1, 0, 0), glm::vec4(-1, 0, 0, 0), glm::vec4(0, 0, 1, 0), glm::vec4(0, 0, 0, 1));
  r.fix = axis * glm::scale(glm::mat4(1.0f), glm::vec3(unit));
  out.metric = true;
  // The scene the file names, else its first.
  const XNode* scene = nullptr;
  if (const XNode* sc = t.child(root, "scene")) {
    if (const XNode* ivs = t.child(*sc, "instance_visual_scene")) scene = t.byUrl(ivs->attr("url"));
  }
  if (!scene) {
    if (const XNode* lib = t.child(root, "library_visual_scenes")) scene = t.child(*lib, "visual_scene");
  }
  if (scene) {
    for (uint32_t k : scene->kids) {
      if (t.nodes[k].name == "node") r.visit(t.nodes[k], glm::mat4(1.0f), 0);
    }
  }
  if (out.meshes.empty() && !r.cancelled) {  // (no scene: every geometry where it was made)
    if (const XNode* lib = t.child(root, "library_geometries")) {
      for (uint32_t k : lib->kids) {
        if (t.nodes[k].name == "geometry") r.place(t.nodes[k], glm::mat4(1.0f), "");
      }
    }
  }
  if (r.cancelled) {
    error = kCancelled;
    return false;
  }
  return true;
}

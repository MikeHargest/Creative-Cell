#include "model_loader.h"

#include <algorithm>
#include <atomic>
#include <cfloat>
#include <charconv>
#include <climits>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <execution>
#include <filesystem>
#include <fstream>
#include <condition_variable>
#include <mutex>
#include <new>
#include <thread>
#include <unordered_map>

#include <windows.h>

#include <glm/gtc/type_ptr.hpp>

#include "formats.h"
#include "stb/stb_image.h"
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
// A plain decimal ("-923.03338623", "1.5e-3"): read by hand, several times
// from_chars's speed. False (q kept) for anything else, or a number past
// what this reads exactly in a double (more than 19 digits, a power of ten
// past 22): from_chars reads those.
bool parsePlainFloat(const char*& q, const char* end, float& out) {
  static constexpr double kPow10[] = {1e0,  1e1,  1e2,  1e3,  1e4,  1e5,  1e6,  1e7,  1e8,  1e9,  1e10, 1e11,
                                      1e12, 1e13, 1e14, 1e15, 1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22};
  const char* s = q;
  bool negative = false;
  if (s < end && *s == '-') negative = true, ++s;
  uint64_t mantissa = 0;
  int digits = 0, exp10 = 0;
  bool any = false;
  for (; s < end && static_cast<unsigned>(*s - '0') < 10; ++s) {
    any = true;
    if (mantissa == 0 && *s == '0') continue;  // (leading zeros)
    if (++digits > 19) return false;
    mantissa = mantissa * 10 + static_cast<unsigned>(*s - '0');
  }
  if (s < end && *s == '.') {
    for (++s; s < end && static_cast<unsigned>(*s - '0') < 10; ++s) {
      any = true;
      --exp10;
      if (mantissa == 0 && *s == '0') continue;
      if (++digits > 19) return false;
      mantissa = mantissa * 10 + static_cast<unsigned>(*s - '0');
    }
  }
  if (!any) return false;
  if (s < end && (*s == 'e' || *s == 'E')) {
    const char* e = s + 1;
    bool eNegative = false;
    if (e < end && (*e == '-' || *e == '+')) eNegative = *e == '-', ++e;
    int ev = 0;
    bool eAny = false;
    for (; e < end && static_cast<unsigned>(*e - '0') < 10; ++e) {
      eAny = true;
      if (ev < 10000) ev = ev * 10 + (*e - '0');
    }
    if (!eAny) return false;
    exp10 += eNegative ? -ev : ev;
    s = e;
  }
  // (a letter right after, as in "1.5f" or "1x": not a plain number)
  if (s < end && (std::isalpha(static_cast<unsigned char>(*s)) || *s == '.')) return false;
  if (mantissa > (uint64_t(1) << 53)) return false;  // (a double holds it exactly up to here)
  double v = static_cast<double>(mantissa);
  if (mantissa != 0) {
    if (exp10 < -22 || exp10 > 22) return false;
    v = exp10 < 0 ? v / kPow10[-exp10] : v * kPow10[exp10];
  }
  out = static_cast<float>(negative ? -v : v);
  q = s;
  return true;
}

float parseFloat(const char*& q, const char* end) {
  while (q < end && (isSpace(*q) || *q == '\n')) ++q;
  if (q < end && *q == '+') ++q;
  float v = 0.0f;
  if (parsePlainFloat(q, end, v)) return v;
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

// --- Materials' pictures ---

// Bigger ones are halved until they fit: a viewer doesn't need more, and a
// few 8K maps would take gigabytes of video memory.
constexpr int kMaxTextureSize = 4096;

void shrinkTexture(TextureImage& t) {
  while (t.width > kMaxTextureSize || t.height > kMaxTextureSize) {
    const int w = std::max(t.width / 2, 1), h = std::max(t.height / 2, 1);
    std::vector<uint8_t> out(static_cast<size_t>(w) * h * 4);
    for (int y = 0; y < h; ++y) {
      const int y0 = std::min(y * 2, t.height - 1), y1 = std::min(y * 2 + 1, t.height - 1);
      for (int x = 0; x < w; ++x) {
        const int x0 = std::min(x * 2, t.width - 1), x1 = std::min(x * 2 + 1, t.width - 1);
        for (int c = 0; c < 4; ++c) {
          auto at = [&](int xx, int yy) { return t.rgba[(static_cast<size_t>(yy) * t.width + xx) * 4 + c]; };
          out[(static_cast<size_t>(y) * w + x) * 4 + c] =
              static_cast<uint8_t>((at(x0, y0) + at(x1, y0) + at(x0, y1) + at(x1, y1) + 2) / 4);
        }
      }
    }
    t.rgba = std::move(out);
    t.width = w, t.height = h;
  }
}

// A picture from its file's bytes (PNG, JPEG, TGA, BMP); null when it can't be read.
TexturePtr decodeTexture(const void* bytes, size_t size) {
  if (!bytes || size == 0 || size > static_cast<size_t>(INT_MAX)) return nullptr;
  int w = 0, h = 0, n = 0;
  stbi_uc* px = stbi_load_from_memory(static_cast<const stbi_uc*>(bytes), static_cast<int>(size), &w, &h, &n, 4);
  if (!px) return nullptr;
  auto t = std::make_shared<TextureImage>();
  t->width = w, t->height = h;
  t->rgba.assign(px, px + static_cast<size_t>(w) * h * 4);
  stbi_image_free(px);
  shrinkTexture(*t);
  return t;
}

TexturePtr readTexture(const std::filesystem::path& p) {
  std::string bytes;
  if (p.empty() || !readFile(p, bytes)) return nullptr;
  return decodeTexture(bytes.data(), bytes.size());
}

// The picture a file names (UTF-8, absolute or from `dir`), found: where it
// says, else by its file name alone next to the model or in a textures
// folder there (models are often moved without their folder tree). Empty:
// nowhere.
std::filesystem::path findTextureFile(const std::string& utf8Name, const std::filesystem::path& dir) {
  if (utf8Name.empty()) return {};
  try {
    const std::filesystem::path p = std::filesystem::u8path(utf8Name);
    std::vector<std::filesystem::path> tries;
    if (p.is_absolute()) {
      tries.push_back(p);
    } else if (!dir.empty()) {
      tries.push_back(dir / p);
    }
    const std::filesystem::path leaf = p.filename();
    if (!dir.empty() && !leaf.empty()) {
      for (const char* sub : {"", "textures", "texture", "tex", "maps", "images"}) tries.push_back(dir / sub / leaf);
    }
    std::error_code ec;
    for (const std::filesystem::path& t : tries) {
      if (std::filesystem::is_regular_file(t, ec)) return t;
    }
  } catch (const std::exception&) {  // (a name that isn't UTF-8)
  }
  return {};
}

// A model's pictures, each read once however many materials use it.
struct TextureSet {
  Model& model;
  std::unordered_map<std::string, int> byKey;  // -> its place in model.textures (-1: couldn't be read)
  template <class Read>
  int get(const std::string& key, Read read) {
    if (key.empty()) return -1;
    const auto it = byKey.find(key);
    if (it != byKey.end()) return it->second;
    int i = -1;
    if (TexturePtr t = read()) {
      i = static_cast<int>(model.textures.size());
      model.textures.push_back(std::move(t));
    }
    byKey.emplace(key, i);
    return i;
  }
  int file(const std::filesystem::path& p) {
    return p.empty() ? -1 : get("file:" + p.u8string(), [&] { return readTexture(p); });
  }
};

// --- OBJ: one mesh per "o" / "g"; normals kept when every face has them ---
// The rest of the line from `q`, spaces trimmed both ends.
std::string restOfLine(const char* q, const char* lineEnd) {
  while (q < lineEnd && isSpace(*q)) ++q;
  const char* e = lineEnd;
  while (e > q && isSpace(e[-1])) --e;
  return std::string(q, e);
}

std::vector<std::string> splitWords(const std::string& s) {
  std::vector<std::string> out;
  size_t i = 0;
  while (i < s.size()) {
    while (i < s.size() && isSpace(s[i])) ++i;
    const size_t b = i;
    while (i < s.size() && !isSpace(s[i])) ++i;
    if (i > b) out.push_back(s.substr(b, i - b));
  }
  return out;
}

// A .mtl's materials: the diffuse color, its opacity and picture.
struct MtlEntry {
  glm::vec3 kd{0.8f};
  float alpha = 1.0f;
  std::filesystem::path map;  // found, or empty
};

void parseMtl(const std::string& s, const std::filesystem::path& dir,
              std::unordered_map<std::string, MtlEntry>& out) {
  MtlEntry* cur = nullptr;
  const char* p = s.c_str();
  const char* end = p + s.size();
  while (p < end) {
    const char* lineEnd = static_cast<const char*>(std::memchr(p, '\n', end - p));
    if (!lineEnd) lineEnd = end;
    while (p < lineEnd && isSpace(*p)) ++p;
    const char* w = p;
    while (p < lineEnd && !isSpace(*p)) ++p;
    const std::string key(w, p);
    if (key == "newmtl") {
      cur = &out[restOfLine(p, lineEnd)];
    } else if (cur && key == "Kd") {
      const char* q = p;
      for (int k = 0; k < 3; ++k) cur->kd[k] = parseFloat(q, lineEnd);
    } else if (cur && key == "d") {
      const char* q = p;
      cur->alpha = parseFloat(q, lineEnd);
    } else if (cur && key == "Tr") {
      const char* q = p;
      cur->alpha = 1.0f - parseFloat(q, lineEnd);
    } else if (cur && key == "map_Kd") {
      // "map_Kd -o 0 0 -bm 1 dir/name with spaces.png": options (a dash and
      // their numbers or on/off) first, the file name is what's left.
      const std::vector<std::string> words = splitWords(restOfLine(p, lineEnd));
      size_t i = 0;
      while (i < words.size() && words[i].size() > 1 && words[i][0] == '-') {
        ++i;
        for (int k = 0; k < 3 && i + 1 < words.size(); ++k) {
          const std::string& a = words[i];
          float f = 0.0f;
          const auto r = std::from_chars(a.data(), a.data() + a.size(), f);
          if (r.ec != std::errc() && a != "on" && a != "off") break;
          ++i;
        }
      }
      std::string name;
      for (; i < words.size(); ++i) name += (name.empty() ? "" : " ") + words[i];
      cur->map = findTextureFile(name, dir);
    }
    p = lineEnd + 1;
  }
}

// The file is read in pieces cut at line ends, a thread each: every piece
// into its own lists, then joined in order. An index the file writes as a
// count back from the end of a list ("f -3 -2 -1") is relative to where the
// piece starts in that list, known only once the pieces before it are read:
// such corners are noted and set right at the join.
struct ObjPiece {
  const char* begin = nullptr;
  const char* end = nullptr;
  std::vector<glm::vec3> pos, nrm;
  std::vector<glm::vec2> tex;
  // Per triangle corner: the position (from 0; -1 none), normal and texture
  // coordinate (-1: none). Per triangle: its material (an index in
  // matNames; kInherit: the one in use where the piece starts).
  std::vector<int32_t> idx, nidx, tidx, mat;
  // The faces' sides, 2 position indices each (as `idx`).
  std::vector<int32_t> edges;
  std::vector<std::string> matNames;
  std::vector<std::string> mtlLibs;
  // An "o" / "g" line: a new mesh from triangle `tri`, side `edge` on.
  struct Begin {
    size_t tri = 0, edge = 0;
    std::string name;
  };
  std::vector<Begin> begins;
  // Relative indices: the slot (kind in the low 2 bits: 0 idx, 1 nidx,
  // 2 tidx, 3 edges); the value there counts from the piece's start.
  std::vector<uint64_t> relative;
  int32_t endMaterial = kInherit;  // the material in use where the piece ends
  bool cancelled = false;
  static constexpr int32_t kInherit = -2;
};

void readObjPiece(ObjPiece& pc, const CancelFn& cancel, bool withMaterials) {
  std::vector<long> face, faceN, faceT;
  std::vector<uint8_t> faceRel;  // per corner: which of the three were relative (bits 0, 1, 2)
  std::unordered_map<std::string, int> matIds;
  int32_t curMaterial = ObjPiece::kInherit;
  const char* p = pc.begin;
  const char* end = pc.end;
  uint32_t lines = 0;
  auto push = [&](std::vector<int32_t>& list, long v, bool rel, int kind) {
    if (rel) pc.relative.push_back(uint64_t(list.size()) << 2 | uint64_t(kind));
    list.push_back(v >= INT32_MIN && v <= INT32_MAX ? static_cast<int32_t>(v) : -1);
  };
  while (p < end) {
    if ((++lines & 0xFFFF) == 0 && cancel && cancel()) {
      pc.cancelled = true;
      return;
    }
    const char* lineEnd = static_cast<const char*>(std::memchr(p, '\n', end - p));
    if (!lineEnd) lineEnd = end;
    while (p < lineEnd && isSpace(*p)) ++p;
    const ptrdiff_t len = lineEnd - p;
    if (len > 2 && p[0] == 'v' && isSpace(p[1])) {
      const char* q = p + 2;
      float v[3];
      for (float& x : v) x = parseFloat(q, lineEnd);
      pc.pos.emplace_back(v[0], v[1], v[2]);
    } else if (len > 3 && p[0] == 'v' && p[1] == 'n' && isSpace(p[2])) {
      const char* q = p + 3;
      float v[3];
      for (float& x : v) x = parseFloat(q, lineEnd);
      pc.nrm.emplace_back(v[0], v[1], v[2]);
    } else if (withMaterials && len > 3 && p[0] == 'v' && p[1] == 't' && isSpace(p[2])) {
      const char* q = p + 3;
      const float u = parseFloat(q, lineEnd);
      const float v = parseFloat(q, lineEnd);
      pc.tex.emplace_back(u, 1.0f - v);  // (OBJ's origin is the picture's bottom left)
    } else if (len > 2 && (p[0] == 'o' || p[0] == 'g') && isSpace(p[1])) {
      const char* q = p + 2;
      const char* e = lineEnd;
      while (e > q && isSpace(e[-1])) --e;
      pc.begins.push_back({pc.idx.size() / 3, pc.edges.size(), std::string(q, e)});
    } else if (len > 7 && std::strncmp(p, "usemtl", 6) == 0 && isSpace(p[6])) {
      const char* q = p + 7;
      const char* e = lineEnd;
      while (e > q && isSpace(e[-1])) --e;
      const auto ins = matIds.emplace(std::string(q, e), static_cast<int>(pc.matNames.size()));
      if (ins.second) pc.matNames.push_back(ins.first->first);
      curMaterial = ins.first->second;
    } else if (withMaterials && len > 7 && std::strncmp(p, "mtllib", 6) == 0 && isSpace(p[6])) {
      pc.mtlLibs.push_back(restOfLine(p + 7, lineEnd));
    } else if (len > 2 && p[0] == 'f' && isSpace(p[1])) {
      // "f 1 2 3", "f 1/1 2/2", "f 1//1", "f 1/1/1", "f -3 -2 -1".
      face.clear();
      faceN.clear();
      faceT.clear();
      faceRel.clear();
      const char* q = p + 2;
      const long np = static_cast<long>(pc.pos.size()), nn = static_cast<long>(pc.nrm.size());
      const long nt = static_cast<long>(pc.tex.size());
      while (q < lineEnd) {
        while (q < lineEnd && isSpace(*q)) ++q;
        if (q >= lineEnd) break;
        bool ok = false;
        const long idx = parseLong(q, lineEnd, ok);
        if (!ok) break;
        uint8_t rel = idx < 0 ? 1 : 0;
        face.push_back(idx < 0 ? np + idx : idx - 1);
        long n = -1, t = -1;
        if (q < lineEnd && *q == '/') {
          ++q;
          if (q < lineEnd && *q != '/') {
            const long ti = parseLong(q, lineEnd, ok);
            if (ok) {
              t = ti < 0 ? nt + ti : ti - 1;
              if (ti < 0) rel |= 4;
            }
          }
          if (q < lineEnd && *q == '/') {
            ++q;
            const long ni = parseLong(q, lineEnd, ok);
            if (ok) {
              n = ni < 0 ? nn + ni : ni - 1;
              if (ni < 0) rel |= 2;
            }
          }
        }
        faceN.push_back(n);
        faceT.push_back(t);
        faceRel.push_back(rel);
        while (q < lineEnd && !isSpace(*q)) ++q;
      }
      if (face.size() >= 3) {
        // Its sides, as the file has them (the fan below cuts it into triangles).
        for (size_t k = 0; k < face.size(); ++k) {
          const size_t k1 = (k + 1) % face.size();
          push(pc.edges, face[k], faceRel[k] & 1, 3);
          push(pc.edges, face[k1], faceRel[k1] & 1, 3);
        }
        for (size_t k = 2; k < face.size(); ++k) {
          for (size_t i : {size_t(0), k - 1, k}) {
            push(pc.idx, face[i], faceRel[i] & 1, 0);
            push(pc.nidx, faceN[i], faceRel[i] & 2, 1);
            if (withMaterials) push(pc.tidx, faceT[i], faceRel[i] & 4, 2);
          }
          if (withMaterials) pc.mat.push_back(curMaterial);
        }
      }
    }
    p = lineEnd + 1;
  }
  pc.endMaterial = curMaterial;
}

// Runs fn(0..count-1) on the machine's threads but one (the UI's), each
// index once. The helpers run at the calling thread's priority: the
// library's background reading, lowered, stays out of the window's way.
template <typename Fn>
void parallelFor(size_t count, Fn fn) {
  const unsigned cores = std::thread::hardware_concurrency();
  const size_t threads = std::min<size_t>(count, cores > 2 ? cores - 1 : 1);
  if (threads <= 1) {
    for (size_t i = 0; i < count; ++i) fn(i);
    return;
  }
  std::atomic<size_t> next{0};
  std::exception_ptr failure;
  std::mutex failureLock;
  auto work = [&] {
    try {
      for (size_t i; (i = next++) < count;) fn(i);
    } catch (...) {
      std::lock_guard<std::mutex> lock(failureLock);
      if (!failure) failure = std::current_exception();
      next = count;
    }
  };
  const int priority = GetThreadPriority(GetCurrentThread());
  std::vector<std::thread> pool;
  for (size_t t = 1; t < threads; ++t) {
    pool.emplace_back([&work, priority] {
      if (priority != THREAD_PRIORITY_ERROR_RETURN) SetThreadPriority(GetCurrentThread(), priority);
      work();
    });
  }
  work();
  for (std::thread& t : pool) t.join();
  if (failure) std::rethrow_exception(failure);  // (bad_alloc: loadModel's message)
}

bool joinObj(std::vector<ObjPiece>& pieces, Model& out, const CancelFn& cancel,
             const std::filesystem::path& sourcePath, bool withMaterials);

// Pieces of about 32 MB (gObjPieceBytes; a small file: one), several per
// thread so that they finish together.
size_t objPieceBytes() { return std::max<size_t>(gObjPieceBytes, 1); }

bool loadObj(const char* data, size_t size, Model& out, const CancelFn& cancel,
             const std::filesystem::path& sourcePath, bool withMaterials) {
  const size_t kPiece = objPieceBytes();
  std::vector<ObjPiece> pieces;
  for (const char* p = data; p < data + size;) {
    const char* e = p + std::min<size_t>(kPiece, data + size - p);
    if (e < data + size) {
      const char* nl = static_cast<const char*>(std::memchr(e, '\n', data + size - e));
      e = nl ? nl + 1 : data + size;
    }
    pieces.emplace_back();
    pieces.back().begin = p;
    pieces.back().end = e;
    p = e;
  }
  parallelFor(pieces.size(), [&](size_t i) { readObjPiece(pieces[i], cancel, withMaterials); });
  return joinObj(pieces, out, cancel, sourcePath, withMaterials);
}

// The same straight from the file: each thread reads its piece into a
// buffer of its own, reads it, and lets it go. (Mapping the file whole
// costs as much again to take down as it takes to read.)
// Piece i starts after the first line end at or past i * kPiece - 1 (the
// first at 0), so that each piece finds its own ends with no word from the
// others. False with `error` empty: cancelled.
bool loadObjFile(const std::filesystem::path& path, Model& out, std::string& error, const CancelFn& cancel,
                 bool withMaterials) {
  uint64_t size = 0;
  {
    std::error_code ec;
    size = std::filesystem::file_size(path, ec);
    if (ec) {
      error = "Couldn't read the file.";
      return false;
    }
  }
  const uint64_t kPiece = objPieceBytes();
  const size_t count = static_cast<size_t>((size + kPiece - 1) / kPiece);
  std::vector<ObjPiece> pieces(count);
  std::atomic<bool> readFailed{false};
  parallelFor(count, [&](size_t i) {
    if (readFailed) return;
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (f == INVALID_HANDLE_VALUE) {
      readFailed = true;
      return;
    }
    // From a byte before the piece (its line end, if there) on, to past the
    // piece's end until a line ends there too (or the file does).
    const uint64_t from = i == 0 ? 0 : i * kPiece - 1;
    const uint64_t nominalEnd = std::min(size, (i + 1) * kPiece);
    std::string buf;
    uint64_t want = std::min(size, nominalEnd + 65536) - from;
    auto readMore = [&](uint64_t upTo) {
      // (in reads of at most 1 GB: ReadFile takes a 32-bit count)
      while (buf.size() < upTo) {
        const size_t at = buf.size();
        const DWORD n = static_cast<DWORD>(std::min<uint64_t>(upTo - at, uint64_t(1) << 30));
        buf.resize(at + n);
        OVERLAPPED ov = {};
        const uint64_t offset = from + at;
        ov.Offset = static_cast<DWORD>(offset);
        ov.OffsetHigh = static_cast<DWORD>(offset >> 32);
        DWORD got = 0;
        if (!ReadFile(f, buf.data() + at, n, &got, &ov) || got != n) return false;
      }
      return true;
    };
    bool ok = readMore(want);
    // The end: past the first line end at or after nominalEnd - 1.
    size_t end = 0;
    if (ok) {
      if (nominalEnd >= size) {
        end = buf.size();
      } else {
        size_t scan = static_cast<size_t>(nominalEnd - 1 - from);
        for (;;) {
          const char* nl = static_cast<const char*>(std::memchr(buf.data() + scan, '\n', buf.size() - scan));
          if (nl) {
            end = static_cast<size_t>(nl - buf.data()) + 1;
            break;
          }
          if (from + buf.size() >= size) {
            end = buf.size();
            break;
          }
          scan = buf.size();
          want = std::min<uint64_t>(size - from, buf.size() * uint64_t(2));
          if (!(ok = readMore(want))) break;
        }
      }
    }
    CloseHandle(f);
    if (!ok) {
      readFailed = true;
      return;
    }
    // The start: past the first line end at or after `from`.
    size_t start = 0;
    if (i > 0) {
      const char* nl = static_cast<const char*>(std::memchr(buf.data(), '\n', end));
      start = nl ? static_cast<size_t>(nl - buf.data()) + 1 : end;  // (none: a line longer than the piece)
    }
    ObjPiece& pc = pieces[i];
    pc.begin = buf.data() + start;
    pc.end = buf.data() + std::max(start, end);
    readObjPiece(pc, cancel, withMaterials);
    pc.begin = pc.end = nullptr;  // (the buffer goes now)
  });
  if (readFailed) {
    error = "Couldn't read the file.";
    return false;
  }
  return joinObj(pieces, out, cancel, path, withMaterials);
}

bool joinObj(std::vector<ObjPiece>& pieces, Model& out, const CancelFn& cancel,
             const std::filesystem::path& sourcePath, bool withMaterials) {
  for (const ObjPiece& pc : pieces) {
    if (pc.cancelled) return false;
  }

  // The file's lists whole, and each piece's relative indices made absolute.
  std::vector<size_t> posBase(pieces.size()), nrmBase(pieces.size()), texBase(pieces.size());
  size_t np = 0, nn = 0, nt = 0;
  for (size_t i = 0; i < pieces.size(); ++i) {
    posBase[i] = np, nrmBase[i] = nn, texBase[i] = nt;
    np += pieces[i].pos.size(), nn += pieces[i].nrm.size(), nt += pieces[i].tex.size();
  }
  std::vector<glm::vec3> pos(np), nrm(nn);
  std::vector<glm::vec2> tex(nt);
  parallelFor(pieces.size(), [&](size_t i) {
    ObjPiece& pc = pieces[i];
    std::copy(pc.pos.begin(), pc.pos.end(), pos.begin() + posBase[i]);
    std::copy(pc.nrm.begin(), pc.nrm.end(), nrm.begin() + nrmBase[i]);
    std::copy(pc.tex.begin(), pc.tex.end(), tex.begin() + texBase[i]);
    std::vector<glm::vec3>().swap(pc.pos);
    std::vector<glm::vec3>().swap(pc.nrm);
    std::vector<glm::vec2>().swap(pc.tex);
    for (uint64_t r : pc.relative) {
      const size_t slot = static_cast<size_t>(r >> 2);
      int32_t* v = nullptr;
      size_t base = 0;
      switch (r & 3) {
        case 0: v = &pc.idx[slot], base = posBase[i]; break;
        case 1: v = &pc.nidx[slot], base = nrmBase[i]; break;
        case 2: v = &pc.tidx[slot], base = texBase[i]; break;
        default: v = &pc.edges[slot], base = posBase[i]; break;
      }
      const int64_t a = int64_t(*v) + int64_t(base);
      *v = a >= 0 && a <= INT32_MAX ? static_cast<int32_t>(a) : -1;
    }
  });

  // The materials in the order the file first uses them; each piece's own
  // numbers to those.
  std::unordered_map<std::string, int> materials;
  std::vector<std::string> materialNames;
  std::vector<std::vector<int32_t>> pieceMat(pieces.size());
  std::vector<int32_t> startMat(pieces.size());
  int32_t curMaterial = -1;
  for (size_t i = 0; i < pieces.size(); ++i) {
    startMat[i] = curMaterial;
    for (const std::string& name : pieces[i].matNames) {
      const auto ins = materials.emplace(name, static_cast<int>(materialNames.size()));
      if (ins.second) materialNames.push_back(name);
      pieceMat[i].push_back(ins.first->second);
    }
    // (the one in use where the piece ends: what the next one starts with)
    if (pieces[i].endMaterial != ObjPiece::kInherit) curMaterial = pieceMat[i][pieces[i].endMaterial];
  }
  out.materials = static_cast<int>(materials.size());
  // A material's picture: only then the texture coordinates are kept.
  bool anyPicture = false;
  if (withMaterials && !materialNames.empty()) {
    // The libraries' entries for the materials the faces use (one the
    // libraries don't have, or no library at all: plain grey, named).
    const std::filesystem::path dir = sourcePath.parent_path();
    std::unordered_map<std::string, MtlEntry> mtl;
    for (const ObjPiece& pc : pieces) {
      for (const std::string& lib : pc.mtlLibs) {
        // (usually one name; several are separated by spaces)
        std::vector<std::filesystem::path> files;
        if (const std::filesystem::path whole = findTextureFile(lib, dir); !whole.empty()) {
          files.push_back(whole);
        } else {
          for (const std::string& w : splitWords(lib)) {
            if (const std::filesystem::path f = findTextureFile(w, dir); !f.empty()) files.push_back(f);
          }
        }
        for (const std::filesystem::path& f : files) {
          std::string text;
          if (readFile(f, text)) parseMtl(text, f.parent_path(), mtl);
        }
      }
    }
    TextureSet textures{out, {}};
    for (const std::string& name : materialNames) {
      if (cancel && cancel()) return false;
      Material m;
      m.name = name;
      const auto it = mtl.find(name);
      if (it != mtl.end()) {
        m.color = glm::vec4(it->second.kd, std::clamp(it->second.alpha, 0.0f, 1.0f));
        m.texture = textures.file(it->second.map);
      }
      anyPicture |= m.texture >= 0;
      out.materialList.push_back(std::move(m));
    }
  }

  // The meshes: from each "o" / "g" line to the next, across pieces. A line
  // before any face only names the mesh to come.
  struct Span {
    size_t piece, tri0, tri1, edge0, edge1;
  };
  struct Raw {
    std::string name;
    std::vector<Span> spans;
    size_t tris = 0;
  };
  std::vector<Raw> raws;
  auto begin = [&](std::string name) {
    if (!raws.empty() && raws.back().tris == 0) {
      if (!name.empty()) raws.back().name = std::move(name);
      return;
    }
    raws.push_back({std::move(name), {}, 0});
  };
  for (size_t i = 0; i < pieces.size(); ++i) {
    const ObjPiece& pc = pieces[i];
    size_t tri = 0, edge = 0;
    auto take = [&](size_t triEnd, size_t edgeEnd) {
      if (triEnd == tri && edgeEnd == edge) return;
      if (raws.empty()) begin("");
      raws.back().spans.push_back({i, tri, triEnd, edge, edgeEnd});
      raws.back().tris += triEnd - tri;
      tri = triEnd, edge = edgeEnd;
    };
    for (const ObjPiece::Begin& b : pc.begins) {
      take(b.tri, b.edge);
      begin(b.name);
    }
    take(pc.idx.size() / 3, pc.edges.size());
  }

  // Each mesh with its own positions (those its triangles use, in the order
  // they first come), meshes in parallel.
  out.meshes.resize(raws.size());
  std::atomic<bool> stop{false};
  parallelFor(raws.size(), [&](size_t r) {
    if (stop) return;
    if (cancel && cancel()) {
      stop = true;
      return;
    }
    const Raw& raw = raws[r];
    SubMesh& m = out.meshes[r];
    m.name = raw.name;
    // (a triangle with a corner out of the file's positions is dropped)
    auto valid = [&](const ObjPiece& pc, size_t t) {
      for (size_t c = t * 3; c < t * 3 + 3; ++c) {
        if (pc.idx[c] < 0 || static_cast<size_t>(pc.idx[c]) >= np) return false;
      }
      return true;
    };
    int64_t lo = INT64_MAX, hi = -1;
    size_t corners = 0;
    for (const Span& s : raw.spans) {
      const ObjPiece& pc = pieces[s.piece];
      for (size_t t = s.tri0; t < s.tri1; ++t) {
        if (!valid(pc, t)) continue;
        corners += 3;
        for (size_t c = t * 3; c < t * 3 + 3; ++c) lo = std::min<int64_t>(lo, pc.idx[c]), hi = std::max<int64_t>(hi, pc.idx[c]);
      }
    }
    if (corners == 0) return;
    // Over the range of positions it uses (a mesh's own are mostly together).
    std::vector<uint32_t> remap(static_cast<size_t>(hi - lo + 1), UINT32_MAX);
    m.indices.reserve(corners);
    bool allNormals = true, anyUv = false;
    for (const Span& s : raw.spans) {
      const ObjPiece& pc = pieces[s.piece];
      for (size_t t = s.tri0; t < s.tri1; ++t) {
        if (!valid(pc, t)) continue;
        for (size_t c = t * 3; c < t * 3 + 3; ++c) {
          uint32_t& to = remap[static_cast<size_t>(pc.idx[c] - lo)];
          if (to == UINT32_MAX) {
            to = static_cast<uint32_t>(m.positions.size());
            m.positions.push_back(pos[static_cast<size_t>(pc.idx[c])]);
          }
          m.indices.push_back(to);
          allNormals &= pc.nidx[c] >= 0 && static_cast<size_t>(pc.nidx[c]) < nn;
          if (anyPicture || out.uvLayout) anyUv |= pc.tidx[c] >= 0 && static_cast<size_t>(pc.tidx[c]) < nt;
        }
      }
    }
    // (a side's ends are corners of its face's triangles, so remapped; a
    // face dropped for a bad index can leave one out: skipped)
    for (const Span& s : raw.spans) {
      const ObjPiece& pc = pieces[s.piece];
      for (size_t k = s.edge0; k + 1 < s.edge1; k += 2) {
        const int64_t a = pc.edges[k], b = pc.edges[k + 1];
        if (a == b || a < lo || a > hi || b < lo || b > hi) continue;
        const uint32_t ra = remap[static_cast<size_t>(a - lo)], rb = remap[static_cast<size_t>(b - lo)];
        if (ra != UINT32_MAX && rb != UINT32_MAX) m.edges.push_back(ra), m.edges.push_back(rb);
      }
    }
    if (allNormals) m.cornerNormals.reserve(corners);
    if (!out.materialList.empty()) m.triMaterials.reserve(corners / 3);
    if (anyUv) m.cornerUVs.reserve(corners);
    for (const Span& s : raw.spans) {
      const ObjPiece& pc = pieces[s.piece];
      for (size_t t = s.tri0; t < s.tri1; ++t) {
        if (!valid(pc, t)) continue;
        for (size_t c = t * 3; c < t * 3 + 3; ++c) {
          if (allNormals) m.cornerNormals.push_back(nrm[static_cast<size_t>(pc.nidx[c])]);
          if (anyUv) {
            const int32_t ti = pc.tidx[c];
            m.cornerUVs.push_back(ti >= 0 && static_cast<size_t>(ti) < nt ? tex[static_cast<size_t>(ti)] : glm::vec2(0.0f));
          }
        }
        if (!out.materialList.empty()) {
          const int32_t k = pc.mat[t];
          m.triMaterials.push_back(k == ObjPiece::kInherit ? startMat[s.piece] : pieceMat[s.piece][k]);
        }
      }
    }
  });
  if (stop) return false;
  // (meshes whose every triangle was dropped)
  out.meshes.erase(std::remove_if(out.meshes.begin(), out.meshes.end(), [](const SubMesh& m) { return m.indices.empty(); }),
                   out.meshes.end());
  return true;
}

bool loadObj(const std::string& s, Model& out, const CancelFn& cancel, const std::filesystem::path& sourcePath,
             bool withMaterials) {
  return loadObj(s.data(), s.size(), out, cancel, sourcePath, withMaterials);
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

ufbx_load_opts fbxOptions(const CancelFn& cancel, bool animation, bool materials) {
  ufbx_load_opts opts = {};
  opts.target_axes = ufbx_axes_right_handed_y_up;
  opts.target_unit_meters = 1.0f;
  opts.space_conversion = UFBX_SPACE_CONVERSION_MODIFY_GEOMETRY;
  opts.generate_missing_normals = true;
  opts.ignore_animation = !animation;
  // (so a node's world is its parents' times its own TRS: what the rig composes)
  if (animation) opts.inherit_mode_handling = UFBX_INHERIT_MODE_HANDLING_COMPENSATE;
  opts.ignore_embedded = !materials;  // (packed-in textures: only when they're shown)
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

std::string fbxString(const ufbx_string& s) { return std::string(s.data, s.length); }

// A material's base color (its PBR one, which ufbx fills from the classic
// diffuse too) times its factor, its opacity and its picture.
Material fbxMaterial(const ufbx_material* m, TextureSet& textures, const std::filesystem::path& dir) {
  Material r;
  r.name = fbxString(m->name);
  const ufbx_material_map& base = m->pbr.base_color;
  const ufbx_material_map& diffuse = m->fbx.diffuse_color;
  const ufbx_material_map& color = base.has_value || !diffuse.has_value ? base : diffuse;
  if (color.has_value) {
    r.color = glm::vec4(color.value_vec3.x, color.value_vec3.y, color.value_vec3.z, 1.0f);
    if (color.value_components >= 4) r.color.a = color.value_vec4.w;
  }
  if (m->pbr.base_factor.has_value) r.color = glm::vec4(glm::vec3(r.color) * m->pbr.base_factor.value_real, r.color.a);
  if (m->pbr.opacity.has_value) r.color.a *= m->pbr.opacity.value_real;
  r.color = glm::clamp(r.color, 0.0f, 1.0f);
  const ufbx_texture* t = base.texture ? base.texture : diffuse.texture;
  if (t && t->type != UFBX_TEXTURE_FILE) t = t->file_textures.count ? t->file_textures.data[0] : nullptr;
  if (t) {
    const std::string key = fbxString(t->filename).empty() ? fbxString(t->relative_filename) : fbxString(t->filename);
    r.texture = textures.get("fbx:" + key + "#" + std::to_string(t->content.size), [&]() -> TexturePtr {
      if (t->content.size) {
        if (TexturePtr img = decodeTexture(t->content.data, t->content.size)) return img;
      }
      for (const ufbx_string* name : {&t->filename, &t->absolute_filename, &t->relative_filename}) {
        if (TexturePtr img = readTexture(findTextureFile(fbxString(*name), dir))) return img;
      }
      return nullptr;
    });
  }
  return r;
}

// The scene's meshes into `out`; the scene freed. `dir`: the file's folder
// (its textures are looked for there too).
bool fbxScene(ufbx_scene* scene, const ufbx_error& err, Model& out, std::string& error, bool animation, bool materials,
              const std::filesystem::path& dir) {
  if (!scene) {
    error = err.type == UFBX_ERROR_CANCELLED
                ? kCancelled
                : std::string("Couldn't read the FBX: ") + std::string(err.description.data, err.description.length);
    return false;
  }
  out.materials = static_cast<int>(scene->materials.count);
  out.metric = true;
  if (materials && scene->materials.count) {
    TextureSet textures{out, {}};
    for (size_t i = 0; i < scene->materials.count; ++i) {
      out.materialList.push_back(fbxMaterial(scene->materials.data[i], textures, dir));
    }
  }
  std::vector<int> rigIndex;
  if (animation) out.rig = fbxRig(scene, rigIndex);
  Rig* rig = out.rig.get();
  std::vector<uint32_t> tri;
  for (size_t i = 0; i < scene->nodes.count; ++i) {
    const ufbx_node* node = scene->nodes.data[i];
    const ufbx_mesh* mesh = node->mesh;
    if (!mesh || mesh->faces.count == 0) continue;
    // With the materials: each face's (the node's own list first: an
    // instance can have its own), and the corners' UVs.
    const bool withMaterials = !out.materialList.empty();
    const bool uvs = (withMaterials || out.uvLayout) && mesh->vertex_uv.exists;
    auto faceMaterial = [&](size_t f) -> int32_t {
      const uint32_t k = mesh->face_material.count > f ? mesh->face_material.data[f] : 0;
      const ufbx_material* mat = k < node->materials.count  ? node->materials.data[k]
                                 : k < mesh->materials.count ? mesh->materials.data[k]
                                                             : nullptr;
      return mat && mat->typed_id < out.materialList.size() ? static_cast<int32_t>(mat->typed_id) : -1;
    };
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
      const int32_t material = withMaterials ? faceMaterial(f) : -1;
      for (uint32_t t = 0; t < n; ++t) {
        uint32_t c[3] = {tri[t * 3], tri[t * 3 + 1], tri[t * 3 + 2]};
        if (det < 0.0) std::swap(c[1], c[2]);
        if (withMaterials) sm.triMaterials.push_back(material);
        for (uint32_t k : c) {
          if (uvs) {
            const ufbx_vec2 uv = ufbx_get_vertex_vec2(&mesh->vertex_uv, k);
            sm.cornerUVs.emplace_back(static_cast<float>(uv.x), 1.0f - static_cast<float>(uv.y));
          }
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

bool loadFbx(const std::string& s, Model& out, std::string& error, const CancelFn& cancel, bool animation,
             bool materials, const std::filesystem::path& sourcePath) {
  const ufbx_load_opts opts = fbxOptions(cancel, animation, materials);
  ufbx_error err;
  return fbxScene(ufbx_load_memory(s.data(), s.size(), &opts, &err), err, out, error, animation, materials,
                  sourcePath.parent_path());
}

bool loadFbxFile(const std::string& utf8Path, Model& out, std::string& error, const CancelFn& cancel, bool animation,
                 bool materials) {
  const ufbx_load_opts opts = fbxOptions(cancel, animation, materials);
  ufbx_error err;
  return fbxScene(ufbx_load_file_len(utf8Path.data(), utf8Path.size(), &opts, &err), err, out, error, animation,
                  materials, std::filesystem::u8path(utf8Path).parent_path());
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

std::string base64Decode(const char* s, size_t n) {
  auto value = [](char c) -> int {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+' || c == '-') return 62;
    if (c == '/' || c == '_') return 63;
    return -1;
  };
  std::string out;
  out.reserve(n / 4 * 3);
  uint32_t acc = 0;
  int bits = 0;
  for (size_t i = 0; i < n; ++i) {
    const int v = value(s[i]);
    if (v < 0) continue;  // (padding, line breaks)
    acc = (acc << 6) | static_cast<uint32_t>(v);
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      out.push_back(static_cast<char>((acc >> bits) & 0xFF));
    }
  }
  return out;
}

// The texture view that colors a material: metal-rough's base color, or
// spec-gloss's diffuse. Null: none.
const cgltf_texture_view* gltfColorView(const cgltf_material& m) {
  if (m.has_pbr_metallic_roughness && m.pbr_metallic_roughness.base_color_texture.texture) {
    return &m.pbr_metallic_roughness.base_color_texture;
  }
  if (m.has_pbr_specular_glossiness && m.pbr_specular_glossiness.diffuse_texture.texture) {
    return &m.pbr_specular_glossiness.diffuse_texture;
  }
  return nullptr;
}

// An image's picture: in a buffer (GLB), a data: URI, or a file next to the .gltf.
TexturePtr gltfImage(const cgltf_image* img, const std::filesystem::path& dir) {
  if (img->buffer_view) {
    const uint8_t* bytes = cgltf_buffer_view_data(img->buffer_view);
    return bytes ? decodeTexture(bytes, img->buffer_view->size) : nullptr;
  }
  if (!img->uri) return nullptr;
  const std::string uri = img->uri;
  if (uri.rfind("data:", 0) == 0) {
    const size_t comma = uri.find(',');
    if (comma == std::string::npos || uri.find(";base64") > comma) return nullptr;
    const std::string bytes = base64Decode(uri.data() + comma + 1, uri.size() - comma - 1);
    return decodeTexture(bytes.data(), bytes.size());
  }
  std::vector<char> name(uri.begin(), uri.end());
  name.push_back('\0');
  cgltf_decode_uri(name.data());  // ("my%20file.png")
  return readTexture(findTextureFile(name.data(), dir));
}

Material gltfMaterial(const cgltf_data* data, const cgltf_material& m, TextureSet& textures,
                      const std::filesystem::path& dir) {
  Material r;
  r.name = m.name ? m.name : "";
  r.color = glm::vec4(1.0f);  // (the spec's default)
  if (m.has_pbr_metallic_roughness) {
    r.color = glm::make_vec4(m.pbr_metallic_roughness.base_color_factor);
  } else if (m.has_pbr_specular_glossiness) {
    r.color = glm::make_vec4(m.pbr_specular_glossiness.diffuse_factor);
  }
  r.color = glm::clamp(r.color, 0.0f, 1.0f);
  if (const cgltf_texture_view* v = gltfColorView(m)) {
    const cgltf_texture* t = v->texture;
    const cgltf_image* img = t->image ? t->image : (t->has_webp ? t->webp_image : nullptr);
    if (img) {
      r.texture = textures.get("gltf:" + std::to_string(cgltf_image_index(data, img)),
                               [&] { return gltfImage(img, dir); });
    }
  }
  if (m.alpha_mode == cgltf_alpha_mode_mask) r.alphaCutoff = m.alpha_cutoff;
  return r;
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
    // With the materials: per vertex its texture coordinates (the set the
    // primitive's color texture reads, its transform applied).
    const bool withMaterials = !out.materialList.empty();
    bool anyUv = false;
    std::vector<glm::vec2> uvs;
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
      int32_t material = -1;
      if (withMaterials || out.uvLayout) {
        if (withMaterials && prim.material) material = static_cast<int32_t>(cgltf_material_index(data, prim.material));
        const cgltf_texture_view* view = withMaterials && prim.material ? gltfColorView(*prim.material) : nullptr;
        const int set = view ? (view->has_transform && view->transform.has_texcoord ? view->transform.texcoord
                                                                                     : view->texcoord)
                             : 0;
        // (no picture: the first set, for the UV view)
        const cgltf_accessor* ta = view || out.uvLayout ? cgltf_find_accessor(&prim, cgltf_attribute_type_texcoord, set)
                                                        : nullptr;
        anyUv |= ta != nullptr;
        // (KHR_texture_transform: offset, then rotation, then scale)
        const bool xf = view && view->has_transform;
        const float cr = xf ? std::cos(view->transform.rotation) : 1.0f, sr = xf ? std::sin(view->transform.rotation) : 0.0f;
        for (cgltf_size v = 0; v < pa->count; ++v) {
          float t[2] = {0, 0};
          if (ta) cgltf_accessor_read_float(ta, v, t, 2);
          if (xf) {
            const float u = t[0] * view->transform.scale[0], w = t[1] * view->transform.scale[1];
            t[0] = view->transform.offset[0] + cr * u + sr * w;
            t[1] = view->transform.offset[1] - sr * u + cr * w;
          }
          uvs.emplace_back(t[0], t[1]);
        }
      }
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
        if (withMaterials) sm.triMaterials.push_back(material);
      }
    }
    if (allNormals) {
      sm.cornerNormals.reserve(sm.indices.size());
      for (uint32_t i : sm.indices) sm.cornerNormals.push_back(normals[i]);
    }
    if (anyUv && uvs.size() == sm.positions.size()) {
      sm.cornerUVs.reserve(sm.indices.size());
      for (uint32_t i : sm.indices) sm.cornerUVs.push_back(uvs[i]);
    }
    if (!sm.indices.empty()) out.meshes.push_back(std::move(sm));
  }
  for (cgltf_size i = 0; i < node->children_count; ++i) gltfNode(data, node->children[i], out, draco, rigIndex);
}

// `path` locates external buffers (.bin); empty — only embedded ones (GLB,
// data: URIs) can be read.
bool loadGltf(const std::string& bytes, const std::filesystem::path& path, Model& out, std::string& error,
              bool animation, bool materials) {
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
  if (materials && data->materials_count) {
    TextureSet textures{out, {}};
    for (cgltf_size i = 0; i < data->materials_count; ++i) {
      out.materialList.push_back(gltfMaterial(data, data->materials[i], textures, path.parent_path()));
    }
  }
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
  // A big mesh in blocks on all the threads (each corner is worked out on its own).
  constexpr size_t kBlock = size_t(1) << 18;
  auto blocks = [&](size_t n, auto fn) {
    if (n <= kBlock * 2) return fn(size_t(0), n);
    parallelFor((n + kBlock - 1) / kBlock, [&](size_t b) { fn(b * kBlock, std::min(n, (b + 1) * kBlock)); });
  };
  std::vector<glm::vec3> face(triCount);
  blocks(triCount, [&](size_t from, size_t to) {
    for (size_t t = from; t < to; ++t) {
      const glm::vec3& a = m.positions[m.indices[t * 3]];
      const glm::vec3& b = m.positions[m.indices[t * 3 + 1]];
      const glm::vec3& c = m.positions[m.indices[t * 3 + 2]];
      face[t] = glm::cross(b - a, c - a);  // length = 2 * area
    }
  });
  // Faces round each vertex (CSR).
  std::vector<uint32_t> start(m.positions.size() + 1, 0), ring(m.indices.size());
  for (uint32_t v : m.indices) ++start[v + 1];
  for (size_t i = 1; i < start.size(); ++i) start[i] += start[i - 1];
  std::vector<uint32_t> fill(start.begin(), start.end() - 1);
  for (size_t i = 0; i < m.indices.size(); ++i) ring[fill[m.indices[i]]++] = static_cast<uint32_t>(i / 3);
  const float cosLimit = std::cos(glm::radians(angleDeg));
  std::vector<glm::vec3> out(m.indices.size());
  blocks(m.indices.size(), [&](size_t from, size_t to) {
    for (size_t i = from; i < to; ++i) {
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
  });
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
size_t gObjPieceBytes = size_t(32) << 20;

bool isOutOfMemoryError(const std::string& error) {
  return error.rfind("The file is too big for the free memory", 0) == 0 || error.rfind("Not enough memory", 0) == 0;
}

namespace {
// Loading takes several times the file's size in memory, with the render
// mesh built after (measured: 4.5-8x for STL; an OBJ, being text, about
// 1.4x: 3.7 GB for one of 2.7 GB and 20 million triangles). A file that
// wouldn't fit in the free RAM isn't started: past that Windows swaps, and
// the whole machine freezes until the process is killed.
uint64_t memoryFactor(const std::string& lowerExt) { return lowerExt == ".obj" ? 2 : 8; }

bool fitsInMemory(uint64_t needBytes) {
  MEMORYSTATUSEX ms = {};
  ms.dwLength = sizeof ms;
  if (!GlobalMemoryStatusEx(&ms)) return true;
  return needBytes <= ms.ullAvailPhys / 10 * 8;  // up to 80% of what's free
}
}  // namespace

static bool loadModelUnchecked(const std::string& utf8Path, Model& out, std::string& error, const CancelFn& cancel,
                               bool animation, bool materials, bool uvs);

bool loadModel(const std::string& utf8Path, Model& out, std::string& error, const CancelFn& cancel, bool animation,
               bool materials, bool uvs) {
  try {
    return loadModelUnchecked(utf8Path, out, error, cancel, animation, materials || uvs, uvs);
  } catch (const std::bad_alloc&) {
    out = Model();
    error = "Not enough memory to open this file.";
    return false;
  }
}

static bool loadModelUnchecked(const std::string& utf8Path, Model& out, std::string& error, const CancelFn& cancel,
                               bool animation, bool materials, bool uvs) {
  out = Model();
  out.uvLayout = uvs;
  const std::filesystem::path path = std::filesystem::u8path(utf8Path);
  {
    std::error_code ec;
    const uint64_t bytes = std::filesystem::file_size(path, ec);
    const uint64_t need = bytes * memoryFactor(lowerExt(path));
    if (!ec && !fitsInMemory(need)) {
      error = "The file is too big for the free memory (needs about " + std::to_string(need >> 20) +
              " MB). Close other programs and try again.";
      return false;
    }
  }
  if (lowerExt(path) == ".fbx") {
    if (!std::filesystem::exists(path)) {
      error = "Couldn't read the file.";
      return false;
    }
    return loadFbxFile(utf8Path, out, error, cancel, animation, materials) && checkModel(out, error);
  }
  if (lowerExt(path) == ".obj") {
    // Read in pieces on all the threads, never whole in memory.
    if (!loadObjFile(path, out, error, cancel, materials)) {
      if (error.empty()) error = kCancelled;
      return false;
    }
    return checkModel(out, error);
  }
  std::string data;
  if (!readFile(path, data)) {
    error = "Couldn't read the file.";
    return false;
  }
  return loadModelFromMemory(data, lowerExt(path), out, error, path, cancel, animation, materials, uvs);
}

bool loadModelFromMemory(const std::string& data, const std::string& ext, Model& out, std::string& error,
                         const std::filesystem::path& sourcePath, const CancelFn& cancel, bool animation,
                         bool materials, bool uvs) {
  out = Model();
  out.uvLayout = uvs;
  materials |= uvs;
  if (ext == ".gltf" || ext == ".glb") {
    if (!loadGltf(data, sourcePath, out, error, animation, materials)) return false;
  } else if (ext == ".obj") {
    if (!loadObj(data, out, cancel, sourcePath, materials)) {
      error = kCancelled;
      return false;
    }
  } else if (ext == ".stl") {
    if (!loadStl(data, out, cancel)) {
      error = kCancelled;
      return false;
    }
  } else if (ext == ".fbx") {
    if (!loadFbx(data, out, error, cancel, animation, materials, sourcePath)) return false;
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

namespace {
// One mesh of the model made ready to draw, its indices counted from its own
// first vertex (buildRenderMesh puts them one after another).
struct MeshChunk {
  std::vector<float> vertices, uvs, skinWeights;
  std::vector<uint16_t> skinSlots;
  std::vector<uint32_t> indices, edges, uvEdges;
  RenderMesh::Part part;
};

// A big list sorted on all the threads (std::execution::par), a small one
// on this one.
void sortKeys(std::vector<uint64_t>& keys) {
  if (keys.size() > (size_t(1) << 20)) {
    std::sort(std::execution::par, keys.begin(), keys.end());
  } else {
    std::sort(keys.begin(), keys.end());
  }
}

void buildChunk(const Model& model, const SubMesh& m, float smoothAngleDeg, bool withEdges, bool skinned,
                bool withUvs, MeshChunk& c) {
  const bool withMaterials = !model.materialList.empty();
  const bool hasSkin = skinned && m.skinSlots.size() == m.positions.size() && m.skinWeights.size() == m.positions.size();
  const std::vector<glm::vec3> computed =
      m.cornerNormals.size() == m.indices.size() ? std::vector<glm::vec3>() : smoothCornerNormals(m, smoothAngleDeg);
  const std::vector<glm::vec3>& normals = computed.empty() ? m.cornerNormals : computed;
  const size_t triCount = m.indices.size() / 3;
  const bool hasMaterials = withMaterials && m.triMaterials.size() == triCount;
  const bool hasUvs = withUvs && m.cornerUVs.size() == m.indices.size();
  // The triangles in material order (a counting sort, stable: the file's
  // order within a material).
  std::vector<uint32_t> order(triCount);
  if (hasMaterials) {
    const int32_t nm = static_cast<int32_t>(model.materialList.size());
    auto key = [&](size_t t) {
      const int32_t k = m.triMaterials[t];
      return static_cast<size_t>(k >= 0 && k < nm ? k + 1 : 0);
    };
    std::vector<uint32_t> start(static_cast<size_t>(nm) + 2, 0);
    for (size_t t = 0; t < triCount; ++t) ++start[key(t) + 1];
    for (size_t k = 1; k < start.size(); ++k) start[k] += start[k - 1];
    for (size_t t = 0; t < triCount; ++t) order[start[key(t)]++] = static_cast<uint32_t>(t);
  } else {
    for (size_t t = 0; t < triCount; ++t) order[t] = static_cast<uint32_t>(t);
  }
  RenderMesh::Part& part = c.part;
  part.name = m.name;
  part.min = glm::vec3(FLT_MAX);
  part.max = glm::vec3(-FLT_MAX);
  c.indices.reserve(m.indices.size());
  // (a vertex per position, and an eighth more where normals split; past
  // that the vector grows)
  c.vertices.reserve((m.positions.size() + m.positions.size() / 8) * 6);
  // One output vertex per (position, normal, uv): corners of a position
  // are chained from head[position]; equal ones share the vertex.
  std::vector<uint32_t> head(m.positions.size(), UINT32_MAX), next;
  for (uint32_t t : order) {
    if (withMaterials) {
      const int32_t mat = hasMaterials && m.triMaterials[t] >= 0 &&
                                  m.triMaterials[t] < static_cast<int32_t>(model.materialList.size())
                              ? m.triMaterials[t]
                              : -1;
      if (part.groups.empty() || part.groups.back().material != mat) {
        RenderMesh::Group g;
        g.firstIndex = static_cast<uint32_t>(c.indices.size());
        g.material = mat;
        part.groups.push_back(g);
      }
      part.groups.back().indexCount += 3;
    }
    for (size_t i = t * size_t(3); i < t * size_t(3) + 3; ++i) {
      const uint32_t p = m.indices[i];
      const glm::vec3& n = normals[i];
      const glm::vec2 uv = hasUvs ? m.cornerUVs[i] : glm::vec2(0.0f);
      uint32_t found = UINT32_MAX;
      for (uint32_t v = head[p]; v != UINT32_MAX; v = next[v]) {
        const float* q = &c.vertices[size_t(v) * 6 + 3];
        if (q[0] == n.x && q[1] == n.y && q[2] == n.z &&
            (!withUvs || (c.uvs[size_t(v) * 2] == uv.x && c.uvs[size_t(v) * 2 + 1] == uv.y))) {
          found = v;
          break;
        }
      }
      if (found == UINT32_MAX) {
        found = static_cast<uint32_t>(next.size());
        next.push_back(head[p]);
        head[p] = found;
        const glm::vec3& pos = m.positions[p];
        c.vertices.insert(c.vertices.end(), {pos.x, pos.y, pos.z, n.x, n.y, n.z});
        if (withUvs) c.uvs.insert(c.uvs.end(), {uv.x, uv.y});
        if (skinned) {
          const glm::u16vec4 sl = hasSkin ? m.skinSlots[p] : glm::u16vec4(0);
          const glm::vec4 w = hasSkin ? m.skinWeights[p] : glm::vec4(0.0f);
          c.skinSlots.insert(c.skinSlots.end(), {sl.x, sl.y, sl.z, sl.w});
          c.skinWeights.insert(c.skinWeights.end(), {w.x, w.y, w.z, w.w});
        }
        part.min = glm::min(part.min, pos);
        part.max = glm::max(part.max, pos);
      }
      c.indices.push_back(found);
    }
  }
  part.indexCount = static_cast<uint32_t>(c.indices.size());
  if (part.indexCount == 0 || !withEdges) return;
  // The wireframe: the file's polygon sides (or the triangles' when it has
  // none), each once — between positions, drawn from a vertex of each.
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
  sortKeys(keys);
  keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
  c.edges.reserve(keys.size() * 2);
  for (uint64_t k : keys) {
    c.edges.push_back(head[static_cast<uint32_t>(k >> 32)]);
    c.edges.push_back(head[static_cast<uint32_t>(k)]);
  }
  part.edgeCount = static_cast<uint32_t>(c.edges.size());
  if (!model.uvLayout || !hasUvs) return;
  // The UV layout's wireframe: the same sides, now between the vertices
  // (each corner's, so a seam's two sides lie apart), each once. The
  // triangles in blocks on all the threads.
  const size_t outTris = c.indices.size() / 3;
  constexpr size_t kBlock = size_t(1) << 17;
  const size_t blocks = (outTris + kBlock - 1) / kBlock;
  std::vector<std::vector<uint64_t>> found(blocks);
  auto sides = [&](size_t b) {
    std::vector<uint64_t>& out = found[b];
    out.reserve(std::min(outTris, (b + 1) * kBlock) * 3 - b * kBlock * 3);
    for (size_t j = b * kBlock; j < std::min(outTris, (b + 1) * kBlock); ++j) {
      const size_t t = order[j];
      for (size_t k = 0; k < 3; ++k) {
        const uint32_t pa = m.indices[t * 3 + k], pb = m.indices[t * 3 + (k + 1) % 3];
        if (pa == pb) continue;
        const uint64_t side = pa < pb ? (uint64_t(pa) << 32 | pb) : (uint64_t(pb) << 32 | pa);
        if (polys && !std::binary_search(keys.begin(), keys.end(), side)) continue;  // (a diagonal)
        const uint32_t va = c.indices[j * 3 + k], vb = c.indices[j * 3 + (k + 1) % 3];
        out.push_back(va < vb ? (uint64_t(va) << 32 | vb) : (uint64_t(vb) << 32 | va));
      }
    }
  };
  if (blocks > 1) {
    parallelFor(blocks, sides);
  } else if (blocks == 1) {
    sides(0);
  }
  size_t total = 0;
  for (const auto& f : found) total += f.size();
  std::vector<uint64_t> uvKeys;
  uvKeys.reserve(total);
  for (auto& f : found) {
    uvKeys.insert(uvKeys.end(), f.begin(), f.end());
    f = std::vector<uint64_t>();
  }
  sortKeys(uvKeys);
  uvKeys.erase(std::unique(uvKeys.begin(), uvKeys.end()), uvKeys.end());
  c.uvEdges.reserve(uvKeys.size() * 2);
  for (uint64_t k : uvKeys) {
    c.uvEdges.push_back(static_cast<uint32_t>(k >> 32));
    c.uvEdges.push_back(static_cast<uint32_t>(k));
  }
  part.uvEdgeCount = static_cast<uint32_t>(c.uvEdges.size());
}

// `to` with `from` after it, each value plus `add`.
void appendOffset(std::vector<uint32_t>& to, const std::vector<uint32_t>& from, uint32_t add) {
  const size_t at = to.size();
  to.resize(at + from.size());
  for (size_t i = 0; i < from.size(); ++i) to[at + i] = from[i] + add;
}
}  // namespace

RenderMesh buildRenderMesh(const Model& model, float smoothAngleDeg, bool withEdges) {
  RenderMesh rm;
  // Animated: each vertex carries its position's slots (a mesh without them: weight 0, stays put).
  const bool skinned = model.rig && !model.rig->empty() &&
                       std::any_of(model.meshes.begin(), model.meshes.end(),
                                   [](const SubMesh& m) { return !m.skinSlots.empty(); });
  // With materials: each part's triangles in runs of one material, and the
  // texture coordinates when there's a picture to put on (or the UV view
  // asked for them).
  const bool withMaterials = !model.materialList.empty();
  const bool withUvs = ((withMaterials && !model.textures.empty()) || model.uvLayout) &&
                       std::any_of(model.meshes.begin(), model.meshes.end(),
                                   [](const SubMesh& m) { return !m.cornerUVs.empty(); });
  if (withMaterials) {
    rm.materials = model.materialList;
    rm.textures = model.textures;
  }
  // The meshes on all the threads, then one after another.
  std::vector<MeshChunk> chunks(model.meshes.size());
  parallelFor(model.meshes.size(), [&](size_t i) {
    buildChunk(model, model.meshes[i], smoothAngleDeg, withEdges, skinned, withUvs, chunks[i]);
  });
  size_t vertexFloats = 0, indexCount = 0, edgeCount = 0, uvEdgeCount = 0;
  for (const MeshChunk& c : chunks) {
    if (c.part.indexCount == 0) continue;
    vertexFloats += c.vertices.size(), indexCount += c.indices.size(), edgeCount += c.edges.size();
    uvEdgeCount += c.uvEdges.size();
  }
  rm.vertices.reserve(vertexFloats);
  rm.indices.reserve(indexCount);
  rm.edges.reserve(edgeCount);
  rm.uvEdges.reserve(uvEdgeCount);
  if (withUvs) rm.uvs.reserve(vertexFloats / 3);
  if (skinned) rm.skinSlots.reserve(vertexFloats / 6 * 4), rm.skinWeights.reserve(vertexFloats / 6 * 4);
  rm.min = glm::vec3(FLT_MAX);
  rm.max = glm::vec3(-FLT_MAX);
  for (MeshChunk& c : chunks) {
    if (c.part.indexCount == 0) continue;
    const uint32_t base = static_cast<uint32_t>(rm.vertices.size() / 6);
    RenderMesh::Part part = std::move(c.part);
    part.firstIndex = static_cast<uint32_t>(rm.indices.size());
    for (RenderMesh::Group& g : part.groups) g.firstIndex += part.firstIndex;
    part.firstEdge = static_cast<uint32_t>(rm.edges.size());
    part.firstUvEdge = static_cast<uint32_t>(rm.uvEdges.size());
    appendOffset(rm.uvEdges, c.uvEdges, base);
    rm.vertices.insert(rm.vertices.end(), c.vertices.begin(), c.vertices.end());
    rm.uvs.insert(rm.uvs.end(), c.uvs.begin(), c.uvs.end());
    rm.skinSlots.insert(rm.skinSlots.end(), c.skinSlots.begin(), c.skinSlots.end());
    rm.skinWeights.insert(rm.skinWeights.end(), c.skinWeights.begin(), c.skinWeights.end());
    appendOffset(rm.indices, c.indices, base);
    appendOffset(rm.edges, c.edges, base);
    c = MeshChunk();  // (its memory back as soon as it's copied)
    rm.min = glm::min(rm.min, part.min);
    rm.max = glm::max(rm.max, part.max);
    rm.parts.push_back(std::move(part));
  }
  if (rm.parts.empty()) rm.min = rm.max = glm::vec3(0.0f);
  return rm;
}

RenderMesh layoutOnTable(std::vector<RenderMesh>& meshes, const std::vector<std::string>& names, bool inPlace) {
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
  glm::vec3 center(totalW * 0.5f, 0.0f, totalD * 0.5f);
  if (inPlace) {
    std::fill(offset.begin(), offset.end(), glm::vec3(0.0f));
    center = glm::vec3(0.0f);
  }
  // One mesh of them all; each model one part.
  size_t vtx = 0, idx = 0;
  bool anyUvs = false;
  for (const RenderMesh& m : meshes) vtx += m.vertices.size(), idx += m.indices.size(), anyUvs |= !m.uvs.empty();
  out.vertices.reserve(vtx);
  out.indices.reserve(idx);
  if (anyUvs) out.uvs.reserve(vtx / 3);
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
    // Its materials after the others' (their pictures too), each of its
    // meshes' runs into this one part.
    if (anyUvs) {
      if (m.uvs.size() == m.vertices.size() / 3) {
        out.uvs.insert(out.uvs.end(), m.uvs.begin(), m.uvs.end());
      } else {
        out.uvs.resize(out.uvs.size() + m.vertices.size() / 3, 0.0f);
      }
    }
    const int32_t firstMaterial = static_cast<int32_t>(out.materials.size());
    const int firstTexture = static_cast<int>(out.textures.size());
    for (Material mat : m.materials) {
      if (mat.texture >= 0) mat.texture += firstTexture;
      out.materials.push_back(std::move(mat));
    }
    out.textures.insert(out.textures.end(), m.textures.begin(), m.textures.end());
    for (const RenderMesh::Part& mp : m.parts) {
      for (RenderMesh::Group g : mp.groups) {
        g.firstIndex += part.firstIndex;
        if (g.material >= 0) g.material += firstMaterial;
        part.groups.push_back(g);
      }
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

SetLoad loadModelsAsParts(const std::vector<std::string>& paths, const std::vector<int64_t>& sizes,
                          const std::vector<std::string>& names, bool inPlace, int threads, int64_t budgetBytes,
                          std::atomic<int>* done, const CancelFn& cancel) {
  SetLoad out;
  const size_t n = paths.size();
  std::vector<RenderMesh> meshes(n);
  std::vector<ModelStats> stats(n);
  std::vector<char> ok(n, 0);
  std::mutex mu;
  std::condition_variable cv;
  size_t next = 0;
  int64_t inFlight = 0;
  bool oom = false;
  auto sizeOf = [&](size_t i) { return i < sizes.size() ? std::max<int64_t>(sizes[i], 0) : 0; };
  auto worker = [&] {
    for (;;) {
      size_t i = 0;
      int64_t bytes = 0;
      {
        std::unique_lock<std::mutex> lock(mu);
        // The next model, once there's room for it in the budget (or nothing else is being read).
        cv.wait(lock, [&] { return next >= n || oom || inFlight == 0 || inFlight + sizeOf(next) <= budgetBytes; });
        if (next >= n || oom) return;
        i = next++;
        bytes = sizeOf(i);
        inFlight += bytes;
      }
      if (!(cancel && cancel())) {
        try {
          Model model;
          std::string err;
          if (loadModel(paths[i], model, err, cancel, false, true)) {
            meshes[i] = buildRenderMesh(model);
            stats[i] = modelStats(model, meshes[i]);
            ok[i] = 1;
          }
        } catch (const std::bad_alloc&) {
          std::lock_guard<std::mutex> lock(mu);
          oom = true;
        } catch (...) {
          // (this one is left out)
        }
      }
      if (done) ++*done;
      {
        std::lock_guard<std::mutex> lock(mu);
        inFlight -= bytes;
      }
      cv.notify_all();
    }
  };
  const int count = std::clamp(threads, 1, static_cast<int>(std::max<size_t>(n, 1)));
  std::vector<std::thread> pool;
  for (int t = 1; t < count; ++t) pool.emplace_back(worker);
  worker();
  for (std::thread& t : pool) t.join();
  if (oom) {
    out.outOfMemory = true;
    return out;
  }
  if (cancel && cancel()) return out;
  // The ones read, in the set's order, one mesh of them.
  std::vector<RenderMesh> shown;
  std::vector<std::string> shownNames;
  bool metric = true;
  for (size_t i = 0; i < n; ++i) {
    if (!ok[i]) {
      ++out.failed;
      continue;
    }
    out.total.triangles += stats[i].triangles;
    out.total.vertices += stats[i].vertices;
    out.total.materials += stats[i].materials;
    metric &= stats[i].metric;
    shown.push_back(std::move(meshes[i]));
    shownNames.push_back(i < names.size() ? names[i] : std::string());
  }
  out.total.parts = static_cast<int>(shown.size());
  try {
    out.mesh = layoutOnTable(shown, shownNames, inPlace);
  } catch (const std::bad_alloc&) {
    out.mesh = RenderMesh();
    out.outOfMemory = true;
    return out;
  }
  out.total.size = out.mesh.max - out.mesh.min;
  out.total.metric = metric && out.total.parts > 0;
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

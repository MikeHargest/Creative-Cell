// STEP (ISO 10303-21, AP203 / AP214 / AP242) read by hand: the file's
// B-rep solids are cut into triangles here, no CAD kernel.
//
//  1. The text: entities "#12=NAME(args);" and complex ones "#12=(A(..)B(..));".
//  2. Geometry: points and frames; curves (line, circle, ellipse, B-spline,
//     polyline) and surfaces (plane, cylinder, cone, sphere, torus,
//     revolution, extrusion, B-spline, offset), each with its own (u, v).
//  3. Edges are cut once (both faces share their points: no cracks). Each
//     face's loops go into the surface's (u, v): seams of round surfaces,
//     poles and cone tips handled; the polygon with its holes is
//     triangulated (ear clipping), and triangles are split where the
//     surface bends away from them.
//  4. Assemblies: parts placed by their transforms, named after their
//     products; the unit to meters, Z up to Y up.
// The wireframe gets the B-rep's own edges.
#include "formats.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

#include <glm/glm.hpp>

namespace {
using sv = std::string_view;
using glm::dmat4;
using glm::dvec2;
using glm::dvec3;
using glm::dvec4;
constexpr double kPi = 3.14159265358979323846;
constexpr double kTwoPi = 2.0 * kPi;

// Into (-pi, pi].
double wrapAngle(double a) {
  a = std::fmod(a, kTwoPi);
  if (a > kPi) a -= kTwoPi;
  if (a <= -kPi) a += kTwoPi;
  return a;
}

bool isBlank(char c) { return static_cast<unsigned char>(c) <= ' '; }
bool isWordChar(char c) {
  return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
}

// =====================================================================
// 1. The file
// =====================================================================
struct Val {
  enum Kind : uint8_t { Null, Num, Ref, Str, Enum, List };
  Kind kind = Null;
  uint32_t a = 0, b = 0;  // Str / Enum: offset, length in the text; List: first, count in the pool
  double num = 0.0;       // Num; Ref: the id
};
const Val kNull{};

struct Part {
  sv name;
  uint32_t args = 0;  // a List in the pool
};

struct Ent {
  uint32_t first = 0, count = 0;  // its parts (one, or several for a complex entity)
};

struct StepFile {
  sv src;
  std::vector<Val> pool;
  std::vector<Part> parts;
  std::vector<Ent> ents;
  std::vector<int64_t> ids;     // entity -> its id
  std::vector<uint32_t> index;  // id -> entity + 1 (0: none)

  const Ent* ent(int64_t id) const {
    if (id <= 0 || id >= static_cast<int64_t>(index.size()) || !index[static_cast<size_t>(id)]) return nullptr;
    return &ents[index[static_cast<size_t>(id)] - 1];
  }
  sv type(const Ent& e) const { return e.count == 1 ? parts[e.first].name : sv(); }
  // The arguments of the part named `t` (the entity's own, or one part of a complex one).
  const Val* args(const Ent& e, sv t) const {
    for (uint32_t k = e.first; k < e.first + e.count; ++k) {
      if (parts[k].name == t) return &pool[parts[k].args];
    }
    return nullptr;
  }
  const Val* args(const Ent& e) const { return e.count == 1 ? &pool[parts[e.first].args] : nullptr; }
  bool has(const Ent& e, sv t) const { return args(e, t) != nullptr; }
  const Val& at(const Val* list, size_t i) const {
    if (!list || list->kind != Val::List || i >= list->b) return kNull;
    return pool[list->a + i];
  }
  static size_t size(const Val& v) { return v.kind == Val::List ? v.b : 0; }
  const Val& item(const Val& list, size_t i) const { return i < size(list) ? pool[list.a + i] : kNull; }
  static int64_t ref(const Val& v) { return v.kind == Val::Ref ? static_cast<int64_t>(v.num) : 0; }
  static double num(const Val& v, double fallback = 0.0) { return v.kind == Val::Num ? v.num : fallback; }
  sv text(const Val& v) const { return v.kind == Val::Str || v.kind == Val::Enum ? src.substr(v.a, v.b) : sv(); }
  bool flag(const Val& v, bool fallback = true) const {
    if (v.kind != Val::Enum) return fallback;
    const sv t = text(v);
    return !(t == "F" || t == "FALSE" || t == "f");
  }
  std::string str(const Val& v) const;

  void skip(size_t& i) const {
    const size_t n = src.size();
    for (;;) {
      while (i < n && isBlank(src[i])) ++i;
      if (i + 1 < n && src[i] == '/' && src[i + 1] == '*') {
        const size_t e = src.find("*/", i + 2);
        i = e == sv::npos ? n : e + 2;
        continue;
      }
      return;
    }
  }
  sv word(size_t& i) const {
    const size_t s = i;
    while (i < src.size() && isWordChar(src[i])) ++i;
    return src.substr(s, i - s);
  }
  bool list(size_t& i, Val& out, std::vector<Val>& scratch, int depth);
  bool parse(const CancelFn& cancel, bool& cancelled);
};

bool StepFile::list(size_t& i, Val& out, std::vector<Val>& scratch, int depth) {
  const size_t n = src.size();
  if (depth > 64 || i >= n || src[i] != '(') return false;
  ++i;
  const size_t start = scratch.size();
  for (;;) {
    skip(i);
    if (i >= n) return false;
    const char c = src[i];
    if (c == ')') {
      ++i;
      break;
    }
    if (c == ',') {
      ++i;
      continue;
    }
    Val v;
    if (c == '$' || c == '*') {
      ++i;
    } else if (c == '#') {
      ++i;
      int64_t id = 0;
      const auto r = std::from_chars(src.data() + i, src.data() + n, id);
      i = static_cast<size_t>(r.ptr - src.data());
      v.kind = Val::Ref;
      v.num = static_cast<double>(id);
    } else if (c == '\'') {
      const size_t s = ++i;
      for (;;) {
        const size_t q = src.find('\'', i);
        if (q == sv::npos) return false;
        if (q + 1 < n && src[q + 1] == '\'') {
          i = q + 2;
          continue;
        }
        v.kind = Val::Str;
        v.a = static_cast<uint32_t>(s);
        v.b = static_cast<uint32_t>(q - s);
        i = q + 1;
        break;
      }
    } else if (c == '"') {
      const size_t q = src.find('"', i + 1);
      if (q == sv::npos) return false;
      i = q + 1;
    } else if (c == '.' && i + 1 < n && ((src[i + 1] >= 'A' && src[i + 1] <= 'Z') || (src[i + 1] >= 'a' && src[i + 1] <= 'z') || src[i + 1] == '_')) {
      const size_t q = src.find('.', i + 1);
      if (q == sv::npos) return false;
      v.kind = Val::Enum;
      v.a = static_cast<uint32_t>(i + 1);
      v.b = static_cast<uint32_t>(q - i - 1);
      i = q + 1;
    } else if (c == '(') {
      if (!list(i, v, scratch, depth + 1)) return false;
    } else if ((c >= '0' && c <= '9') || c == '-' || c == '+' || c == '.') {
      const char* p = src.data() + i + (c == '+' ? 1 : 0);
      double d = 0.0;
      const auto r = std::from_chars(p, src.data() + n, d);
      if (r.ptr == p) {
        ++i;
        continue;
      }
      i = static_cast<size_t>(r.ptr - src.data());
      v.kind = Val::Num;
      v.num = r.ec == std::errc() ? d : 0.0;
    } else if (isWordChar(c)) {  // a typed value: LENGTH_MEASURE(1.5) is 1.5
      word(i);
      skip(i);
      if (i < n && src[i] == '(') {
        Val inner;
        if (!list(i, inner, scratch, depth + 1)) return false;
        v = inner.b == 1 ? pool[inner.a] : inner;
      }
    } else {
      ++i;
      continue;
    }
    scratch.push_back(v);
  }
  out = Val();
  out.kind = Val::List;
  out.a = static_cast<uint32_t>(pool.size());
  out.b = static_cast<uint32_t>(scratch.size() - start);
  pool.insert(pool.end(), scratch.begin() + static_cast<ptrdiff_t>(start), scratch.end());
  scratch.resize(start);
  return true;
}

bool StepFile::parse(const CancelFn& cancel, bool& cancelled) {
  size_t i = src.find("DATA;");
  if (i == sv::npos) return false;
  i += 5;
  const size_t n = src.size();
  std::vector<Val> scratch;
  pool.reserve(n / 6);
  size_t tick = 0;
  auto toSemicolon = [&] {
    while (i < n && src[i] != ';') {
      if (src[i] == '\'') {  // (a string may hold a ';')
        const size_t q = src.find('\'', i + 1);
        i = q == sv::npos ? n : q + 1;
      } else {
        ++i;
      }
    }
    if (i < n) ++i;
  };
  for (;;) {
    if ((++tick & 0xFFF) == 0 && cancel && cancel()) {
      cancelled = true;
      return false;
    }
    skip(i);
    if (i >= n || src.compare(i, 6, "ENDSEC") == 0) break;
    if (src[i] != '#') {
      toSemicolon();
      continue;
    }
    ++i;
    int64_t id = 0;
    const auto r = std::from_chars(src.data() + i, src.data() + n, id);
    i = static_cast<size_t>(r.ptr - src.data());
    skip(i);
    if (i >= n || src[i] != '=' || id <= 0 || id > 400000000) {
      toSemicolon();
      continue;
    }
    ++i;
    skip(i);
    Ent e;
    e.first = static_cast<uint32_t>(parts.size());
    bool ok = true;
    auto onePart = [&] {
      const sv name = word(i);
      skip(i);
      Val a;
      if (i < n && src[i] == '(') {
        if (!list(i, a, scratch, 0)) return false;
      } else {
        a.kind = Val::List;
      }
      pool.push_back(a);
      parts.push_back({name, static_cast<uint32_t>(pool.size() - 1)});
      return true;
    };
    if (i < n && src[i] == '(') {
      ++i;
      for (;;) {
        skip(i);
        if (i >= n) break;
        if (src[i] == ')') {
          ++i;
          break;
        }
        if (!isWordChar(src[i]) || !onePart()) {
          ok = false;
          break;
        }
      }
    } else {
      ok = onePart();
    }
    toSemicolon();
    if (!ok) {
      parts.resize(e.first);
      continue;
    }
    e.count = static_cast<uint32_t>(parts.size()) - e.first;
    if (static_cast<size_t>(id) >= index.size()) index.resize(static_cast<size_t>(id) + 1 + index.size() / 2, 0);
    index[static_cast<size_t>(id)] = static_cast<uint32_t>(ents.size() + 1);
    ents.push_back(e);
    ids.push_back(id);
  }
  return !ents.empty();
}

void appendUtf8(std::string& out, uint32_t cp) {
  if (cp < 0x80) {
    out += static_cast<char>(cp);
  } else if (cp < 0x800) {
    out += static_cast<char>(0xC0 | cp >> 6);
    out += static_cast<char>(0x80 | (cp & 0x3F));
  } else if (cp < 0x10000) {
    out += static_cast<char>(0xE0 | cp >> 12);
    out += static_cast<char>(0x80 | (cp >> 6 & 0x3F));
    out += static_cast<char>(0x80 | (cp & 0x3F));
  } else {
    out += static_cast<char>(0xF0 | cp >> 18);
    out += static_cast<char>(0x80 | (cp >> 12 & 0x3F));
    out += static_cast<char>(0x80 | (cp >> 6 & 0x3F));
    out += static_cast<char>(0x80 | (cp & 0x3F));
  }
}

// A string's text: '' is ', \X2\...\X0\ is UTF-16, \X4\ UTF-32, \X\hh and \S\c Latin-1.
std::string StepFile::str(const Val& v) const {
  const sv t = text(v);
  std::string out;
  auto hex = [&](size_t at, int digits, uint32_t& cp) {
    if (at + digits > t.size()) return false;
    return std::from_chars(t.data() + at, t.data() + at + digits, cp, 16).ptr == t.data() + at + digits;
  };
  size_t i = 0;
  while (i < t.size()) {
    const char c = t[i];
    if (c == '\'' && i + 1 < t.size() && t[i + 1] == '\'') {
      out += '\'';
      i += 2;
    } else if (c == '\\' && t.compare(i, 4, "\\X2\\") == 0) {
      i += 4;
      uint32_t hi = 0;
      while (i < t.size() && t[i] != '\\') {
        uint32_t cp = 0;
        if (!hex(i, 4, cp)) break;
        i += 4;
        if (cp >= 0xD800 && cp < 0xDC00) {
          hi = cp;
          continue;
        }
        if (cp >= 0xDC00 && cp < 0xE000 && hi) cp = 0x10000 + ((hi - 0xD800) << 10) + (cp - 0xDC00);
        hi = 0;
        appendUtf8(out, cp);
      }
      if (t.compare(i, 4, "\\X0\\") == 0) i += 4;
    } else if (c == '\\' && t.compare(i, 4, "\\X4\\") == 0) {
      i += 4;
      while (i < t.size() && t[i] != '\\') {
        uint32_t cp = 0;
        if (!hex(i, 8, cp)) break;
        i += 8;
        appendUtf8(out, cp);
      }
      if (t.compare(i, 4, "\\X0\\") == 0) i += 4;
    } else if (c == '\\' && t.compare(i, 3, "\\X\\") == 0) {
      uint32_t cp = 0;
      if (hex(i + 3, 2, cp)) appendUtf8(out, cp);
      i += 5;
    } else if (c == '\\' && t.compare(i, 3, "\\S\\") == 0 && i + 3 < t.size()) {
      appendUtf8(out, static_cast<unsigned char>(t[i + 3]) + 128u);
      i += 4;
    } else if (c == '\\' && i + 1 < t.size() && t[i + 1] == '\\') {
      out += '\\';
      i += 2;
    } else {
      out += c;
      ++i;
    }
  }
  return out;
}

// =====================================================================
// 2. Geometry
// =====================================================================
struct Frame {
  dvec3 o{0.0}, x{1, 0, 0}, y{0, 1, 0}, z{0, 0, 1};
  dmat4 matrix() const {
    return dmat4(dvec4(x, 0.0), dvec4(y, 0.0), dvec4(z, 0.0), dvec4(o, 1.0));
  }
};

// A B-spline (rational: control points as (w x, w y, w z, w)), knots spelled out.
struct Spline1 {
  int deg = 0;
  std::vector<dvec4> cp;
  std::vector<double> knots;
  double lo = 0.0, hi = 1.0;
};

int findSpan(const std::vector<double>& U, int deg, int n, double t) {
  // n: control point count; spans deg .. n-1
  if (t >= U[static_cast<size_t>(n)]) {
    int k = n - 1;
    while (k > deg && U[static_cast<size_t>(k)] >= U[static_cast<size_t>(k) + 1]) --k;
    return k;
  }
  if (t <= U[static_cast<size_t>(deg)]) {
    int k = deg;
    while (k < n - 1 && U[static_cast<size_t>(k) + 1] <= U[static_cast<size_t>(deg)]) ++k;
    return k;
  }
  int lo = deg, hi = n;
  while (hi - lo > 1) {
    const int mid = (lo + hi) / 2;
    if (t < U[static_cast<size_t>(mid)]) hi = mid;
    else lo = mid;
  }
  return lo;
}

// de Boor on homogeneous points.
dvec4 deBoor(const dvec4* cps, size_t stride, const std::vector<double>& U, int deg, int n, double t) {
  const int span = findSpan(U, deg, n, t);
  std::array<dvec4, 32> d;
  const int p = std::min(deg, 31);
  for (int j = 0; j <= p; ++j) d[static_cast<size_t>(j)] = cps[static_cast<size_t>(span - p + j) * stride];
  for (int r = 1; r <= p; ++r) {
    for (int j = p; j >= r; --j) {
      const int i = span - p + j;
      const double den = U[static_cast<size_t>(i + p + 1 - r)] - U[static_cast<size_t>(i)];
      const double a = den > 0.0 ? (t - U[static_cast<size_t>(i)]) / den : 0.0;
      d[static_cast<size_t>(j)] = (1.0 - a) * d[static_cast<size_t>(j - 1)] + a * d[static_cast<size_t>(j)];
    }
  }
  return d[static_cast<size_t>(p)];
}

dvec3 fromHomogeneous(const dvec4& h) { return std::abs(h.w) > 1e-300 ? dvec3(h) / h.w : dvec3(h); }

// The knots with their multiplicities spelled out; false when they don't fit the control points.
bool expandKnots(const std::vector<double>& knots, const std::vector<int>& mults, int deg, size_t cps,
                 std::vector<double>& out) {
  out.clear();
  for (size_t k = 0; k < knots.size() && k < mults.size(); ++k) {
    for (int m = 0; m < mults[k] && m < 64; ++m) out.push_back(knots[k]);
  }
  const size_t want = cps + static_cast<size_t>(deg) + 1;
  if (out.size() == want) return true;
  if (out.size() + 2 == want && !out.empty()) {  // (some writers leave out the end knots)
    out.insert(out.begin(), out.front());
    out.push_back(out.back());
    return true;
  }
  return false;
}

struct Curve {
  enum Kind { None, Line, Circle, Ellipse, Spline, Poly } kind = None;
  Frame f;
  double r1 = 0.0, r2 = 0.0;
  dvec3 p{0.0}, d{1, 0, 0};
  Spline1 s;
  std::vector<dvec3> pts;
  mutable std::vector<std::pair<double, dvec3>> seeds;

  bool periodic() const { return kind == Circle || kind == Ellipse; }
  double lo() const { return kind == Spline ? s.lo : 0.0; }
  double hi() const {
    return kind == Spline ? s.hi : kind == Poly ? static_cast<double>(pts.size() - 1) : periodic() ? kTwoPi : 1.0;
  }

  dvec3 at(double t) const {
    switch (kind) {
      case Line: return p + t * d;
      case Circle:
      case Ellipse: return f.o + r1 * std::cos(t) * f.x + r2 * std::sin(t) * f.y;
      case Spline:
        return fromHomogeneous(deBoor(s.cp.data(), 1, s.knots, s.deg, static_cast<int>(s.cp.size()), std::clamp(t, s.lo, s.hi)));
      case Poly: {
        if (pts.empty()) return dvec3(0.0);
        if (pts.size() == 1) return pts[0];
        const double c = std::clamp(t, 0.0, static_cast<double>(pts.size() - 1));
        const size_t k = std::min(static_cast<size_t>(c), pts.size() - 2);
        return glm::mix(pts[k], pts[k + 1], c - static_cast<double>(k));
      }
      default: return dvec3(0.0);
    }
  }

  // The parameter of the curve's point nearest q.
  double param(const dvec3& q) const {
    switch (kind) {
      case Line: return glm::dot(q - p, d);
      case Circle:
      case Ellipse: {
        const dvec3 w = q - f.o;
        double a = std::atan2(glm::dot(w, f.y) / std::max(r2, 1e-300), glm::dot(w, f.x) / std::max(r1, 1e-300));
        if (a < 0.0) a += kTwoPi;
        return a;
      }
      case Spline:
      case Poly: {
        if (seeds.empty()) {
          if (kind == Poly) {
            for (size_t k = 0; k < pts.size(); ++k) seeds.push_back({static_cast<double>(k), pts[k]});
          } else {
            for (size_t k = static_cast<size_t>(s.deg); k + 1 < s.knots.size() && k < s.cp.size(); ++k) {
              const double a = s.knots[k], b = s.knots[k + 1];
              if (b <= a) continue;
              for (int j = 0; j < 8; ++j) {
                const double t = a + (b - a) * j / 8.0;
                seeds.push_back({t, at(t)});
              }
            }
            seeds.push_back({s.hi, at(s.hi)});
          }
        }
        if (seeds.empty()) return lo();
        size_t best = 0;
        double bd = 1e300;
        for (size_t k = 0; k < seeds.size(); ++k) {
          const double dd = glm::dot(seeds[k].second - q, seeds[k].second - q);
          if (dd < bd) bd = dd, best = k;
        }
        double a = seeds[best > 0 ? best - 1 : 0].first;
        double b = seeds[std::min(best + 1, seeds.size() - 1)].first;
        // Golden section on the distance between the neighbors.
        const double g = 0.6180339887498949;
        double x1 = b - g * (b - a), x2 = a + g * (b - a);
        auto dist = [&](double t) {
          const dvec3 e = at(t) - q;
          return glm::dot(e, e);
        };
        double f1 = dist(x1), f2 = dist(x2);
        for (int it = 0; it < 48 && b - a > 1e-12 * (1.0 + std::abs(a)); ++it) {
          if (f1 < f2) {
            b = x2, x2 = x1, f2 = f1;
            x1 = b - g * (b - a), f1 = dist(x1);
          } else {
            a = x1, x1 = x2, f1 = f2;
            x2 = a + g * (b - a), f2 = dist(x2);
          }
        }
        return 0.5 * (a + b);
      }
      default: return 0.0;
    }
  }

  // Straight pieces to start from (then split where they stray more than `tol`).
  int pieces(double a, double b, double tol) const {
    switch (kind) {
      case Line: return 1;
      case Circle:
      case Ellipse: {
        const double r = std::max(r1, r2);
        double step = r > tol ? 2.0 * std::acos(std::clamp(1.0 - tol / r, -1.0, 1.0)) : kPi / 4.0;
        step = std::clamp(step, kPi / 12.0, kPi / 4.0);
        return std::max(1, static_cast<int>(std::ceil(std::abs(b - a) / step - 1e-9)));
      }
      case Spline: {
        int spans = 0;
        for (size_t k = 0; k + 1 < s.knots.size(); ++k) {
          if (s.knots[k + 1] > s.knots[k] && s.knots[k + 1] > std::min(a, b) && s.knots[k] < std::max(a, b)) ++spans;
        }
        return std::clamp(spans * 2, 2, 4000);
      }
      case Poly: return std::max(1, static_cast<int>(std::ceil(std::abs(b - a) - 1e-9)));
      default: return 1;
    }
  }
};

struct Surface {
  enum Kind { None, Plane, Cylinder, Cone, Sphere, Torus, Revolution, Extrusion, Spline, Offset } kind = None;
  Frame f;
  double r = 0.0, r2 = 0.0, tanA = 0.0;
  const Curve* curve = nullptr;
  dvec3 axO{0.0}, axD{0, 0, 1}, refRadial{1, 0, 0};
  dvec3 ext{0, 0, 1};
  int du = 0, dv = 0, nu = 0, nv = 0;
  std::vector<dvec4> cp;  // nu x nv, u major
  std::vector<double> ku, kv;
  const Surface* base = nullptr;
  double dist = 0.0;
  double u0 = 0.0, u1 = 1.0, v0 = 0.0, v1 = 1.0;  // the parameter box (round ones: one turn)
  bool periodicU = false, periodicV = false, boundedV = false;
  double scaleU = 1.0, scaleV = 1.0;  // rough lengths per unit of u, v (for the triangulation's shapes)
  mutable std::vector<std::pair<dvec2, dvec3>> seeds;

  dvec3 at(const dvec2& uv) const {
    const double u = uv.x, v = uv.y;
    const dvec3 er = std::cos(u) * f.x + std::sin(u) * f.y;
    switch (kind) {
      case Plane: return f.o + u * f.x + v * f.y;
      case Cylinder: return f.o + r * er + v * f.z;
      case Cone: return f.o + (r + v * tanA) * er + v * f.z;
      case Sphere: return f.o + r * (std::cos(v) * er + std::sin(v) * f.z);
      case Torus: return f.o + (r + r2 * std::cos(v)) * er + r2 * std::sin(v) * f.z;
      case Revolution: {
        const dvec3 w = curve->at(v) - axO;
        const double c = std::cos(u), s = std::sin(u);
        return axO + w * c + glm::cross(axD, w) * s + axD * glm::dot(axD, w) * (1.0 - c);
      }
      case Extrusion: return curve->at(u) + v * ext;
      case Spline: {
        const double uu = std::clamp(u, u0, u1), vv = std::clamp(v, v0, v1);
        const int spanV = findSpan(kv, dv, nv, vv);
        std::array<dvec4, 32> col;
        const int p = std::min(dv, 31);
        for (int j = 0; j <= p; ++j) {
          const int vi = spanV - p + j;
          col[static_cast<size_t>(j)] = deBoor(cp.data() + vi, static_cast<size_t>(nv), ku, du, nu, uu);
        }
        // de Boor along v over the columns just made (they are the v span's control points).
        for (int rr = 1; rr <= p; ++rr) {
          for (int j = p; j >= rr; --j) {
            const int i = spanV - p + j;
            const double den = kv[static_cast<size_t>(i + p + 1 - rr)] - kv[static_cast<size_t>(i)];
            const double a = den > 0.0 ? (vv - kv[static_cast<size_t>(i)]) / den : 0.0;
            col[static_cast<size_t>(j)] = (1.0 - a) * col[static_cast<size_t>(j - 1)] + a * col[static_cast<size_t>(j)];
          }
        }
        return fromHomogeneous(col[static_cast<size_t>(p)]);
      }
      case Offset: return base->at(uv) + dist * base->normal(uv);
      default: return dvec3(0.0);
    }
  }

  double rangeU() const { return u1 - u0 < 1e200 ? std::max(1.0, u1 - u0) : 1.0; }
  double rangeV() const { return v1 - v0 < 1e200 ? std::max(1.0, v1 - v0) : 1.0; }

  dvec3 numericNormal(const dvec2& uv) const {
    const double hu = 1e-6 * rangeU(), hv = 1e-6 * rangeV();
    double ua = uv.x - hu, ub = uv.x + hu, va = uv.y - hv, vb = uv.y + hv;
    if (kind == Spline) {  // (stay inside the patch)
      if (ua < u0) ua = u0, ub = u0 + 2 * hu;
      if (ub > u1) ub = u1, ua = u1 - 2 * hu;
      if (va < v0) va = v0, vb = v0 + 2 * hv;
      if (vb > v1) vb = v1, va = v1 - 2 * hv;
    }
    const dvec3 su = at({ub, uv.y}) - at({ua, uv.y});
    const dvec3 svv = at({uv.x, vb}) - at({uv.x, va});
    const dvec3 n = glm::cross(su / (ub - ua), svv / (vb - va));
    const double l = glm::length(n);
    const double scale = glm::length(su / (ub - ua)) * glm::length(svv / (vb - va));
    return l > 1e-12 * std::max(scale, 1e-300) && l > 0.0 ? n / l : dvec3(0.0);
  }

  // The direction of Su x Sv (unit), zero where it has none (a pole, a tip).
  dvec3 normal(const dvec2& uv) const {
    const double u = uv.x, v = uv.y;
    const dvec3 er = std::cos(u) * f.x + std::sin(u) * f.y;
    switch (kind) {
      case Plane: return f.z;
      case Cylinder: return er;
      case Cone: {
        const double rad = r + v * tanA;
        if (std::abs(rad) < 1e-12 * std::max(1.0, std::abs(r))) return dvec3(0.0);
        const dvec3 n = glm::normalize(er - tanA * f.z);
        return rad > 0.0 ? n : -n;
      }
      case Sphere:
        if (std::abs(std::cos(v)) < 1e-12) return dvec3(0.0);
        return std::cos(v) * er + std::sin(v) * f.z;
      case Torus:
        // (a torus with a small major radius closes on its axis: a pole there)
        if (std::abs(r + r2 * std::cos(v)) < 1e-9 * std::max(std::abs(r), std::abs(r2))) return dvec3(0.0);
        return std::cos(v) * er + std::sin(v) * f.z;
      case Offset: return base->normal(uv);
      default: return numericNormal(uv);
    }
  }

  bool singular(const dvec2& uv) const { return glm::dot(normal(uv), normal(uv)) < 0.5; }

  dvec2 newton(const dvec3& q, dvec2 uv) const {
    for (int it = 0; it < 24; ++it) {
      const double hu = 1e-7 * rangeU(), hv = 1e-7 * rangeV();
      const dvec3 s = at(uv);
      const dvec3 su = (at({std::min(uv.x + hu, u1), uv.y}) - at({std::max(uv.x - hu, u0), uv.y})) /
                       (std::min(uv.x + hu, u1) - std::max(uv.x - hu, u0));
      const dvec3 sv = (at({uv.x, std::min(uv.y + hv, v1)}) - at({uv.x, std::max(uv.y - hv, v0)})) /
                       (std::min(uv.y + hv, v1) - std::max(uv.y - hv, v0));
      const dvec3 rr = s - q;
      const double a = glm::dot(su, su), b = glm::dot(su, sv), c = glm::dot(sv, sv);
      const double g1 = glm::dot(su, rr), g2 = glm::dot(sv, rr);
      const double det = a * c - b * b;
      dvec2 step;
      if (std::abs(det) > 1e-30 * std::max(1.0, a * c)) {
        step = dvec2((c * g1 - b * g2) / det, (a * g2 - b * g1) / det);
      } else {
        step = dvec2(a > 1e-30 ? g1 / a : 0.0, c > 1e-30 ? g2 / c : 0.0);
      }
      dvec2 next = uv - step;
      if (kind == Spline || boundedV) next.y = std::clamp(next.y, v0, v1);
      if (kind == Spline) next.x = std::clamp(next.x, u0, u1);
      if (glm::length(next - uv) < 1e-12 * (1.0 + glm::length(uv))) {
        uv = next;
        break;
      }
      uv = next;
    }
    return uv;
  }

  // The (u, v) of the surface point nearest q; `hint`: a nearby (u, v) to start from.
  dvec2 uv(const dvec3& q, const dvec2* hint) const {
    const dvec3 w = q - f.o;
    switch (kind) {
      case Plane: return {glm::dot(w, f.x), glm::dot(w, f.y)};
      case Cylinder:
      case Cone: return {std::atan2(glm::dot(w, f.y), glm::dot(w, f.x)), glm::dot(w, f.z)};
      case Sphere: {
        const double x = glm::dot(w, f.x), y = glm::dot(w, f.y), z = glm::dot(w, f.z);
        return {std::atan2(y, x), std::atan2(z, std::sqrt(x * x + y * y))};
      }
      case Torus: {
        const double u = std::atan2(glm::dot(w, f.y), glm::dot(w, f.x));
        const dvec3 er = std::cos(u) * f.x + std::sin(u) * f.y;
        const dvec3 t = w - r * er;
        return {u, std::atan2(glm::dot(t, f.z), glm::dot(t, er))};
      }
      case Revolution: {
        dvec3 rq = q - axO;
        rq -= axD * glm::dot(rq, axD);
        const double u = std::atan2(glm::dot(glm::cross(refRadial, rq), axD), glm::dot(refRadial, rq));
        // Back into the profile's plane, then onto the profile.
        const dvec3 wq = q - axO;
        const double c = std::cos(-u), s = std::sin(-u);
        const dvec3 back = axO + wq * c + glm::cross(axD, wq) * s + axD * glm::dot(axD, wq) * (1.0 - c);
        return {u, curve->param(back)};
      }
      case Extrusion: {
        const double ee = std::max(glm::dot(ext, ext), 1e-300);
        double v = 0.0, u = curve->param(q);
        for (int it = 0; it < 4; ++it) {
          v = glm::dot(q - curve->at(u), ext) / ee;
          u = curve->param(q - v * ext);
        }
        return {u, v};
      }
      case Offset: return base->uv(q, hint);
      case Spline: {
        if (seeds.empty()) {
          const int su = std::clamp((nu - du) * 3, 8, 48), svn = std::clamp((nv - dv) * 3, 8, 48);
          for (int i = 0; i <= su; ++i) {
            for (int j = 0; j <= svn; ++j) {
              const dvec2 p(u0 + (u1 - u0) * i / su, v0 + (v1 - v0) * j / svn);
              seeds.push_back({p, at(p)});
            }
          }
        }
        double bd = 1e300;
        dvec2 start(u0, v0);
        for (const auto& s : seeds) {
          const double d2 = glm::dot(s.second - q, s.second - q);
          if (d2 < bd) bd = d2, start = s.first;
        }
        dvec2 best = newton(q, start);
        if (hint) {
          const dvec2 other = newton(q, *hint);
          if (glm::length(at(other) - q) < glm::length(at(best) - q) * (1.0 + 1e-9)) best = other;
        }
        return best;
      }
      default: return {0.0, 0.0};
    }
  }
};

struct Geo {
  const StepFile& f;
  double angle = 1.0;  // radians per angle unit of the file
  std::unordered_map<int64_t, std::unique_ptr<Curve>> curves;
  std::unordered_map<int64_t, std::unique_ptr<Surface>> surfaces;

  dvec3 point(int64_t id) const {
    const Ent* e = f.ent(id);
    if (!e) return dvec3(0.0);
    const Val* a = f.args(*e, "CARTESIAN_POINT");
    if (!a) {
      if (const Val* vp = f.args(*e, "VERTEX_POINT")) return point(StepFile::ref(f.at(vp, 1)));
      return dvec3(0.0);
    }
    const Val& c = f.at(a, 1);
    dvec3 p(0.0);
    for (size_t k = 0; k < 3 && k < StepFile::size(c); ++k) p[static_cast<int>(k)] = StepFile::num(f.item(c, k));
    return p;
  }

  dvec3 direction(int64_t id, const dvec3& fallback) const {
    const Ent* e = f.ent(id);
    if (!e) return fallback;
    if (const Val* a = f.args(*e, "DIRECTION")) {
      const Val& c = f.at(a, 1);
      dvec3 d(0.0);
      for (size_t k = 0; k < 3 && k < StepFile::size(c); ++k) d[static_cast<int>(k)] = StepFile::num(f.item(c, k));
      const double l = glm::length(d);
      return l > 1e-300 ? d / l : fallback;
    }
    if (const Val* a = f.args(*e, "VECTOR")) return direction(StepFile::ref(f.at(a, 1)), fallback);
    return fallback;
  }

  Frame frame(int64_t id) const {
    Frame fr;
    const Ent* e = f.ent(id);
    if (!e) return fr;
    const Val* a = f.args(*e, "AXIS2_PLACEMENT_3D");
    if (!a) return fr;
    fr.o = point(StepFile::ref(f.at(a, 1)));
    fr.z = direction(StepFile::ref(f.at(a, 2)), dvec3(0, 0, 1));
    dvec3 x = direction(StepFile::ref(f.at(a, 3)), std::abs(fr.z.x) < 0.9 ? dvec3(1, 0, 0) : dvec3(0, 1, 0));
    x -= fr.z * glm::dot(x, fr.z);
    if (glm::length(x) < 1e-12) x = std::abs(fr.z.x) < 0.9 ? dvec3(1, 0, 0) : dvec3(0, 1, 0), x -= fr.z * glm::dot(x, fr.z);
    fr.x = glm::normalize(x);
    fr.y = glm::cross(fr.z, fr.x);
    return fr;
  }

  bool spline1(int deg, const Val& cps, const Val& mults, const Val& knots, const Val* weights, Spline1& s) {
    s.deg = deg;
    if (deg < 1 || deg > 30) return false;
    for (size_t k = 0; k < StepFile::size(cps); ++k) {
      const double w = weights ? StepFile::num(f.item(*weights, k), 1.0) : 1.0;
      s.cp.push_back(dvec4(point(StepFile::ref(f.item(cps, k))) * w, w));
    }
    std::vector<double> kn;
    std::vector<int> ml;
    for (size_t k = 0; k < StepFile::size(knots); ++k) kn.push_back(StepFile::num(f.item(knots, k)));
    for (size_t k = 0; k < StepFile::size(mults); ++k) ml.push_back(static_cast<int>(StepFile::num(f.item(mults, k))));
    if (s.cp.size() < static_cast<size_t>(deg) + 1 || !expandKnots(kn, ml, deg, s.cp.size(), s.knots)) return false;
    s.lo = s.knots[static_cast<size_t>(deg)];
    s.hi = s.knots[s.cp.size()];
    return s.hi > s.lo;
  }

  const Curve* curve(int64_t id, int depth = 0) {
    if (depth > 8) return nullptr;
    const Ent* e = f.ent(id);
    if (!e) return nullptr;
    // Curves that stand for another.
    for (sv alias : {"SURFACE_CURVE", "SEAM_CURVE", "INTERSECTION_CURVE", "BOUNDED_SURFACE_CURVE", "TRIMMED_CURVE"}) {
      if (const Val* a = f.args(*e, alias)) return curve(StepFile::ref(f.at(a, 1)), depth + 1);
    }
    auto it = curves.find(id);
    if (it != curves.end()) return it->second.get();
    auto c = std::make_unique<Curve>();
    if (const Val* a = f.args(*e, "LINE")) {
      c->kind = Curve::Line;
      c->p = point(StepFile::ref(f.at(a, 1)));
      c->d = direction(StepFile::ref(f.at(a, 2)), dvec3(1, 0, 0));
    } else if (const Val* a = f.args(*e, "CIRCLE")) {
      c->kind = Curve::Circle;
      c->f = frame(StepFile::ref(f.at(a, 1)));
      c->r1 = c->r2 = StepFile::num(f.at(a, 2));
    } else if (const Val* a = f.args(*e, "ELLIPSE")) {
      c->kind = Curve::Ellipse;
      c->f = frame(StepFile::ref(f.at(a, 1)));
      c->r1 = StepFile::num(f.at(a, 2));
      c->r2 = StepFile::num(f.at(a, 3));
    } else if (const Val* a = f.args(*e, "POLYLINE")) {
      c->kind = Curve::Poly;
      const Val& pl = f.at(a, 1);
      for (size_t k = 0; k < StepFile::size(pl); ++k) c->pts.push_back(point(StepFile::ref(f.item(pl, k))));
      if (c->pts.size() < 2) c->kind = Curve::None;
    } else if (const Val* a = f.args(*e, "B_SPLINE_CURVE_WITH_KNOTS")) {
      bool ok;
      if (const Val* b = f.args(*e, "B_SPLINE_CURVE")) {  // complex: (deg, cps, ...) apart from (mults, knots, ...)
        ok = spline1(static_cast<int>(StepFile::num(f.at(b, 0))), f.at(b, 1), f.at(a, 0), f.at(a, 1),
                     f.args(*e, "RATIONAL_B_SPLINE_CURVE") ? &f.at(f.args(*e, "RATIONAL_B_SPLINE_CURVE"), 0) : nullptr,
                     c->s);
      } else {
        ok = spline1(static_cast<int>(StepFile::num(f.at(a, 1))), f.at(a, 2), f.at(a, 6), f.at(a, 7), nullptr, c->s);
      }
      c->kind = ok ? Curve::Spline : Curve::None;
    } else if (const Val* a = f.args(*e, "BEZIER_CURVE")) {
      const int deg = static_cast<int>(StepFile::num(f.at(a, 1)));
      const Val& cps = f.at(a, 2);
      for (size_t k = 0; k < StepFile::size(cps); ++k) c->s.cp.push_back(dvec4(point(StepFile::ref(f.item(cps, k))), 1.0));
      if (deg >= 1 && c->s.cp.size() == static_cast<size_t>(deg) + 1) {
        c->s.deg = deg;
        c->s.knots.assign(static_cast<size_t>(deg) + 1, 0.0);
        c->s.knots.insert(c->s.knots.end(), static_cast<size_t>(deg) + 1, 1.0);
        c->s.lo = 0.0, c->s.hi = 1.0;
        c->kind = Curve::Spline;
      }
    }
    if (c->kind == Curve::None) {
      curves[id] = nullptr;
      return nullptr;
    }
    return (curves[id] = std::move(c)).get();
  }

  const Surface* surface(int64_t id, int depth = 0) {
    if (depth > 8) return nullptr;
    auto it = surfaces.find(id);
    if (it != surfaces.end()) return it->second.get();
    const Ent* e = f.ent(id);
    if (!e) return nullptr;
    auto s = std::make_unique<Surface>();
    Surface& S = *s;
    if (const Val* a = f.args(*e, "PLANE")) {
      S.kind = Surface::Plane;
      S.f = frame(StepFile::ref(f.at(a, 1)));
      S.u0 = S.v0 = -1e300, S.u1 = S.v1 = 1e300;
    } else if (const Val* a = f.args(*e, "CYLINDRICAL_SURFACE")) {
      S.kind = Surface::Cylinder;
      S.f = frame(StepFile::ref(f.at(a, 1)));
      S.r = StepFile::num(f.at(a, 2));
      S.periodicU = true;
      S.scaleU = S.r;
    } else if (const Val* a = f.args(*e, "CONICAL_SURFACE")) {
      S.kind = Surface::Cone;
      S.f = frame(StepFile::ref(f.at(a, 1)));
      S.r = StepFile::num(f.at(a, 2));
      S.tanA = std::tan(StepFile::num(f.at(a, 3)) * angle);
      S.periodicU = true;
      S.scaleU = std::max(S.r, 1e-6);
    } else if (const Val* a = f.args(*e, "SPHERICAL_SURFACE")) {
      S.kind = Surface::Sphere;
      S.f = frame(StepFile::ref(f.at(a, 1)));
      S.r = StepFile::num(f.at(a, 2));
      S.periodicU = true;
      S.boundedV = true;
      S.v0 = -kPi / 2, S.v1 = kPi / 2;
      S.scaleU = S.scaleV = S.r;
    } else if (const Val* a = f.args(*e, "TOROIDAL_SURFACE")) {
      S.kind = Surface::Torus;
      S.f = frame(StepFile::ref(f.at(a, 1)));
      S.r = StepFile::num(f.at(a, 2));
      S.r2 = StepFile::num(f.at(a, 3));
      S.periodicU = S.periodicV = true;
      S.scaleU = S.r + S.r2, S.scaleV = S.r2;
    } else if (const Val* a = f.args(*e, "DEGENERATE_TOROIDAL_SURFACE")) {
      S.kind = Surface::Torus;
      S.f = frame(StepFile::ref(f.at(a, 1)));
      S.r = StepFile::num(f.at(a, 2));
      S.r2 = StepFile::num(f.at(a, 3));
      S.periodicU = S.periodicV = true;
      S.scaleU = S.r + S.r2, S.scaleV = S.r2;
    } else if (const Val* a = f.args(*e, "SURFACE_OF_REVOLUTION")) {
      S.kind = Surface::Revolution;
      S.curve = curve(StepFile::ref(f.at(a, 1)));
      const Ent* ax = f.ent(StepFile::ref(f.at(a, 2)));
      const Val* aa = ax ? f.args(*ax, "AXIS1_PLACEMENT") : nullptr;
      if (!S.curve || !aa) {
        S.kind = Surface::None;
      } else {
        S.axO = point(StepFile::ref(f.at(aa, 1)));
        S.axD = direction(StepFile::ref(f.at(aa, 2)), dvec3(0, 0, 1));
        S.periodicU = true;
        if (S.curve->kind != Curve::Line) {
          S.v0 = S.curve->lo(), S.v1 = S.curve->hi(), S.boundedV = true;
        } else {
          S.v0 = -1e300, S.v1 = 1e300;
        }
        // The profile's side of the axis: u = 0.
        for (double t : {0.5, 0.25, 0.75, 0.0, 1.0}) {
          const double tt = S.curve->kind == Curve::Line ? t : S.v0 + (S.v1 - S.v0) * t;
          dvec3 w = S.curve->at(tt) - S.axO;
          w -= S.axD * glm::dot(w, S.axD);
          if (glm::length(w) > 1e-9) {
            S.refRadial = glm::normalize(w);
            break;
          }
        }
        S.u0 = 0.0, S.u1 = kTwoPi;
      }
    } else if (const Val* a = f.args(*e, "SURFACE_OF_LINEAR_EXTRUSION")) {
      S.kind = Surface::Extrusion;
      S.curve = curve(StepFile::ref(f.at(a, 1)));
      const Ent* ve = f.ent(StepFile::ref(f.at(a, 2)));
      const Val* va = ve ? f.args(*ve, "VECTOR") : nullptr;
      if (!S.curve || !va) {
        S.kind = Surface::None;
      } else {
        S.ext = direction(StepFile::ref(f.at(va, 1)), dvec3(0, 0, 1)) * StepFile::num(f.at(va, 2), 1.0);
        S.u0 = S.curve->lo(), S.u1 = S.curve->hi();
        S.v0 = -1e300, S.v1 = 1e300;
      }
    } else if (const Val* a = f.args(*e, "B_SPLINE_SURFACE_WITH_KNOTS")) {
      const Val* b = f.args(*e, "B_SPLINE_SURFACE");
      const Val* rw = f.args(*e, "RATIONAL_B_SPLINE_SURFACE");
      // simple: (name, du, dv, cps, form, uc, vc, si, umult, vmult, uknots, vknots, spec)
      // complex: B_SPLINE_SURFACE(du, dv, cps, ...) and B_SPLINE_SURFACE_WITH_KNOTS(umult, vmult, uknots, vknots, spec)
      const Val* head = b ? b : a;
      const size_t o = b ? 0 : 1;
      S.du = static_cast<int>(StepFile::num(f.at(head, o)));
      S.dv = static_cast<int>(StepFile::num(f.at(head, o + 1)));
      const Val& grid = f.at(head, o + 2);
      const size_t ko = b ? 0 : 8;
      const Val& um = f.at(a, ko), &vm = f.at(a, ko + 1), &uk = f.at(a, ko + 2), &vk = f.at(a, ko + 3);
      const Val* weights = rw ? &f.at(rw, 0) : nullptr;
      S.nu = static_cast<int>(StepFile::size(grid));
      S.nv = S.nu ? static_cast<int>(StepFile::size(f.item(grid, 0))) : 0;
      bool ok = S.du >= 1 && S.dv >= 1 && S.du <= 30 && S.dv <= 30 && S.nu > S.du && S.nv > S.dv;
      for (int i = 0; ok && i < S.nu; ++i) {
        const Val& row = f.item(grid, static_cast<size_t>(i));
        if (static_cast<int>(StepFile::size(row)) != S.nv) {
          ok = false;
          break;
        }
        const Val& wrow = weights ? f.item(*weights, static_cast<size_t>(i)) : kNull;
        for (int j = 0; j < S.nv; ++j) {
          const double w = weights ? StepFile::num(f.item(wrow, static_cast<size_t>(j)), 1.0) : 1.0;
          S.cp.push_back(dvec4(point(StepFile::ref(f.item(row, static_cast<size_t>(j)))) * w, w));
        }
      }
      auto knots = [&](const Val& kn, const Val& ml, int deg, int n, std::vector<double>& out) {
        std::vector<double> k;
        std::vector<int> m;
        for (size_t i = 0; i < StepFile::size(kn); ++i) k.push_back(StepFile::num(f.item(kn, i)));
        for (size_t i = 0; i < StepFile::size(ml); ++i) m.push_back(static_cast<int>(StepFile::num(f.item(ml, i))));
        return expandKnots(k, m, deg, static_cast<size_t>(n), out);
      };
      ok = ok && knots(uk, um, S.du, S.nu, S.ku) && knots(vk, vm, S.dv, S.nv, S.kv);
      if (ok) {
        S.kind = Surface::Spline;
        S.u0 = S.ku[static_cast<size_t>(S.du)], S.u1 = S.ku[static_cast<size_t>(S.nu)];
        S.v0 = S.kv[static_cast<size_t>(S.dv)], S.v1 = S.kv[static_cast<size_t>(S.nv)];
        S.boundedV = true;
        if (!(S.u1 > S.u0) || !(S.v1 > S.v0)) S.kind = Surface::None;
      }
    } else if (const Val* a = f.args(*e, "OFFSET_SURFACE")) {
      S.base = surface(StepFile::ref(f.at(a, 1)), depth + 1);
      if (S.base) {
        S.kind = Surface::Offset;
        S.dist = StepFile::num(f.at(a, 2));
        S.periodicU = S.base->periodicU, S.periodicV = S.base->periodicV, S.boundedV = S.base->boundedV;
        S.u0 = S.base->u0, S.u1 = S.base->u1, S.v0 = S.base->v0, S.v1 = S.base->v1;
        S.scaleU = S.base->scaleU, S.scaleV = S.base->scaleV;
      }
    } else if (const Val* a = f.args(*e, "RECTANGULAR_TRIMMED_SURFACE")) {
      return surface(StepFile::ref(f.at(a, 1)), depth + 1);
    }
    if (S.kind == Surface::None) {
      surfaces[id] = nullptr;
      return nullptr;
    }
    // Lengths per unit of u and v, measured, for the ones without a formula.
    if (S.kind == Surface::Revolution || S.kind == Surface::Extrusion || S.kind == Surface::Spline) {
      const double uc = S.kind == Surface::Revolution ? 0.0 : 0.5 * (S.u0 + S.u1);
      const double vc = S.kind == Surface::Extrusion ? 0.0 : (S.boundedV ? 0.5 * (S.v0 + S.v1) : 0.0);
      const double hu = 1e-4 * std::max(1e-9, S.kind == Surface::Revolution ? 1.0 : S.u1 - S.u0);
      const double hv = 1e-4 * std::max(1e-9, S.boundedV ? S.v1 - S.v0 : 1.0);
      const double lu = glm::length(S.at({uc + hu, vc}) - S.at({uc, vc})) / hu;
      const double lv = glm::length(S.at({uc, vc + hv}) - S.at({uc, vc})) / hv;
      S.scaleU = lu > 1e-12 ? lu : 1.0;
      S.scaleV = lv > 1e-12 ? lv : 1.0;
    }
    return (surfaces[id] = std::move(s)).get();
  }
};

// =====================================================================
// 3. Triangles: a polygon with holes (ear clipping), in a plane
// =====================================================================
double cross2(const dvec2& a, const dvec2& b, const dvec2& c) { return (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x); }

double ringArea(const std::vector<dvec2>& p, const std::vector<int>& ring) {
  double a = 0.0;
  for (size_t i = 0; i < ring.size(); ++i) {
    const dvec2& u = p[static_cast<size_t>(ring[i])];
    const dvec2& v = p[static_cast<size_t>(ring[(i + 1) % ring.size()])];
    a += u.x * v.y - v.x * u.y;
  }
  return 0.5 * a;
}

struct Earcut {
  const std::vector<dvec2>& p;
  struct Node {
    int i, prev, next;
  };
  std::vector<Node> nodes;
  double eps = 0.0;

  int ring(const std::vector<int>& r) {
    const int first = static_cast<int>(nodes.size());
    const int n = static_cast<int>(r.size());
    for (int k = 0; k < n; ++k) nodes.push_back({r[static_cast<size_t>(k)], first + (k + n - 1) % n, first + (k + 1) % n});
    return first;
  }
  const dvec2& at(int node) const { return p[static_cast<size_t>(nodes[static_cast<size_t>(node)].i)]; }

  static bool inside(const dvec2& q, const dvec2& a, const dvec2& b, const dvec2& c) {
    const double d1 = cross2(a, b, q), d2 = cross2(b, c, q), d3 = cross2(c, a, q);
    const bool neg = d1 < 0 || d2 < 0 || d3 < 0, pos = d1 > 0 || d2 > 0 || d3 > 0;
    return !(neg && pos);
  }

  // Joins a hole into the outer chain (a cut from its rightmost point to an outer point it sees).
  bool bridge(int outer, int hole) {
    int m = hole;
    for (int k = nodes[static_cast<size_t>(hole)].next; k != hole; k = nodes[static_cast<size_t>(k)].next) {
      if (at(k).x > at(m).x || (at(k).x == at(m).x && at(k).y < at(m).y)) m = k;
    }
    const dvec2 M = at(m);
    double best = 1e300;
    int cand = -1;
    int k = outer;
    do {
      const int nx = nodes[static_cast<size_t>(k)].next;
      const dvec2 a = at(k), b = at(nx);
      if (((a.y <= M.y && b.y >= M.y) || (b.y <= M.y && a.y >= M.y)) && a.y != b.y) {
        const double x = a.x + (M.y - a.y) * (b.x - a.x) / (b.y - a.y);
        if (x >= M.x - eps && x < best) {
          best = x;
          cand = a.x > b.x ? k : nx;
        }
      }
      k = nx;
    } while (k != outer);
    if (cand < 0) return false;
    // A point inside (M, I, P) is closer to the cut: the one at the smallest angle.
    const dvec2 I(best, M.y), P = at(cand);
    double bestAngle = std::atan2(std::abs(P.y - M.y), P.x - M.x), bestDist = glm::length(P - M);
    const int first = cand;
    k = outer;
    do {
      const dvec2 c = at(k);
      if (k != first && c != P && c != M && c.x >= M.x - eps && inside(c, M, I, P)) {
        const double ang = std::atan2(std::abs(c.y - M.y), c.x - M.x);
        const double dist = glm::length(c - M);
        if (ang < bestAngle - 1e-12 || (std::abs(ang - bestAngle) <= 1e-12 && dist < bestDist)) {
          bestAngle = ang, bestDist = dist;
          cand = k;
        }
      }
      k = nodes[static_cast<size_t>(k)].next;
    } while (k != outer);
    const int c = cand, cn = nodes[static_cast<size_t>(c)].next, h = m, hp = nodes[static_cast<size_t>(m)].prev;
    const int m2 = static_cast<int>(nodes.size());
    nodes.push_back({nodes[static_cast<size_t>(h)].i, hp, m2 + 1});
    nodes.push_back({nodes[static_cast<size_t>(c)].i, m2, cn});
    nodes[static_cast<size_t>(c)].next = h;
    nodes[static_cast<size_t>(h)].prev = c;
    nodes[static_cast<size_t>(hp)].next = m2;
    nodes[static_cast<size_t>(cn)].prev = m2 + 1;
    return true;
  }

  bool isEar(int b) const {
    const int a = nodes[static_cast<size_t>(b)].prev, c = nodes[static_cast<size_t>(b)].next;
    const dvec2 A = at(a), B = at(b), C = at(c);
    if (cross2(A, B, C) <= eps) return false;
    for (int k = nodes[static_cast<size_t>(c)].next; k != a; k = nodes[static_cast<size_t>(k)].next) {
      const dvec2 q = at(k);
      if (q == A || q == B || q == C) continue;
      if (inside(q, A, B, C)) return false;
    }
    return true;
  }

  void run(const std::vector<std::vector<int>>& rings, std::vector<std::array<int, 3>>& out) {
    if (rings.empty() || rings[0].size() < 3) return;
    dvec2 lo(1e300), hi(-1e300);
    for (const auto& r : rings) {
      for (int i : r) lo = glm::min(lo, p[static_cast<size_t>(i)]), hi = glm::max(hi, p[static_cast<size_t>(i)]);
    }
    const double size = std::max(hi.x - lo.x, hi.y - lo.y);
    eps = size * size * 1e-14;
    int outer = ring(rings[0]);
    // Holes from the right, so each cut stays clear of the holes still to come.
    std::vector<std::pair<double, size_t>> order;
    for (size_t h = 1; h < rings.size(); ++h) {
      if (rings[h].size() < 3) continue;
      double mx = -1e300;
      for (int i : rings[h]) mx = std::max(mx, p[static_cast<size_t>(i)].x);
      order.push_back({mx, h});
    }
    std::sort(order.begin(), order.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    for (const auto& [mx, h] : order) {
      const int hs = ring(rings[h]);
      bridge(outer, hs);
    }
    int count = 1;
    for (int k = nodes[static_cast<size_t>(outer)].next; k != outer; k = nodes[static_cast<size_t>(k)].next) ++count;
    int cur = outer, stall = 0;
    auto remove = [&](int b) {
      const int a = nodes[static_cast<size_t>(b)].prev, c = nodes[static_cast<size_t>(b)].next;
      nodes[static_cast<size_t>(a)].next = c;
      nodes[static_cast<size_t>(c)].prev = a;
      --count;
      return c;
    };
    while (count > 3) {
      if (isEar(cur)) {
        out.push_back({nodes[static_cast<size_t>(nodes[static_cast<size_t>(cur)].prev)].i, nodes[static_cast<size_t>(cur)].i,
                       nodes[static_cast<size_t>(nodes[static_cast<size_t>(cur)].next)].i});
        cur = remove(cur);
        stall = 0;
        continue;
      }
      cur = nodes[static_cast<size_t>(cur)].next;
      if (++stall > count) {
        // Stuck: drop a flat corner if there is one, else cut the next convex corner anyway.
        int k = cur, pick = -1;
        do {
          const double ar = cross2(at(nodes[static_cast<size_t>(k)].prev), at(k), at(nodes[static_cast<size_t>(k)].next));
          if (std::abs(ar) <= eps) {
            pick = k;
            break;
          }
          k = nodes[static_cast<size_t>(k)].next;
        } while (k != cur);
        if (pick >= 0) {
          cur = remove(pick);
        } else {
          k = cur;
          do {
            if (cross2(at(nodes[static_cast<size_t>(k)].prev), at(k), at(nodes[static_cast<size_t>(k)].next)) > 0) {
              pick = k;
              break;
            }
            k = nodes[static_cast<size_t>(k)].next;
          } while (k != cur);
          if (pick < 0) return;  // (nothing convex left: give up the rest)
          out.push_back({nodes[static_cast<size_t>(nodes[static_cast<size_t>(pick)].prev)].i, nodes[static_cast<size_t>(pick)].i,
                         nodes[static_cast<size_t>(nodes[static_cast<size_t>(pick)].next)].i});
          cur = remove(pick);
        }
        stall = 0;
      }
    }
    const int a = nodes[static_cast<size_t>(cur)].prev, c = nodes[static_cast<size_t>(cur)].next;
    if (cross2(at(a), at(cur), at(c)) > eps) {
      out.push_back({nodes[static_cast<size_t>(a)].i, nodes[static_cast<size_t>(cur)].i, nodes[static_cast<size_t>(c)].i});
    }
  }
};

// A triangulated polygon made Delaunay (Lawson: a side whose far corner
// falls in the other triangle's circle is turned, till none is; the outline's
// sides stay), then points put inside it one by one (split the
// triangle holding the point, then flip what is no longer Delaunay; the
// polygon's own sides are never flipped). cand: the points to try, in an order
// where each is near the one before; a point too close to a corner or to the
// outline (closer than minDist) is left out. The ones used are appended to p,
// and their indices in cand returned.
std::vector<size_t> insertPoints(std::vector<dvec2>& p, const std::unordered_set<uint64_t>& boundary,
                                 std::vector<std::array<int, 3>>& tris, const std::vector<dvec2>& cand, double minDist) {
  std::vector<size_t> used;
  if (tris.empty()) return used;
  auto key = [](int a, int b) {
    return a < b ? (static_cast<uint64_t>(a) << 32 | static_cast<uint32_t>(b)) : (static_cast<uint64_t>(b) << 32 | static_cast<uint32_t>(a));
  };
  struct T {
    int v[3];
    int nb[3];    // across v[i]-v[i+1]
    bool fix[3];  // that side is the outline
  };
  std::vector<T> t(tris.size());
  {
    std::unordered_map<uint64_t, std::pair<int, int>> side;
    side.reserve(tris.size() * 2);
    for (size_t i = 0; i < tris.size(); ++i) {
      if (cross2(p[static_cast<size_t>(tris[i][0])], p[static_cast<size_t>(tris[i][1])], p[static_cast<size_t>(tris[i][2])]) < 0.0) {
        std::swap(tris[i][1], tris[i][2]);  // (all counterclockwise)
      }
      for (int e = 0; e < 3; ++e) {
        t[i].v[e] = tris[i][static_cast<size_t>(e)];
        t[i].nb[e] = -1;
        const uint64_t k = key(tris[i][static_cast<size_t>(e)], tris[i][static_cast<size_t>((e + 1) % 3)]);
        t[i].fix[e] = boundary.count(k) != 0;
        auto [it, fresh] = side.emplace(k, std::make_pair(static_cast<int>(i), e));
        if (!fresh && it->second.first >= 0) {
          const int o = it->second.first, oe = it->second.second;
          t[i].nb[e] = o;
          t[static_cast<size_t>(o)].nb[oe] = static_cast<int>(i);
          it->second.first = -2;  // (a third use: left alone)
        }
      }
    }
  }
  auto P = [&](int i) -> const dvec2& { return p[static_cast<size_t>(i)]; };
  auto inCircle = [&](int a, int b, int c, int d) {
    const dvec2 A = P(a) - P(d), B = P(b) - P(d), C = P(c) - P(d);
    const double det = glm::dot(A, A) * (B.x * C.y - C.x * B.y) - glm::dot(B, B) * (A.x * C.y - C.x * A.y) +
                       glm::dot(C, C) * (A.x * B.y - B.x * A.y);
    const double scale = glm::dot(A, A) + glm::dot(B, B) + glm::dot(C, C);
    return det > 1e-12 * scale * scale;
  };
  auto repoint = [&](int x, int from, int to) {
    if (x < 0) return;
    for (int& n : t[static_cast<size_t>(x)].nb) {
      if (n == from) n = to;
    }
  };
  // Flips side e of triangle a when the point across it is inside a's circle.
  std::vector<std::pair<int, int>> stack;
  auto legalize = [&]() {
    size_t guard = 0;
    while (!stack.empty() && ++guard < 100000000) {
      auto [a, e] = stack.back();
      stack.pop_back();
      T& A = t[static_cast<size_t>(a)];
      const int b = A.nb[e];
      if (b < 0 || A.fix[e]) continue;
      T& B = t[static_cast<size_t>(b)];
      const int x = A.v[e], y = A.v[(e + 1) % 3], c = A.v[(e + 2) % 3];
      int f = -1;
      for (int k = 0; k < 3; ++k) {
        if (B.v[k] == y && B.v[(k + 1) % 3] == x) f = k;
      }
      if (f < 0) continue;
      const int d = B.v[(f + 2) % 3];
      if (!inCircle(x, y, c, d)) continue;
      if (cross2(P(x), P(d), P(c)) <= 0.0 || cross2(P(d), P(y), P(c)) <= 0.0) continue;
      const int nYC = A.nb[(e + 1) % 3], nCX = A.nb[(e + 2) % 3];
      const bool fYC = A.fix[(e + 1) % 3], fCX = A.fix[(e + 2) % 3];
      const int nXD = B.nb[(f + 1) % 3], nDY = B.nb[(f + 2) % 3];
      const bool fXD = B.fix[(f + 1) % 3], fDY = B.fix[(f + 2) % 3];
      // a = (x, d, c), b = (d, y, c)
      A = T{{x, d, c}, {nXD, b, nCX}, {fXD, false, fCX}};
      B = T{{d, y, c}, {nDY, nYC, a}, {fDY, fYC, false}};
      repoint(nXD, b, a);
      repoint(nYC, a, b);
      // (all four sides of the quad may now be wrong)
      stack.push_back({a, 0});
      stack.push_back({a, 2});
      stack.push_back({b, 0});
      stack.push_back({b, 1});
    }
    stack.clear();
  };
  auto inside = [&](int ti, const dvec2& q, int& out) {
    const T& A = t[static_cast<size_t>(ti)];
    for (int e = 0; e < 3; ++e) {
      if (cross2(P(A.v[e]), P(A.v[(e + 1) % 3]), q) < 0.0) {
        out = e;
        return false;
      }
    }
    return true;
  };
  // First all of it Delaunay (the flips go on till none is left).
  for (int i = 0; i < static_cast<int>(t.size()); ++i) {
    for (int e = 0; e < 3; ++e) stack.push_back({i, e});
  }
  legalize();
  int hint = 0;
  const double md2 = minDist * minDist;
  for (size_t ci = 0; ci < cand.size(); ++ci) {
    const dvec2 q = cand[ci];
    // Walk there from the last one; through the outline or lost: look everywhere.
    int cur = hint, found = -1;
    for (size_t step = 0; step < 4 * t.size() + 16 && cur >= 0; ++step) {
      int e = -1;
      if (inside(cur, q, e)) {
        found = cur;
        break;
      }
      cur = t[static_cast<size_t>(cur)].nb[e];
    }
    if (found < 0) {
      for (size_t i = 0; i < t.size(); ++i) {
        int e;
        if (inside(static_cast<int>(i), q, e)) {
          found = static_cast<int>(i);
          break;
        }
      }
    }
    if (found < 0) continue;
    hint = found;
    T& A = t[static_cast<size_t>(found)];
    bool near = false;
    for (int e = 0; e < 3 && !near; ++e) {
      const dvec2 &u = P(A.v[e]), &w = P(A.v[(e + 1) % 3]);
      const dvec2 d = q - u;
      if (glm::dot(d, d) < md2) near = true;
      const double len = glm::length(w - u);
      const double h = cross2(u, w, q) / std::max(len, 1e-300);
      if (h < (A.fix[e] ? minDist : 1e-9 * len)) near = true;  // (on a side: not worth a sliver)
    }
    if (near) continue;
    const int np = static_cast<int>(p.size());
    p.push_back(q);
    used.push_back(ci);
    const int a = A.v[0], b = A.v[1], c = A.v[2];
    const int n0 = A.nb[0], n1 = A.nb[1], n2 = A.nb[2];
    const bool f0 = A.fix[0], f1 = A.fix[1], f2 = A.fix[2];
    const int t0 = found, t1 = static_cast<int>(t.size()), t2 = t1 + 1;
    t[static_cast<size_t>(t0)] = T{{a, b, np}, {n0, t1, t2}, {f0, false, false}};
    t.push_back(T{{b, c, np}, {n1, t2, t0}, {f1, false, false}});
    t.push_back(T{{c, a, np}, {n2, t0, t1}, {f2, false, false}});
    repoint(n1, t0, t1);
    repoint(n2, t0, t2);
    stack.push_back({t0, 0});
    stack.push_back({t1, 0});
    stack.push_back({t2, 0});
    legalize();
  }
  tris.resize(t.size());
  for (size_t i = 0; i < t.size(); ++i) tris[i] = {t[i].v[0], t[i].v[1], t[i].v[2]};
  return used;
}

// =====================================================================
// 3b. A solid's faces into triangles
// =====================================================================
struct BrepMesh {
  std::vector<dvec3> pos;
  std::vector<uint32_t> tris;
  std::vector<dvec3> normals;  // per corner
  std::vector<uint32_t> edges;
  int faces = 0, failed = 0;
};

struct Mesher {
  const StepFile& f;
  Geo& geo;
  const CancelFn& cancel;
  size_t tick = 0;
  bool cancelled = false;
  double tol = 1e-3;
  BrepMesh m;
  std::unordered_map<int64_t, uint32_t> vertices;
  std::unordered_map<int64_t, std::vector<uint32_t>> edgePolys;
  std::unordered_set<int64_t> wired;
  int debug = std::getenv("CC_STEP_DEBUG") ? std::atoi(std::getenv("CC_STEP_DEBUG")) : 0;

  uint32_t add(const dvec3& p) {
    m.pos.push_back(p);
    return static_cast<uint32_t>(m.pos.size() - 1);
  }

  uint32_t vertex(int64_t id) {
    auto it = vertices.find(id);
    if (it != vertices.end()) return it->second;
    return vertices[id] = add(geo.point(id));
  }

  void sampleCurve(const Curve& c, double s, double e, std::vector<double>& ts) const {
    const int n0 = c.pieces(s, e, tol);
    ts.push_back(s);
    dvec3 prev = c.at(s);
    for (int k = 1; k <= n0; ++k) {
      const double t = s + (e - s) * k / n0;
      const dvec3 pt = c.at(t);
      if (c.kind != Curve::Line) refine(c, ts.back(), prev, t, pt, 0, ts);
      ts.push_back(t);
      prev = pt;
    }
  }
  void refine(const Curve& c, double a, const dvec3& pa, double b, const dvec3& pb, int depth, std::vector<double>& ts) const {
    const double mt = 0.5 * (a + b);
    const dvec3 pm = c.at(mt);
    if (depth < 10 && glm::length(pm - 0.5 * (pa + pb)) > tol) {
      refine(c, a, pa, mt, pm, depth + 1, ts);
      ts.push_back(mt);
      refine(c, mt, pm, b, pb, depth + 1, ts);
    }
  }

  // An edge's points from its first vertex to its second (shared by the faces either side).
  const std::vector<uint32_t>& edge(int64_t id) {
    auto it = edgePolys.find(id);
    if (it != edgePolys.end()) return it->second;
    std::vector<uint32_t>& out = edgePolys[id];
    const Ent* e = f.ent(id);
    const Val* a = e ? f.args(*e, "EDGE_CURVE") : nullptr;
    if (!a) return out;
    const int64_t v1 = StepFile::ref(f.at(a, 1)), v2 = StepFile::ref(f.at(a, 2));
    const uint32_t i1 = vertex(v1), i2 = vertex(v2);
    const Curve* c = geo.curve(StepFile::ref(f.at(a, 3)));
    const bool same = f.flag(f.at(a, 4));
    if (!c || c->kind == Curve::Line) {
      out = {i1, i2};
      return out;
    }
    const dvec3 p1 = m.pos[i1], p2 = m.pos[i2];
    const double t1 = c->param(p1), t2 = c->param(p2);
    const bool closedEdge = v1 == v2 || glm::length(p1 - p2) < tol * 1e-3;
    std::vector<double> ts;
    if (c->periodic()) {
      // Round the circle the curve's way (from s up to e), then turned to run v1 -> v2.
      const double s = same ? t1 : t2;
      double en = same ? t2 : t1;
      while (en <= s + 1e-12) en += kTwoPi;
      if (closedEdge) en = s + kTwoPi;
      else if (en - s > kTwoPi) en -= kTwoPi;
      sampleCurve(*c, s, en, ts);
      if (!same) std::reverse(ts.begin(), ts.end());
    } else {
      // A curve that closes on itself (a spline round a hole): its start and
      // end are one point, so a vertex there could be either; the edge's
      // sense says which.
      const double lo = c->lo(), hi = c->hi(), eps = 1e-6 * (hi - lo);
      const bool loop = glm::length(c->at(lo) - c->at(hi)) < std::max(tol * 0.05, 1e-12);
      double a = t1, b = t2;
      if (loop) {
        if (same) {
          if (a > hi - eps) a = lo;
          if (b < lo + eps) b = hi;
        } else {
          if (a < lo + eps) a = hi;
          if (b > hi - eps) b = lo;
        }
      }
      if (closedEdge && (std::abs(a - b) < eps || loop)) {
        if (std::abs(a - b) < eps) a = same ? lo : hi, b = same ? hi : lo;
      }
      if (closedEdge && !loop) a = same ? lo : hi, b = same ? hi : lo;
      sampleCurve(*c, a, b, ts);  // (from the first vertex to the second)
    }
    out.push_back(i1);
    for (size_t k = 1; k + 1 < ts.size(); ++k) out.push_back(add(c->at(ts[k])));
    out.push_back(i2);
    return out;
  }

  struct Loop {
    std::vector<uint32_t> g;
    std::vector<int> run;  // the seam traversal each point starts, -1: not on a seam
    bool outerBound = false;
  };

  struct LV {
    uint32_t g;
    dvec2 uv;
    dvec3 n;
  };

  void face(int64_t id, bool flip, int depth = 0) {
    if (depth > 4 || cancelled) return;
    if ((++tick & 0x3F) == 0 && cancel && cancel()) {
      cancelled = true;
      return;
    }
    const Ent* e = f.ent(id);
    if (!e) return;
    if (const Val* a = f.args(*e, "ORIENTED_FACE")) {
      face(StepFile::ref(f.at(a, 2)), flip != !f.flag(f.at(a, 3)), depth + 1);
      return;
    }
    const Val* a = f.args(*e, "ADVANCED_FACE");
    if (!a) a = f.args(*e, "FACE_SURFACE");
    if (!a) return;
    ++m.faces;
    const Surface* s = geo.surface(StepFile::ref(f.at(a, 2)));
    const bool sense = f.flag(f.at(a, 3)) != flip;
    // The loops, as points; edges met twice in the face are its seams.
    std::unordered_map<int64_t, int> uses;
    const Val& bounds = f.at(a, 1);
    std::vector<std::pair<const Val*, bool>> boundLoops;  // (loop args, outer)
    for (size_t k = 0; k < StepFile::size(bounds); ++k) {
      const Ent* b = f.ent(StepFile::ref(f.item(bounds, k)));
      if (!b) continue;
      const Val* ba = f.args(*b, "FACE_OUTER_BOUND");
      const bool outer = ba != nullptr;
      if (!ba) ba = f.args(*b, "FACE_BOUND");
      if (!ba) continue;
      boundLoops.push_back({ba, outer});
      const Ent* l = f.ent(StepFile::ref(f.at(ba, 1)));
      const Val* la = l ? f.args(*l, "EDGE_LOOP") : nullptr;
      if (!la) continue;
      const Val& oes = f.at(la, 1);
      for (size_t j = 0; j < StepFile::size(oes); ++j) {
        const Ent* oe = f.ent(StepFile::ref(f.item(oes, j)));
        const Val* oa = oe ? f.args(*oe, "ORIENTED_EDGE") : nullptr;
        if (oa) ++uses[StepFile::ref(f.at(oa, 3))];
      }
    }
    std::vector<Loop> loops;
    int runs = 0;
    for (const auto& [ba, outer] : boundLoops) {
      Loop L;
      L.outerBound = outer;
      const Ent* l = f.ent(StepFile::ref(f.at(ba, 1)));
      if (!l) continue;
      if (const Val* la = f.args(*l, "EDGE_LOOP")) {
        const Val& oes = f.at(la, 1);
        bool broken = false;
        for (size_t j = 0; j < StepFile::size(oes); ++j) {
          const Ent* oe = f.ent(StepFile::ref(f.item(oes, j)));
          const Val* oa = oe ? f.args(*oe, "ORIENTED_EDGE") : nullptr;
          if (!oa) continue;
          const int64_t eid = StepFile::ref(f.at(oa, 3));
          std::vector<uint32_t> pts = edge(eid);
          if (pts.size() < 2) {
            broken = true;
            break;
          }
          if (!f.flag(f.at(oa, 4))) std::reverse(pts.begin(), pts.end());
          const int run = uses[eid] >= 2 ? runs++ : -1;
          for (size_t q = 0; q + 1 < pts.size(); ++q) {
            L.g.push_back(pts[q]);
            L.run.push_back(run);
          }
          // The wireframe: the B-rep's edges, seams left out.
          if (uses[eid] < 2 && wired.insert(eid).second) {
            const std::vector<uint32_t>& ep = edgePolys[eid];
            for (size_t q = 0; q + 1 < ep.size(); ++q) m.edges.push_back(ep[q]), m.edges.push_back(ep[q + 1]);
          }
        }
        if (broken) {
          ++m.failed;
          return;
        }
      } else if (const Val* pa = f.args(*l, "POLY_LOOP")) {
        const Val& pts = f.at(pa, 1);
        for (size_t j = 0; j < StepFile::size(pts); ++j) {
          L.g.push_back(vertex(StepFile::ref(f.item(pts, j))));
          L.run.push_back(-1);
        }
        for (size_t j = 0; j < L.g.size(); ++j) {
          m.edges.push_back(L.g[j]), m.edges.push_back(L.g[(j + 1) % L.g.size()]);
        }
      } else {
        continue;  // (a vertex loop: a tip or a pole, handled below)
      }
      if (!f.flag(f.at(ba, 2))) {
        std::reverse(L.g.begin(), L.g.end());
        std::reverse(L.run.begin(), L.run.end());
        // (a reversed point list starts each edge at its other end: shift the run marks by one)
        if (!L.run.empty()) std::rotate(L.run.begin(), L.run.begin() + 1, L.run.end());
      }
      if (L.g.size() >= 2) loops.push_back(std::move(L));
    }
    if (!s) {
      // No surface we know: flat loops still make a face.
      ++m.failed;
      return;
    }
    if (loops.empty()) {
      ++m.failed;
      return;
    }
    const size_t before = m.tris.size();
    const bool ok = meshFace(*s, sense, loops);
    if (!ok) ++m.failed;
    if (debug > 1) {
      std::fprintf(stderr, "  face #%lld kind %d sense %d loops %zu -> %s, %zu tris\n", static_cast<long long>(id),
                   static_cast<int>(s->kind), sense ? 1 : 0, loops.size(), ok ? "ok" : "FAILED", (m.tris.size() - before) / 3);
    }
  }

  bool meshFace(const Surface& s, bool sense, std::vector<Loop>& loops) {
    std::vector<LV> lv;
    struct Ring {
      std::vector<int> v;
      int wu = 0, wv = 0;
      bool outerBound = false;
    };
    std::vector<Ring> rings;
    for (Loop& L : loops) {
      const size_t n = L.g.size();
      std::vector<dvec2> uv(n);
      std::vector<char> sing(n, 0);
      dvec2 hint;
      bool hasHint = false;
      for (size_t i = 0; i < n; ++i) {
        uv[i] = s.uv(m.pos[L.g[i]], hasHint ? &hint : nullptr);
        if (debug > 1) {
          const double err = glm::length(s.at(uv[i]) - m.pos[L.g[i]]);
          if (err > tol) std::fprintf(stderr, "    off the surface by %.4f (tol %.4f) at point %zu uv (%.4f, %.4f)\n", err, tol, i, uv[i].x, uv[i].y);
        }
        sing[i] = s.singular(uv[i]);
        if (!sing[i]) hint = uv[i], hasHint = true;
      }
      // Round surfaces: one stretch of (u, v) without the jump at +-pi. Seams
      // (passed twice) take the side of the point next to them.
      for (int axis = 0; axis < 2; ++axis) {
        if (!(axis == 0 ? s.periodicU : s.periodicV)) continue;
        bool have = false;
        double prev = 0.0;
        for (size_t i = 0; i < n; ++i) {
          if (sing[i] || L.run[i] >= 0) continue;
          if (have) uv[i][axis] = prev + wrapAngle(uv[i][axis] - prev);
          prev = uv[i][axis];
          have = true;
        }
        if (!have) {  // (only seams: follow on)
          for (size_t i = 0; i < n; ++i) {
            if (sing[i]) continue;
            if (have) uv[i][axis] = prev + wrapAngle(uv[i][axis] - prev);
            prev = uv[i][axis];
            have = true;
          }
          continue;
        }
        size_t i = 0;
        while (i < n) {
          if (L.run[i] < 0) {
            ++i;
            continue;
          }
          size_t j = i;
          while (j < n && L.run[j] == L.run[i]) ++j;
          const size_t before = (i + n - 1) % n, after = j % n;
          double ref = 0.0;
          bool found = false;
          if (L.run[before] < 0 && !sing[before]) ref = uv[before][axis], found = true;
          else if (L.run[after] < 0 && !sing[after]) ref = uv[after][axis], found = true;
          if (!found) {  // (two seams in a row: the nearest plain point before)
            for (size_t k = 1; k < n && !found; ++k) {
              const size_t q = (i + n - k) % n;
              if (L.run[q] < 0 && !sing[q]) ref = uv[q][axis], found = true;
            }
          }
          for (size_t k = i; k < j; ++k) {
            if (!sing[k]) uv[k][axis] = ref + wrapAngle(uv[k][axis] - ref);
          }
          i = j;
        }
      }
      // A pole or a tip: one point in space, a stretch of u in the plane.
      Ring R;
      R.outerBound = L.outerBound;
      for (size_t i = 0; i < n; ++i) {
        if (!sing[i]) {
          R.v.push_back(static_cast<int>(lv.size()));
          lv.push_back({L.g[i], uv[i], s.normal(uv[i])});
          continue;
        }
        size_t pi = (i + n - 1) % n, ni = (i + 1) % n;
        for (size_t k = 0; k < n && sing[pi]; ++k) pi = (pi + n - 1) % n;
        for (size_t k = 0; k < n && sing[ni]; ++k) ni = (ni + 1) % n;
        const double ua = sing[pi] ? uv[i].x : uv[pi].x, ub = sing[ni] ? uv[i].x : uv[ni].x;
        R.v.push_back(static_cast<int>(lv.size()));
        lv.push_back({L.g[i], {ua, uv[i].y}, dvec3(0.0)});
        if (std::abs(ub - ua) > 1e-9) {
          R.v.push_back(static_cast<int>(lv.size()));
          lv.push_back({L.g[i], {ub, uv[i].y}, dvec3(0.0)});
        }
      }
      if (R.v.size() < 2) continue;
      auto winding = [&](int axis) {
        const double first = lv[static_cast<size_t>(R.v.front())].uv[axis], last = lv[static_cast<size_t>(R.v.back())].uv[axis];
        return static_cast<int>(std::lround((last + wrapAngle(first - last) - first) / kTwoPi));
      };
      if (s.periodicU) R.wu = winding(0);
      if (s.periodicV) R.wv = winding(1);
      rings.push_back(std::move(R));
    }
    if (rings.empty()) return false;
    if (debug > 2) {
      for (const Ring& R : rings) {
        std::fprintf(stderr, "    ring %zu pts wu %d wv %d:", R.v.size(), R.wu, R.wv);
        for (size_t k = 0; k < R.v.size() && k < 400; ++k) {
          std::fprintf(stderr, " (%.3f,%.3f)", lv[static_cast<size_t>(R.v[k])].uv.x, lv[static_cast<size_t>(R.v[k])].uv.y);
        }
        std::fprintf(stderr, "\n");
      }
    }
    // Loops that go round the surface instead of closing on it.
    std::vector<size_t> open, closed;
    for (size_t r = 0; r < rings.size(); ++r) {
      if (rings[r].wv != 0) return false;  // (round a torus the other way: not handled)
      (rings[r].wu != 0 ? open : closed).push_back(r);
    }
    auto addPoint = [&](uint32_t g, const dvec2& uv) {
      lv.push_back({g, uv, s.normal(uv)});
      return static_cast<int>(lv.size() - 1);
    };
    std::vector<int> outer;
    std::vector<std::vector<int>> holes;
    if (open.empty()) {
      size_t big = closed[0];
      double bigArea = -1.0;
      std::vector<dvec2> scaled(lv.size());
      for (size_t i = 0; i < lv.size(); ++i) scaled[i] = dvec2(lv[i].uv.x * s.scaleU, lv[i].uv.y * s.scaleV);
      for (size_t r : closed) {
        const double ar = std::abs(ringArea(scaled, rings[r].v));
        if (ar > bigArea) bigArea = ar, big = r;
      }
      outer = rings[big].v;
      for (size_t r : closed) {
        if (r != big) holes.push_back(rings[r].v);
      }
    } else if (open.size() == 2) {
      // A band round the surface (a cylinder between two circles): cut it open at u0.
      std::vector<int> A = rings[open[0]].v, B = rings[open[1]].v;
      if (rings[open[0]].wu < 0) std::reverse(A.begin(), A.end());
      if (rings[open[1]].wu > 0) std::reverse(B.begin(), B.end());
      const double U0 = lv[static_cast<size_t>(A[0])].uv.x;
      outer = A;
      outer.push_back(addPoint(lv[static_cast<size_t>(A[0])].g, {U0 + kTwoPi, lv[static_cast<size_t>(A[0])].uv.y}));
      // B runs down in u: shifted so U0 + 2pi falls on it, then cut there.
      const double T = U0 + kTwoPi;
      const double b0 = lv[static_cast<size_t>(B[0])].uv.x;
      const double shift = kTwoPi * std::ceil((T - b0) / kTwoPi - 1e-12);
      const size_t nb = B.size();
      std::vector<std::pair<int, double>> path;  // (local point, u) over one turn and a bit
      for (size_t k = 0; k <= 2 * nb; ++k) {
        const int idx = B[k % nb];
        const double u = lv[static_cast<size_t>(B[k % nb])].uv.x + shift - kTwoPi * static_cast<double>(k / nb);
        path.push_back({idx, u});
      }
      size_t j = 0;
      while (j + 1 < path.size() && !(path[j].second >= T - 1e-12 && path[j + 1].second < T - 1e-12)) ++j;
      if (j + 1 >= path.size()) return false;
      // The cut point (on the straight piece between two edge points: no crack beside it).
      const auto& pa = path[j];
      const auto& pb = path[j + 1];
      const double fr = (pa.second - T) / std::max(pa.second - pb.second, 1e-300);
      const LV& la = lv[static_cast<size_t>(pa.first)];
      const LV& lb = lv[static_cast<size_t>(pb.first)];
      uint32_t gx;
      double vx;
      if (fr < 1e-9) gx = la.g, vx = la.uv.y;
      else if (fr > 1 - 1e-9) gx = lb.g, vx = lb.uv.y;
      else gx = add(glm::mix(m.pos[la.g], m.pos[lb.g], fr)), vx = glm::mix(la.uv.y, lb.uv.y, fr);
      outer.push_back(addPoint(gx, {T, vx}));
      for (size_t k = j + 1; k < path.size(); ++k) {
        if (path[k].second <= U0 + 1e-12) break;
        const LV& q = lv[static_cast<size_t>(path[k].first)];
        outer.push_back(addPoint(q.g, {path[k].second, q.uv.y}));
      }
      outer.push_back(addPoint(gx, {U0, vx}));
      for (size_t r : closed) holes.push_back(rings[r].v);
    } else if (open.size() == 1) {
      // A cap (a dome, a cone's side): the loop, then the pole or tip across.
      std::vector<int> A = rings[open[0]].v;
      const int w = rings[open[0]].wu;
      if (w < 0) std::reverse(A.begin(), A.end());
      const bool up = (w > 0) == sense;  // (the face lies left of its loop)
      double vp;
      if (s.kind == Surface::Cone) {
        vp = std::abs(s.tanA) > 1e-12 ? -s.r / s.tanA : 0.0;
      } else if (s.boundedV || s.kind == Surface::Sphere) {
        vp = up ? s.v1 : s.v0;
      } else {
        return false;
      }
      const double U0 = lv[static_cast<size_t>(A[0])].uv.x;
      outer = A;
      outer.push_back(addPoint(lv[static_cast<size_t>(A[0])].g, {U0 + kTwoPi, lv[static_cast<size_t>(A[0])].uv.y}));
      const uint32_t pole = add(s.at({U0, vp}));
      const int steps = 24;
      for (int k = 0; k <= steps; ++k) {
        const double u = U0 + kTwoPi * (1.0 - static_cast<double>(k) / steps);
        const int at = addPoint(pole, {u, vp});
        lv[static_cast<size_t>(at)].n = dvec3(0.0);
        outer.push_back(at);
      }
      for (size_t r : closed) holes.push_back(rings[r].v);
    } else {
      return false;
    }
    // Holes on the same turn as the outline.
    if (s.periodicU || s.periodicV) {
      dvec2 lo(1e300), hi(-1e300);
      for (int i : outer) lo = glm::min(lo, lv[static_cast<size_t>(i)].uv), hi = glm::max(hi, lv[static_cast<size_t>(i)].uv);
      for (auto& h : holes) {
        dvec2 c(0.0);
        for (int i : h) c += lv[static_cast<size_t>(i)].uv;
        c /= static_cast<double>(h.size());
        dvec2 shift(0.0);
        for (int axis = 0; axis < 2; ++axis) {
          if (!(axis == 0 ? s.periodicU : s.periodicV)) continue;
          while (c[axis] + shift[axis] < lo[axis] - 1e-9) shift[axis] += kTwoPi;
          while (c[axis] + shift[axis] > hi[axis] + 1e-9) shift[axis] -= kTwoPi;
        }
        if (shift != dvec2(0.0)) {
          for (int& i : h) i = addPoint(lv[static_cast<size_t>(i)].g, lv[static_cast<size_t>(i)].uv + shift);
        }
      }
    }
    // How many pieces each way the face takes for its triangles to stay within
    // tol of the surface and to turn less than 20 degrees each: measured along
    // a few lines across the face's (u, v) box, with its lengths per unit of
    // u and v (the triangles' shapes are judged at those).
    double su = s.scaleU, sv = s.scaleV;
    int nu = 1, nv = 1;
    dvec2 lo(1e300), hi(-1e300);
    for (int i : outer) lo = glm::min(lo, lv[static_cast<size_t>(i)].uv), hi = glm::max(hi, lv[static_cast<size_t>(i)].uv);
    if (s.kind != Surface::Plane && hi.x - lo.x > 1e-12 && hi.y - lo.y > 1e-12) {
      const double maxTurn = 20.0 * kPi / 180.0;
      auto angle = [](const dvec3& a, const dvec3& b) {
        const double l = glm::length(a) * glm::length(b);
        return l > 0.0 ? std::acos(std::clamp(glm::dot(a, b) / l, -1.0, 1.0)) : 0.0;
      };
      auto measure = [&](int dir, double& length) {
        int need = 1;
        double total = 0.0;
        const int lines = 3;
        for (int k = 0; k < lines; ++k) {
          const double w = (k + 0.5) / lines;
          for (int N = 32;; N *= 4) {
            std::vector<dvec3> q(static_cast<size_t>(N) + 1), nn(static_cast<size_t>(N) + 1);
            for (int i = 0; i <= N; ++i) {
              const double t = static_cast<double>(i) / N;
              const dvec2 uv = dir == 0 ? dvec2(lo.x + t * (hi.x - lo.x), lo.y + w * (hi.y - lo.y))
                                        : dvec2(lo.x + w * (hi.x - lo.x), lo.y + t * (hi.y - lo.y));
              q[static_cast<size_t>(i)] = s.at(uv);
              nn[static_cast<size_t>(i)] = s.normal(uv);
            }
            double len = 0.0, pieces = 0.0, worst = 0.0;
            for (int i = 1; i <= N; ++i) len += glm::length(q[static_cast<size_t>(i)] - q[static_cast<size_t>(i - 1)]);
            for (int i = 1; i < N; ++i) {
              const dvec3 d0 = q[static_cast<size_t>(i)] - q[static_cast<size_t>(i - 1)];
              const dvec3 d1 = q[static_cast<size_t>(i + 1)] - q[static_cast<size_t>(i)];
              const double a = std::max({angle(d0, d1), angle(nn[static_cast<size_t>(i - 1)], nn[static_cast<size_t>(i)]),
                                         angle(nn[static_cast<size_t>(i)], nn[static_cast<size_t>(i + 1)])});
              const double l = 0.5 * (glm::length(d0) + glm::length(d1));
              worst = std::max(worst, a);
              pieces += std::max(std::sqrt(a * l / (8.0 * tol)), a / maxTurn);
            }
            if (worst > 0.5 && N < 512) continue;  // (too coarse to tell: again, finer)
            total += len;
            need = std::max(need, static_cast<int>(std::ceil(pieces)));
            break;
          }
        }
        length = total / lines;
        return need;
      };
      double lu = 0.0, lvv = 0.0;
      nu = measure(0, lu);
      nv = measure(1, lvv);
      if (lu > 1e-12) su = lu / (hi.x - lo.x);
      if (lvv > 1e-12) sv = lvv / (hi.y - lo.y);
      const double most = 40000.0;
      if (static_cast<double>(nu) * nv > most) {
        const double k = std::sqrt(most / (static_cast<double>(nu) * nv));
        nu = std::max(1, static_cast<int>(nu * k));
        nv = std::max(1, static_cast<int>(nv * k));
      }
    }
    // Triangles in the plane of (u, v) scaled to rough lengths.
    std::vector<dvec2> pts(lv.size());
    for (size_t i = 0; i < lv.size(); ++i) pts[i] = dvec2(lv[i].uv.x * su, lv[i].uv.y * sv);
    if (ringArea(pts, outer) < 0) std::reverse(outer.begin(), outer.end());
    for (auto& h : holes) {
      if (ringArea(pts, h) > 0) std::reverse(h.begin(), h.end());
    }
    std::vector<std::vector<int>> all{outer};
    all.insert(all.end(), holes.begin(), holes.end());
    std::vector<std::array<int, 3>> tris;
    Earcut ec{pts, {}, 0.0};
    ec.run(all, tris);
    if (tris.empty()) return false;
    std::unordered_set<uint64_t> boundary;
    auto key = [](int a, int b) {
      return a < b ? (static_cast<uint64_t>(a) << 32 | static_cast<uint32_t>(b)) : (static_cast<uint64_t>(b) << 32 | static_cast<uint32_t>(a));
    };
    for (const auto& r : all) {
      for (size_t i = 0; i < r.size(); ++i) boundary.insert(key(r[i], r[(i + 1) % r.size()]));
    }
    // Ear clipping leaves fans of slivers: flipped into Delaunay triangles
    // (fewer splits to make below, better shading), with points put inside
    // where the surface bends: on a grid of nu x nv cells, where the face is
    // (rows cut across its rings), away from its outline.
    std::vector<dvec2> cand, candUV;
    double minDist = 0.0;
    if (nu > 1 || nv > 1) {
      const double cu = (hi.x - lo.x) / nu, cv = (hi.y - lo.y) / nv;
      minDist = 0.4 * std::min(cu * su, cv * sv);
      std::vector<double> xs;
      for (int j = 1; j < nv; ++j) {
        const double v = lo.y + j * cv, y = v * sv;
        xs.clear();
        for (const auto& r : all) {
          for (size_t i = 0; i < r.size(); ++i) {
            const dvec2& a = pts[static_cast<size_t>(r[i])];
            const dvec2& b = pts[static_cast<size_t>(r[(i + 1) % r.size()])];
            if ((a.y <= y) != (b.y <= y)) xs.push_back(a.x + (y - a.y) / (b.y - a.y) * (b.x - a.x));
          }
        }
        std::sort(xs.begin(), xs.end());
        const size_t rowStart = cand.size();
        for (int i = 1; i < nu; ++i) {
          const double u = lo.x + i * cu, x = u * su;
          const size_t at = static_cast<size_t>(std::upper_bound(xs.begin(), xs.end(), x) - xs.begin());
          if (at % 2 == 0) continue;  // outside
          if (x - xs[at - 1] < minDist || xs[at] - x < minDist) continue;
          cand.push_back({x, y});
          candUV.push_back({u, v});
        }
        if (j % 2 == 0) {  // (every other row backwards: each point near the one before)
          std::reverse(cand.begin() + static_cast<std::ptrdiff_t>(rowStart), cand.end());
          std::reverse(candUV.begin() + static_cast<std::ptrdiff_t>(rowStart), candUV.end());
        }
      }
    }
    {
      const auto usedPts = insertPoints(pts, boundary, tris, cand, minDist);
      if (debug > 1) std::fprintf(stderr, "    grid %d x %d (%.4g, %.4g per unit), %zu inside, %zu used, %zu tris\n", nu, nv, su, sv, cand.size(), usedPts.size(), tris.size());
      for (size_t c : usedPts) {
        const dvec2 uv = candUV[c];
        lv.push_back({add(s.at(uv)), uv, s.normal(uv)});
      }
    }
    // Split triangles where the surface bends away from them (never the
    // outline's pieces: they are the neighbors' too).
    if (s.kind != Surface::Plane) {
      const double cosMax = std::cos(20.0 * kPi / 180.0);
      for (int round = 0; round < 10; ++round) {
        std::unordered_map<uint64_t, int> mid;
        bool any = false;
        size_t nBent = 0, nOff = 0;
        auto split = [&](int a, int b) {
          const uint64_t k = key(a, b);
          if (boundary.count(k)) return -1;
          auto it = mid.find(k);
          if (it != mid.end()) return it->second;
          const LV& A = lv[static_cast<size_t>(a)];
          const LV& B = lv[static_cast<size_t>(b)];
          const dvec2 uvm = 0.5 * (A.uv + B.uv);
          const dvec3 pm = s.at(uvm);
          // (how far off the side itself, not off its middle: a straight line
          // with its parameter spread unevenly is still straight)
          const dvec3 pa = m.pos[A.g], ab = m.pos[B.g] - pa;
          const double ab2 = glm::dot(ab, ab);
          const double along = ab2 > 0.0 ? std::clamp(glm::dot(pm - pa, ab) / ab2, 0.0, 1.0) : 0.0;
          const double dev = glm::length(pm - (pa + along * ab));
          const bool bent = glm::dot(A.n, A.n) > 0.5 && glm::dot(B.n, B.n) > 0.5 && glm::dot(A.n, B.n) < cosMax;
          int r = -1;
          nBent += bent, nOff += dev > tol;
          if (dev > tol || bent) {
            r = static_cast<int>(lv.size());
            lv.push_back({add(pm), uvm, s.normal(uvm)});
            any = true;
          }
          mid[k] = r;
          return r;
        };
        std::vector<std::array<int, 3>> next;
        next.reserve(tris.size() * 2);
        for (const auto& t : tris) {
          const int m0 = split(t[0], t[1]), m1 = split(t[1], t[2]), m2 = split(t[2], t[0]);
          const int c = (m0 >= 0) + (m1 >= 0) + (m2 >= 0);
          if (c == 0) {
            next.push_back(t);
          } else if (c == 3) {
            next.push_back({t[0], m0, m2});
            next.push_back({m0, t[1], m1});
            next.push_back({m2, m1, t[2]});
            next.push_back({m0, m1, m2});
          } else if (c == 1) {
            // rotate so the split side is t0-t1
            std::array<int, 3> v = t;
            int mm = m0;
            if (m1 >= 0) v = {t[1], t[2], t[0]}, mm = m1;
            if (m2 >= 0) v = {t[2], t[0], t[1]}, mm = m2;
            next.push_back({v[0], mm, v[2]});
            next.push_back({mm, v[1], v[2]});
          } else {
            // two split: rotate so the whole side is t2-t0
            std::array<int, 3> v = t;
            int a = m0, b = m1;
            if (m0 < 0) v = {t[1], t[2], t[0]}, a = m1, b = m2;
            else if (m1 < 0) v = {t[2], t[0], t[1]}, a = m2, b = m0;
            next.push_back({a, v[1], b});
            next.push_back({v[0], a, b});
            next.push_back({v[0], b, v[2]});
          }
        }
        tris.swap(next);
        if (debug > 2) std::fprintf(stderr, "    round %d: %zu tris, %zu points, %zu bent, %zu off\n", round, tris.size(), lv.size(), nBent, nOff);
        if (!any || lv.size() > 400000) break;
      }
    }
    // Out, facing the face's way.
    for (const auto& t : tris) {
      std::array<int, 3> v = t;
      if (!sense) std::swap(v[1], v[2]);
      const uint32_t g0 = lv[static_cast<size_t>(v[0])].g, g1 = lv[static_cast<size_t>(v[1])].g, g2 = lv[static_cast<size_t>(v[2])].g;
      if (g0 == g1 || g1 == g2 || g2 == g0) continue;
      const dvec3 fn = glm::cross(m.pos[g1] - m.pos[g0], m.pos[g2] - m.pos[g0]);
      const double fl = glm::length(fn);
      if (!(fl > 0.0)) continue;
      m.tris.insert(m.tris.end(), {g0, g1, g2});
      for (int k = 0; k < 3; ++k) {
        dvec3 n = lv[static_cast<size_t>(v[static_cast<size_t>(k)])].n;
        if (glm::dot(n, n) < 0.5) n = fn / fl;
        else if (!sense) n = -n;
        m.normals.push_back(n);
      }
    }
    return true;
  }

  void shell(int64_t id, bool flip, int depth = 0) {
    if (depth > 4) return;
    const Ent* e = f.ent(id);
    if (!e) return;
    for (sv t : {"ORIENTED_CLOSED_SHELL", "ORIENTED_OPEN_SHELL"}) {
      if (const Val* a = f.args(*e, t)) {
        shell(StepFile::ref(f.at(a, 2)), flip != !f.flag(f.at(a, 3)), depth + 1);
        return;
      }
    }
    for (sv t : {"CLOSED_SHELL", "OPEN_SHELL", "CONNECTED_FACE_SET"}) {
      if (const Val* a = f.args(*e, t)) {
        const Val& faces = f.at(a, 1);
        for (size_t k = 0; k < StepFile::size(faces) && !cancelled; ++k) face(StepFile::ref(f.item(faces, k)), flip);
        return;
      }
    }
  }

  // The vertices' extent, for the tolerance (a thousandth of the part's size).
  void extent(int64_t id, dvec3& lo, dvec3& hi, int depth = 0) {
    const Ent* e = f.ent(id);
    if (!e || depth > 12) return;
    const sv t = f.type(*e);
    if (t == "VERTEX_POINT" || t == "CARTESIAN_POINT") {
      const dvec3 p = geo.point(id);
      lo = glm::min(lo, p), hi = glm::max(hi, p);
      return;
    }
    const Val* a = f.args(*e);
    if (!a) return;
    // Follow the topology down to the vertices.
    static const sv kinds[] = {"MANIFOLD_SOLID_BREP", "BREP_WITH_VOIDS", "FACETED_BREP", "SHELL_BASED_SURFACE_MODEL",
                               "CLOSED_SHELL", "OPEN_SHELL", "ORIENTED_CLOSED_SHELL", "ORIENTED_OPEN_SHELL",
                               "CONNECTED_FACE_SET", "ADVANCED_FACE", "FACE_SURFACE", "ORIENTED_FACE",
                               "FACE_OUTER_BOUND", "FACE_BOUND", "EDGE_LOOP", "POLY_LOOP", "ORIENTED_EDGE", "EDGE_CURVE",
                               "FACE_BASED_SURFACE_MODEL"};
    if (std::find(std::begin(kinds), std::end(kinds), t) == std::end(kinds)) return;
    for (size_t k = 0; k < StepFile::size(*a); ++k) {
      const Val& v = f.item(*a, k);
      if (t == "ADVANCED_FACE" || t == "FACE_SURFACE") {
        if (k == 2) continue;  // (not the surface)
      }
      if (t == "EDGE_CURVE" && k == 3) continue;  // (not the curve)
      if (v.kind == Val::Ref) {
        extent(StepFile::ref(v), lo, hi, depth + 1);
      } else if (v.kind == Val::List) {
        for (size_t j = 0; j < StepFile::size(v); ++j) extent(StepFile::ref(f.item(v, j)), lo, hi, depth + 1);
      }
    }
  }

  void brep(int64_t id) {
    const Ent* e = f.ent(id);
    if (!e) return;
    dvec3 lo(1e300), hi(-1e300);
    extent(id, lo, hi);
    const double size = hi.x >= lo.x ? glm::length(hi - lo) : 1.0;
    tol = std::max(size * 8e-4, 1e-9);
    if (const Val* a = f.args(*e, "MANIFOLD_SOLID_BREP")) {
      shell(StepFile::ref(f.at(a, 1)), false);
    } else if (const Val* a = f.args(*e, "BREP_WITH_VOIDS")) {
      shell(StepFile::ref(f.at(a, 1)), false);
      const Val& voids = f.at(a, 2);
      for (size_t k = 0; k < StepFile::size(voids); ++k) shell(StepFile::ref(f.item(voids, k)), false);
    } else if (const Val* a = f.args(*e, "FACETED_BREP")) {
      shell(StepFile::ref(f.at(a, 1)), false);
    } else if (const Val* a = f.args(*e, "SHELL_BASED_SURFACE_MODEL")) {
      const Val& shells = f.at(a, 1);
      for (size_t k = 0; k < StepFile::size(shells); ++k) shell(StepFile::ref(f.item(shells, k)), false);
    } else if (const Val* a = f.args(*e, "FACE_BASED_SURFACE_MODEL")) {
      const Val& sets = f.at(a, 1);
      for (size_t k = 0; k < StepFile::size(sets); ++k) shell(StepFile::ref(f.item(sets, k)), false);
    }
  }
};

bool isBrep(const StepFile& f, const Ent& e) {
  return f.has(e, "MANIFOLD_SOLID_BREP") || f.has(e, "BREP_WITH_VOIDS") || f.has(e, "FACETED_BREP") ||
         f.has(e, "SHELL_BASED_SURFACE_MODEL") || f.has(e, "FACE_BASED_SURFACE_MODEL");
}

// =====================================================================
// 4. Units, assemblies, names
// =====================================================================
double prefixFactor(sv p) {
  static const std::pair<sv, double> kPrefixes[] = {
      {"EXA", 1e18}, {"PETA", 1e15}, {"TERA", 1e12}, {"GIGA", 1e9}, {"MEGA", 1e6}, {"KILO", 1e3}, {"HECTO", 1e2},
      {"DECA", 1e1}, {"DECI", 1e-1}, {"CENTI", 1e-2}, {"MILLI", 1e-3}, {"MICRO", 1e-6}, {"NANO", 1e-9}, {"PICO", 1e-12}};
  for (const auto& [name, v] : kPrefixes) {
    if (p == name) return v;
  }
  return 1.0;
}

// A unit in SI (meters, radians); 0 when it can't be told.
double unitFactor(const StepFile& f, int64_t id, int depth = 0) {
  const Ent* e = f.ent(id);
  if (!e || depth > 6) return 0.0;
  if (const Val* si = f.args(*e, "SI_UNIT")) return prefixFactor(f.text(f.at(si, 0)));
  if (const Val* cb = f.args(*e, "CONVERSION_BASED_UNIT")) {
    const Ent* m = f.ent(StepFile::ref(f.at(cb, 1)));
    if (!m) return 0.0;
    const Val* ma = nullptr;
    for (sv t : {"LENGTH_MEASURE_WITH_UNIT", "PLANE_ANGLE_MEASURE_WITH_UNIT", "MEASURE_WITH_UNIT"}) {
      if ((ma = f.args(*m, t)) != nullptr) break;
    }
    if (!ma) return 0.0;
    return StepFile::num(f.at(ma, 0)) * unitFactor(f, StepFile::ref(f.at(ma, 1)), depth + 1);
  }
  return 0.0;
}
}  // namespace

bool loadStep(const std::string& data, Model& out, std::string& error, const CancelFn& cancel) {
  StepFile f;
  f.src = data;
  if (data.compare(0, 13, "ISO-10303-21;") != 0 && data.find("ISO-10303-21;") > 1024) {
    error = "Not a STEP file.";
    return false;
  }
  bool cancelled = false;
  if (!f.parse(cancel, cancelled)) {
    error = cancelled ? kCancelled : "This STEP file can't be read.";
    return false;
  }
  Geo geo{f};
  // Units: what the shapes' context assigns (else millimeters, radians).
  double length = 0.0, angle = 0.0;
  for (size_t i = 0; i < f.ents.size() && (length == 0.0 || angle == 0.0); ++i) {
    const Val* gu = f.args(f.ents[i], "GLOBAL_UNIT_ASSIGNED_CONTEXT");
    if (!gu) continue;
    const Val& units = f.at(gu, 0);
    for (size_t k = 0; k < StepFile::size(units); ++k) {
      const int64_t u = StepFile::ref(f.item(units, k));
      const Ent* ue = f.ent(u);
      if (!ue) continue;
      if (length == 0.0 && f.has(*ue, "LENGTH_UNIT")) length = unitFactor(f, u);
      if (angle == 0.0 && f.has(*ue, "PLANE_ANGLE_UNIT")) angle = unitFactor(f, u);
    }
  }
  if (!(length > 0.0)) length = 1e-3;
  if (!(angle > 0.0)) angle = 1.0;
  geo.angle = angle;

  // Representations: which hold which solids; which are the same space
  // (union-find); which are placed in which (assemblies, mapped items).
  std::unordered_map<int64_t, int64_t> parent;  // union-find over representation ids
  auto findRep = [&](int64_t x) {
    auto it = parent.find(x);
    if (it == parent.end()) return x;
    int64_t r = x;
    while (parent.count(r) && parent[r] != r) r = parent[r];
    while (parent.count(x) && parent[x] != r) {
      const int64_t n = parent[x];
      parent[x] = r;
      x = n;
    }
    return r;
  };
  auto unite = [&](int64_t a, int64_t b) {
    if (!parent.count(a)) parent[a] = a;
    if (!parent.count(b)) parent[b] = b;
    a = findRep(a), b = findRep(b);
    if (a != b) parent[a] = b;
  };
  std::unordered_map<int64_t, std::vector<int64_t>> repBreps;  // representation -> solids it lists
  struct Link {
    int64_t child, parent;
    dmat4 m;
  };
  std::vector<Link> links;
  std::unordered_map<int64_t, int64_t> repProduct;  // representation -> product definition
  std::unordered_map<int64_t, int64_t> relParentPD;  // representation relationship -> its assembly's product definition
  for (size_t i = 0; i < f.ents.size(); ++i) {
    const Ent& e = f.ents[i];
    const int64_t id = f.ids[i];
    const sv t = f.type(e);
    if (const Val* a = f.args(e)) {
      if (t == "SHAPE_DEFINITION_REPRESENTATION") {
        const Ent* pds = f.ent(StepFile::ref(f.at(a, 0)));
        const Val* pa = pds ? f.args(*pds, "PRODUCT_DEFINITION_SHAPE") : nullptr;
        if (pa) repProduct[StepFile::ref(f.at(a, 1))] = StepFile::ref(f.at(pa, 2));
      } else if (t == "CONTEXT_DEPENDENT_SHAPE_REPRESENTATION") {
        const Ent* pds = f.ent(StepFile::ref(f.at(a, 1)));
        const Val* pa = pds ? f.args(*pds, "PRODUCT_DEFINITION_SHAPE") : nullptr;
        const Ent* nauo = pa ? f.ent(StepFile::ref(f.at(pa, 2))) : nullptr;
        const Val* na = nauo ? f.args(*nauo, "NEXT_ASSEMBLY_USAGE_OCCURRENCE") : nullptr;
        if (na) relParentPD[StepFile::ref(f.at(a, 0))] = StepFile::ref(f.at(na, 3));
      } else if (t.size() > 14 && t.compare(t.size() - 14, 14, "REPRESENTATION") == 0) {
        const Val& items = f.at(a, 1);
        for (size_t k = 0; k < StepFile::size(items); ++k) {
          const int64_t it = StepFile::ref(f.item(items, k));
          const Ent* ie = f.ent(it);
          if (!ie) continue;
          if (isBrep(f, *ie)) {
            repBreps[id].push_back(it);
          } else if (const Val* mi = f.args(*ie, "MAPPED_ITEM")) {
            const Ent* rm = f.ent(StepFile::ref(f.at(mi, 1)));
            const Val* ra = rm ? f.args(*rm, "REPRESENTATION_MAP") : nullptr;
            if (!ra) continue;
            const dmat4 m = geo.frame(StepFile::ref(f.at(mi, 2))).matrix() *
                            glm::inverse(geo.frame(StepFile::ref(f.at(ra, 0))).matrix());
            links.push_back({StepFile::ref(f.at(ra, 1)), id, m});
          }
        }
      } else if (t == "SHAPE_REPRESENTATION_RELATIONSHIP" || t == "REPRESENTATION_RELATIONSHIP") {
        unite(StepFile::ref(f.at(a, 2)), StepFile::ref(f.at(a, 3)));
      }
    }
    if (e.count > 1 && f.has(e, "SHAPE_REPRESENTATION") && f.has(e, "REPRESENTATION")) {
      const Val* a = f.args(e, "REPRESENTATION");
      const Val& items = f.at(a, 1);
      for (size_t k = 0; k < StepFile::size(items); ++k) {
        const Ent* ie = f.ent(StepFile::ref(f.item(items, k)));
        if (ie && isBrep(f, *ie)) repBreps[id].push_back(StepFile::ref(f.item(items, k)));
      }
    }
  }
  // Placements of one representation in another (assemblies).
  for (size_t i = 0; i < f.ents.size(); ++i) {
    const Ent& e = f.ents[i];
    const Val* tr = f.args(e, "REPRESENTATION_RELATIONSHIP_WITH_TRANSFORMATION");
    const Val* rr = f.args(e, "REPRESENTATION_RELATIONSHIP");
    if (!tr || !rr) continue;
    const int64_t r1 = StepFile::ref(f.at(rr, 2)), r2 = StepFile::ref(f.at(rr, 3));
    const Ent* te = f.ent(StepFile::ref(f.at(tr, 0)));
    const Val* ta = te ? f.args(*te, "ITEM_DEFINED_TRANSFORMATION") : nullptr;
    dmat4 m1(1.0), m2(1.0);
    if (ta) {
      m1 = geo.frame(StepFile::ref(f.at(ta, 2))).matrix();
      m2 = geo.frame(StepFile::ref(f.at(ta, 3))).matrix();
    }
    // Which side is the assembly: the product structure says, else rep_2.
    bool firstIsParent = false;
    auto it = relParentPD.find(f.ids[i]);
    if (it != relParentPD.end()) {
      auto p1 = repProduct.find(r1);
      if (p1 != repProduct.end() && p1->second == it->second) firstIsParent = true;
      if (!firstIsParent) {  // (maybe through a representation of the same space)
        for (const auto& [rep, pd] : repProduct) {
          if (pd == it->second && findRep(rep) == findRep(r1) && parent.count(r1)) {
            firstIsParent = true;
            break;
          }
        }
      }
    }
    if (firstIsParent) links.push_back({r2, r1, m1 * glm::inverse(m2)});
    else links.push_back({r1, r2, m2 * glm::inverse(m1)});
  }
  // Group by space; each group's placements in the world.
  std::unordered_map<int64_t, std::vector<std::pair<int64_t, dmat4>>> up;  // group -> (parent group, matrix)
  for (const Link& l : links) up[findRep(l.child)].push_back({findRep(l.parent), l.m});
  std::unordered_map<int64_t, std::vector<dmat4>> placed;
  std::unordered_set<int64_t> visiting;
  size_t instances = 0;
  std::function<const std::vector<dmat4>&(int64_t)> placements = [&](int64_t g) -> const std::vector<dmat4>& {
    auto it = placed.find(g);
    if (it != placed.end()) return it->second;
    std::vector<dmat4> out;
    auto u = up.find(g);
    if (u == up.end() || visiting.count(g)) {
      out.push_back(dmat4(1.0));
    } else {
      visiting.insert(g);
      for (const auto& [pg, m] : u->second) {
        const std::vector<dmat4> pp = placements(pg);
        for (const dmat4& p : pp) {
          if (instances > 200000) break;
          out.push_back(p * m);
          ++instances;
        }
      }
      visiting.erase(g);
    }
    return placed[g] = std::move(out);
  };
  auto productName = [&](int64_t pd) -> std::string {
    const Ent* e = f.ent(pd);
    const Val* a = e ? f.args(*e, "PRODUCT_DEFINITION") : nullptr;
    if (!a) return {};
    const Ent* fe = f.ent(StepFile::ref(f.at(a, 2)));
    const Val* fa = nullptr;
    if (fe) {
      for (sv t : {"PRODUCT_DEFINITION_FORMATION", "PRODUCT_DEFINITION_FORMATION_WITH_SPECIFIED_SOURCE"}) {
        if ((fa = f.args(*fe, t)) != nullptr) break;
      }
    }
    const Ent* pe = fa ? f.ent(StepFile::ref(f.at(fa, 2))) : nullptr;
    const Val* pa = pe ? f.args(*pe, "PRODUCT") : nullptr;
    if (!pa) return {};
    std::string name = f.str(f.at(pa, 1));
    if (name.empty()) name = f.str(f.at(pa, 0));
    return name;
  };
  // Each group's name: its product's.
  std::unordered_map<int64_t, std::string> groupName;
  for (const auto& [rep, pd] : repProduct) {
    std::string& n = groupName[findRep(rep)];
    if (n.empty()) n = productName(pd);
  }
  // What to draw: (solid, matrix, name).
  struct Instance {
    int64_t brep;
    dmat4 m;
    std::string name;
  };
  std::vector<Instance> todo;
  std::unordered_map<int64_t, std::vector<int64_t>> groupBreps;
  for (const auto& [rep, breps] : repBreps) {
    auto& gb = groupBreps[findRep(rep)];
    for (int64_t b : breps) {
      if (std::find(gb.begin(), gb.end(), b) == gb.end()) gb.push_back(b);
    }
  }
  for (auto& [g, breps] : groupBreps) {
    std::sort(breps.begin(), breps.end());
    const std::vector<dmat4> ps = placements(g);
    for (int64_t b : breps) {
      std::string name = groupName.count(g) ? groupName[g] : std::string();
      const Ent* be = f.ent(b);
      if (be && (name.empty() || breps.size() > 1)) {
        const Val* ba = f.args(*be);
        const std::string own = ba ? f.str(f.at(ba, 0)) : std::string();
        if (!own.empty()) name = name.empty() ? own : name + " / " + own;
      }
      for (const dmat4& m : ps) todo.push_back({b, m, name});
    }
  }
  if (todo.empty()) {  // (no representations: every solid as it is)
    for (size_t i = 0; i < f.ents.size(); ++i) {
      if (isBrep(f, f.ents[i])) {
        const Val* ba = f.args(f.ents[i]);
        todo.push_back({f.ids[i], dmat4(1.0), ba ? f.str(f.at(ba, 0)) : std::string()});
      }
    }
  }
  if (todo.empty()) {
    error = "No solids or surfaces in this STEP file (only drawings or wires).";
    return false;
  }
  std::sort(todo.begin(), todo.end(), [](const Instance& a, const Instance& b) { return a.brep < b.brep; });
  // Mesh each solid once; place it as often as the assembly has it.
  const dmat4 fix = dmat4(dvec4(1, 0, 0, 0), dvec4(0, 0, -1, 0), dvec4(0, 1, 0, 0), dvec4(0, 0, 0, 1)) *
                    dmat4(dvec4(length, 0, 0, 0), dvec4(0, length, 0, 0), dvec4(0, 0, length, 0), dvec4(0, 0, 0, 1));
  int faces = 0, failed = 0;
  std::unique_ptr<BrepMesh> mesh;
  int64_t meshed = 0;
  for (const Instance& in : todo) {
    if (cancel && cancel()) {
      error = kCancelled;
      return false;
    }
    if (!mesh || meshed != in.brep) {
      Mesher ms{f, geo, cancel};
      ms.brep(in.brep);
      if (ms.cancelled) {
        error = kCancelled;
        return false;
      }
      faces += ms.m.faces;
      failed += ms.m.failed;
      mesh = std::make_unique<BrepMesh>(std::move(ms.m));
      meshed = in.brep;
    }
    if (mesh->tris.empty()) continue;
    const dmat4 full = fix * in.m;
    const glm::dmat3 rot(fix * in.m);
    const bool mirrored = glm::determinant(rot) < 0.0;
    SubMesh sm;
    sm.name = in.name.empty() ? "Solid" : in.name;
    sm.positions.reserve(mesh->pos.size());
    for (const dvec3& p : mesh->pos) sm.positions.push_back(glm::vec3(full * dvec4(p, 1.0)));
    sm.indices = mesh->tris;
    sm.cornerNormals.reserve(mesh->normals.size());
    for (const dvec3& n : mesh->normals) {
      dvec3 r = rot * n;
      const double l = glm::length(r);
      sm.cornerNormals.push_back(glm::vec3(l > 0 ? r / l : r));
    }
    if (mirrored) {
      for (size_t k = 0; k + 2 < sm.indices.size(); k += 3) {
        std::swap(sm.indices[k + 1], sm.indices[k + 2]);
        std::swap(sm.cornerNormals[k + 1], sm.cornerNormals[k + 2]);
      }
    }
    sm.edges = mesh->edges;
    out.meshes.push_back(std::move(sm));
  }
  out.metric = true;
  if (out.meshes.empty()) {
    error = "None of this STEP file's " + std::to_string(faces) + " faces could be meshed.";
    return false;
  }
  if (std::getenv("CC_STEP_DEBUG")) std::fprintf(stderr, "step: %d faces, %d not meshed\n", faces, failed);
  return true;
}

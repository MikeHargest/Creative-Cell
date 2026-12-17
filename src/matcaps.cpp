#include "matcaps.h"

#include <algorithm>
#include <fstream>
#include <iterator>
#include <string_view>
#include <system_error>

#include "jobs.h"
#include "stb/stb_image.h"
#include "util.h"

namespace fs = std::filesystem;

namespace {
constexpr int kPreviewSize = 96;  // the Settings page's swatches (pixels, before mipmaps)
constexpr int kMaxFullSize = 2048;
constexpr int kMaxPreviewsInFlight = 6;
constexpr int kMaxFilesInPack = 1000;

// The file decoded to RGBA (rows top to bottom); empty when it can't be.
std::vector<uint8_t> decode(const fs::path& file, int& w, int& h) {
  w = h = 0;
  std::string bytes;
  {
    std::ifstream f(file, std::ios::binary);
    if (f) bytes.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
  }
  std::vector<uint8_t> rgba;
  if (bytes.empty()) return rgba;
  int n = 0;
  unsigned char* px = stbi_load_from_memory(reinterpret_cast<const stbi_uc*>(bytes.data()),
                                            static_cast<int>(bytes.size()), &w, &h, &n, 4);
  if (px && w > 0 && h > 0) rgba.assign(px, px + static_cast<size_t>(w) * h * 4);
  stbi_image_free(px);
  return rgba;
}

// Shrunk by whole steps of two (each pixel the mean of four) until it fits `limit`.
void halveToFit(std::vector<uint8_t>& rgba, int& w, int& h, int limit) {
  while ((w > limit || h > limit) && w > 1 && h > 1) {
    const int nw = w / 2, nh = h / 2;
    std::vector<uint8_t> out(static_cast<size_t>(nw) * nh * 4);
    for (int y = 0; y < nh; ++y) {
      for (int x = 0; x < nw; ++x) {
        for (int c = 0; c < 4; ++c) {
          const auto at = [&](int sx, int sy) { return rgba[(static_cast<size_t>(sy) * w + sx) * 4 + c]; };
          const int sum = at(2 * x, 2 * y) + at(2 * x + 1, 2 * y) + at(2 * x, 2 * y + 1) + at(2 * x + 1, 2 * y + 1);
          out[(static_cast<size_t>(y) * nw + x) * 4 + c] = static_cast<uint8_t>((sum + 2) / 4);
        }
      }
    }
    rgba = std::move(out);
    w = nw;
    h = nh;
  }
}

GLuint upload(const std::vector<uint8_t>& rgba, int w, int h) {
  GLuint tex = 0;
  glGenTextures(1, &tex);
  glBindTexture(GL_TEXTURE_2D, tex);
  glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
  glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
  glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
  glx::GenerateMipmap(GL_TEXTURE_2D);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  glBindTexture(GL_TEXTURE_2D, 0);
  return tex;
}

// A free place for `name` in `dir`: the name itself, or "stem 2.ext", "stem 3.ext"...
// Empty when the same file (by size) is already there under that name.
fs::path freePlace(const fs::path& dir, const fs::path& name, uintmax_t size) {
  std::error_code ec;
  fs::path to = dir / name;
  if (!fs::exists(to, ec)) return to;
  if (fs::file_size(to, ec) == size && !ec) return {};
  for (int i = 2;; ++i) {
    to = dir / (name.stem().wstring() + L" " + std::to_wstring(i) + name.extension().wstring());
    if (!fs::exists(to, ec)) return to;
  }
}

// A file or folder name that's safe to make (no separators; not empty).
std::wstring cleanName(std::wstring s) {
  for (wchar_t& c : s) {
    if (c < 32 || std::wstring_view(L"<>:\"/\\|?*").find(c) != std::wstring_view::npos) c = L'_';
  }
  while (!s.empty() && (s.back() == L' ' || s.back() == L'.')) s.pop_back();
  return s.empty() ? std::wstring(L"Pack") : s;
}
}  // namespace

bool isMatcapImage(const fs::path& p) {
  const std::string e = lower(pathU8(p.extension()));
  return e == ".png" || e == ".jpg" || e == ".jpeg";
}

MatcapLibrary::MatcapLibrary(Jobs& jobs, fs::path dir) : jobs_(jobs), dir_(std::move(dir)) { rescan(); }

MatcapLibrary::~MatcapLibrary() {
  for (auto& [key, p] : previews_) {
    if (p.tex) glDeleteTextures(1, &p.tex);
  }
  dropFull();
}

void MatcapLibrary::dropFull() {
  for (Full& f : full_) {
    if (f.tex) glDeleteTextures(1, &f.tex);
  }
  full_.clear();
}

void MatcapLibrary::rescan() {
  std::error_code ec;
  fs::create_directories(dir_, ec);
  items_.clear();
  for (fs::recursive_directory_iterator it(dir_, fs::directory_options::skip_permission_denied, ec), end;
       !ec && it != end; it.increment(ec)) {
    if (!it->is_regular_file(ec) || !isMatcapImage(it->path())) continue;
    const fs::path rel = it->path().lexically_relative(dir_);
    Matcap m;
    m.key = pathU8(rel.generic_wstring());
    m.name = pathU8(rel.stem());
    // A pack is the first folder under this one (deeper folders belong to it).
    m.pack = rel.has_parent_path() ? pathU8(*rel.begin()) : std::string();
    m.file = it->path();
    items_.push_back(std::move(m));
  }
  // Loose ones first, then the packs; by name in each (case ignored).
  std::sort(items_.begin(), items_.end(), [](const Matcap& a, const Matcap& b) {
    if (a.pack.empty() != b.pack.empty()) return a.pack.empty();
    const std::string pa = lower(a.pack), pb = lower(b.pack);
    if (pa != pb) return pa < pb;
    return lower(a.key) < lower(b.key);
  });
  // Pictures of files that went away, or that may have changed: made again.
  for (auto& [key, p] : previews_) {
    if (p.tex) glDeleteTextures(1, &p.tex);
  }
  previews_.clear();
  previewsInFlight_ = 0;
  generation_ = std::make_shared<int>(0);  // (loads under way: their results dropped)
  dropFull();
}

const Matcap* MatcapLibrary::find(const std::string& key) const {
  for (const Matcap& m : items_) {
    if (m.key == key) return &m;
  }
  return nullptr;
}

GLuint MatcapLibrary::preview(size_t i) {
  if (i >= items_.size()) return 0;
  const Matcap& m = items_[i];
  Preview& p = previews_[m.key];
  if (p.tex || p.loading || p.failed) return p.tex;
  if (previewsInFlight_ >= kMaxPreviewsInFlight) return 0;  // next frame
  p.loading = true;
  ++previewsInFlight_;
  std::weak_ptr<int> gen = generation_;
  jobs_.run([this, key = m.key, file = m.file, gen] {
    int w = 0, h = 0;
    std::vector<uint8_t> rgba = decode(file, w, h);
    if (!rgba.empty()) halveToFit(rgba, w, h, kPreviewSize);
    jobs_.post([this, key, gen, w, h, rgba = std::move(rgba)] {
      if (gen.expired()) return;
      --previewsInFlight_;
      auto it = previews_.find(key);
      if (it == previews_.end()) return;
      it->second.loading = false;
      if (rgba.empty()) it->second.failed = true;
      else it->second.tex = upload(rgba, w, h);
    });
  });
  return 0;
}

GLuint MatcapLibrary::texture(const std::string& key) {
  if (key.empty()) return 0;
  for (Full& f : full_) {
    if (f.key == key) {
      f.used = ++clock_;
      return f.tex;
    }
  }
  if (full_.size() >= 2) {  // the one not asked for longest goes
    auto old = std::min_element(full_.begin(), full_.end(), [](const Full& a, const Full& b) { return a.used < b.used; });
    if (old->tex) glDeleteTextures(1, &old->tex);
    full_.erase(old);
  }
  Full f;
  f.key = key;
  f.used = ++clock_;
  if (const Matcap* m = find(key)) {
    // (Read here: the view shows it this frame, not a frame of Clay first.)
    int w = 0, h = 0;
    std::vector<uint8_t> rgba = decode(m->file, w, h);
    if (!rgba.empty()) {
      halveToFit(rgba, w, h, kMaxFullSize);
      f.tex = upload(rgba, w, h);
      f.serial = ++serials_;
    }
  }
  full_.push_back(f);
  return f.tex;
}

uint64_t MatcapLibrary::textureSerial(const std::string& key) const {
  for (const Full& f : full_) {
    if (f.key == key) return f.serial;
  }
  return 0;
}

int MatcapLibrary::addFiles(const std::vector<std::string>& files, const std::string& pack) {
  std::error_code ec;
  const fs::path to = pack.empty() ? dir_ : dir_ / cleanName(u8(pack).wstring());
  fs::create_directories(to, ec);
  int n = 0;
  for (const std::string& f : files) {
    const fs::path from = u8(f);
    if (!isMatcapImage(from) || !fs::is_regular_file(from, ec)) continue;
    const uintmax_t size = fs::file_size(from, ec);
    if (ec) continue;
    const fs::path place = freePlace(to, from.filename(), size);
    if (place.empty()) continue;  // (already in)
    if (fs::copy_file(from, place, fs::copy_options::none, ec)) ++n;
  }
  rescan();
  return n;
}

int MatcapLibrary::addPack(const std::string& folder) {
  const fs::path from = u8(folder);
  std::error_code ec;
  if (!fs::is_directory(from, ec)) return 0;
  // (A folder inside this one is already where it should be.)
  const fs::path rel = fs::weakly_canonical(from, ec).lexically_relative(fs::weakly_canonical(dir_, ec));
  if (!rel.empty() && *rel.begin() != L"..") {
    rescan();
    return 0;
  }
  const fs::path to = dir_ / cleanName(from.filename().wstring());
  int n = 0, seen = 0;
  for (fs::recursive_directory_iterator it(from, fs::directory_options::skip_permission_denied, ec), end;
       !ec && it != end && seen < kMaxFilesInPack; it.increment(ec)) {
    if (!it->is_regular_file(ec) || !isMatcapImage(it->path())) continue;
    ++seen;
    // The pack's own subfolders kept under it.
    const fs::path sub = to / it->path().parent_path().lexically_relative(from);
    std::error_code e2;
    fs::create_directories(sub, e2);
    const uintmax_t size = fs::file_size(it->path(), e2);
    if (e2) continue;
    const fs::path place = freePlace(sub, it->path().filename(), size);
    if (place.empty()) continue;
    if (fs::copy_file(it->path(), place, fs::copy_options::none, e2)) ++n;
  }
  rescan();
  return n;
}

bool MatcapLibrary::remove(const std::string& key) {
  const Matcap* m = find(key);
  if (!m) return false;
  const bool ok = moveToRecycleBin({pathU8(m->file)});
  rescan();
  return ok;
}

bool MatcapLibrary::removePack(const std::string& pack) {
  if (pack.empty()) return false;
  const fs::path folder = dir_ / u8(pack);
  std::error_code ec;
  if (!fs::is_directory(folder, ec)) return false;
  const bool ok = moveToRecycleBin({pathU8(folder)});
  rescan();
  return ok;
}

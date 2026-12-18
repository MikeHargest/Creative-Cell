#include "app.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shlobj.h>

#include <GLFW/glfw3.h>
#define GLFW_EXPOSE_NATIVE_WIN32
#include <GLFW/glfw3native.h>
#include <imgui_internal.h>

#include <algorithm>
#include <cstring>
#include <fstream>
#include <map>
#include <sstream>

#include "cgltf/cgltf.h"
#include "file_dialog.h"
#include "mesh_export.h"
#include "ole_drag.h"
#include "scanner.h"
#include "shell_integration.h"
#include "util.h"


namespace {
constexpr int64_t kRecentSeconds = 7 * 24 * 3600;
// Break into Set by loose parts: more than this are refused (a mesh that
// falls into crumbs gives a set of dust, thousands of files). A file's
// objects have no limit: someone made each of them.
const size_t kMaxLooseParts = 2000;

// The files a model needs next to it: a glTF's buffers and pictures, an
// OBJ's material libraries (copied along when importing with copying).
std::vector<std::filesystem::path> companions(const std::filesystem::path& model) {
  std::vector<std::filesystem::path> out;
  const std::string ext = lower(pathU8(model.extension()));
  const std::filesystem::path dir = model.parent_path();
  auto relative = [&](const std::string& uri) {
    if (uri.empty() || uri.rfind("data:", 0) == 0 || uri.find("://") != std::string::npos) return;
    out.push_back(dir / u8(uri));
  };
  if (ext == ".gltf") {
    std::ifstream f(model, std::ios::binary);
    std::string json((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    cgltf_options o = {};
    cgltf_data* d = nullptr;
    if (cgltf_parse(&o, json.data(), json.size(), &d) == cgltf_result_success) {
      for (cgltf_size i = 0; i < d->buffers_count; ++i) {
        if (d->buffers[i].uri) {
          std::string u = d->buffers[i].uri;
          cgltf_decode_uri(u.data());
          relative(u.c_str());
        }
      }
      for (cgltf_size i = 0; i < d->images_count; ++i) {
        if (d->images[i].uri) {
          std::string u = d->images[i].uri;
          cgltf_decode_uri(u.data());
          relative(u.c_str());
        }
      }
      cgltf_free(d);
    }
  } else if (ext == ".obj") {
    std::ifstream f(model, std::ios::binary);
    std::string line;
    while (std::getline(f, line)) {
      if (line.rfind("mtllib", 0) == 0 && line.size() > 7) {
        std::string name = line.substr(7);
        while (!name.empty() && (name.back() == '\r' || name.back() == ' ')) name.pop_back();
        relative(name);
      }
    }
  }
  return out;
}

// `name` in `dir`, or "name (2)", "name (3)"... when that's taken.
std::filesystem::path freeName(const std::filesystem::path& dir, const std::filesystem::path& name) {
  std::error_code ec;
  std::filesystem::path p = dir / name;
  for (int i = 2; std::filesystem::exists(p, ec); ++i) {
    std::filesystem::path n = name.stem();
    n += L" (" + std::to_wstring(i) + L")";
    n += name.extension();
    p = dir / n;
  }
  return p;
}

std::string defaultLibraryDir() {
  wchar_t* docs = nullptr;
  std::filesystem::path p;
  if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &docs))) p = std::filesystem::path(docs);
  CoTaskMemFree(docs);
  if (p.empty()) p = dataDir();
  return pathU8(p / L"Creative Cell Library");
}
}  // namespace

bool App::init(GLFWwindow* window, const LaunchOptions& opts) {
  window_ = window;
  opts_ = opts;
  std::string error;
  if (!openLibraryFile(error)) {
    // Runs anyway, on an empty library in memory (nothing is written to the
    // real file); the Library tab explains, and files opened from Explorer
    // still work.
    libraryUnavailable_ = true;
    libraryError_ = error;
  }
  if (!renderer_.init()) return false;
  jobs_ = std::make_unique<Jobs>();
  jobs_->onPost = [] { glfwPostEmptyEvent(); };  // a result wakes the main loop
  thumbs_ = std::make_unique<ThumbCache>(*jobs_, dataDir() / L"thumbs");
  matcaps_ = std::make_unique<MatcapLibrary>(*jobs_, dataDir() / L"matcaps");
  // A thumbnail file gone (cache cleared by hand): made again.
  thumbs_->onMissing = [this](int64_t id) {
    // (Analyzed, its picture not drawn yet: not missing, just not there yet.)
    for (const PendingThumb& p : thumbQueue_) {
      if (p.id == id) return;
    }
    const Asset* a = lib_.find(id);
    if (a && !a->needsAnalysis() && a->error.empty()) {
      lib_.setAnalysisError(id, "", 0);  // analyzed_mtime 0: analyzed again
      forgetThumb(id);  // (one set by hand, gone too: the automatic one)
    }
  };

  applyLibrarySettings();

  // A file that couldn't be read for want of memory (other programs had it,
  // or an older version asked too much): tried again, once a session.
  {
    std::vector<int64_t> retry;
    for (const Asset& a : lib_.assets()) {
      if (isOutOfMemoryError(a.error)) retry.push_back(a.id);
    }
    for (int64_t id : retry) lib_.setAnalysisError(id, "", 0);  // analyzed_mtime 0: analyzed again
  }

  // Thumbnails made before Explorer's handler could find them by file: found
  // from now on (once, in the background).
  if (!libraryUnavailable_ && lib_.settingInt("thumbs.byfile", 0) == 0) {
    std::vector<std::pair<int64_t, std::filesystem::path>> files;
    for (const Asset& a : lib_.assets()) {
      if (!a.needsAnalysis() && a.error.empty()) files.emplace_back(a.id, u8(a.path));
    }
    thumbs_->linkForExplorer(std::move(files), [this] { lib_.setSetting("thumbs.byfile", "1"); });
  }

  if (libraryUnavailable_) {
    toast("The library couldn't be opened: it isn't shown. See the Library tab.");
  }
  if (!opts_.openPaths.empty()) {
    // Opened from Explorer: the files in tabs; the library isn't scanned
    // until its tab is shown.
    openTabs(opts_.openPaths);
    return true;
  }
  if (libraryUnavailable_) return true;
  libraryStarted_ = true;
  scanAll();
  if (!opts_.importPaths.empty()) importPaths(opts_.importPaths);
  if (opts_.settings) openSettings();
  return true;
}

// Opens library.db. When it can't be (the disk is full, the file is locked),
// `error` says why, in words, and an empty library in memory is opened
// instead so the rest of the app has something to stand on.
bool App::openLibraryFile(std::string& error) {
  std::string raw;
  if (lib_.open(dataDir() / L"library.db", raw)) return true;
  error = raw;
  ULARGE_INTEGER freeBytes = {};
  if (GetDiskFreeSpaceExW(dataDir().c_str(), &freeBytes, nullptr, nullptr) && freeBytes.QuadPart < (64ull << 20)) {
    error = "The disk is full (" + formatBytes(static_cast<int64_t>(freeBytes.QuadPart)) +
            " free), so the library can't be opened. Free some space, then press Retry.\n(" + raw + ")";
  } else {
    error = "The library file couldn't be opened: " + raw +
            "\nIt may be locked by another program or damaged. Nothing was changed in it.";
  }
  std::string ignored;
  lib_.open(":memory:", ignored);
  return false;
}

void App::retryLibrary() {
  std::string error;
  if (openLibraryFile(error)) {
    libraryUnavailable_ = false;
    libraryError_.clear();
    applyLibrarySettings();
    libraryStarted_ = true;
    scanAll();
    toast("The library is open");
  } else {
    libraryError_ = error;
    toast("Still can't open the library");
  }
}

void App::applyLibrarySettings() {
  sidebarW_ = lib_.settingFloat("ui.sidebarW", sidebarW_);
  sidebarOpen_ = lib_.settingInt("ui.sidebarOpen", 1) != 0;
  inspectorOpen_ = lib_.settingInt("ui.inspectorOpen", 1) != 0;
  previewDocked_ = lib_.settingInt("ui.previewDocked", 0) != 0;  // (a tab of its own unless docked)
  inspectorW_ = lib_.settingFloat("ui.inspectorW", inspectorW_);
  viewerFrac_ = lib_.settingFloat("ui.viewerFrac", viewerFrac_);
  infoFolded_ = lib_.settingInt("ui.infoFolded", 0);
  sideFolded_ = lib_.settingInt("ui.sideFolded", 0);
  infoHidden_ = lib_.settingInt("ui.infoHidden", 0) != 0;
  tileSize_ = lib_.settingFloat("ui.tile", tileSize_);
  listRowSize_ = std::clamp(lib_.settingFloat("ui.listRow", listRowSize_), 28.0f, 120.0f);
  viewMode_ = static_cast<ViewMode>(lib_.settingInt("ui.view", 0));
  sort_ = static_cast<SortBy>(lib_.settingInt("ui.sort", 0));
  sortDesc_ = lib_.settingInt("ui.sortDesc", 1) != 0;
  viewer_.shading = static_cast<Shading>(lib_.settingInt("viewer.shading", 0));
  // (Wire and Points left the bar: one saved from before is Solid now.)
  if (viewer_.shading == Shading::Wire || viewer_.shading == Shading::Points) viewer_.shading = Shading::Solid;
  viewer_.grid = lib_.settingInt("viewer.grid", 1) != 0;
  viewer_.ao = lib_.settingInt("viewer.ao", 0) != 0;
  viewer_.freeOrbit = lib_.settingInt("viewer.freeOrbit", 0) != 0;
  viewer_.materials = lib_.settingInt("viewer.materials", 1) != 0;
  showFps_ = lib_.settingInt("viewer.fps", 1) != 0;
  uncappedFps_ = lib_.settingInt("viewer.uncapped", 0) != 0;
  viewer_.matcap = lib_.setting("viewer.matcap");
  thumbMatcap_ = lib_.setting("thumbs.matcap");
  {
    std::istringstream ids(lib_.setting("thumbs.custom"));
    for (int64_t id = 0; ids >> id;) customThumbs_.insert(id);
  }
  {
    // Z up, model by model (their files, lowered, a line each).
    std::istringstream files(lib_.setting("viewer.zUpFiles"));
    for (std::string f; std::getline(files, f);) {
      if (!f.empty()) zUpFiles_.insert(f);
    }
  }
  viewer_.uvOpen = lib_.settingInt("viewer.uv", 0) != 0;
  // Turned on from Settings: brought up to date (new formats get "Open with" too).
  if (shellIntegrationRegistered() && !shellIntegrationByInstaller()) {
    std::string ignored;
    registerShellIntegration(ignored);
  }
  hiddenFormats_.clear();
  {
    const std::string saved = lib_.setting("library.hiddenFormats");
    size_t at = 0;
    while (at < saved.size()) {
      const size_t comma = std::min(saved.find(',', at), saved.size());
      if (comma > at) hiddenFormats_.insert(saved.substr(at, comma - at));
      at = comma + 1;
    }
  }
  ++formatsRev_;
  copyOnImport_ = lib_.settingInt("import.copy", 0) != 0;
  libraryDir_ = lib_.setting("import.dir", defaultLibraryDir());
  viewer_.camera.resetToIsometricView();
  viewer_.camera.update(10.0f);
}

void App::shutdown() {
  // Gone from the screen at once (the background work may take a moment to stop).
  if (window_) glfwHideWindow(window_);
  saveUiState();
  saveWindowPlace();
  stopping_ = true;  // (a big file still loading gives up)
  // Workers stop first (their results point into the app), while `jobs_`
  // still points at the Jobs: a job that ends now still calls jobs_->post().
  if (jobs_) jobs_->stop();
  jobs_.reset();
  viewer_.mesh.release();
  for (CachedMesh& c : meshCache_) c.mesh.release();
  meshCache_.clear();
  viewer_.target.release();
  viewer_.uvTarget.release();
  if (viewer_.gpuQueries[0] && glx::DeleteQueries) glx::DeleteQueries(2, viewer_.gpuQueries);
  thumbs_.reset();
  matcaps_.reset();
  renderer_.shutdown();
  lib_.close();
}

void App::saveUiState() {
  lib_.setSetting("ui.sidebarW", std::to_string(sidebarW_));
  lib_.setSetting("ui.sidebarOpen", sidebarOpen_ ? "1" : "0");
  lib_.setSetting("ui.inspectorOpen", inspectorOpen_ ? "1" : "0");
  lib_.setSetting("ui.previewDocked", previewDocked_ ? "1" : "0");
  lib_.setSetting("ui.inspectorW", std::to_string(inspectorW_));
  lib_.setSetting("ui.viewerFrac", std::to_string(viewerFrac_));
  lib_.setSetting("ui.infoFolded", std::to_string(infoFolded_));
  lib_.setSetting("ui.sideFolded", std::to_string(sideFolded_));
  lib_.setSetting("ui.infoHidden", infoHidden_ ? "1" : "0");
  lib_.setSetting("ui.tile", std::to_string(tileSize_));
  lib_.setSetting("ui.listRow", std::to_string(listRowSize_));
  lib_.setSetting("ui.view", std::to_string(static_cast<int>(viewMode_)));
  lib_.setSetting("ui.sort", std::to_string(static_cast<int>(sort_)));
  lib_.setSetting("ui.sortDesc", sortDesc_ ? "1" : "0");
  lib_.setSetting("viewer.shading", std::to_string(static_cast<int>(viewer_.shading)));
  lib_.setSetting("viewer.grid", viewer_.grid ? "1" : "0");
  lib_.setSetting("viewer.ao", viewer_.ao ? "1" : "0");
  lib_.setSetting("viewer.freeOrbit", viewer_.freeOrbit ? "1" : "0");
  lib_.setSetting("viewer.materials", viewer_.materials ? "1" : "0");
  lib_.setSetting("viewer.fps", showFps_ ? "1" : "0");
  lib_.setSetting("viewer.uncapped", uncappedFps_ ? "1" : "0");
  lib_.setSetting("viewer.matcap", viewer_.matcap);
  lib_.setSetting("thumbs.matcap", thumbMatcap_);
  {
    std::vector<std::string> files(zUpFiles_.begin(), zUpFiles_.end());
    std::sort(files.begin(), files.end());
    std::string s;
    for (const std::string& f : files) s += f + "\n";
    lib_.setSetting("viewer.zUpFiles", s);
  }
  lib_.setSetting("viewer.uv", viewer_.uvOpen ? "1" : "0");
  lib_.setSetting("import.copy", copyOnImport_ ? "1" : "0");
  lib_.setSetting("import.dir", libraryDir_);
  uiStateDirtyAt_ = 0.0;
}

void App::saveWindowPlace() {
  if (!window_) return;
  const bool maxed = glfwGetWindowAttrib(window_, GLFW_MAXIMIZED) != 0;
  lib_.setSetting("win.max", maxed ? "1" : "0");
  if (!maxed && !glfwGetWindowAttrib(window_, GLFW_ICONIFIED)) {
    int x, y, w, h;
    glfwGetWindowPos(window_, &x, &y);
    glfwGetWindowSize(window_, &w, &h);
    lib_.setSetting("win.rect", std::to_string(x) + " " + std::to_string(y) + " " + std::to_string(w) + " " +
                                    std::to_string(h));
  }
}

void App::restoreWindowPlace() {
  int x, y, w, h;
  const std::string rect = lib_.setting("win.rect");
  if (std::sscanf(rect.c_str(), "%d %d %d %d", &x, &y, &w, &h) == 4 && w > 200 && h > 150) {
    // Only onto a screen that's still there.
    int count = 0;
    GLFWmonitor** monitors = glfwGetMonitors(&count);
    for (int m = 0; m < count; ++m) {
      int mx, my, mw, mh;
      glfwGetMonitorWorkarea(monitors[m], &mx, &my, &mw, &mh);
      if (x + 40 >= mx && x + 40 < mx + mw && y + 10 >= my && y + 10 < my + mh) {
        glfwSetWindowPos(window_, x, y);
        glfwSetWindowSize(window_, w, h);
        break;
      }
    }
  }
  if (lib_.setting("win.max", "1") == "1") glfwMaximizeWindow(window_);
}

// --- import and scanning ---

void App::importPaths(const std::vector<std::string>& paths) {
  if (libraryUnavailable_) {
    toast("The library isn't open, so nothing can be added to it");
    return;
  }
  std::vector<std::string> folders, files;
  int skipped = 0;
  for (const std::string& raw : paths) {
    const std::string p = normalizePath(raw);
    std::error_code ec;
    const auto st = std::filesystem::status(u8(p), ec);
    if (std::filesystem::is_directory(st)) {
      folders.push_back(p);
    } else if (std::filesystem::is_regular_file(st) && isModelExtension(lower(pathU8(u8(p).extension())))) {
      files.push_back(p);
    } else {
      ++skipped;
    }
  }
  if (folders.empty() && files.empty()) {
    if (skipped) toast("Nothing to import: only FBX, OBJ, glTF, GLB and STL are read");
    return;
  }
  const int64_t intoCollection = source_.kind == SourceKind::Collection ? source_.id : 0;

  auto finish = [this, intoCollection](const std::vector<int64_t>& folderIds, const std::vector<std::string>& filePaths) {
    std::vector<int64_t> added;
    for (const std::string& f : filePaths) {
      FileEntry e;
      if (statFile(f, e)) added.push_back(lib_.addFile(e));
    }
    for (int64_t id : folderIds) scanFolder(id);
    if (intoCollection && !added.empty()) lib_.addToCollection(intoCollection, added);
    if (!added.empty()) {
      refreshVisible();
      selection_.clear();
      for (int64_t id : added) selection_.insert(id);
      focused_ = anchor_ = added.back();
      scrollToFocus_ = true;
    }
    std::string msg;
    if (!added.empty()) msg = "Added " + std::to_string(added.size()) + (added.size() == 1 ? " model" : " models");
    if (!folderIds.empty()) {
      if (!msg.empty()) msg += ", ";
      msg += "watching " + std::to_string(folderIds.size()) + (folderIds.size() == 1 ? " folder" : " folders");
    }
    toast(msg);
  };

  if (!copyOnImport_) {
    std::vector<int64_t> folderIds;
    for (const std::string& f : folders) folderIds.push_back(lib_.addFolder(f));
    finish(folderIds, files);
    return;
  }
  // Copying: into the Library folder (watched), then indexed from there.
  const std::string dest = libraryDir_;
  toast("Copying " + std::to_string(folders.size() + files.size()) + " item(s) into the library folder...");
  jobs_->run([this, dest, folders, files, finish] {
    std::error_code ec;
    const std::filesystem::path d = u8(dest);
    std::filesystem::create_directories(d, ec);
    std::vector<std::string> copied;
    std::string failed;
    for (const std::string& f : folders) {
      const std::filesystem::path target = freeName(d, u8(f).filename());
      std::filesystem::copy(u8(f), target, std::filesystem::copy_options::recursive, ec);
      if (ec) failed = pathU8(u8(f).filename());
    }
    for (const std::string& f : files) {
      const std::filesystem::path src = u8(f);
      const std::filesystem::path target = freeName(d, src.filename());
      if (std::filesystem::copy_file(src, target, ec)) {
        copied.push_back(pathU8(target));
        for (const std::filesystem::path& c : companions(src)) {
          std::filesystem::path rel = c.lexically_relative(src.parent_path());
          std::filesystem::create_directories((d / rel).parent_path(), ec);
          std::filesystem::copy_file(c, d / rel, std::filesystem::copy_options::skip_existing, ec);
        }
      } else {
        failed = pathU8(src.filename());
      }
    }
    jobs_->post([this, dest, copied, failed, finish] {
      const int64_t folderId = lib_.addFolder(dest);
      finish({folderId}, copied);
      if (!failed.empty()) toast("Couldn't copy " + failed);
    });
  });
}

void App::scanFolder(int64_t folderId) {
  const WatchedFolder* f = lib_.folder(folderId);
  if (!f) return;
  ++scansInFlight_;
  const std::string path = f->path;
  const std::vector<std::string> skip = lib_.excludedFolders();
  jobs_->run([this, folderId, path, skip] {
    std::vector<FileEntry> files = ::scanFolder(path, &stopping_, &skip);
    jobs_->post([this, folderId, files = std::move(files)] {
      --scansInFlight_;
      lib_.syncFolder(folderId, files);
    });
  });
}

void App::scanAll() {
  for (const WatchedFolder& f : lib_.folders()) scanFolder(f.id);
  // Files added by themselves: still there?
  std::vector<std::pair<int64_t, std::string>> loose;
  for (const Asset& a : lib_.assets()) {
    if (a.folderId == 0 && !a.hidden) loose.emplace_back(a.id, a.path);
  }
  if (loose.empty()) return;
  jobs_->run([this, loose] {
    std::vector<std::pair<int64_t, FileEntry>> found;
    std::vector<int64_t> gone;
    for (const auto& [id, path] : loose) {
      FileEntry e;
      if (statFile(path, e)) found.emplace_back(id, e);
      else gone.push_back(id);
    }
    jobs_->post([this, found, gone] {
      for (const auto& [id, e] : found) {
        const Asset* a = lib_.find(id);
        if (a && (a->size != e.size || a->mtime != e.mtime || a->missing)) lib_.addFile(e);
      }
      // (Marked missing, not forgotten: a drive may just be unplugged.)
      for (int64_t id : gone) lib_.setMissing(id, true);
    });
  });
}

// --- missing files ---

void App::findMissing(int64_t id) {
  const Asset* a = lib_.find(id);
  if (!a || !a->missing || finding_.count(id)) return;
  const std::string name = lower(pathU8(u8(a->path).filename()));
  // 1. The library knows the file at another place already (a scan found it
  // there): the same name and size.
  std::string known;
  for (const Asset& b : lib_.assets()) {
    if (b.id == id || b.missing || b.size != a->size || lower(pathU8(u8(b.path).filename())) != name) continue;
    known = b.path;
    if (b.mtime == a->mtime) break;
  }
  FileEntry e;
  if (!known.empty() && statFile(known, e)) {
    relinkMissing(id, e);
    return;
  }
  // 2. Its watched folder, looked through in the background: the same name
  // and size, else the only file of that name.
  const WatchedFolder* f = lib_.folder(a->folderId);
  if (!f) {
    pickMissingFile(id);
    return;
  }
  finding_.insert(id);
  toast("Looking for " + a->name + "...");
  const std::string root = f->path;
  const int64_t size = a->size;
  const std::vector<std::string> skip = lib_.excludedFolders();
  jobs_->run([this, id, root, name, size, skip] {
    const std::vector<FileEntry> files = ::scanFolder(root, &stopping_, &skip);
    std::vector<FileEntry> sameName;
    for (const FileEntry& fe : files) {
      if (lower(pathU8(u8(fe.path).filename())) == name) sameName.push_back(fe);
    }
    FileEntry found;
    bool ok = false;
    for (const FileEntry& fe : sameName) {
      if (fe.size == size) {
        found = fe;
        ok = true;
        break;
      }
    }
    if (!ok && sameName.size() == 1) {
      found = sameName[0];
      ok = true;
    }
    jobs_->post([this, id, ok, found] {
      finding_.erase(id);
      const Asset* a = lib_.find(id);
      if (!a || !a->missing) return;
      if (ok) {
        relinkMissing(id, found);
      } else {
        toast("Couldn't find " + a->name + ": pick the file");
        pickMissingFile(id);
      }
    });
  });
}

void App::pickMissingFile(int64_t id) {
  if (!lib_.find(id)) return;
  const std::vector<std::string> files = openModelFilesDialog(window_);
  if (files.empty()) return;
  FileEntry e;
  if (!statFile(normalizePath(files.front()), e)) {
    toast("Couldn't read that file");
    return;
  }
  relinkMissing(id, e);
}

void App::relinkMissing(int64_t id, const FileEntry& file) {
  if (!lib_.find(id)) return;
  const int64_t now = lib_.relink(id, file);
  if (!now) return;
  if (now != id) {
    // Merged into the entry the scan made for the file's new place.
    forgetThumb(id);
    if (selection_.erase(id)) selection_.insert(now);
    if (focused_ == id) focused_ = now;
  }
  toast("Found: " + file.path);
}

void App::pumpAnalysis() {
  // A few files at a time, and only so many bytes of them: a big FBX takes
  // several times its size in memory while it loads. One always goes,
  // however big.
  constexpr int64_t kBytesInFlight = 768ll << 20;
  // All the workers but one (a model opened in the view starts at once).
  const int limit = std::max(2, jobs_->threads() - 1);
  if (static_cast<int>(analyzing_.size()) >= limit || thumbQueue_.size() >= 3) return;
  int64_t inFlight = 0;
  for (const auto& [id, bytes] : analyzing_) inFlight += bytes;
  auto start = [this, &inFlight](const Asset& a) {
    analyzing_[a.id] = a.size;
    inFlight += a.size;
    const int64_t id = a.id, mtime = a.mtime, bytes = a.size;
    const std::string path = a.path;
    const bool zUp = zUpFiles_.count(lower(normalizePath(path))) != 0;  // (its thumbnail stands so)
    const double queuedAt = profileNowMs();
    jobs_->run([this, id, mtime, path, bytes, queuedAt, zUp] {
      // Below the window's priority (and so its helper threads): a big file
      // read in the background doesn't make the view stutter. (The worker
      // goes back to normal for the next job, which may be the view's.)
      struct Lowered {
        Lowered() { SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL); }
        ~Lowered() { SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL); }
      } lowered;
      double t = profileNowMs();
      profileRecord("job_wait", id, t - queuedAt, bytes);
      Model model;
      std::string error;
      auto mesh = std::make_shared<RenderMesh>();
      bool ok = loadModel(path, model, error, [this] { return stopping_.load(); });
      if (stopping_) return;  // closing: the rest (a big mesh's build) isn't waited for
      profileRecord("load", id, profileNowMs() - t, bytes);
      ModelStats stats;
      if (ok) {
        try {
          t = profileNowMs();
          *mesh = buildRenderMesh(model, 40.0f, false);  // (no wireframe: the thumbnail and stats need none)
          profileRecord("build", id, profileNowMs() - t, static_cast<int64_t>(mesh->indices.size() / 3));
          t = profileNowMs();
          stats = modelStats(model, *mesh);
          if (zUp) turnMeshUp(*mesh, true);  // (after the stats: they're the file's)
          profileRecord("stats", id, profileNowMs() - t);
        } catch (const std::bad_alloc&) {
          ok = false;
          error = "Not enough memory to open this file.";
        }
      }
      jobs_->post([this, id, mtime, ok, error, stats, mesh] {
        analyzing_.erase(id);
        if (!lib_.find(id) || error == kCancelled) return;
        if (!ok) {
          lib_.setAnalysisError(id, error, mtime);
          if (!customThumbs_.count(id)) thumbs_->forget(id);
          return;
        }
        lib_.setAnalysis(id, stats, mtime);
        thumbQueue_.push_back({id, mesh, profileNowMs()});
      });
    });
  };
  auto eligible = [&](const Asset* a) {
    return a && !a->hidden && a->needsAnalysis() && !analyzing_.count(a->id) &&
           (analyzing_.empty() || inFlight + a->size <= kBytesInFlight);
  };
  // What's on screen first, then the rest.
  for (int64_t id : visible_) {
    if (static_cast<int>(analyzing_.size()) >= limit) return;
    const Asset* a = lib_.find(id);
    if (eligible(a)) start(*a);
  }
  for (const Asset& a : lib_.assets()) {
    if (static_cast<int>(analyzing_.size()) >= limit) return;
    if (eligible(&a)) start(a);
  }
}

void App::renderPendingThumbnails() {
  const double t0 = glfwGetTime();
  while (!thumbQueue_.empty() && glfwGetTime() - t0 < 0.010) {
    PendingThumb p = std::move(thumbQueue_.front());
    thumbQueue_.erase(thumbQueue_.begin());
    double t = profileNowMs();
    profileRecord("render_wait", p.id, t - p.readyAt);
    GpuMesh g;
    uploadMesh(*p.mesh, g);
    profileRecord("upload", p.id, profileNowMs() - t);
    t = profileNowMs();
    std::vector<uint8_t> rgba;
    const bool drawn = renderer_.thumbnail(g, ThumbCache::kSize, rgba, thumbMatcapTexture());
    profileRecord("draw_read", p.id, profileNowMs() - t);
    if (drawn && !customThumbs_.count(p.id)) {  // (one set by hand stays)
      const Asset* a = lib_.find(p.id);
      thumbs_->put(p.id, std::move(rgba), a ? u8(a->path) : std::filesystem::path());
    }
    g.release();
  }
}

void App::saveCustomThumbs() {
  std::vector<int64_t> ids(customThumbs_.begin(), customThumbs_.end());
  std::sort(ids.begin(), ids.end());
  std::string s;
  for (int64_t id : ids) s += (s.empty() ? "" : " ") + std::to_string(id);
  lib_.setSetting("thumbs.custom", s);
}

void App::forgetThumb(int64_t id) {
  thumbs_->forget(id);
  if (customThumbs_.erase(id)) saveCustomThumbs();
}

bool App::canThumbFromView(int64_t id) const {
  const Viewer& v = viewer_;
  if (id <= 0 || v.setId != 0 || v.loading || !v.mesh.valid() || v.viewW <= 0 || v.viewH <= 0) return false;
  const Asset* a = lib_.find(id);
  if (!a || a->missing) return false;
  // (a library model in the side view, or its file in a tab of its own)
  return v.assetId == id || (!v.path.empty() && lower(v.path) == lower(a->path));
}

void App::thumbnailFromView(int64_t id) {
  if (!canThumbFromView(id)) return;
  const Asset* a = lib_.find(id);
  // The square in the middle of the view: as tall as it when it's wider
  // than tall, else as wide.
  const Viewer& v = viewer_;
  float fovY = 35.0f;
  if (v.viewW < v.viewH) {
    fovY = glm::degrees(2.0f * std::atan(std::tan(glm::radians(35.0f) * 0.5f) * v.viewW / v.viewH));
  }
  ViewParams p = viewerParams(1.0f, fovY);
  std::vector<uint8_t> rgba;
  if (!renderer_.snapshot(v.mesh, p, ThumbCache::kSize, rgba)) {
    toast("Couldn't draw the thumbnail");
    return;
  }
  thumbs_->put(id, std::move(rgba), u8(a->path));
  customThumbs_.insert(id);
  saveCustomThumbs();
  toast("Thumbnail set from the view");
}

void App::resetThumbnail(int64_t id) {
  if (!customThumbs_.erase(id)) return;
  saveCustomThumbs();
  // Analyzed again: the automatic picture is drawn then.
  if (lib_.find(id)) lib_.setAnalysisError(id, "", 0);
  toast("Thumbnail back to the automatic one");
}

void App::loadViewer(int64_t id) {
  if (id == viewer_.assetId && viewer_.setId == 0) return;
  viewer_.assetId = id;
  viewer_.setId = 0;
  viewer_.setOnly.clear();
  ++viewer_.token;
  stashViewerMesh();
  resetViewerAnim();
  viewer_.error.clear();
  viewer_.hoverPart = viewer_.soloPart = -1;
  viewer_.loading = false;
  viewer_.statsValid = false;
  const Asset* a = lib_.find(id);
  if (!a) return;
  if (a->missing) {
    viewer_.error = "The file isn't there any more.";
    return;
  }
  // Changed on disk since the last scan: the entry catches up (size, date;
  // analyzed again), so the library says what the file tab says.
  FileEntry e;
  if (statFile(a->path, e)) {
    viewer_.fileSize = e.size;
    if (e.size != a->size || e.mtime != a->mtime) {
      lib_.addFile(e);
      a = lib_.find(id);
    }
  }
  viewer_.path = a->path;
  startViewerLoad(a->path, id, a->mtime);
}

void App::loadSetViewer(int64_t setId, const std::vector<int64_t>& only) {
  if (viewer_.setId == setId && viewer_.assetId == 0 && viewer_.setOnly == only) return;
  viewer_.assetId = 0;
  viewer_.setId = setId;
  viewer_.setOnly = only;
  ++viewer_.token;
  stashViewerMesh();
  resetViewerAnim();
  viewer_.error.clear();
  viewer_.hoverPart = viewer_.soloPart = -1;
  viewer_.loading = false;
  viewer_.statsValid = false;
  const ModelSet* s = lib_.findSet(setId);
  if (!s) return;
  const bool inPlace = s->inPlace;
  std::vector<std::string> paths, names;
  std::vector<int64_t> sizes;
  // A set: its models as their files have them. One in place (the parts of
  // one model) stands Z up when its parts do (they follow their model).
  bool allZUp = true;
  for (int64_t id : lib_.setMembers(setId)) {
    if (!only.empty() && !std::binary_search(only.begin(), only.end(), id)) continue;
    const Asset* a = lib_.find(id);
    if (!a || a->missing) continue;
    paths.push_back(a->path);
    names.push_back(a->name);
    sizes.push_back(a->size);
    allZUp &= zUpFiles_.count(lower(normalizePath(a->path))) != 0;
  }
  viewer_.zUp = inPlace && allZUp && !paths.empty();
  if (paths.empty()) {
    viewer_.error = "This set has no models to show.";
    return;
  }
  viewer_.path.clear();
  viewer_.loading = true;
  viewer_.uvRequested = false;  // (a set has no UV view)
  viewer_.loadStarted = glfwGetTime();
  const uint64_t token = viewer_.token;
  auto doneCount = std::make_shared<std::atomic<int>>(0);
  viewer_.setLoadDone = doneCount;
  viewer_.setLoadTotal = static_cast<int>(paths.size());
  // Its models read several at a time (all the workers but one; no more
  // than so many bytes of files at once), then all as one mesh: on the
  // table, or in place.
  const int threads = std::max(1, jobs_->threads() - 1);
  jobs_->run(
      [this, token, paths, names, sizes, inPlace, threads, doneCount] {
        auto cancel = [this, token] { return stopping_ || viewer_.token != token; };
        SetLoad load = loadModelsAsParts(paths, sizes, names, inPlace, threads, 768ll << 20, doneCount.get(), cancel);
        if (cancel()) return;
        auto mesh = std::make_shared<RenderMesh>(std::move(load.mesh));
        const ModelStats total = load.total;
        const int failed = load.failed;
        std::string error;
        if (load.outOfMemory) error = "Not enough memory to show the whole set.";
        else if (total.parts == 0) error = "None of the set's models could be read.";
        jobs_->post([this, token, mesh, total, error, failed] {
          if (token != viewer_.token) return;
          viewer_.loading = false;
          if (!error.empty()) {
            viewer_.error = error;
            return;
          }
          uploadMesh(*mesh, viewer_.mesh);
          viewer_.stats = total;
          viewer_.statsValid = true;
          meshShown();
          if (failed) toast(std::to_string(failed) + (failed == 1 ? " model of the set" : " models of the set") +
                            " couldn't be read");
        });
      },
      true);
}

void App::breakIntoSet(int64_t assetId, bool byObjects) {
  if (libraryUnavailable_) {
    toast("The library isn't open, so nothing can be added to it");
    return;
  }
  const Asset* a = lib_.find(assetId);
  if (!a || a->missing || breaking_.count(assetId)) return;  // (its progress: the status bar)
  const std::string path = a->path, name = a->name, dest = libraryDir_;
  const bool zUp = zUpFiles_.count(lower(normalizePath(path))) != 0;
  auto progress = std::make_shared<BreakProgress>();
  progress->name = name;
  breaking_[assetId] = progress;
  jobs_->run([this, assetId, byObjects, path, name, dest, zUp, progress] {
    std::vector<std::string> written;
    std::string error;
    try {
      Model model;
      if (!loadModel(path, model, error, [this] { return stopping_.load(); })) {
        if (error.empty()) error = "Couldn't read the file.";
      } else {
        progress->stage = 1;
        std::vector<SubMesh> parts;
        if (byObjects) {
          int n = 0;
          for (SubMesh& m : model.meshes) {
            ++n;
            if (m.indices.empty()) continue;
            if (m.name.empty()) m.name = name + " " + std::to_string(n);
            parts.push_back(std::move(m));
          }
        } else {
          for (const SubMesh& m : model.meshes) {
            bool tooMany = false;
            size_t count = 0;
            const size_t room = kMaxLooseParts - std::min(kMaxLooseParts, parts.size());
            std::vector<SubMesh> loose = splitLooseParts(m, m.name.empty() || model.meshes.size() == 1 ? name : m.name,
                                                         room, tooMany, count);
            if (tooMany) {
              error = "Over " + std::to_string(kMaxLooseParts) + " loose parts: it falls into crumbs (try by objects).";
              break;
            }
            for (SubMesh& p : loose) parts.push_back(std::move(p));
          }
        }
        const bool metric = model.metric;
        model = Model();  // (its memory goes before the files are written)
        if (error.empty() && parts.size() < 2) {
          error = byObjects ? "It's one object: nothing to break apart (try loose parts)."
                            : "It's all one piece: nothing to break apart.";
        }
        if (error.empty()) {
          // Files in "<model> parts" in the library folder; meters (FBX,
          // glTF...) as GLB, files without a unit (STL, OBJ...) as STL.
          const char* ext = metric ? ".glb" : ".stl";
          std::error_code ec;
          std::filesystem::create_directories(u8(dest), ec);
          const std::filesystem::path dir = freeName(u8(dest), u8(fileNameFor(name, "Model") + " parts"));
          std::filesystem::create_directories(dir, ec);
          if (ec) error = "Couldn't make the folder " + pathU8(dir);
          progress->total = static_cast<int>(parts.size());
          progress->stage = 2;
          for (size_t i = 0; i < parts.size() && error.empty(); ++i) {
            if (stopping_) return;
            const std::string base = fileNameFor(parts[i].name, "Part " + std::to_string(i + 1));
            const std::filesystem::path file = freeName(dir, u8(base + ext));
            const bool ok = metric ? writeGlb(file, parts[i], error) : writeStl(file, parts[i], error);
            if (ok) written.push_back(pathU8(file));
            parts[i] = SubMesh();
            progress->done = static_cast<int>(i + 1);
          }
          progress->stage = 3;
        }
      }
    } catch (const std::bad_alloc&) {
      error = "Not enough memory to break this model apart.";
    }
    jobs_->post([this, assetId, name, written, error, zUp] {
      breaking_.erase(assetId);
      if (!error.empty() && error != kCancelled) toast("Couldn't break \"" + name + "\" apart: " + error);
      if (written.empty()) return;
      std::vector<int64_t> ids;
      for (const std::string& f : written) {
        FileEntry e;
        if (!statFile(f, e)) continue;
        ids.push_back(lib_.addFile(e));
        if (zUp) zUpFiles_.insert(lower(normalizePath(f)));  // (they stand as their model does)
      }
      if (zUp) uiStateDirtyAt_ = ImGui::GetTime();
      if (ids.empty()) return;
      const int64_t sid = lib_.createSet(name);
      lib_.addToSet(sid, ids);
      lib_.setSetInPlace(sid, true);
      openSet(sid, 0);
      toast("\"" + name + "\" broken into " + std::to_string(ids.size()) + " parts: the set \"" + name + "\"");
    });
  });
}

void App::mergeModels(const std::vector<int64_t>& ids, const std::string& name, bool trashThem) {
  if (libraryUnavailable_) {
    toast("The library isn't open, so nothing can be added to it");
    return;
  }
  std::vector<std::string> paths;
  std::vector<int64_t> merged;
  bool allZUp = true;
  for (int64_t id : ids) {
    const Asset* a = lib_.find(id);
    if (!a || a->missing) continue;
    paths.push_back(a->path);
    merged.push_back(id);
    allZUp &= zUpFiles_.count(lower(normalizePath(a->path))) != 0;
  }
  if (paths.size() < 2) {
    toast("Pick two models or more to merge");
    return;
  }
  // The new file: next to the first model when that's in the library folder
  // (a broken-apart model's parts), else in the library folder itself.
  std::string dest = libraryDir_;
  if (pathInside(paths[0], libraryDir_)) dest = pathU8(u8(paths[0]).parent_path());
  auto progress = std::make_shared<BreakProgress>();
  progress->name = name;
  progress->merge = true;
  progress->total = static_cast<int>(paths.size());
  merging_.push_back(progress);
  jobs_->run([this, paths, merged, name, dest, trashThem, allZUp, progress] {
    std::string error, written;
    try {
      // Every model's meshes, as they are in their files, into one mesh.
      SubMesh one;
      one.name = name;
      bool normals = true, metric = true, plain = true;
      for (size_t i = 0; i < paths.size() && error.empty(); ++i) {
        Model model;
        std::string err;
        if (!loadModel(paths[i], model, err, [this] { return stopping_.load(); })) {
          error = err == kCancelled ? err : "Couldn't read " + pathU8(u8(paths[i]).filename()) + ": " + err;
          break;
        }
        metric &= model.metric;
        plain &= !model.metric;
        for (const SubMesh& m : model.meshes) {
          const uint32_t base = static_cast<uint32_t>(one.positions.size());
          one.positions.insert(one.positions.end(), m.positions.begin(), m.positions.end());
          for (uint32_t k : m.indices) one.indices.push_back(base + k);
          normals &= m.cornerNormals.size() == m.indices.size();
          if (normals) one.cornerNormals.insert(one.cornerNormals.end(), m.cornerNormals.begin(), m.cornerNormals.end());
        }
        progress->done = static_cast<int>(i + 1);
      }
      if (!normals) one.cornerNormals.clear();  // (some had none: worked out by the viewer, for all)
      if (error.empty() && !metric && !plain) {
        error = "Some are in meters and some in file units: they can't be put in one file as they are.";
      }
      if (error.empty() && one.indices.empty()) error = "There's nothing to merge.";
      if (error.empty()) {
        progress->stage = 2;
        std::error_code ec;
        std::filesystem::create_directories(u8(dest), ec);
        const std::filesystem::path file = freeName(u8(dest), u8(fileNameFor(name, "Merged") + (metric ? ".glb" : ".stl")));
        if (metric ? writeGlb(file, one, error) : writeStl(file, one, error)) written = pathU8(file);
        progress->stage = 3;
      }
    } catch (const std::bad_alloc&) {
      error = "Not enough memory to merge these models.";
    }
    jobs_->post([this, merged, name, written, error, trashThem, allZUp, progress] {
      merging_.erase(std::remove(merging_.begin(), merging_.end(), progress), merging_.end());
      if (!error.empty() && error != kCancelled) toast("Couldn't merge: " + error);
      FileEntry e;
      if (written.empty() || !statFile(written, e)) return;
      const int64_t id = lib_.addFile(e);
      if (allZUp) {
        zUpFiles_.insert(lower(normalizePath(written)));  // (it stands as its parts did)
        uiStateDirtyAt_ = ImGui::GetTime();
      }
      // Where the parts were, it is: their sets (in their place, when they
      // go to the Trash) and their collections.
      for (const ModelSet& s : std::vector<ModelSet>(lib_.sets())) {
        const bool had = std::any_of(merged.begin(), merged.end(), [&](int64_t m) { return lib_.inSet(s.id, m); });
        if (!had) continue;
        lib_.addToSet(s.id, {id});
        if (trashThem) lib_.removeFromSet(s.id, merged);
      }
      for (const Collection& c : std::vector<Collection>(lib_.collections())) {
        const bool had = std::any_of(merged.begin(), merged.end(), [&](int64_t m) { return lib_.inCollection(c.id, m); });
        if (had) lib_.addToCollection(c.id, {id});
      }
      if (trashThem) {
        lib_.setHidden(merged, true);
        for (int64_t m : merged) selection_.erase(m);
      }
      refreshVisible();
      selection_.clear();
      selection_.insert(id);
      focused_ = anchor_ = id;
      scrollToFocus_ = true;
      toast("Merged " + std::to_string(merged.size()) + " models into \"" + name + "\"" +
                (trashThem ? " (they're in the Trash)" : ""),
            trashThem ? merged : std::vector<int64_t>());
    });
  });
}

void App::openInViewer(const std::string& path) {
  viewer_.setId = 0;
  viewer_.setOnly.clear();
  viewer_.assetId = -1;  // (a file outside the library)
  ++viewer_.token;
  stashViewerMesh();
  resetViewerAnim();
  viewer_.error.clear();
  viewer_.hoverPart = viewer_.soloPart = -1;
  viewer_.statsValid = false;
  viewer_.path = normalizePath(path);
  FileEntry e;
  viewer_.fileSize = statFile(viewer_.path, e) ? e.size : 0;
  // In the library but changed since the last scan: its entry catches up too.
  if (const Asset* a = lib_.findByPath(viewer_.path); a && !a->hidden && viewer_.fileSize &&
                                                      (a->size != e.size || a->mtime != e.mtime)) {
    lib_.addFile(e);
  }
  const std::string name = pathU8(u8(viewer_.path).filename());
  glfwSetWindowTitle(window_, (name + "  -  Creative Cell").c_str());
  // The models next to it, for the arrows.
  if (siblingsDir_ != pathU8(u8(viewer_.path).parent_path())) {
    siblingsDir_ = pathU8(u8(viewer_.path).parent_path());
    siblings_.clear();
    std::error_code ec;
    for (const auto& f : std::filesystem::directory_iterator(u8(siblingsDir_), ec)) {
      if (f.is_regular_file(ec) && isModelExtension(lower(pathU8(f.path().extension())))) {
        siblings_.push_back(normalizePath(pathU8(f.path())));
      }
    }
    std::sort(siblings_.begin(), siblings_.end(), [](const std::string& a, const std::string& b) { return lower(a) < lower(b); });
  }
  startViewerLoad(viewer_.path, -1, 0);
}

void App::startViewerLoad(const std::string& path, int64_t id, int64_t mtime) {
  viewer_.zUp = zUpFiles_.count(lower(normalizePath(path))) != 0;  // (this model's own)
  if (showCachedMesh(path)) return;
  viewer_.loading = true;
  viewer_.loadStarted = glfwGetTime();
  const uint64_t token = viewer_.token;
  // The file as it's read now: the key it's kept under after.
  FileEntry e;
  const bool stated = statFile(path, e);
  const std::string key = stated ? lower(normalizePath(path)) : std::string();
  const int64_t fileSize = stated ? e.size : 0, fileMtime = stated ? e.mtime : 0;
  const bool zUp = viewer_.zUp;  // turned here (the GPU's copy isn't touched after)
  const bool uvs = viewer_.uvOpen;  // (its UV layout: only while the UV window is open)
  viewer_.uvRequested = uvs;
  jobs_->run(
      [this, token, id, path, mtime, key, fileSize, fileMtime, zUp, uvs] {
        Model model;
        std::string error;
        auto mesh = std::make_shared<RenderMesh>();
        // Another model picked meanwhile: this one gives up halfway.
        // (with its animation: the viewer plays it; and its materials)
        bool ok = loadModel(
            path, model, error, [this, token] { return stopping_ || viewer_.token != token; }, true, true, uvs);
        ModelStats stats;
        if (ok) {
          try {
            *mesh = buildRenderMesh(model);
            stats = modelStats(model, *mesh);
            if (zUp) turnMeshUp(*mesh, true);  // (after the stats: they're the file's)
          } catch (const std::bad_alloc&) {
            ok = false;
            error = "Not enough memory to open this file.";
          }
        }
        std::shared_ptr<Rig> rig = ok && !mesh->skinSlots.empty() ? model.rig : nullptr;
        jobs_->post([this, token, id, path, mtime, ok, error, stats, mesh, rig, key, fileSize, fileMtime, zUp] {
          if (token != viewer_.token) return;
          viewer_.loading = false;
          if (!ok) {
            viewer_.error = error;
            return;
          }
          trimMeshCache();  // (room made first when video memory is short)
          uploadMesh(*mesh, viewer_.mesh);
          viewer_.meshKey = key;
          viewer_.meshSize = fileSize;
          viewer_.meshMtime = fileMtime;
          startViewerAnim(rig, path);
          viewer_.stats = stats;
          viewer_.statsValid = true;
          // The same load serves the library when it wasn't analyzed yet, or
          // its analysis failed (as when the memory was short then).
          bool turned = zUp;
          const Asset* a = id > 0 ? lib_.find(id) : nullptr;
          if (a && (a->needsAnalysis() || !a->error.empty()) && a->mtime == mtime && !analyzing_.count(id)) {
            lib_.setAnalysis(id, stats, mtime);
            // (the library's picture stands as the model does in the view: its own Z up)
            const bool auto_ = !customThumbs_.count(id);  // (one set by hand stays)
            std::vector<uint8_t> rgba;
            if (auto_ && renderer_.thumbnail(viewer_.mesh, ThumbCache::kSize, rgba, thumbMatcapTexture())) {
              thumbs_->put(id, std::move(rgba), u8(a->path));
            }
          }
          meshShown(turned);
          // Loaded again (for its UVs): the camera where it was.
          if (viewer_.keepCamera && viewer_.keptCameraKey == key && zUp == viewer_.zUp) viewer_.camera = viewer_.keptCamera;
          viewer_.keepCamera = false;
        });
      },
      true);
}

void App::startViewerAnim(std::shared_ptr<Rig> rig, const std::string& path) {
  if (!rig || !viewer_.mesh.skinVbo) return;
  viewer_.anim.rig = rig;
  viewer_.anim.playing = true;  // (an animated file starts moving)
  // Seen before (another tab and back): where it was left, paused or not.
  const auto place = viewer_.animPlaces.find(lower(normalizePath(path)));
  if (place != viewer_.animPlaces.end()) {
    viewer_.anim.clip = std::clamp(place->second.clip, 0, static_cast<int>(rig->clips.size()) - 1);
    viewer_.anim.time =
        std::clamp(place->second.time, 0.0, static_cast<double>(rig->clips[viewer_.anim.clip].duration));
    viewer_.anim.playing = place->second.playing;
  }
}

namespace {
// What a mesh takes on the GPU (near enough: the buffers and the pictures).
size_t gpuMeshBytes(const GpuMesh& m) {
  size_t edges = 0;
  for (const RenderMesh::Part& p : m.parts) edges += p.edgeCount + p.uvEdgeCount;
  size_t b = m.vertexCount * 6 * sizeof(float) + (m.indexCount + edges) * sizeof(uint32_t);
  if (m.skinVbo) b += m.vertexCount * 4 * (sizeof(uint16_t) + sizeof(float));
  if (m.uvVbo) b += m.vertexCount * 2 * sizeof(float);
  b += m.textures.size() * (size_t(16) << 20);  // (a 2K picture with its mipmaps)
  return b;
}

// Free video memory in bytes (NVIDIA only; 0: not known).
size_t freeVideoMemory() {
  GLint kb = 0;
  while (glGetError() != GL_NO_ERROR) {
  }
  glGetIntegerv(GL_GPU_MEMORY_INFO_CURRENT_AVAILABLE_VIDMEM_NVX, &kb);
  if (glGetError() != GL_NO_ERROR) return 0;
  return static_cast<size_t>(std::max(kb, 0)) << 10;
}
}  // namespace

void App::stashViewerMesh() {
  if (!viewer_.mesh.valid() || viewer_.meshKey.empty()) {
    viewer_.mesh.release();
  } else {
    for (size_t i = 0; i < meshCache_.size(); ++i) {
      if (meshCache_[i].key == viewer_.meshKey) {
        meshCache_[i].mesh.release();
        meshCache_.erase(meshCache_.begin() + static_cast<std::ptrdiff_t>(i));
        break;
      }
    }
    CachedMesh c;
    c.key = viewer_.meshKey;
    c.size = viewer_.meshSize;
    c.mtime = viewer_.meshMtime;
    c.mesh = viewer_.mesh;
    c.zUp = viewer_.zUp;
    c.uvLayout = viewer_.uvRequested;
    c.stats = viewer_.stats;
    c.rig = viewer_.anim.rig;
    c.camera = viewer_.camera;
    c.bytes = gpuMeshBytes(viewer_.mesh);
    meshCache_.push_back(std::move(c));
    viewer_.mesh = GpuMesh();  // (the cache has its buffers now)
  }
  viewer_.meshKey.clear();
  trimMeshCache();
}

bool App::showCachedMesh(const std::string& path) {
  FileEntry e;
  if (meshCache_.empty() || !statFile(path, e)) return false;
  const std::string key = lower(normalizePath(path));
  for (size_t i = 0; i < meshCache_.size(); ++i) {
    CachedMesh& c = meshCache_[i];
    if (c.key != key) continue;
    // Changed on disk, or the UV window wants the UVs it was read without: read again.
    if (c.size != e.size || c.mtime != e.mtime || (viewer_.uvOpen && !c.uvLayout)) {
      c.mesh.release();
      meshCache_.erase(meshCache_.begin() + static_cast<std::ptrdiff_t>(i));
      return false;
    }
    viewer_.mesh.release();
    viewer_.mesh = c.mesh;
    viewer_.meshKey = c.key;
    viewer_.meshSize = c.size;
    viewer_.meshMtime = c.mtime;
    viewer_.uvRequested = c.uvLayout;
    viewer_.stats = c.stats;
    viewer_.statsValid = true;
    viewer_.loading = false;
    const bool turned = c.zUp;
    const Camera camera = c.camera;
    const std::shared_ptr<Rig> rig = c.rig;
    meshCache_.erase(meshCache_.begin() + static_cast<std::ptrdiff_t>(i));
    startViewerAnim(rig, path);
    meshShown(turned);
    if (turned == viewer_.zUp) viewer_.camera = camera;  // where it was left
    return true;
  }
  return false;
}

void App::trimMeshCache() {
  // A few models, so much memory in all; and none kept while the card is
  // short of memory (the shown model would be drawn from system memory then).
  constexpr size_t kBudget = size_t(1280) << 20, kKeepFree = size_t(768) << 20;
  constexpr size_t kMaxModels = 8;
  size_t total = 0;
  for (const CachedMesh& c : meshCache_) total += c.bytes;
  while (!meshCache_.empty()) {
    const size_t free = freeVideoMemory();
    if (total <= kBudget && meshCache_.size() <= kMaxModels && (free == 0 || free >= kKeepFree)) break;
    total -= meshCache_.front().bytes;
    meshCache_.front().mesh.release();
    meshCache_.erase(meshCache_.begin());
  }
}

void App::meshShown(bool turned) {
  if (viewer_.zUp != turned) turnMeshUp(viewer_.mesh, viewer_.zUp);
  frameViewer();
  viewer_.floorY = viewer_.mesh.min.y;
  viewer_.gridStep = niceGridStep(std::max(viewer_.mesh.radius(), 1e-4f));
  // The UV view: the whole square, over the model's first picture.
  viewer_.uvScale = 0.0f;
  viewer_.uvPicture = -1;
  for (size_t i = 0; i < viewer_.mesh.textures.size() && viewer_.mesh.uvVbo; ++i) {
    if (viewer_.mesh.textures[i]) {
      viewer_.uvPicture = static_cast<int>(i);
      break;
    }
  }
}

void App::setUvOpen(bool on) {
  if (viewer_.uvOpen == on) return;
  viewer_.uvOpen = on;
  uiStateDirtyAt_ = ImGui::GetTime();
  // Shown (or on its way) without its UVs: read again with them.
  if (on && !viewer_.uvRequested && viewer_.setId == 0 && viewer_.assetId != 0 && !viewer_.path.empty()) {
    reloadViewer();
  }
}

void App::reloadViewer() {
  viewer_.keepCamera = viewer_.mesh.valid() && !viewer_.meshKey.empty();
  viewer_.keptCamera = viewer_.camera;
  viewer_.keptCameraKey = viewer_.meshKey;
  if (viewer_.assetId > 0) {
    const int64_t id = viewer_.assetId;
    viewer_.assetId = 0;  // (else it's taken as already shown)
    loadViewer(id);
  } else if (viewer_.assetId == -1) {
    const std::string path = viewer_.path;
    openInViewer(path);
  }
}

void App::setViewerZUp(bool on) {
  if (viewer_.zUp == on) return;
  viewer_.zUp = on;
  uiStateDirtyAt_ = ImGui::GetTime();
  // Kept for this model (a set's isn't: its models are the files as they are).
  if (viewer_.setId == 0 && !viewer_.path.empty()) {
    const std::string key = lower(normalizePath(viewer_.path));
    if (on) zUpFiles_.insert(key);
    else zUpFiles_.erase(key);
  }
  // A set in place (one model's parts): every part turns with it, their
  // thumbnails made again standing so.
  if (const ModelSet* s = viewer_.setId ? lib_.findSet(viewer_.setId) : nullptr; s && s->inPlace) {
    for (int64_t id : lib_.setMembers(s->id)) {
      const Asset* a = lib_.find(id);
      if (!a) continue;
      const std::string key = lower(normalizePath(a->path));
      if (on == (zUpFiles_.count(key) != 0)) continue;
      if (on) zUpFiles_.insert(key);
      else zUpFiles_.erase(key);
      if (!customThumbs_.count(id) && !a->missing) lib_.setAnalysisError(id, "", 0);  // (analyzed again)
    }
  }
  if (!viewer_.mesh.valid()) return;
  turnMeshUp(viewer_.mesh, on);
  viewer_.floorY = viewer_.mesh.min.y;
  frameViewer();
  // Its library thumbnail stands the same way (unless one was set by hand).
  if (viewer_.setId == 0 && !viewer_.loading) {
    const Asset* a = viewer_.assetId > 0 ? lib_.find(viewer_.assetId) : lib_.findByPath(viewer_.path);
    if (a && !a->hidden && !a->needsAnalysis() && a->error.empty() && !customThumbs_.count(a->id)) {
      std::vector<uint8_t> rgba;
      if (renderer_.thumbnail(viewer_.mesh, ThumbCache::kSize, rgba, thumbMatcapTexture())) {
        thumbs_->put(a->id, std::move(rgba), u8(a->path));
      }
    }
  }
}

void App::frameViewer() {
  if (!viewer_.mesh.valid()) return;
  // The bounding sphere fits the narrower of the two view angles (a tall
  // panel is narrow sideways), with a little air. Camera::frame stands
  // 2.2 x the radius it's given off the center.
  const float r = std::max(viewer_.mesh.radius(), 1e-4f);
  const float halfV = glm::radians(35.0f) * 0.5f;
  const float halfH = std::atan(std::tan(halfV) * std::max(viewer_.aspect, 0.1f));
  const float dist = r / std::sin(std::min(halfV, halfH)) * 1.08f;
  viewer_.camera.frame(viewer_.mesh.center(), dist / 2.2f);
}

void App::removeFromLibrary(const std::vector<int64_t>& ids) {
  if (ids.empty()) return;
  lib_.setHidden(ids, true);
  for (int64_t id : ids) selection_.erase(id);
  if (!isSelected(focused_)) focused_ = selection_.empty() ? 0 : *selection_.begin();
  toast("Moved " + std::to_string(ids.size()) + (ids.size() == 1 ? " model" : " models") + " to the Trash", ids);
}

void App::restoreFromTrash(const std::vector<int64_t>& ids) {
  if (ids.empty()) return;
  lib_.setHidden(ids, false);
  for (int64_t id : ids) selection_.erase(id);
  if (!isSelected(focused_)) focused_ = selection_.empty() ? 0 : *selection_.begin();
  toast("Restored " + std::to_string(ids.size()) + (ids.size() == 1 ? " model" : " models"));
}

void App::restoreSet(int64_t setId) {
  int back = 0, gone = 0, inHidden = 0;
  std::vector<int64_t> unhide;
  for (const Library::SetItem& item : lib_.setItemsGone(setId)) {
    if (const Asset* a = lib_.findByPath(item.path)) {  // removed with Undo: still there, hidden
      unhide.push_back(a->id);
      ++back;
      continue;
    }
    FileEntry e;
    if (!statFile(item.path, e)) {
      ++gone;
    } else if (lib_.isExcluded(item.path)) {
      ++inHidden;  // (its folder is hidden: shown again, it's back by itself)
    } else {
      lib_.addFile(e);  // (back in the set as it's added)
      ++back;
    }
  }
  if (!unhide.empty()) lib_.setHidden(unhide, false);
  std::string msg = "Restored " + std::to_string(back) + (back == 1 ? " model" : " models");
  if (inHidden) msg += "; " + std::to_string(inHidden) + " in hidden folders (show them to bring those back)";
  if (gone) msg += "; " + std::to_string(gone) + " no longer on disk";
  toast(msg);
}

void App::deleteFiles(const std::vector<int64_t>& ids) {
  std::vector<std::string> paths;
  std::vector<int64_t> found;
  for (int64_t id : ids) {
    if (const Asset* a = lib_.find(id)) {
      // (a file already gone from disk: only its entry goes)
      std::error_code ec;
      if (std::filesystem::exists(u8(a->path), ec)) paths.push_back(a->path);
      found.push_back(id);
    }
  }
  if (!paths.empty() && !moveToRecycleBin(paths)) {
    toast("Couldn't move the files to the Recycle Bin");
    return;
  }
  for (int64_t id : found) {
    forgetThumb(id);
    selection_.erase(id);
    if (viewer_.assetId == id) loadViewer(0);
  }
  lib_.forget(found);
  if (!isSelected(focused_)) focused_ = 0;
  toast("Moved " + std::to_string(found.size()) + (found.size() == 1 ? " file" : " files") + " to the Recycle Bin");
}

void App::toast(const std::string& text, std::vector<int64_t> undoUnhide) {
  if (text.empty()) return;
  toasts_.push_back({text, ImGui::GetTime() + (undoUnhide.empty() ? 3.5 : 7.0), std::move(undoUnhide)});
  if (toasts_.size() > 3) toasts_.erase(toasts_.begin());
}

// --- what's shown ---

const FormatInfo kFormats[] = {
    {"fbx", "FBX", ".fbx", "Meshes, skeletons and animation (binary and ASCII)"},
    {"gltf", "glTF", ".gltf .glb", "Meshes, skins and animation (Draco, embedded or separate files)"},
    {"obj", "OBJ", ".obj", "Polygons, groups and objects"},
    {"stl", "STL", ".stl", "Binary and ASCII"},
    {"step", "STEP", ".step .stp", "CAD solids and assemblies (AP203 / AP214 / AP242)"},
    {"3mf", "3MF", ".3mf", "3D printing projects (components, several parts)"},
    {"ply", "PLY", ".ply", "Scans: ASCII and binary, with normals"},
    {"dae", "COLLADA", ".dae", "Scenes, polygons, skinned meshes at rest"},
    {"3ds", "3DS", ".3ds", "3D Studio meshes, with their quad edges"},
    {"amf", "AMF", ".amf", "3D printing, plain or zipped"},
    {"off", "OFF", ".off", "Object File Format (ASCII)"},
};
const int kFormatCount = static_cast<int>(sizeof kFormats / sizeof kFormats[0]);

std::string formatKeyOf(const std::string& ext) {
  if (ext == "glb") return "gltf";
  if (ext == "stp") return "step";
  return ext;
}

bool App::formatShown(const std::string& ext) const {
  return hiddenFormats_.empty() || !hiddenFormats_.count(formatKeyOf(ext));
}

void App::setFormatShown(const std::string& key, bool shown) {
  if (shown == !hiddenFormats_.count(key)) return;
  if (shown) hiddenFormats_.erase(key);
  else hiddenFormats_.insert(key);
  ++formatsRev_;
  if (!format_.empty() && hiddenFormats_.count(format_)) format_.clear();  // (the toolbar's filter: off with it)
  std::string saved;
  for (int i = 0; i < kFormatCount; ++i) {
    if (!hiddenFormats_.count(kFormats[i].key)) continue;
    if (!saved.empty()) saved += ',';
    saved += kFormats[i].key;
  }
  lib_.setSetting("library.hiddenFormats", saved);
}

bool App::inSource(const Asset& a, const Source& s) const {
  if (s.kind == SourceKind::Trash) return a.hidden && formatShown(a.ext);
  if (!listed(a)) return false;
  switch (s.kind) {
    case SourceKind::All:
      return true;
    case SourceKind::Recent:
      return a.added >= nowSeconds() - kRecentSeconds;
    case SourceKind::Missing:
      return a.missing;
    case SourceKind::Folder:
      return a.folderId == s.id && (s.sub.empty() || pathInside(a.path, s.sub));
    case SourceKind::Collection:
      return lib_.inCollection(s.id, a.id);
    case SourceKind::Set:
      return lib_.inSet(s.id, a.id);
    case SourceKind::Trash:
      break;
  }
  return false;
}

void App::refreshVisible() {
  // Analysis results come one by one, many a second while a library is
  // first read: what they change (the count left, the sort by triangles) is
  // caught up with twice a second, not at every one (each catch-up goes
  // through every model).
  const double now = glfwGetTime();
  if (seenAnalysisRev_ != lib_.analysisRevision() && now - seenAnalysisAt_ > 0.5) {
    seenAnalysisRev_ = lib_.analysisRevision();
    seenAnalysisAt_ = now;
  }
  // Counts for the sidebar.
  if (countsRev_ != lib_.revision() + formatsRev_ || countsAnalysisRev_ != seenAnalysisRev_) {
    countsRev_ = lib_.revision() + formatsRev_;
    countsAnalysisRev_ = seenAnalysisRev_;
    countAll_ = countRecent_ = countMissing_ = countPending_ = countTrash_ = 0;
    std::map<int64_t, int> perFolder;
    const int64_t recent = nowSeconds() - kRecentSeconds;
    for (const Asset& a : lib_.assets()) {
      if (a.hidden && formatShown(a.ext)) ++countTrash_;
      if (!listed(a)) continue;
      ++countAll_;
      countRecent_ += a.added >= recent;
      countMissing_ += a.missing;
      countPending_ += a.needsAnalysis();
      if (a.folderId) ++perFolder[a.folderId];
    }
    folderCounts_.assign(perFolder.begin(), perFolder.end());
    if (source_.kind == SourceKind::Missing && countMissing_ == 0) source_ = Source();
    if (source_.kind == SourceKind::Folder && !lib_.folder(source_.id)) source_ = Source();
    if (source_.kind == SourceKind::Collection) {
      const auto& cs = lib_.collections();
      if (std::none_of(cs.begin(), cs.end(), [&](const Collection& c) { return c.id == source_.id; })) source_ = Source();
    }
    if (source_.kind == SourceKind::Set && !lib_.findSet(source_.id)) {
      // The set is gone: back to where it was opened from.
      const auto& cs = lib_.collections();
      const bool parentThere =
          std::any_of(cs.begin(), cs.end(), [&](const Collection& c) { return c.id == setParent_; });
      source_ = setParent_ && parentThere ? Source{SourceKind::Collection, setParent_, ""} : Source();
      setParent_ = 0;
    } else if (source_.kind == SourceKind::Set && setParent_ && !lib_.setInCollection(setParent_, source_.id)) {
      // It left the collection it was opened from (or that was deleted): it
      // stays open, on its own (no way back to the collection).
      setParent_ = 0;
    }
  }
  std::string sig = std::to_string(lib_.revision()) + "|" + std::to_string(formatsRev_) + "|" + std::to_string(static_cast<int>(source_.kind)) + "|" +
                    std::to_string(source_.id) + "|" + source_.sub + "|" + search_ + "|" + format_ + "|" +
                    std::to_string(static_cast<int>(sort_)) + (sortDesc_ ? "d" : "a") +
                    // (only this order follows the analysis)
                    (sort_ == SortBy::Triangles ? "|" + std::to_string(seenAnalysisRev_) : std::string());
  if (sig == visibleSig_) return;
  visibleSig_ = std::move(sig);
  const std::string needle = search_;
  // The models themselves, not their ids: the sort compares them without a
  // look-up (and names lowered once each, not at every comparison).
  struct Row {
    const Asset* a;
    std::string name;  // lowered, for the sort by name
  };
  std::vector<Row> rows;
  for (const Asset& a : lib_.assets()) {
    if (!inSource(a, source_)) continue;
    if (!format_.empty()) {
      const bool match = format_ == "gltf"   ? (a.ext == "gltf" || a.ext == "glb")
                         : format_ == "step" ? (a.ext == "step" || a.ext == "stp")
                                             : a.ext == format_;
      if (!match) continue;
    }
    if (!needle.empty() && !containsNoCase(a.name, needle) && !containsNoCase(a.path, needle)) continue;
    rows.push_back({&a, sort_ == SortBy::Name ? lower(a.name) : std::string()});
  }
  std::stable_sort(rows.begin(), rows.end(), [&](const Row& x, const Row& y) {
    const Asset &a = *x.a, &b = *y.a;
    bool less;
    switch (sort_) {
      case SortBy::Name: {
        if (x.name == y.name) return a.id < b.id;
        less = x.name < y.name;
        return sortDesc_ ? !less : less;
      }
      case SortBy::Size:
        if (a.size == b.size) return a.id < b.id;
        less = a.size < b.size;
        break;
      case SortBy::Triangles:
        if (a.triangles == b.triangles) return a.id < b.id;
        less = a.triangles < b.triangles;
        break;
      default:
        if (a.added == b.added) return sortDesc_ ? a.id > b.id : a.id < b.id;
        less = a.added < b.added;
        break;
    }
    return sortDesc_ ? !less : less;
  });
  visible_.clear();
  visible_.reserve(rows.size());
  for (const Row& r : rows) visible_.push_back(r.a->id);
}

const std::vector<FolderNode>& App::folderTree(int64_t folderId) {
  if (treesRev_ != lib_.revision() + formatsRev_) {
    treesRev_ = lib_.revision() + formatsRev_;
    folderTrees_.clear();
  }
  for (const auto& [id, tree] : folderTrees_) {
    if (id == folderId) return tree;
  }
  FolderNode root;
  const WatchedFolder* f = lib_.folder(folderId);
  if (f) {
    root.path = f->path;
    // Walks the directories of `rel` (relative to the folder, '\\'-separated,
    // each part ending in a '\\'), making nodes on the way; `count` adds one to each.
    auto descend = [&](const std::string& rel, bool count) {
      FolderNode* node = &root;
      if (count) ++node->count;
      size_t start = 0;
      for (size_t slash; (slash = rel.find('\\', start)) != std::string::npos; start = slash + 1) {
        const std::string part = rel.substr(start, slash - start);
        auto it = std::find_if(node->children.begin(), node->children.end(),
                               [&](const FolderNode& n) { return n.name == part; });
        if (it == node->children.end()) {
          FolderNode n;
          n.name = part;
          n.path = node->path + "\\" + part;
          node->children.push_back(std::move(n));
          it = node->children.end() - 1;
        }
        node = &*it;
        if (count) ++node->count;
      }
      return node;
    };
    for (const Asset& a : lib_.assets()) {
      if (!listed(a) || a.folderId != folderId) continue;
      // The directories between the folder and the file.
      descend(a.path.size() > f->path.size() + 1 ? a.path.substr(f->path.size() + 1) : "", true);
    }
    // Excluded subfolders stay in the tree, marked, so they can be brought back.
    for (const std::string& e : lib_.excludedFolders()) {
      if (e.size() <= f->path.size() + 1 || !pathInside(e, f->path)) continue;
      FolderNode* node = descend(e.substr(f->path.size() + 1) + "\\", false);
      node->path = e;
      node->excluded = true;
    }
    std::function<void(FolderNode&)> sortTree = [&](FolderNode& n) {
      std::sort(n.children.begin(), n.children.end(),
                [](const FolderNode& a, const FolderNode& b) { return lower(a.name) < lower(b.name); });
      for (FolderNode& c : n.children) sortTree(c);
    };
    sortTree(root);
  }
  folderTrees_.emplace_back(folderId, std::move(root.children));
  return folderTrees_.back().second;
}

// --- selection ---

void App::selectOnly(int64_t id) {
  selection_.clear();
  if (id) selection_.insert(id);
  focused_ = anchor_ = id;
}

void App::clickSelect(int64_t id, int index) {
  const ImGuiIO& io = ImGui::GetIO();
  if (io.KeyShift && anchor_) {
    auto it = std::find(visible_.begin(), visible_.end(), anchor_);
    if (it != visible_.end()) {
      const int a = static_cast<int>(it - visible_.begin());
      if (!io.KeyCtrl) selection_.clear();
      for (int i = std::min(a, index); i <= std::max(a, index); ++i) selection_.insert(visible_[i]);
      focused_ = id;
      return;
    }
  }
  if (io.KeyCtrl) {
    if (isSelected(id)) {
      selection_.erase(id);
      focused_ = selection_.empty() ? 0 : (isSelected(focused_) ? focused_ : *selection_.begin());
    } else {
      selection_.insert(id);
      focused_ = id;
    }
    anchor_ = id;
    return;
  }
  selectOnly(id);
}

void App::selectAll() {
  selection_.clear();
  selection_.insert(visible_.begin(), visible_.end());
  if (!isSelected(focused_)) focused_ = visible_.empty() ? 0 : visible_.front();
}

void App::clearSelection() {
  selection_.clear();
  focused_ = 0;
}

std::vector<int64_t> App::selectedIds() const {
  std::vector<int64_t> out;
  for (int64_t id : visible_) {
    if (isSelected(id)) out.push_back(id);
  }
  // Selected but filtered out of view: still selected, at the end.
  for (int64_t id : selection_) {
    if (std::find(visible_.begin(), visible_.end(), id) == visible_.end()) out.push_back(id);
  }
  return out;
}

// --- the frame ---

bool App::uncappedFrames() const {
  // (only while the 3D view was on screen last frame, with something in it:
  // the library alone, or a minimized window, doesn't spin the GPU)
  return uncappedFps_ && viewer_.mesh.valid() && ImGui::GetCurrentContext() &&
         ImGui::GetFrameCount() - viewerDrawnFrame_ <= 1;
}

double App::frameInterval() {
  // The 3D view moving by itself: smooth.
  if (viewer_.turntable || viewer_.camera.animating() || viewerMax_ && viewer_.loading ||
      (viewerAnimated() && (viewer_.anim.playing || viewer_.anim.scrubbing))) {
    return 1.0 / 60.0;
  }
  // Work going on that shows (pulses, the status dot, thumbnails arriving).
  if (viewer_.loading || !toasts_.empty() || scansInFlight_ > 0 || countPending_ > 0 || !analyzing_.empty() ||
      !thumbQueue_.empty() || jobs_->busy() > 0 || jobs_->hasPosted()) {
    return 1.0 / 30.0;
  }
  return 0.0;
}

// A selected model; else a set: the card clicked in a collection, or the
// set being looked into. Nothing loads while no view shows it.
void App::syncViewerToSelection(bool shown) {
  // Several parts picked in a set in place (a model broken apart): the view
  // shows just them, where they are.
  if (shown && source_.kind == SourceKind::Set && selection_.size() > 1) {
    if (const ModelSet* s = lib_.findSet(source_.id); s && s->inPlace) {
      std::vector<int64_t> only(selection_.begin(), selection_.end());
      std::sort(only.begin(), only.end());
      loadSetViewer(source_.id, only);
      return;
    }
  }
  const int64_t showAsset = shown && isSelected(focused_) ? focused_ : 0;
  int64_t showSet = 0;
  if (shown && !showAsset && selection_.empty()) {
    if (focusedSet_ && lib_.findSet(focusedSet_) && source_.kind == SourceKind::Collection) showSet = focusedSet_;
    else if (source_.kind == SourceKind::Set) showSet = source_.id;
  }
  if (showSet) loadSetViewer(showSet);
  else loadViewer(showAsset);
}

void App::setPreviewDocked(bool docked) {
  previewDocked_ = docked;
  viewer_.reframe = true;  // (a panel and a page differ in shape)
  if (docked) {
    inspectorOpen_ = true;
    // Split in half (the line between can go anywhere after).
    if (ImGui::GetCurrentContext()) inspectorW_ = ImGui::GetIO().DisplaySize.x * 0.5f / ui::s();
  } else {
    viewerMax_ = false;
  }
  uiStateDirtyAt_ = ImGui::GetTime();
}

// The toolbar's preview button (Ctrl+]): the preview at the library's right
// (the window split in half), or off.
void App::togglePreviewSplit() {
  setPreviewDocked(!previewDocked_);
  if (previewDocked_) activateTab(-1);
}

void App::injectTestInput() {
  if (opts_.clicks.empty()) return;
  const int f = frameCount_ - 40;
  if (f < 0) return;
  const size_t i = static_cast<size_t>(f / 30);
  const int phase = f % 30;
  if (i >= opts_.clicks.size()) return;
  ImGuiIO& io = ImGui::GetIO();
  // The position every frame of the step (it holds against the real cursor):
  // pressed at the start point, moved to the end point over a few frames,
  // released there (a click: the two are the same).
  const ImVec4& s = opts_.clicks[i];
  const float t = std::clamp((phase - 5) / 12.0f, 0.0f, 1.0f);
  io.AddMousePosEvent(s.x + (s.z - s.x) * t, s.y + (s.w - s.y) * t);
  if (phase == 3) io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
  if (phase == 20) io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
}

void App::frame() {
  ++frameCount_;
  jobs_->drainMain(6.0);
  if (pendingIgnore_) {
    removeFromLibrary({pendingIgnore_});  // (files stay; the toast has Undo)
    pendingIgnore_ = 0;
  }
  if (pendingFind_) {
    const int64_t id = pendingFind_;
    pendingFind_ = 0;
    findMissing(id);
  }
  if (!pendingExclude_.empty()) {
    const std::string path = normalizePath(pendingExclude_);
    pendingExclude_.clear();
    const int n = lib_.excludeFolder(path);
    if (source_.kind == SourceKind::Folder && !source_.sub.empty() && pathInside(source_.sub, path)) source_.sub.clear();
    toast("Hid " + pathU8(u8(path).filename()) + ": " + std::to_string(n) + (n == 1 ? " model" : " models") +
          " left the library (Settings > Watched Folders brings it back)");
  }
  if (pendingDeleteSet_) {
    const ModelSet* s = lib_.findSet(pendingDeleteSet_);
    if (s) toast("Set \"" + s->name + "\" deleted (its models stay)");
    lib_.deleteSet(pendingDeleteSet_);
    pendingDeleteSet_ = 0;
  }
  if (!pendingOpen_.empty()) {
    std::vector<std::string> paths;
    paths.swap(pendingOpen_);
    openTabs(paths);
  }
  if (!pendingImport_.empty()) {
    std::vector<std::string> paths;
    paths.swap(pendingImport_);
    activateTab(-1);
    importPaths(paths);
  }
  if (!dropped_.empty()) {
    std::vector<std::string> paths;
    paths.swap(dropped_);
    if (activeTab_ >= 0) {
      // Dropped on a file tab: looked at (new tabs), not imported.
      std::vector<std::string> models;
      for (const std::string& p : paths) {
        if (isModelExtension(lower(pathU8(u8(p).extension())))) models.push_back(p);
      }
      openTabs(models);
    } else {
      importPaths(paths);
    }
  }
  viewerOnly_ = activeTab_ >= 0;
  // The tab strip is always there (the Library tab alone when no files are
  // open), so the layout doesn't jump when the first file tab appears.
  const float tabH = ui::px(36);
  drawTabBar(ImVec2(0, 0), ImVec2(ImGui::GetIO().DisplaySize.x, tabH));
  // A tab clicked in the strip switches now: else this frame would run the
  // library's half, which points the shared 3D view back at its selection
  // and drops the file that tab has just started loading.
  viewerOnly_ = activeTab_ >= 0;
  if (activeTab_ == kSettingsTab) {
    settingsFrame(tabH);
    return;
  }
  if (viewerOnly_) {
    viewerModeFrame(tabH);
    return;
  }
  pumpAnalysis();
  renderPendingThumbnails();
  refreshVisible();
  if (frameCount_ == 3 && opts_.selectIndex >= 0 && opts_.selectIndex < static_cast<int>(visible_.size())) {
    selectOnly(visible_[opts_.selectIndex]);
  }
  // The inspector follows the focused asset.
  const Asset* fa = lib_.find(focused_);
  if (!fa || !listed(*fa)) focused_ = 0;
  syncViewerToSelection((previewDocked_ && inspectorOpen_) || viewerMax_);

  const ImGuiIO& io = ImGui::GetIO();
  const float W = io.DisplaySize.x, H = io.DisplaySize.y;
  if (W <= 0 || H <= 0) return;
  const float topH = tabH, statusH = ui::px(26), gap = ui::px(1);
  const float bodyY = topH, bodyH = std::max(1.0f, H - topH - statusH);
  const float minSide = ui::px(180), minCenter = ui::px(320);
  // A folded side panel takes no room (its button in the browser's toolbar
  // brings it back).
  const float sw = sidebarOpen_ ? std::clamp(ui::px(sidebarW_), minSide, std::max(minSide, W * 0.35f)) : 0.0f;
  // The inspector panel: only with the preview docked (else it's the Preview tab).
  const bool inspectorShown = previewDocked_ && inspectorOpen_;
  const float iw =
      inspectorShown ? std::clamp(ui::px(inspectorW_), ui::px(260), std::max(ui::px(260), W - sw - minCenter)) : 0.0f;
  const float leftGap = sidebarOpen_ ? gap : 0.0f, rightGap = inspectorShown ? gap : 0.0f;

  if (viewerMax_) {
    // The 3D view over the whole window (its button, Esc or F11 go back).
    ui::beginPanel("##viewerMax", ImVec2(0, topH), ImVec2(W, H - topH), ui::col::bg0);
    drawViewer(ImVec2(0, topH), ImVec2(W, H - topH));
    ui::endPanel();
  } else {
    // The library, and with the preview docked the preview at its right (a
    // plain line between them; the split anywhere, half by default).
    if (sidebarOpen_) drawSidebar(ImVec2(0, bodyY), ImVec2(sw, bodyH));
    drawBrowser(ImVec2(sw + leftGap, bodyY), ImVec2(W - sw - iw - leftGap - rightGap, bodyH));
    if (inspectorShown) drawInspector(ImVec2(W - iw, bodyY), ImVec2(iw, bodyH));
    drawStatusBar(ImVec2(0, H - statusH), ImVec2(W, statusH));
    float swRaw = sidebarW_, iwRaw = inspectorW_;
    if (sidebarOpen_ && splitter("##split_side", ImVec2(sw - ui::px(2), bodyY), ImVec2(ui::px(5), bodyH), true, swRaw,
                                 1.0f / ui::s(), 180.0f, 520.0f)) {
      sidebarW_ = swRaw;
      uiStateDirtyAt_ = ImGui::GetTime();
    }
    const float iwMax = std::max(260.0f, (W - sw - minCenter) / ui::s());
    if (inspectorShown && splitter("##split_insp", ImVec2(W - iw - ui::px(3), bodyY), ImVec2(ui::px(5), bodyH), true, iwRaw,
                                   -1.0f / ui::s(), 260.0f, iwMax)) {
      inspectorW_ = iwRaw;
      uiStateDirtyAt_ = ImGui::GetTime();
    }
  }

  drawModals();
  drawToasts();
  handleShortcuts();
  dragOutIfLeaving();
  thumbs_->endFrame();
  if (uiStateDirtyAt_ > 0.0 && ImGui::GetTime() - uiStateDirtyAt_ > 1.0) saveUiState();
}

bool App::splitter(const char* id, ImVec2 pos, ImVec2 size, bool vertical, float& value, float sign, float lo, float hi) {
  ImGui::SetNextWindowPos(pos);
  ImGui::SetNextWindowSize(size);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
  ImGui::PushStyleVar(ImGuiStyleVar_WindowMinSize, ImVec2(1, 1));
  ImGui::Begin(id, nullptr,
               ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                   ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoFocusOnAppearing);
  ImGui::PopStyleVar(2);
  ImGui::InvisibleButton("##drag", size);
  const bool hot = ImGui::IsItemHovered() || ImGui::IsItemActive();
  if (hot) ImGui::SetMouseCursor(vertical ? ImGuiMouseCursor_ResizeEW : ImGuiMouseCursor_ResizeNS);
  bool changed = false;
  if (ImGui::IsItemActive()) {
    const float d = vertical ? ImGui::GetIO().MouseDelta.x : ImGui::GetIO().MouseDelta.y;
    if (d != 0.0f) {
      value = std::clamp(value + d * sign, lo, std::max(lo, hi));
      changed = true;
    }
  }
  if (hot) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 a = vertical ? ImVec2(pos.x + size.x * 0.5f, pos.y) : ImVec2(pos.x, pos.y + size.y * 0.5f);
    const ImVec2 b = vertical ? ImVec2(a.x, pos.y + size.y) : ImVec2(pos.x + size.x, a.y);
    dl->AddLine(a, b, IM_COL32(120, 120, 120, 255), 1.0f);
  }
  ImGui::End();
  return changed;
}

void App::dragOutIfLeaving() {
  const ImGuiPayload* pl = ImGui::GetDragDropPayload();
  if (!pl || !pl->IsDataType("CC_ASSETS")) return;
  // Where the mouse is now, from Windows (the window doesn't hear about
  // the mouse once it's outside).
  HWND hwnd = glfwGetWin32Window(window_);
  POINT pt;
  RECT rc;
  if (!GetCursorPos(&pt) || !GetClientRect(hwnd, &rc)) return;
  ScreenToClient(hwnd, &pt);
  if (PtInRect(&rc, pt)) return;
  if (!(GetAsyncKeyState(VK_LBUTTON) & 0x8000)) return;
  const int64_t* ids = static_cast<const int64_t*>(pl->Data);
  std::vector<std::string> paths;
  for (size_t i = 0; i < pl->DataSize / sizeof(int64_t); ++i) {
    const Asset* a = lib_.find(ids[i]);
    if (a && !a->missing) paths.push_back(a->path);
  }
  ImGui::ClearDragDrop();
  // Out to Windows: Blender, Unreal, Unity, Explorer take it as files.
  dragFilesOut(paths);
  // The button went up inside Windows' loop: ImGui never saw it.
  ImGui::GetIO().AddMouseButtonEvent(ImGuiMouseButton_Left, false);
}

void App::handleShortcuts() {
  const ImGuiIO& io = ImGui::GetIO();
  const bool typing = io.WantTextInput;
  if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_F)) focusSearch_ = true;
  if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_Comma)) toggleSettings();
  tabShortcuts();
  if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_LeftBracket)) {
    sidebarOpen_ = !sidebarOpen_;
    uiStateDirtyAt_ = ImGui::GetTime();
  }
  if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_RightBracket)) togglePreviewSplit();
  if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_I)) {
    std::vector<std::string> files = openModelFilesDialog(window_);
    if (!files.empty()) importPaths(files);
  }
  if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_G) && !selection_.empty()) newSetFrom(selectedIds());
  if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_M) && selection_.size() > 1 &&
      source_.kind != SourceKind::Trash) {
    mergeAssets_ = selectedIds();
    mergeOpen_ = true;
  }
  if (typing || ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId)) return;
  if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_A)) selectAll();
  if (ImGui::IsKeyPressed(ImGuiKey_F11, false) && (viewerMax_ || viewer_.mesh.valid())) viewerMax_ = !viewerMax_;
  if (viewerMax_ && ImGui::IsKeyPressed(ImGuiKey_Escape)) {
    viewerMax_ = false;
  } else if (ImGui::IsKeyPressed(ImGuiKey_Escape)) {
    if (search_[0]) {
      search_[0] = 0;
    } else if (!selection_.empty() || source_.kind != SourceKind::Set || !setParent_) {
      clearSelection();
    } else {
      source_ = Source{SourceKind::Collection, setParent_, ""};  // out of the set, back to its collection
    }
  }
  const std::vector<int64_t> sel = selectedIds();
  if (ImGui::IsKeyChordPressed(ImGuiKey_Delete) && !sel.empty()) {
    if (source_.kind == SourceKind::Trash) confirmDelete_ = sel;  // (in the Trash already: the files go)
    else removeFromLibrary(sel);
  }
  if (ImGui::IsKeyChordPressed(ImGuiMod_Shift | ImGuiKey_Delete) && !sel.empty()) confirmDelete_ = sel;
  if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_C) && !sel.empty()) {
    std::string text;
    for (int64_t id : sel) {
      if (const Asset* a = lib_.find(id)) text += (text.empty() ? "" : "\r\n") + a->path;
    }
    ImGui::SetClipboardText(text.c_str());
    toast(sel.size() == 1 ? "Path copied" : std::to_string(sel.size()) + " paths copied");
  }
  if (ImGui::IsKeyPressed(ImGuiKey_Enter) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter)) {
    if (const Asset* a = lib_.find(focused_)) openWithDefaultApp(a->path);
  }
  if (ImGui::IsKeyPressed(ImGuiKey_F, false) && viewer_.mesh.valid()) {
    if (viewer_.uvOpen && viewer_.setId == 0) viewer_.uvScale = 0.0f;  // (the UVs: the whole square)
    else frameViewer();
  }
  // (Ctrl+G makes a set, Ctrl+M merges: not these)
  if (ImGui::IsKeyPressed(ImGuiKey_G, false) && !ImGui::GetIO().KeyCtrl) {
    viewer_.grid = !viewer_.grid, uiStateDirtyAt_ = ImGui::GetTime();
  }
  if (ImGui::IsKeyPressed(ImGuiKey_M, false) && !ImGui::GetIO().KeyCtrl) {
    viewer_.materials = !viewer_.materials, uiStateDirtyAt_ = ImGui::GetTime();
  }
  if (ImGui::IsKeyPressed(ImGuiKey_U, false) && !ImGui::GetIO().KeyCtrl) setUvOpen(!viewer_.uvOpen);
  const ImGuiKey shadeKeys[3] = {ImGuiKey_1, ImGuiKey_2, ImGuiKey_3};
  const Shading shadeModes[3] = {Shading::Solid, Shading::SolidWire, Shading::Render};
  for (int i = 0; i < 3; ++i) {
    if (ImGui::IsKeyPressed(shadeKeys[i], false) && !ImGui::GetIO().KeyCtrl) {
      viewer_.shading = shadeModes[i];
      uiStateDirtyAt_ = ImGui::GetTime();
    }
  }
  // Arrows walk the grid (rows of `gridColumns_`) or the list.
  int step = 0;
  const int rowStep = viewMode_ == ViewMode::Grid ? std::max(1, gridColumns_) : 1;
  if (ImGui::IsKeyPressed(ImGuiKey_LeftArrow)) step = -1;
  if (ImGui::IsKeyPressed(ImGuiKey_RightArrow)) step = 1;
  if (ImGui::IsKeyPressed(ImGuiKey_UpArrow)) step = -rowStep;
  if (ImGui::IsKeyPressed(ImGuiKey_DownArrow)) step = rowStep;
  if (step && !visible_.empty()) {
    auto it = std::find(visible_.begin(), visible_.end(), focused_);
    int i = it == visible_.end() ? (step > 0 ? -1 : static_cast<int>(visible_.size())) : static_cast<int>(it - visible_.begin());
    i = std::clamp(i + step, 0, static_cast<int>(visible_.size()) - 1);
    const int64_t id = visible_[i];
    if (io.KeyShift) {
      clickSelect(id, i);
    } else {
      selectOnly(id);
    }
    scrollToFocus_ = true;
  }
}

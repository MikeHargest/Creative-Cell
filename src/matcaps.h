#pragma once

#include "gl_loader.h"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

class Jobs;

// Matcaps: pictures of a lit sphere that give the Solid views their look
// (the built-in one, Clay, is the renderer's own lighting). The user's own
// live in one folder of the data folder, as they are: images at its top,
// and packs as subfolders of it (a pack's images in one group). A file put
// there by hand shows up on rescan().
struct Matcap {
  std::string key;   // its path under the folder, '/' between parts: what's saved
  std::string name;  // the file's name without its extension
  std::string pack;  // the subfolder it's in ("" at the top)
  std::filesystem::path file;
};

class MatcapLibrary {
 public:
  MatcapLibrary(Jobs& jobs, std::filesystem::path dir);
  ~MatcapLibrary();

  const std::filesystem::path& dir() const { return dir_; }
  // The folder read again (made if it's not there).
  void rescan();
  const std::vector<Matcap>& items() const { return items_; }
  const Matcap* find(const std::string& key) const;

  // A small picture of item i for the Settings page (0 while it loads in the
  // background, or when it can't be read).
  GLuint preview(size_t i);
  // The full picture of this one, for the 3D view and the thumbnails (0:
  // not there or not an image — Clay then). Two kept: the view's and the
  // thumbnails' may differ.
  GLuint texture(const std::string& key);
  // A new number each time texture() reads this picture (GL may hand the
  // same names out again); 0 when it isn't held.
  uint64_t textureSerial(const std::string& key) const;

  // Image files copied in: into `pack` (a subfolder; "" the top). Names that
  // are taken get " 2", " 3"...; a file already there with the same size is
  // left as it is. Returns how many came in.
  int addFiles(const std::vector<std::string>& files, const std::string& pack);
  // A folder of matcaps as a pack (its name; the images in it and under it).
  int addPack(const std::string& folder);
  // To the Recycle Bin: a matcap, or a whole pack.
  bool remove(const std::string& key);
  bool removePack(const std::string& pack);

 private:
  struct Preview {
    GLuint tex = 0;
    bool loading = false, failed = false;
  };
  void dropFull();

  Jobs& jobs_;
  std::filesystem::path dir_;
  std::vector<Matcap> items_;
  std::unordered_map<std::string, Preview> previews_;  // by key
  int previewsInFlight_ = 0;
  struct Full {
    std::string key;
    GLuint tex = 0;  // (0 kept too: a file that can't be read isn't read again each frame)
    uint64_t serial = 0, used = 0;
  };
  std::vector<Full> full_;
  uint64_t serials_ = 0, clock_ = 0;
  std::shared_ptr<int> generation_ = std::make_shared<int>(0);  // gone: results dropped
};

// Whether this file looks like a matcap the app can read (by its extension).
bool isMatcapImage(const std::filesystem::path& p);

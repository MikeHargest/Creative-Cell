#pragma once

#include <glm/glm.hpp>

#include <cstdint>
#include <filesystem>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "model_loader.h"

struct sqlite3;

// A model file the library knows. Files are indexed where they lie: the
// library never moves them (Import with copying puts a copy in the Library
// folder first).
struct Asset {
  int64_t id = 0;
  std::string path;  // absolute, UTF-8
  std::string name;  // file name without extension
  std::string ext;   // lower case, no dot: "fbx"
  int64_t folderId = 0;  // the watched folder it was found in; 0 — added by itself
  int64_t size = 0, mtime = 0, added = 0;
  // From the last analysis (load + thumbnail); -1 — not analyzed yet.
  int64_t triangles = -1, vertices = -1;
  int parts = -1, materials = -1;
  glm::vec3 dims{0.0f};
  bool metric = false;
  int64_t analyzedMtime = 0;  // the mtime the analysis and thumbnail are of
  std::string error;          // the analysis failed (cleared when the file changes)
  bool missing = false;       // not found on the last scan
  bool hidden = false;        // removed from the library (its file stays)

  bool needsAnalysis() const { return !missing && analyzedMtime != mtime; }
};

struct WatchedFolder {
  int64_t id = 0;
  std::string path;
};

struct Collection {
  int64_t id = 0;
  std::string name;
};

// A set: models that go together (a set of bolts). A model can be in several
// sets; a set can be put into collections, where it shows as one item.
struct ModelSet {
  int64_t id = 0;
  std::string name;
};

struct FileEntry {
  std::string path;
  int64_t size = 0, mtime = 0;
};

class Library {
 public:
  ~Library();
  bool open(const std::filesystem::path& dbFile, std::string& error);
  void close();

  // Everything, in memory (hidden rows included — check `hidden`).
  const std::vector<Asset>& assets() const { return assets_; }
  const Asset* find(int64_t id) const;
  const Asset* findByPath(const std::string& normalizedPath) const;
  const std::vector<WatchedFolder>& folders() const { return folders_; }
  const WatchedFolder* folder(int64_t id) const;
  const std::vector<Collection>& collections() const { return collections_; }
  // Bumped by every change but one: views rebuild what they show when it moves.
  uint64_t revision() const { return revision_; }
  // The exception, bumped instead: a model's analysis (triangles, size, its
  // error) came in. Many a second while a library is first read, and none
  // of them moves a model, a folder or a name.
  uint64_t analysisRevision() const { return analysisRevision_; }

  // A folder to watch. Inside one already watched: that one's id. Holding
  // watched ones: they're folded into it.
  int64_t addFolder(const std::string& path);
  // Stops watching; its assets leave the library (files stay).
  void removeFolder(int64_t id);
  struct SyncResult {
    int added = 0, changed = 0, missing = 0;
  };
  // A folder's scan: new files in, changed ones marked for analysis, gone
  // ones marked missing (found again — back).
  SyncResult syncFolder(int64_t folderId, const std::vector<FileEntry>& files);
  // One file by itself (dropped, Add Files). Already known: shown again.
  int64_t addFile(const FileEntry& file);

  void setAnalysis(int64_t id, const ModelStats& s, int64_t analyzedMtime);
  void setAnalysisError(int64_t id, const std::string& error, int64_t analyzedMtime);
  // Every asset analyzed again (thumbnails rebuilt).
  void resetAnalysis();

  void setHidden(const std::vector<int64_t>& ids, bool hidden);
  void setMissing(int64_t id, bool missing);
  // A missing asset found again at `file`. When that file is in the library
  // already (a scan picked it up at its new place), the two become one: the
  // old entry's collections go to it and the old entry goes. Else the entry
  // follows the file. Returns the asset that stands for the file now.
  int64_t relink(int64_t id, const FileEntry& file);
  // Rows gone for good (their files deleted, or missing ones cleaned up).
  void forget(const std::vector<int64_t>& ids);

  int64_t createCollection(const std::string& name);
  void renameCollection(int64_t id, const std::string& name);
  void deleteCollection(int64_t id);
  void moveCollection(int64_t id, int toIndex);
  void addToCollection(int64_t collectionId, const std::vector<int64_t>& assetIds);
  void removeFromCollection(int64_t collectionId, const std::vector<int64_t>& assetIds);
  bool inCollection(int64_t collectionId, int64_t assetId) const;
  int collectionSize(int64_t collectionId) const;  // its models and its sets
  std::vector<int64_t> collectionsOf(int64_t assetId) const;

  // Excluded folders: kept out of the library (and of the scans); their
  // files stay on disk. Excluding one forgets its models; including it
  // again lets the next scan find them.
  const std::vector<std::string>& excludedFolders() const { return excluded_; }
  bool isExcluded(const std::string& path) const;  // inside an excluded folder
  int excludeFolder(const std::string& path);      // how many models left the library
  void includeFolder(const std::string& path);

  // Sets, by name.
  const std::vector<ModelSet>& sets() const { return sets_; }
  const ModelSet* findSet(int64_t id) const;
  int64_t createSet(const std::string& name);
  void renameSet(int64_t id, const std::string& name);
  void deleteSet(int64_t id);  // the set only: its models stay in the library
  void addToSet(int64_t setId, const std::vector<int64_t>& assetIds);
  void removeFromSet(int64_t setId, const std::vector<int64_t>& assetIds);
  bool inSet(int64_t setId, int64_t assetId) const;
  std::vector<int64_t> setMembers(int64_t setId) const;  // shown ones (not removed), by id
  int setSize(int64_t setId) const;
  std::vector<int64_t> setsOf(int64_t assetId) const;
  // A set keeps each of its models' file path and name, so that one that
  // left the library (its folder no longer watched or hidden, the file
  // deleted) comes back in when its file does — or by restoreSet.
  struct SetItem {
    std::string path, name;
  };
  // Its models that aren't in the library now.
  std::vector<SetItem> setItemsGone(int64_t setId) const;
  // Sets inside collections. A set always lives in at least one: taking it
  // out of its last one is refused (false), and deleting a collection
  // deletes the sets that were only in it (their models stay).
  void addSetToCollection(int64_t collectionId, int64_t setId);
  bool removeSetFromCollection(int64_t collectionId, int64_t setId);
  bool setInCollection(int64_t collectionId, int64_t setId) const;
  std::vector<int64_t> setsInCollection(int64_t collectionId) const;  // by name
  int collectionCountOfSet(int64_t setId) const;
  std::vector<int64_t> setsOnlyIn(int64_t collectionId) const;  // gone with it when it's deleted
  // Sets in no collection (from before the rule) put into one named `name`
  // (made when there's none of that name). How many moved.
  int adoptLooseSets(const std::string& name);

  std::string setting(const std::string& key, const std::string& fallback = "") const;
  void setSetting(const std::string& key, const std::string& value);
  int settingInt(const std::string& key, int fallback) const;
  float settingFloat(const std::string& key, float fallback) const;

 private:
  bool exec(const char* sql);
  void load();
  Asset* findMut(int64_t id);
  int64_t insertAsset(const FileEntry& f, int64_t folderId);
  void writeAsset(const Asset& a);
  void touch() { ++revision_; }
  void sortSets();

  sqlite3* db_ = nullptr;
  std::vector<Asset> assets_;
  std::unordered_map<int64_t, size_t> byId_;
  std::unordered_map<std::string, int64_t> byPath_;
  std::vector<WatchedFolder> folders_;
  std::vector<Collection> collections_;
  std::unordered_map<int64_t, std::unordered_set<int64_t>> members_;  // collection -> assets
  std::vector<ModelSet> sets_;
  std::vector<std::string> excluded_;
  std::unordered_map<int64_t, std::unordered_set<int64_t>> setMembers_;      // set -> assets
  std::unordered_map<int64_t, std::unordered_map<std::string, SetItem>> setItems_;  // set -> lowered path -> item
  void keepSetItem(int64_t setId, const Asset& a);
  void dropSetItems(const std::string& key);  // a file (its path lowered) out of every set's items
  std::unordered_map<int64_t, std::unordered_set<int64_t>> collectionSets_;  // collection -> sets
  std::unordered_map<std::string, std::string> settings_;
  uint64_t revision_ = 1;
  uint64_t analysisRevision_ = 1;
};

// "E:\Models\a.fbx" — absolute, normalized, backslashes.
std::string normalizePath(const std::string& utf8Path);
// `path` lies inside `folder` (or is it).
bool pathInside(const std::string& path, const std::string& folder);

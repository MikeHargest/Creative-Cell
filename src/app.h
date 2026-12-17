#pragma once

#include <imgui.h>

#include <cstdint>
#include <memory>
#include <string>
#include <atomic>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "animation.h"
#include "camera.h"
#include "jobs.h"
#include "library.h"
#include "matcaps.h"
#include "renderer.h"
#include "thumbs.h"
#include "ui_style.h"

struct GLFWwindow;

constexpr const char* kAppVersion = CC_VERSION;

// What the grid shows: the whole library, a part of it, a collection or a set.
enum class SourceKind { All, Recent, Missing, Folder, Collection, Set };
struct Source {
  SourceKind kind = SourceKind::All;
  int64_t id = 0;   // folder / collection / set
  std::string sub;  // folder: a subfolder (absolute) or "" for all of it
  bool operator==(const Source& o) const { return kind == o.kind && id == o.id && sub == o.sub; }
  bool operator!=(const Source& o) const { return !(*this == o); }
};

enum class SortBy { Added, Name, Size, Triangles };
enum class ViewMode { Grid, List };

// The subfolders of a watched folder that hold models (for the sidebar).
struct FolderNode {
  std::string name, path;
  int count = 0;  // models in it and below
  bool excluded = false;  // kept out of the library: shown dimmed, with a crossed-out eye
  std::vector<FolderNode> children;
};

// A note at the bottom of the window for a few seconds; with Undo for removals.
struct Toast {
  std::string text;
  double until = 0.0;
  std::vector<int64_t> undoUnhide;
};

struct LaunchOptions {
  std::string shotPath;  // screenshot to this PNG and quit (checks)
  int shotFrames = 120;
  std::vector<std::string> importPaths;
  std::vector<std::string> openPaths;  // files opened from Explorer: viewer only, not imported
  int selectIndex = -1;  // select the n-th visible asset at start
  bool settings = false;  // start on the Settings tab (checks)
  // Scripted mouse (checks): a left click (x, y, x, y) or a drag from (x, y)
  // to (z, w); one every 30 frames from frame 40, in order.
  std::vector<ImVec4> clicks;
};

class App {
 public:
  bool init(GLFWwindow* window, const LaunchOptions& opts);
  void shutdown();
  void frame();
  void injectTestInput();  // --click: the scripted clicks, between the backend's input and NewFrame
  void onDrop(const std::vector<std::string>& paths) { dropped_.insert(dropped_.end(), paths.begin(), paths.end()); }
  // From another launch (Explorer's Open): files to show in tabs, folders /
  // files to import.
  void openFiles(const std::vector<std::string>& paths) { pendingOpen_.insert(pendingOpen_.end(), paths.begin(), paths.end()); }
  void importLater(const std::vector<std::string>& paths) {
    pendingImport_.insert(pendingImport_.end(), paths.begin(), paths.end());
  }
  bool wantsQuit() const { return quit_; }
  // How soon the next frame is needed: 0 — not until an event (nothing moves).
  double frameInterval();
  // Window place / size, kept between runs.
  void saveWindowPlace();
  void restoreWindowPlace();

 private:
  // --- work ---
  void importPaths(const std::vector<std::string>& paths);
  // A missing file found again: in the library at another place, else in
  // its watched folder (in the background), else picked by hand.
  void findMissing(int64_t id);
  void pickMissingFile(int64_t id);
  void relinkMissing(int64_t id, const FileEntry& file);
  bool openLibraryFile(std::string& error);  // false: the in-memory library is in use
  void applyLibrarySettings();               // the saved layout and options, from the opened library
  void retryLibrary();
  void scanFolder(int64_t folderId);
  void scanAll();
  void pumpAnalysis();
  void renderPendingThumbnails();
  void loadViewer(int64_t assetId);
  void loadSetViewer(int64_t setId);  // the set's models side by side in the view
  void drawSetInfo(int64_t setId);     // the inspector's details of a set
  // A file outside the library in the viewer (the viewer-only window).
  void openInViewer(const std::string& path);
  void startViewerLoad(const std::string& path, int64_t assetId, int64_t mtime);
  void viewerModeFrame(float top);
  void drawViewerModeBar(ImVec2 pos, ImVec2 size);
  void stepSibling(int delta);
  // Tabs: the library and the open files.
  void drawTabBar(ImVec2 pos, ImVec2 size);
  void openTabs(const std::vector<std::string>& paths);
  void activateTab(int index);  // -1: the library
  void closeTab(int index);
  void tabShortcuts();  // Ctrl+W, Ctrl+Tab / Ctrl+Shift+Tab, Ctrl+1 (library)
  // The camera back on the whole model (its bounding sphere fills the view).
  void frameViewer();
  void setViewerZUp(bool on);  // turns the shown mesh, frames it again
  // Animation: cleared for a new model; moved on by the frame's time and
  // the pose worked out when it changed; the bar under the 3D view.
  void resetViewerAnim();
  void updateViewerAnim(float dt);
  void drawTimeline(ImVec2 pos, float width);
  bool viewerAnimated() const { return viewer_.anim.rig && !viewer_.anim.rig->empty() && viewer_.mesh.skinVbo; }
  void meshShown();            // after an upload: Z up applied, floor, grid, framing
  void removeFromLibrary(const std::vector<int64_t>& ids);
  // A set's models that left the library, back in it (from the files the set keeps).
  void restoreSet(int64_t setId);
  void deleteFiles(const std::vector<int64_t>& ids);
  void refreshVisible();
  const std::vector<FolderNode>& folderTree(int64_t folderId);
  bool inSource(const Asset& a, const Source& s) const;
  void toast(const std::string& text, std::vector<int64_t> undoUnhide = {});
  void saveUiState();

  // --- selection ---
  void selectOnly(int64_t id);
  void clickSelect(int64_t id, int visibleIndex);
  void selectAll();
  void clearSelection();
  std::vector<int64_t> selectedIds() const;  // in visible order
  bool isSelected(int64_t id) const { return selection_.count(id) != 0; }

  // --- UI (ui_*.cpp) ---
  // Import and settings, placed leftwards from `rx` in the current
  // window (the browser's toolbar); returns where they end.
  float drawAppActions(float rx, float cy);
  void drawSidebar(ImVec2 pos, ImVec2 size);
  void drawBrowser(ImVec2 pos, ImVec2 size);
  void drawBrowserToolbar(float width);
  void drawGrid();
  void drawList();
  void drawEmptyState(bool libraryEmpty);
  void drawInspector(ImVec2 pos, ImVec2 size);
  void drawViewer(ImVec2 pos, ImVec2 size);
  void drawAssetInfo(const Asset& a);
  void drawMultiInfo(const std::vector<int64_t>& ids);
  void drawStatusBar(ImVec2 pos, ImVec2 size);
  void drawSettingsPage(ImVec2 pos, ImVec2 size);
  void drawMatcapSettings();  // Settings > Matcaps: pick the solid views' look, add your own
  void settingsFrame(float top);  // the Settings tab shown: the page instead of the library
  void drawInfo(ImVec2 pos, ImVec2 size);   // the details under / beside the view
  void syncViewerToSelection(bool shown);   // the view loads what's selected (a model or a set)
  void setPreviewDocked(bool docked);
  void togglePreviewSplit();  // the toolbar's preview button: split at the right / a tab of its own
  void openSettings();
  void toggleSettings();           // Ctrl+, : Settings, or back to the tab it was opened from
  void drawToasts();
  void drawModals();
  void assetContextMenu(int64_t clickedId);
  void collectionMenuItems(const std::vector<int64_t>& ids);
  // Sets.
  void setMenuItems(const std::vector<int64_t>& ids);  // "Add to Set" submenu
  void newSetFrom(const std::vector<int64_t>& ids);     // asks for the name (Ctrl+G: the selection)
  void newSetIn(int64_t collectionId);  // a set in this collection (the selected models, or empty)
  void openSet(int64_t setId, int64_t fromCollection);  // its models in the grid
  // (inside a BeginPopup) `inCollection`: the collection it's shown in; -1 the one shown in the grid
  void setContextMenu(int64_t setId, int64_t inCollection = -1);
  void drawSetCards(const std::vector<int64_t>& setIds); // a collection's sets, above its models
  void drawSetRows(const std::vector<int64_t>& setIds);  // the same as rows (the list view)
  bool splitter(const char* id, ImVec2 pos, ImVec2 size, bool vertical, float& value, float sign, float lo, float hi);
  void handleShortcuts();
  void beginDragAssets(int64_t id);
  // Models dragged past the window's edge go on as files to other programs.
  void dragOutIfLeaving();

  GLFWwindow* window_ = nullptr;
  LaunchOptions opts_;
  int frameCount_ = 0;
  bool quit_ = false;

  Library lib_;
  std::unique_ptr<Jobs> jobs_;
  Renderer renderer_;
  std::unique_ptr<ThumbCache> thumbs_;
  std::unique_ptr<MatcapLibrary> matcaps_;  // the user's matcaps (Settings > Matcaps)
  // The library's thumbnails are drawn with this matcap ("" Clay): set when
  // they're all made again with the view's one, so new ones match the rest.
  std::string thumbMatcap_;
  GLuint thumbMatcapTexture() { return matcaps_ ? matcaps_->texture(thumbMatcap_) : 0; }
  void rebuildThumbnails(const std::string& matcap);  // every thumbnail made again, with this matcap
  // Settings > Windows: Explorer's cached thumbnails of the library's files
  // made again (in the background; one run at a time).
  void refreshExplorerThumbnailsOfLibrary();
  bool explorerRefreshing_ = false;

  // Browsing.
  Source source_;
  char search_[256] = "";
  std::string format_;  // "" all, "fbx", "obj", "gltf" (glTF + GLB), "stl", "3mf", "ply", "dae", "3ds", "amf", "off"
  SortBy sort_ = SortBy::Added;
  bool sortDesc_ = true;
  ViewMode viewMode_ = ViewMode::Grid;
  float tileSize_ = 168.0f;  // px at 100 %
  float listRowSize_ = 36.0f;  // the list's row height (its picture grows with it), px at 100 %
  std::vector<int64_t> visible_;
  uint64_t visibleKey_ = 0;
  std::string visibleSig_;
  int gridColumns_ = 1;
  bool scrollToFocus_ = false;
  bool focusSearch_ = false;

  // Counts for the sidebar (updated with the library).
  int countAll_ = 0, countRecent_ = 0, countMissing_ = 0, countPending_ = 0;
  // The status bar's progress of building thumbnails: a batch starts when
  // there's work, grows when more comes in meanwhile, ends when none is left.
  int thumbBatchTotal_ = 0, thumbBatchLast_ = 0;
  double thumbBatchStart_ = 0.0;
  std::vector<std::pair<int64_t, int>> folderCounts_;
  uint64_t countsRev_ = 0, countsAnalysisRev_ = 0;
  // The library's analysis revision as last caught up with (twice a second at most).
  uint64_t seenAnalysisRev_ = 0;
  double seenAnalysisAt_ = -1.0;
  std::vector<std::pair<int64_t, std::vector<FolderNode>>> folderTrees_;
  uint64_t treesRev_ = 0;
  std::unordered_set<std::string> expanded_;  // sidebar folder nodes open
  // The folders' "..." menu > Hide & Show Folders: the tree shows the hidden
  // subfolders too (dimmed), and every subfolder an eye that hides or shows
  // it. Off, the hidden ones are out of sight (but kept: on again, they're back).
  bool editFolderVisibility_ = false;

  // Selection: a set, the focused one (inspector, keyboard) and the anchor
  // for Shift ranges.
  std::unordered_set<int64_t> selection_;
  int64_t focused_ = 0;
  int64_t anchor_ = 0;

  // Analysis (load + stats + thumbnail) in the background.
  std::unordered_map<int64_t, int64_t> analyzing_;  // asset -> its file's size
  std::atomic<bool> stopping_{false};  // shutting down: loads give up
  struct PendingThumb {
    int64_t id;
    std::shared_ptr<RenderMesh> mesh;
    double readyAt = 0.0;  // profileNowMs() when it was queued (CC_PROFILE)
  };
  std::vector<PendingThumb> thumbQueue_;
  int scansInFlight_ = 0;

  // The 3D view of the focused asset.
  struct Viewer {
    int64_t assetId = 0;
    int64_t setId = 0;  // a whole set shown, laid out on a table (assetId is 0 then)
    std::atomic<uint64_t> token{0};  // a new one each load (read by the loading thread)
    bool loading = false;
    std::string error;
    GpuMesh mesh;
    Camera camera;
    RenderTarget target;
    Shading shading = Shading::Solid;
    bool grid = true;
    bool ao = false;  // ambient occlusion in Solid / Edges (Render has it always)
    std::string matcap;  // Solid / Edges look: a matcap's key ("" the built-in Clay)
    bool turntable = false;
    bool zUp = false;  // models taken as Z up (CAD, most STL): turned to stand in this Y-up view
    // The shown file's animation (FBX, glTF) and where its playback is.
    struct Anim {
      std::shared_ptr<Rig> rig;  // null: the model doesn't move
      int clip = 0;
      double time = 0.0;  // seconds into the clip
      bool playing = false;
      float speed = 1.0f;
      bool loop = true;
      std::vector<glm::mat4> palette;  // the pose at `time`
      uint64_t poseSerial = 0;
      int poseClip = -1;
      double poseTime = -1.0;
      bool poseZUp = false;
      bool scrubbing = false;  // the playhead held (playback waits)
      bool wasPlaying = false;
    } anim;
    // Where each file's animation was left (clip, time, paused or not):
    // back on that file (another tab and back), it goes on from there.
    struct AnimPlace {
      int clip = 0;
      double time = 0.0;
      bool playing = true;
    };
    std::unordered_map<std::string, AnimPlace> animPlaces;  // by lowered path
    std::vector<float> drawnSig;  // what the picture in `target` was drawn from
    int hoverPart = -1, soloPart = -1;
    float floorY = 0.0f, gridStep = 1.0f;
    double loadStarted = 0.0;
    float aspect = 1.0f;  // width / height of the view, last frame
    bool reframe = false;  // the view moved (panel <-> tab): framed again at its new size
    std::string path;     // the file shown
    ModelStats stats;     // from its load
    bool statsValid = false;
    int64_t fileSize = 0;
  } viewer_;

  // Layout (px at 100 %), kept between runs.
  float sidebarW_ = 248.0f;
  float inspectorW_ = 400.0f;
  float viewerFrac_ = 0.52f;
  bool infoHidden_ = false;  // the info under the 3D view folded away: the view takes the panel
  int sideFolded_ = 0;  // sidebar sections folded: 1 models, 2 folders, 4 collections (and the sets)
  int infoFolded_ = 0;  // folded: inspector 1 geometry, 2 file, 4 collections; 8 the viewer's outliner
  bool sidebarOpen_ = true, inspectorOpen_ = true;
  bool viewerMax_ = false;  // the 3D view over the whole window (F11)
  // Files opened from Explorer, each a tab next to the Library tab (one
  // window: a second launch hands its files over). A file tab is just the
  // viewer — nothing goes into the library unless asked ("Add to Library");
  // the arrows walk the models in the file's folder.
  std::vector<std::string> tabs_;
  int activeTab_ = -1;            // -1: the library
  bool viewerOnly_ = false;       // a file tab is shown (this frame)
  bool libraryStarted_ = false;   // folders scanned (once the Library tab is first shown)
  // The library file couldn't be opened (a full disk, a locked or damaged
  // file): the app runs on an empty library kept in memory, the file stays
  // untouched, and the Library tab says why, with a Retry.
  // Find / Ignore pressed on a missing asset: done at the start of the next
  // frame (it may remove the asset the drawing code is holding).
  int64_t pendingFind_ = 0, pendingIgnore_ = 0;
  std::string pendingExclude_;  // a folder to keep out of the library (done at the next frame's start)
  std::unordered_set<int64_t> finding_;  // being looked for in a folder
  bool libraryUnavailable_ = false;
  std::string libraryError_;
  std::vector<std::string> pendingOpen_, pendingImport_;
  std::string siblingsDir_;
  std::vector<std::string> siblings_;

  // Import.
  bool copyOnImport_ = false;
  std::string libraryDir_;
  std::vector<std::string> dropped_;
  bool dropHover_ = false;

  // Windows and dialogs.
  // The Settings tab (left of Library) is activeTab_ == kSettingsTab.
  static constexpr int kSettingsTab = -3;
  // The preview split: the library's toolbar button (Ctrl+]) shows the 3D
  // view and the details of what's selected at the library's right (the
  // window split in half, "Library | Preview" one tab), or hides them. Kept
  // between runs.
  bool previewDocked_ = false;
  int tabBeforeSettings_ = -1;  // where Esc / Ctrl+, go back to
  int settingsJump_ = -1;       // a section picked in the menu: scrolled to next frame
  int settingsCurrent_ = 0;     // the section being read (marked in the menu)
  bool newCollectionOpen_ = false;
  std::vector<int64_t> newCollectionAssets_;  // added to it once made
  char nameBuf_[128] = "";
  int64_t renameCollection_ = 0;
  // Sets: the one shown was opened from this collection (0: from the sidebar).
  int64_t setParent_ = 0;
  int64_t focusedSet_ = 0;  // a set card clicked in a collection: the view shows the set
  bool newSetOpen_ = false;
  std::vector<int64_t> newSetAssets_;  // go into the new set
  int64_t newSetCollection_ = 0;       // the collection shown when it was asked for
  bool newSetIntoCollection_ = true;   // put the set there, in place of these models
  int64_t newSetShownCollection_ = 0;  // (the collection shown when it was asked for; 0 none)
  int64_t renameSet_ = 0;
  int64_t pendingDeleteSet_ = 0;
  std::vector<int64_t> confirmDelete_;
  std::vector<Toast> toasts_;
  std::string marketplaceNote_;
  double uiStateDirtyAt_ = 0.0;
};

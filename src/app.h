#pragma once

#include <imgui.h>

#include <cstdint>
#include <memory>
#include <string>
#include <atomic>
#include <deque>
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
// Trash: the models taken out of the library (their files stay until it's
// emptied: then they go to the Windows Recycle Bin).
enum class SourceKind { All, Recent, Missing, Folder, Collection, Set, Trash };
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

// The formats the library reads, one entry each (glTF with GLB, STEP with
// STP): Settings > Formats and the toolbar's format filter.
struct FormatInfo {
  const char* key;    // "fbx", "gltf", ...
  const char* name;   // "FBX"
  const char* exts;   // ".gltf .glb"
  const char* about;  // what it carries
};
extern const FormatInfo kFormats[];
extern const int kFormatCount;
// An asset's `ext` ("glb") to its format's key ("gltf").
std::string formatKeyOf(const std::string& ext);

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
  // Frames as fast as the GPU goes (Settings > Viewer: no vsync, the 3D view
  // drawn every frame) while the view is on screen with a model in it.
  bool uncappedFrames() const;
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
  // The set's models side by side in the view (a set in place: put together
  // where they are). `only`: just these of them (sorted; empty: all).
  void loadSetViewer(int64_t setId, const std::vector<int64_t>& only = {});
  // Break into Set: the model's objects (`byObjects`) or its loose parts,
  // each written as a file in the library folder, and a set (in place) of
  // them. In the background.
  void breakIntoSet(int64_t assetId, bool byObjects);
  // A model being broken apart, or models merged, for the status bar
  // (written by its job).
  struct BreakProgress {
    std::string name;
    bool merge = false;
    // Breaking: 0 reading the file, 1 finding its parts, 2 writing them, 3 into the library.
    // Merging: 0 reading the models (done / total), 2 writing, 3 into the library.
    std::atomic<int> stage{0};
    std::atomic<int> done{0}, total{0};
  };
  std::unordered_map<int64_t, std::shared_ptr<BreakProgress>> breaking_;  // by the model's id
  std::vector<std::shared_ptr<BreakProgress>> merging_;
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
  // After an upload: Z up applied (`turned`: the mesh is turned already),
  // floor, grid, framing.
  void meshShown(bool turned = false);
  void removeFromLibrary(const std::vector<int64_t>& ids);  // into the Trash (Undo on the toast)
  void restoreFromTrash(const std::vector<int64_t>& ids);
  // Merge: the models' geometry as one model, each part where it is, a new
  // file (the library folder); it goes into the sets and collections they
  // were in, they into the Trash when asked. In the background.
  void mergeModels(const std::vector<int64_t>& ids, const std::string& name, bool trashThem);
  std::vector<int64_t> mergeAssets_;  // the Merge dialog's models (open while not empty)
  bool mergeOpen_ = false;
  bool mergeTrash_ = true;  // the dialog's "move the merged models to the Trash"
  // A set's models that left the library, back in it (from the files the set keeps).
  void restoreSet(int64_t setId);
  void deleteFiles(const std::vector<int64_t>& ids);
  void refreshVisible();
  const std::vector<FolderNode>& folderTree(int64_t folderId);
  bool inSource(const Asset& a, const Source& s) const;
  // Settings > Formats: the formats the library shows (by `ext`, "glb" goes
  // with "gltf", "stp" with "step"). A model of a format turned off stays in
  // the library, out of sight; on again, it's back.
  bool formatShown(const std::string& ext) const;
  bool listed(const Asset& a) const { return !a.hidden && formatShown(a.ext); }
  void setFormatShown(const std::string& key, bool shown);
  std::unordered_set<std::string> hiddenFormats_;  // the keys of kFormats turned off
  uint64_t formatsRev_ = 0;                         // bumped when they change
  std::unordered_map<std::string, int> formatCounts_;  // Settings > Formats: models of each (by key)
  uint64_t formatCountsRev_ = ~0ull;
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
  // Thumbnails set by hand from the view (the button under it): never drawn
  // over by the automatic ones (kept by "Rebuild Thumbnails" too) until
  // reset. Saved as "thumbs.custom", the ids with spaces between.
  std::unordered_set<int64_t> customThumbs_;
  // The models shown Z up (their files, lowered): each model's own switch.
  std::unordered_set<std::string> zUpFiles_;
  void saveCustomThumbs();
  bool canThumbFromView(int64_t id) const;  // the view shows this asset, loaded
  void thumbnailFromView(int64_t id);
  void resetThumbnail(int64_t id);  // back to the automatic one
  void forgetThumb(int64_t id);     // the picture gone (its file deleted), set by hand or not
  bool thumbFrameHint_ = false;  // the button's hovered: the view shows what it takes
  // The view's camera and look as drawn, for a picture `aspect` wide (w/h)
  // whose height takes `fovY` degrees.
  ViewParams viewerParams(float aspect, float fovY = 35.0f) const;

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
  int countAll_ = 0, countRecent_ = 0, countMissing_ = 0, countPending_ = 0, countTrash_ = 0;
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
  // Settings > Watched Folders: the subfolder trees' nodes open there (apart
  // from the sidebar's), each subfolder with an eye that hides or shows it.
  std::unordered_set<std::string> settingsExpanded_;
  std::unordered_set<int64_t> settingsFoldedRoots_;  // watched folders whose subfolders are folded away there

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
    std::vector<int64_t> setOnly;  // only these of its models (sorted; empty: all)
    // A set being read: its models read so far (by the loading job), of how many.
    std::shared_ptr<std::atomic<int>> setLoadDone;
    int setLoadTotal = 0;
    std::atomic<uint64_t> token{0};  // a new one each load (read by the loading thread)
    bool loading = false;
    std::string error;
    GpuMesh mesh;
    Camera camera;
    RenderTarget target;
    Shading shading = Shading::Solid;
    bool grid = true;
    bool ao = false;  // ambient occlusion in Solid / Edges (Render has it always)
    bool materials = true;  // the model's materials shown (when it has any)
    int viewW = 0, viewH = 0;  // the 3D picture's size last drawn (pixels)
    std::string matcap;  // Solid / Edges look: a matcap's key ("" the built-in Clay)
    bool turntable = false;
    // Free orbit (ZBrush, CAD): the view turns over the top and rolls, the
    // floor not kept level. Kept between sessions.
    bool freeOrbit = false;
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
    // The FPS counter: when the picture was drawn (the past second's), and
    // the GPU's time for one draw (two time stamps, read when ready; -1: none yet).
    std::deque<double> drawnAt;
    unsigned int gpuQueries[2] = {0, 0};
    bool gpuPending = false;
    float gpuMs = -1.0f;
    int hoverPart = -1, soloPart = -1;
    float floorY = 0.0f, gridStep = 1.0f;
    double loadStarted = 0.0;
    float aspect = 1.0f;  // width / height of the view, last frame
    bool reframe = false;  // the view moved (panel <-> tab): framed again at its new size
    std::string path;     // the file shown
    ModelStats stats;     // from its load
    bool statsValid = false;
    int64_t fileSize = 0;
    // The shown mesh's file as it was read (lowered path, size, date; the key
    // empty: a set, or nothing): it's kept on the GPU when another is shown.
    std::string meshKey;
    int64_t meshSize = 0, meshMtime = 0;
    // The preview shows the UV layout instead of the model (kept between
    // runs): meanwhile models load with it (`uvRequested`: the load under
    // way, or the shown one's, asked for it). Its view: `uvCenter` in UV
    // space, `uvScale` picture pixels a unit (0: fit the square).
    bool uvOpen = false;
    bool uvRequested = false;
    glm::vec2 uvCenter{0.5f};
    float uvScale = 0.0f;
    int uvPicture = -1;  // the picture under the square, in mesh.textures (-1: none)
    RenderTarget uvTarget;
    std::vector<float> uvSig;
    // Loaded again for its UVs: the camera stays where it was (for this file).
    bool keepCamera = false;
    Camera keptCamera;
    std::string keptCameraKey;
  } viewer_;

  // Models shown before, still on the GPU (the latest last): back on one (its
  // tab, its card) it's there at once, the camera where it was left. Up to a
  // budget of video memory; the oldest go first.
  struct CachedMesh {
    std::string key;
    int64_t size = 0, mtime = 0;
    GpuMesh mesh;
    bool zUp = false;  // the way it's turned
    bool uvLayout = false;  // loaded with its UV layout
    ModelStats stats;
    std::shared_ptr<Rig> rig;
    Camera camera;
    size_t bytes = 0;
  };
  std::vector<CachedMesh> meshCache_;
  void stashViewerMesh();                         // the shown mesh into the cache (or freed)
  bool showCachedMesh(const std::string& path);   // from the cache into the view: false, not there
  void trimMeshCache();
  void startViewerAnim(std::shared_ptr<Rig> rig, const std::string& path);
  // The preview's mode: the model, or its UVs (a model loaded without its
  // UVs is loaded again with them, the camera kept).
  void setUvOpen(bool on);
  void reloadViewer();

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
  bool showFps_ = true;       // Settings > Viewer: the FPS counter over the 3D view
  bool uncappedFps_ = false;  // Settings > Viewer: no frame cap (see uncappedFrames)
  int viewerDrawnFrame_ = -10;  // the ImGui frame the 3D view was last on screen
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
  // The collection it goes in: 0 none (a set on its own), kNewCollection a
  // new one by the name typed in the dialog.
  int64_t newSetCollection_ = 0;
  static constexpr int64_t kNewCollection = -1;
  bool newSetIntoCollection_ = true;   // put the set there, in place of these models
  int64_t newSetShownCollection_ = 0;  // (the collection shown when it was asked for; 0 none)
  int64_t renameSet_ = 0;
  int64_t pendingDeleteSet_ = 0;
  std::vector<int64_t> confirmDelete_;
  std::vector<Toast> toasts_;
  std::string marketplaceNote_;
  double uiStateDirtyAt_ = 0.0;
};

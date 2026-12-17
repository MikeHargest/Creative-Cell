// The left panel: where the grid's assets come from.
#include <imgui_internal.h>

#include <algorithm>
#include <cstring>
#include <functional>

#include "app.h"
#include "file_dialog.h"
#include "util.h"

using namespace ui;

namespace {
enum class RowState { None, Clicked, Toggled, Eye };

// A sidebar row: icon, label, count on the right; `chevron` 0 none, 1
// closed, 2 open (a click on it toggles); `eye` 0 none, 1 shown, 2 hidden
// (an eye at the right end; a click on it gives RowState::Eye).
RowState sideRow(const char* id, Icon icon, const char* label, int count, bool selected, float indent, int chevron,
                 bool dim = false, int eye = 0) {
  ImDrawList* dl = ImGui::GetWindowDrawList();
  const ImVec2 p = ImGui::GetCursorScreenPos();
  const float w = ImGui::GetContentRegionAvail().x, h = px(30);
  const bool clicked = ImGui::InvisibleButton(id, ImVec2(w, h));
  const bool hov = ImGui::IsItemHovered();
  const ImVec2 e(p.x + w, p.y + h);
  if (selected) {
    dl->AddRectFilled(p, e, col::bg3, px(6));
  } else if (hov) {
    dl->AddRectFilled(p, e, IM_COL32(30, 30, 30, 255), px(6));
  }
  float x = p.x + px(8) + indent;
  const float cy = p.y + h * 0.5f;
  bool toggled = false;
  if (chevron) {
    const ImVec2 cc(x + px(6), cy);
    const bool overChevron = hov && ImGui::GetIO().MousePos.x < x + px(14);
    drawIcon(dl, chevron == 2 ? Icon::ChevronDown : Icon::ChevronRight, cc, px(10),
             overChevron ? col::text : col::text3);
    toggled = clicked && overChevron;
  }
  x += px(16);
  const ImU32 fg = selected ? col::text : dim ? col::text3 : col::text2;
  drawIcon(dl, icon, ImVec2(x + px(7), cy), px(14), dim ? col::text3 : selected ? col::text : col::text2);
  x += px(22);
  float right = e.x - px(10);  // where the count ends
  bool overEye = false;
  if (eye) {
    const ImVec2 ec(e.x - px(16), cy);
    overEye = hov && ImGui::GetIO().MousePos.x > ec.x - px(11);
    if (overEye) dl->AddRectFilled(ImVec2(ec.x - px(11), cy - px(11)), ImVec2(ec.x + px(11), cy + px(11)), col::bg4, px(5));
    drawIcon(dl, eye == 2 ? Icon::EyeOff : Icon::Eye, ec, px(14), overEye ? col::text : eye == 2 ? col::text3 : col::text2);
    if (overEye) tooltip(eye == 2 ? "Hidden: not in the library, scans skip it. Click to show it again"
                                  : "Shown in the library. Click to hide it (the files stay on disk)");
    right = ec.x - px(16);
  }
  float countW = 0.0f;
  char buf[32] = "";
  if (count >= 0) {
    std::snprintf(buf, sizeof buf, "%s", formatCount(count).c_str());
    countW = fonts.mono->CalcTextSizeA(px(13), FLT_MAX, 0, buf).x;
    dl->AddText(fonts.mono, px(13), ImVec2(right - countW, cy - px(6.5f)), selected ? col::text2 : col::text3, buf);
  }
  textClipped(dl, fonts.sans, textSize(), ImVec2(x, cy - textSize() * 0.5f),
              dim ? col::text3 : selected || hov ? col::text : fg, label, right - x - countW - px(8));
  if (clicked && overEye) return RowState::Eye;
  if (toggled) return RowState::Toggled;
  return clicked ? RowState::Clicked : RowState::None;
}

// A section's header: a chevron and its name in bold; a click on it folds
// or unfolds the section (`folded`, its `bit`). `reserve`: room at the right
// for the section's buttons, which go at `right` (their row's right end), at `top`.
bool sideSection(const char* label, int& folded, int bit, float reserve, float& right, float& top) {
  ImDrawList* dl = ImGui::GetWindowDrawList();
  const ImVec2 pos = ImGui::GetCursorScreenPos();
  const float w = ImGui::GetContentRegionAvail().x, h = px(28);
  const bool open = (folded & bit) == 0;
  ImGui::PushID(label);
  bool toggled = ImGui::InvisibleButton("##fold", ImVec2(std::max(w - reserve, px(40)), h));
  const bool hov = ImGui::IsItemHovered();
  ImGui::PopID();
  if (hov) dl->AddRectFilled(pos, ImVec2(pos.x + w - reserve, pos.y + h), IM_COL32(26, 26, 26, 255), px(5));
  const ImU32 fg = hov ? col::text : col::text2;
  drawIcon(dl, open ? Icon::ChevronDown : Icon::ChevronRight, ImVec2(pos.x + px(9), pos.y + h * 0.5f), px(10), fg);
  const float fs = px(12.5f);
  dl->AddText(fonts.sansBold, fs, ImVec2(pos.x + px(20), pos.y + (h - fs) * 0.5f), fg, label);
  if (toggled) folded ^= bit;
  right = pos.x + w;
  top = pos.y + (h - px(22)) * 0.5f;
  // (the buttons placed by the caller; the rows go under the header)
  ImGui::SetCursorScreenPos(ImVec2(pos.x, pos.y + h));
  ImGui::Dummy(ImVec2(0, 0));
  return toggled;
}

// An icon button in a section header, `slot` 0 the rightmost.
bool headerButton(const char* id, Icon icon, float right, float top, int slot, bool on, const char* tip) {
  const ImVec2 after = ImGui::GetCursorScreenPos();
  ImGui::SetCursorScreenPos(ImVec2(right - px(22) - slot * px(24), top));
  const bool clicked = iconButton(id, icon, px(22), on, tip);
  ImGui::SetCursorScreenPos(after);
  return clicked;
}

std::string lastPart(const std::string& path) {
  const size_t s = path.find_last_of('\\');
  return s == std::string::npos ? path : path.substr(s + 1);
}
}  // namespace

void App::drawSidebar(ImVec2 pos, ImVec2 size) {
  beginPanel("##sidebar", pos, size, col::bg0, ImVec2(px(10), px(8)));
  ImDrawList* panelDl = ImGui::GetWindowDrawList();
  panelDl->AddLine(ImVec2(pos.x + size.x - 1, pos.y), ImVec2(pos.x + size.x - 1, pos.y + size.y), col::line);

  // The marketplace keeps its place for later: bottom left, under the lists.
  // (The library is the first tab in the strip above.)
  const float wsW = ImGui::GetContentRegionAvail().x, wsH = px(34);
  const float wsBlockH = wsH + px(10);
  const float w = wsW, h = wsH;
  auto workspace = [&](const char* id, Icon icon, const char* label, bool active, bool enabled, const char* badge) {
      const ImVec2 p = ImGui::GetCursorScreenPos();
      ImGui::BeginDisabled(!enabled);
      ImGui::InvisibleButton(id, ImVec2(w, h));
      ImGui::EndDisabled();
      const bool hov = ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled);
      const ImVec2 e(p.x + w, p.y + h);
      if (active) {
        panelDl->AddRectFilled(p, e, col::bg3, px(6));
        panelDl->AddRectFilled(ImVec2(p.x, p.y + px(9)), ImVec2(p.x + px(2.5f), e.y - px(9)), col::accent, px(2));
      } else if (hov && enabled) {
        panelDl->AddRectFilled(p, e, IM_COL32(30, 30, 30, 255), px(6));
      }
      const float cy = p.y + h * 0.5f;
      const ImU32 fg = active ? col::text : enabled ? col::text2 : col::text3;
      drawIcon(panelDl, icon, ImVec2(p.x + px(19), cy), px(15), fg);
      panelDl->AddText(fonts.sans, px(14), ImVec2(p.x + px(36), cy - px(7.5f)), fg, label);
      if (badge) {
        const float bw = fonts.mono->CalcTextSizeA(px(11), FLT_MAX, 0, badge).x + px(10);
        const ImVec2 b0(e.x - bw - px(10), cy - px(8));
        panelDl->AddRect(b0, ImVec2(b0.x + bw, b0.y + px(16)), col::bg4, px(3));
        panelDl->AddText(fonts.mono, px(11), ImVec2(b0.x + px(5), b0.y + px(3)), col::text3, badge);
      }
      if (!enabled && hov) tooltip("Marketplace is planned for a later version");
    };

  // The lists take all the room above the marketplace row.
  ImGui::BeginChild("##sideScroll", ImVec2(0, pos.y + size.y - ImGui::GetCursorScreenPos().y - px(8) - wsBlockH), 0);
  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, px(2)));

  // --- the models ---
  float hRight = 0.0f, hTop = 0.0f;  // (where a header's buttons go)
  auto folding = [&](const char* label, int bit, float reserve) {
    if (sideSection(label, sideFolded_, bit, reserve, hRight, hTop)) uiStateDirtyAt_ = ImGui::GetTime();
    return (sideFolded_ & bit) == 0;
  };
  const bool modelsOpen = folding("MODELS", 1, 0.0f);
  auto pick = [&](const Source& s) {
    if (source_ != s) {
      source_ = s;
      scrollToFocus_ = false;
    }
  };
  if (modelsOpen &&
      sideRow("##all", Icon::Box, "All Models", countAll_, source_.kind == SourceKind::All, 0, 0) == RowState::Clicked) {
    pick(Source{});
  }
  if (modelsOpen && sideRow("##recent", Icon::Clock, "Recently Added", countRecent_, source_.kind == SourceKind::Recent,
                            0, 0) == RowState::Clicked) {
    pick(Source{SourceKind::Recent});
  }
  if (modelsOpen && ImGui::IsItemHovered()) tooltip("Added in the last 7 days");
  if (modelsOpen && countMissing_ > 0) {
    if (sideRow("##missing", Icon::Warning, "Missing Files", countMissing_, source_.kind == SourceKind::Missing, 0, 0) ==
        RowState::Clicked) {
      pick(Source{SourceKind::Missing});
    }
    if (ImGui::IsItemHovered()) tooltip("Files that were moved or deleted outside the app");
  }

  // --- folders ---
  ImGui::Dummy(ImVec2(0, px(10)));
  const bool foldersOpen = folding("FOLDERS", 2, lib_.folders().empty() ? px(24) : px(48));
  if (headerButton("##addFolder", Icon::Plus, hRight, hTop, 0, false, "Watch a folder")) {
    const std::string dir = pickFolderDialog(window_, "Add Folder");
    if (!dir.empty()) {
      const bool keep = copyOnImport_;
      copyOnImport_ = false;
      importPaths({dir});
      copyOnImport_ = keep;
    }
  }
  if (!lib_.folders().empty()) {
    // "...", next to the "+": rescanning, and the mode that hides and shows
    // subfolders. Lit while that mode is on or a scan runs.
    if (headerButton("##foldersMore", Icon::Dots, hRight, hTop, 1, editFolderVisibility_ || scansInFlight_ > 0,
                     "Folder options")) {
      ImGui::OpenPopup("##foldersMenu");
    }
    if (ImGui::BeginPopup("##foldersMenu")) {
      if (menuItem("Rescan Folders", Icon::Refresh, scansInFlight_ > 0 ? "scanning..." : nullptr)) scanAll();
      if (ImGui::IsItemHovered()) tooltip("Every watched folder: new, changed and missing files");
      ImGui::Separator();
      if (menuItem("Hide & Show Folders", Icon::Eye, nullptr, editFolderVisibility_)) {
        editFolderVisibility_ = !editFolderVisibility_;
        if (editFolderVisibility_) {
          for (const WatchedFolder& f : lib_.folders()) expanded_.insert(f.path);  // (the subfolders in sight)
        }
      }
      if (ImGui::IsItemHovered()) {
        tooltip("Shows the hidden subfolders too, with an eye on each to hide or show it.\n"
                "Turn it off and the hidden ones are out of sight; the files stay on disk.");
      }
      ImGui::EndPopup();
    }
  }
  if (foldersOpen && editFolderVisibility_ && !lib_.folders().empty()) {
    // What the mode is, and the way out of it.
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(col::text3));
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + px(6));
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Click an eye to hide or show");
    ImGui::PopStyleColor();
    ImGui::SameLine();
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + px(6));
    if (chip("Done", false)) editFolderVisibility_ = false;
  }
  if (foldersOpen && lib_.folders().empty()) {
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(col::text3));
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + px(6));
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextUnformatted("Add a folder to keep it in sync");
    ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();
  }
  int64_t removeFolder = 0;
  std::string includeAgain;  // an excluded subfolder whose eye was clicked (done after the rows)
  const std::vector<WatchedFolder> noFolders;  // (the section folded: no rows)
  for (const WatchedFolder& f : foldersOpen ? lib_.folders() : noFolders) {
    int count = 0;
    for (const auto& [fid, c] : folderCounts_) {
      if (fid == f.id) count = c;
    }
    ImGui::PushID(static_cast<int>(f.id));
    const std::vector<FolderNode>& tree = folderTree(f.id);
    // Out of the hide & show mode, the hidden subfolders aren't drawn.
    auto anyShown = [&](const std::vector<FolderNode>& nodes) {
      return !nodes.empty() && (editFolderVisibility_ || std::any_of(nodes.begin(), nodes.end(),
                                                                      [](const FolderNode& n) { return !n.excluded; }));
    };
    const std::string key = f.path;
    const bool open = expanded_.count(key) != 0;
    const bool sel = source_.kind == SourceKind::Folder && source_.id == f.id && source_.sub.empty();
    const RowState r = sideRow("##folder", Icon::Folder, lastPart(f.path).c_str(), count, sel, 0,
                               !anyShown(tree) ? 0 : open ? 2 : 1);
    if (ImGui::IsItemHovered() && !ImGui::IsItemActive()) tooltip(f.path.c_str());
    if (r == RowState::Toggled) {
      if (open) expanded_.erase(key);
      else expanded_.insert(key);
    } else if (r == RowState::Clicked) {
      pick(Source{SourceKind::Folder, f.id, ""});
    }
    if (ImGui::BeginPopupContextItem("##folderMenu")) {
      if (menuItem("Rescan", Icon::Refresh)) scanFolder(f.id);
      if (menuItem("Show in Explorer", Icon::Reveal)) revealInExplorer(f.path);
      ImGui::Separator();
      if (menuItem("Stop Watching", Icon::Close)) removeFolder = f.id;
      if (ImGui::IsItemHovered()) tooltip("Its models leave the library; the files stay on disk");
      ImGui::EndPopup();
    }
    // Subfolders.
    std::function<void(const std::vector<FolderNode>&, float)> drawNodes = [&](const std::vector<FolderNode>& nodes,
                                                                                 float indent) {
      for (const FolderNode& n : nodes) {
        if (n.excluded && !editFolderVisibility_) continue;
        ImGui::PushID(n.path.c_str());
        const bool nOpen = expanded_.count(n.path) != 0;
        const bool nSel = source_.kind == SourceKind::Folder && source_.id == f.id && source_.sub == n.path;
        const RowState nr = sideRow("##sub", Icon::Folder, n.name.c_str(), n.excluded ? -1 : n.count, nSel, indent,
                                    !anyShown(n.children) ? 0 : nOpen ? 2 : 1, n.excluded,
                                    editFolderVisibility_ ? (n.excluded ? 2 : 1) : 0);
        if (nr == RowState::Toggled) {
          if (nOpen) expanded_.erase(n.path);
          else expanded_.insert(n.path);
        } else if (nr == RowState::Eye) {
          if (n.excluded) includeAgain = n.path;
          else pendingExclude_ = n.path;
        } else if (nr == RowState::Clicked && !n.excluded) {
          pick(Source{SourceKind::Folder, f.id, n.path});
        }
        if (ImGui::BeginPopupContextItem("##subMenu")) {
          if (menuItem("Show in Explorer", Icon::Reveal)) revealInExplorer(n.path);
          ImGui::Separator();
          if (n.excluded) {
            if (menuItem("Show in Library", Icon::Eye)) includeAgain = n.path;
            if (ImGui::IsItemHovered()) tooltip("Its models come back with a rescan");
          } else {
            if (menuItem("Hide from Library", Icon::EyeOff)) pendingExclude_ = n.path;
            if (ImGui::IsItemHovered()) {
              tooltip("Its models (and its subfolders') leave the library and scans skip it;\n"
                      "the files stay on disk. The eye next to it brings it back.");
            }
          }
          ImGui::EndPopup();
        }
        if (nOpen) drawNodes(n.children, indent + px(14));
        ImGui::PopID();
      }
    };
    if (open) drawNodes(tree, px(14));
    ImGui::PopID();
  }
  if (removeFolder) lib_.removeFolder(removeFolder);
  if (!includeAgain.empty()) {
    lib_.includeFolder(includeAgain);
    for (const WatchedFolder& f : lib_.folders()) {
      if (pathInside(includeAgain, f.path)) scanFolder(f.id);  // (its models come back)
    }
    toast("Shown again: " + lastPart(includeAgain));
  }

  // --- collections ---
  ImGui::Dummy(ImVec2(0, px(10)));
  const bool collectionsOpen = folding("COLLECTIONS", 4, px(48));
  if (headerButton("##newCollection", Icon::Plus, hRight, hTop, 0, false, "New collection")) {
    newCollectionAssets_.clear();
    newCollectionOpen_ = true;
  }
  if (headerButton("##newSet", Icon::Layers, hRight, hTop, 1, false,
                   "New set: of the selected models, or empty  (Ctrl+G)")) {
    newSetIn(source_.kind == SourceKind::Collection ? source_.id : 0);
  }
  if (collectionsOpen && lib_.collections().empty() && lib_.sets().empty()) {
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(col::text3));
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + px(6));
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextUnformatted("Group models across folders: make a collection, then drag models onto it. "
                           "Sets go in collections too");
    ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();
  }
  // A set's row: under its collection (indented), or after the collections when it's in none.
  auto setRow = [&](const ModelSet& s, float indent, int64_t inCollection) {
    ImGui::PushID(static_cast<int>(s.id) + 0x40000000);
    const bool sel = source_.kind == SourceKind::Set && source_.id == s.id;
    if (sideRow("##set", Icon::Layers, s.name.c_str(), lib_.setSize(s.id), sel, indent, 0) == RowState::Clicked) {
      if (!sel) openSet(s.id, inCollection);
    }
    // Models dropped on it join it; dragged onto a collection, it goes there.
    if (ImGui::BeginDragDropSource(ImGuiDragDropFlags_SourceNoPreviewTooltip)) {
      ImGui::SetDragDropPayload("CC_SET", &s.id, sizeof s.id);
      ImGui::EndDragDropSource();
    }
    if (ImGui::BeginDragDropTarget()) {
      if (const ImGuiPayload* pl = ImGui::AcceptDragDropPayload("CC_ASSETS")) {
        const int64_t* ids = static_cast<const int64_t*>(pl->Data);
        std::vector<int64_t> v(ids, ids + pl->DataSize / sizeof(int64_t));
        lib_.addToSet(s.id, v);
        toast("Added " + std::to_string(v.size()) + " to " + s.name);
      }
      ImGui::EndDragDropTarget();
    }
    if (ImGui::BeginPopupContextItem("##setMenu")) {
      setContextMenu(s.id, inCollection);
      ImGui::EndPopup();
    }
    ImGui::PopID();
  };
  int64_t deleteCollection = 0;
  int64_t moveId = 0;
  int moveTo = -1;
  // (a copy: rows may change it; none while the section is folded)
  const std::vector<Collection> collections = collectionsOpen ? lib_.collections() : std::vector<Collection>();
  for (size_t i = 0; i < collections.size(); ++i) {
    const Collection& c = collections[i];
    ImGui::PushID(static_cast<int>(c.id));
    const bool sel = source_.kind == SourceKind::Collection && source_.id == c.id;
    // Its sets go under it (open unless folded with the chevron).
    const std::vector<int64_t> colSets = lib_.setsInCollection(c.id);
    const std::string foldKey = "colfold:" + std::to_string(c.id);
    const bool colOpen = expanded_.count(foldKey) == 0;
    const RowState cr = sideRow("##col", Icon::Collection, c.name.c_str(), lib_.collectionSize(c.id), sel, 0,
                                colSets.empty() ? 0 : colOpen ? 2 : 1);
    if (cr == RowState::Toggled) {
      if (colOpen) expanded_.insert(foldKey);
      else expanded_.erase(foldKey);
    } else if (cr == RowState::Clicked) {
      pick(Source{SourceKind::Collection, c.id, ""});
    }
    // Models dropped on it join it; collections dragged reorder.
    if (ImGui::BeginDragDropSource(ImGuiDragDropFlags_SourceNoPreviewTooltip)) {
      ImGui::SetDragDropPayload("CC_COLLECTION", &c.id, sizeof c.id);
      ImGui::EndDragDropSource();
    }
    if (ImGui::BeginDragDropTarget()) {
      if (const ImGuiPayload* pl = ImGui::AcceptDragDropPayload("CC_ASSETS")) {
        const int64_t* ids = static_cast<const int64_t*>(pl->Data);
        std::vector<int64_t> v(ids, ids + pl->DataSize / sizeof(int64_t));
        lib_.addToCollection(c.id, v);
        toast("Added " + std::to_string(v.size()) + " to " + c.name);
      }
      if (const ImGuiPayload* pl = ImGui::AcceptDragDropPayload("CC_COLLECTION")) {
        moveId = *static_cast<const int64_t*>(pl->Data);
        moveTo = static_cast<int>(i);
      }
      if (const ImGuiPayload* pl = ImGui::AcceptDragDropPayload("CC_SET")) {
        const int64_t sid = *static_cast<const int64_t*>(pl->Data);
        lib_.addSetToCollection(c.id, sid);
        if (const ModelSet* s = lib_.findSet(sid)) toast("Set \"" + s->name + "\" put in " + c.name);
      }
      ImGui::EndDragDropTarget();
    }
    if (ImGui::BeginPopupContextItem("##colMenu")) {
      if (menuItem(selection_.empty() ? "New Set..." : "New Set from Selection...", Icon::Layers)) newSetIn(c.id);
      if (ImGui::IsItemHovered()) {
        tooltip(selection_.empty() ? "An empty set in this collection: drag models onto it"
                                   : "A set in this collection, of the selected models");
      }
      ImGui::Separator();
      if (menuItem("Rename...", Icon::Pencil)) renameCollection_ = c.id;
      ImGui::Separator();
      if (menuItem("Delete Collection", Icon::Trash)) deleteCollection = c.id;
      if (ImGui::IsItemHovered()) {
        const size_t n = lib_.setsOnlyIn(c.id).size();
        tooltip(n ? "The collection and its sets that aren't in another collection; the models stay in the library"
                  : "Only the collection; its models stay in the library");
      }
      ImGui::EndPopup();
    }
    if (colOpen) {
      for (int64_t sid : colSets) {
        if (const ModelSet* s = lib_.findSet(sid)) {
          const ModelSet copy = *s;  // (the row may change the sets)
          setRow(copy, px(14), c.id);
        }
      }
    }
    ImGui::PopID();
  }
  if (deleteCollection) {
    const size_t n = lib_.setsOnlyIn(deleteCollection).size();
    lib_.deleteCollection(deleteCollection);
    if (n) toast("Collection deleted with " + std::to_string(n) + (n == 1 ? " set" : " sets") + " (the models stay)");
  }
  if (moveId) lib_.moveCollection(moveId, moveTo);

  // Sets in no collection: in this section too, after the collections.
  // (a copy: rows may change it; none while the section is folded)
  const std::vector<ModelSet> setsCopy = collectionsOpen ? lib_.sets() : std::vector<ModelSet>();
  for (const ModelSet& s : setsCopy) {
    const bool inSome = std::any_of(lib_.collections().begin(), lib_.collections().end(),
                                    [&](const Collection& c) { return lib_.setInCollection(c.id, s.id); });
    if (!inSome) setRow(s, 0.0f, 0);
  }
  // (an item after the last header's buttons put the cursor back: ImGui
  // wants one, or the child's size is asserted on when the section is folded)
  ImGui::Dummy(ImVec2(0, px(4)));

  ImGui::PopStyleVar();
  ImGui::EndChild();

  // Marketplace, bottom left, under a separator.
  {
    const float rowY = pos.y + size.y - px(8) - wsH;
    panelDl->AddLine(ImVec2(pos.x, rowY - px(5)), ImVec2(pos.x + size.x - 1, rowY - px(5)), col::line);
    ImGui::SetCursorScreenPos(ImVec2(pos.x + px(10), rowY));
    workspace("##wsMarket", Icon::Store, "Marketplace", false, false, "SOON");
  }

  endPanel();
}

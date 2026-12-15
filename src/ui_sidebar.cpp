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
  sectionHeader("MODELS");
  auto pick = [&](const Source& s) {
    if (source_ != s) {
      source_ = s;
      scrollToFocus_ = false;
    }
  };
  if (sideRow("##all", Icon::Box, "All Models", countAll_, source_.kind == SourceKind::All, 0, 0) == RowState::Clicked) {
    pick(Source{});
  }
  if (sideRow("##recent", Icon::Clock, "Recently Added", countRecent_, source_.kind == SourceKind::Recent, 0, 0) ==
      RowState::Clicked) {
    pick(Source{SourceKind::Recent});
  }
  if (ImGui::IsItemHovered()) tooltip("Added in the last 7 days");
  if (countMissing_ > 0) {
    if (sideRow("##missing", Icon::Warning, "Missing Files", countMissing_, source_.kind == SourceKind::Missing, 0, 0) ==
        RowState::Clicked) {
      pick(Source{SourceKind::Missing});
    }
    if (ImGui::IsItemHovered()) tooltip("Files that were moved or deleted outside the app");
  }

  // --- folders ---
  ImGui::Dummy(ImVec2(0, px(10)));
  const ImVec2 foldersHeader = ImGui::GetCursorScreenPos();
  const float foldersW = ImGui::GetContentRegionAvail().x;
  if (sectionHeader("FOLDERS", Icon::Plus, true, "Watch a folder")) {
    const std::string dir = pickFolderDialog(window_, "Add Folder");
    if (!dir.empty()) {
      const bool keep = copyOnImport_;
      copyOnImport_ = false;
      importPaths({dir});
      copyOnImport_ = keep;
    }
  }
  if (!lib_.folders().empty()) {
    // Rescan every watched folder: next to the "+" (new, changed and missing files).
    const ImVec2 after = ImGui::GetCursorScreenPos();
    ImGui::SetCursorScreenPos(ImVec2(foldersHeader.x + foldersW - px(22) - px(24), foldersHeader.y + px(2)));
    if (iconButton("##rescanAll", Icon::Refresh, px(22), scansInFlight_ > 0, "Rescan folders")) scanAll();
    ImGui::SetCursorScreenPos(after);
  }
  if (lib_.folders().empty()) {
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(col::text3));
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + px(6));
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextUnformatted("Add a folder to keep it in sync");
    ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();
  }
  int64_t removeFolder = 0;
  std::string includeAgain;  // an excluded subfolder whose eye was clicked (done after the rows)
  for (const WatchedFolder& f : lib_.folders()) {
    int count = 0;
    for (const auto& [fid, c] : folderCounts_) {
      if (fid == f.id) count = c;
    }
    ImGui::PushID(static_cast<int>(f.id));
    const std::vector<FolderNode>& tree = folderTree(f.id);
    const std::string key = f.path;
    const bool open = expanded_.count(key) != 0;
    const bool sel = source_.kind == SourceKind::Folder && source_.id == f.id && source_.sub.empty();
    const RowState r = sideRow("##folder", Icon::Folder, lastPart(f.path).c_str(), count, sel, 0,
                               tree.empty() ? 0 : open ? 2 : 1);
    if (ImGui::IsItemHovered() && !ImGui::IsItemActive()) tooltip(f.path.c_str());
    if (r == RowState::Toggled) {
      if (open) expanded_.erase(key);
      else expanded_.insert(key);
    } else if (r == RowState::Clicked) {
      pick(Source{SourceKind::Folder, f.id, ""});
    }
    if (ImGui::BeginPopupContextItem("##folderMenu")) {
      if (ImGui::MenuItem("Rescan")) scanFolder(f.id);
      if (ImGui::MenuItem("Show in Explorer")) revealInExplorer(f.path);
      ImGui::Separator();
      if (ImGui::MenuItem("Stop Watching")) removeFolder = f.id;
      if (ImGui::IsItemHovered()) tooltip("Its models leave the library; the files stay on disk");
      ImGui::EndPopup();
    }
    // Subfolders.
    std::function<void(const std::vector<FolderNode>&, float)> drawNodes = [&](const std::vector<FolderNode>& nodes,
                                                                                 float indent) {
      for (const FolderNode& n : nodes) {
        ImGui::PushID(n.path.c_str());
        const bool nOpen = expanded_.count(n.path) != 0;
        const bool nSel = source_.kind == SourceKind::Folder && source_.id == f.id && source_.sub == n.path;
        const RowState nr = sideRow("##sub", Icon::Folder, n.name.c_str(), n.excluded ? -1 : n.count, nSel, indent,
                                    n.children.empty() ? 0 : nOpen ? 2 : 1, n.excluded, n.excluded ? 2 : 1);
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
          if (ImGui::MenuItem("Show in Explorer")) revealInExplorer(n.path);
          ImGui::Separator();
          if (n.excluded) {
            if (ImGui::MenuItem("Show in Library")) includeAgain = n.path;
            if (ImGui::IsItemHovered()) tooltip("Its models come back with a rescan");
          } else {
            if (ImGui::MenuItem("Hide from Library")) pendingExclude_ = n.path;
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
  if (sectionHeader("COLLECTIONS", Icon::Plus, true, "New collection")) {
    newCollectionAssets_.clear();
    newCollectionOpen_ = true;
  }
  if (lib_.collections().empty()) {
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(col::text3));
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + px(6));
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextUnformatted("Group models across folders: make a collection, then drag models onto it");
    ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();
  }
  int64_t deleteCollection = 0;
  int64_t moveId = 0;
  int moveTo = -1;
  const std::vector<Collection> collections = lib_.collections();  // (a copy: rows may change it)
  for (size_t i = 0; i < collections.size(); ++i) {
    const Collection& c = collections[i];
    ImGui::PushID(static_cast<int>(c.id));
    const bool sel = source_.kind == SourceKind::Collection && source_.id == c.id;
    if (sideRow("##col", Icon::Collection, c.name.c_str(), lib_.collectionSize(c.id), sel, 0, 0) == RowState::Clicked) {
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
      if (ImGui::MenuItem("Rename...")) renameCollection_ = c.id;
      if (ImGui::MenuItem("Delete Collection")) deleteCollection = c.id;
      if (ImGui::IsItemHovered()) tooltip("Only the collection; its models stay in the library");
      ImGui::EndPopup();
    }
    ImGui::PopID();
  }
  if (deleteCollection) lib_.deleteCollection(deleteCollection);
  if (moveId) lib_.moveCollection(moveId, moveTo);

  // --- sets ---
  ImGui::Dummy(ImVec2(0, px(10)));
  if (sectionHeader("SETS", Icon::Plus, true, "New set from the selected models  (Ctrl+G)")) {
    if (selection_.empty()) toast("Select the models for the set first");
    else newSetFrom(selectedIds());
  }
  if (lib_.sets().empty()) {
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(col::text3));
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + px(6));
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextUnformatted("Models that go together: select several, then right-click > Add to Set");
    ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();
  }
  const std::vector<ModelSet> setsCopy = lib_.sets();  // (a copy: rows may change it)
  for (const ModelSet& s : setsCopy) {
    ImGui::PushID(static_cast<int>(s.id) + 0x40000000);
    const bool sel = source_.kind == SourceKind::Set && source_.id == s.id;
    if (sideRow("##set", Icon::Layers, s.name.c_str(), lib_.setSize(s.id), sel, 0, 0) == RowState::Clicked) {
      if (!sel) openSet(s.id, 0);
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
      setContextMenu(s.id);
      ImGui::EndPopup();
    }
    ImGui::PopID();
  }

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

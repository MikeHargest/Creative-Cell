// The middle: the assets of the picked source as tiles or a table.
#include <imgui_internal.h>

#include <algorithm>
#include <cmath>
#include <cstring>

#include "app.h"
#include "file_dialog.h"
#include "util.h"

using namespace ui;

namespace {
std::string shortCount(int64_t n) {
  if (n < 0) return "—";
  char buf[32];
  if (n < 1000) {
    std::snprintf(buf, sizeof buf, "%lld", static_cast<long long>(n));
  } else if (n < 1000000) {
    std::snprintf(buf, sizeof buf, "%.1fK", n / 1000.0);
  } else {
    std::snprintf(buf, sizeof buf, "%.1fM", n / 1000000.0);
  }
  return buf;
}

std::string upper(std::string s) {
  for (char& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
  return s;
}

const char* sortName(SortBy s) {
  switch (s) {
    case SortBy::Name:
      return "Name";
    case SortBy::Size:
      return "File size";
    case SortBy::Triangles:
      return "Triangles";
    default:
      return "Date added";
  }
}
}  // namespace

void App::beginDragAssets(int64_t id) {
  if (!ImGui::BeginDragDropSource(ImGuiDragDropFlags_SourceAllowNullID)) return;
  // A selected tile carries the whole selection; another one only itself.
  std::vector<int64_t> ids = isSelected(id) ? selectedIds() : std::vector<int64_t>{id};
  ImGui::SetDragDropPayload("CC_ASSETS", ids.data(), ids.size() * sizeof(int64_t));
  const Asset* a = lib_.find(id);
  if (ids.size() == 1 && a) {
    ImGui::Text("%s", a->name.c_str());
  } else {
    ImGui::Text("%zu models", ids.size());
  }
  ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(col::text3));
  ImGui::TextUnformatted("Drop on a collection, or drag out of the window");
  ImGui::TextUnformatted("into Blender, Unreal, Unity, Explorer");
  ImGui::PopStyleColor();
  ImGui::EndDragDropSource();
}

void App::collectionMenuItems(const std::vector<int64_t>& ids) {
  for (const Collection& c : lib_.collections()) {
    const bool all = std::all_of(ids.begin(), ids.end(), [&](int64_t id) { return lib_.inCollection(c.id, id); });
    if (menuItem(c.name.c_str(), Icon::Collection, nullptr, all)) {
      if (all) lib_.removeFromCollection(c.id, ids);
      else lib_.addToCollection(c.id, ids);
    }
  }
  if (!lib_.collections().empty()) ImGui::Separator();
  if (menuItem("New Collection...", Icon::Plus)) {
    newCollectionAssets_ = ids;
    newCollectionOpen_ = true;
  }
}

// --- sets ---

void App::setMenuItems(const std::vector<int64_t>& ids) {
  if (menuItem("New Set from Selection...", Icon::Plus, "Ctrl+G")) newSetFrom(ids);
  if (!lib_.sets().empty()) ImGui::Separator();
  for (const ModelSet& s : lib_.sets()) {
    const bool all = std::all_of(ids.begin(), ids.end(), [&](int64_t id) { return lib_.inSet(s.id, id); });
    if (menuItem(s.name.c_str(), Icon::Layers, nullptr, all)) {
      if (all) lib_.removeFromSet(s.id, ids);
      else lib_.addToSet(s.id, ids);
    }
  }
}

void App::newSetFrom(const std::vector<int64_t>& ids) {
  if (ids.empty()) return;
  newSetAssets_ = ids;
  newSetCollection_ = source_.kind == SourceKind::Collection ? source_.id : 0;
  newSetIntoCollection_ = true;
  newSetOpen_ = true;
}

void App::newSetIn(int64_t collectionId) {
  newSetAssets_ = selectedIds();
  newSetCollection_ = collectionId;
  // (models picked while this collection is shown may move into the set)
  newSetIntoCollection_ = source_.kind == SourceKind::Collection && source_.id == collectionId;
  newSetOpen_ = true;
}

void App::openSet(int64_t setId, int64_t fromCollection) {
  source_ = Source{SourceKind::Set, setId, ""};
  setParent_ = fromCollection;
  clearSelection();
}

void App::setContextMenu(int64_t setId, int64_t inCollection) {
  const ModelSet* s = lib_.findSet(setId);
  if (!s) return;
  if (inCollection < 0) inCollection = source_.kind == SourceKind::Collection ? source_.id : 0;
  if (menuItem("Open", Icon::Layers)) openSet(setId, inCollection);
  if (menuItem("Rename...", Icon::Pencil)) renameSet_ = setId;
  // A set always lives in a collection: its last one can't be unticked.
  const bool lastHome = lib_.collectionCountOfSet(setId) <= 1;
  if (beginMenu("Collections", Icon::Collection)) {
    for (const Collection& c : lib_.collections()) {
      const bool in = lib_.setInCollection(c.id, setId);
      if (menuItem(c.name.c_str(), Icon::Collection, nullptr, in, !(in && lastHome))) {
        if (in) lib_.removeSetFromCollection(c.id, setId);
        else lib_.addSetToCollection(c.id, setId);
      }
      if (in && lastHome && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        tooltip("A set always lives in a collection: put it in another one first");
      }
    }
    ImGui::EndMenu();
  }
  if (inCollection > 0 && lib_.setInCollection(inCollection, setId)) {
    if (menuItem("Remove from This Collection", Icon::Minus, nullptr, false, !lastHome)) {
      lib_.removeSetFromCollection(inCollection, setId);
    }
    if (lastHome && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
      tooltip("A set always lives in a collection: put it in another one first, or delete the set");
    }
  }
  ImGui::Separator();
  if (menuItem("Delete Set", Icon::Trash)) pendingDeleteSet_ = setId;
  if (ImGui::IsItemHovered()) tooltip("Only the set; its models stay in the library");
}

// A collection's sets, as cards the size of the model tiles: a 2x2 of their
// first models' pictures, a sheet peeking out behind (a pile, not one model).
// A click opens the set; dragging one onto a collection in the sidebar puts
// it there too.
void App::drawSetCards(const std::vector<int64_t>& setIds) {
  const float avail = ImGui::GetContentRegionAvail().x;
  const float gap = px(6);
  const int cols = std::max(1, static_cast<int>((avail + gap) / (px(tileSize_) + gap)));
  const float tileW = std::floor((avail - gap * (cols - 1)) / cols);
  const float pad = px(4), textPad = px(9), headerH = px(46), cardR = px(3);
  const float tileH = headerH + (tileW - pad * 2) + pad;
  const ImVec2 origin(ImGui::GetCursorScreenPos().x, ImGui::GetCursorScreenPos().y + px(4));
  ImDrawList* dl = ImGui::GetWindowDrawList();
  int i = 0;
  for (int64_t sid : setIds) {
    const ModelSet* s = lib_.findSet(sid);
    if (!s) continue;
    const ImVec2 p(origin.x + (i % cols) * (tileW + gap), origin.y + (i / cols) * (tileH + gap + px(4)));
    const ImVec2 e(p.x + tileW, p.y + tileH);
    ++i;
    ImGui::PushID(static_cast<int>(sid));
    ImGui::SetCursorScreenPos(p);
    // A click picks it (the view shows the whole set); a double click opens it.
    if (ImGui::InvisibleButton("##setCard", ImVec2(tileW, tileH))) {
      clearSelection();
      focusedSet_ = sid;
    }
    const bool hov = ImGui::IsItemHovered();
    if (hov && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
      openSet(sid, source_.kind == SourceKind::Collection ? source_.id : 0);
    }
    const bool picked = focusedSet_ == sid && selection_.empty();
    if (ImGui::BeginDragDropSource()) {
      ImGui::SetDragDropPayload("CC_SET", &sid, sizeof sid);
      ImGui::Text("Set: %s", s->name.c_str());
      ImGui::EndDragDropSource();
    }
    if (ImGui::BeginPopupContextItem("##setMenu")) {
      setContextMenu(sid);
      ImGui::EndPopup();
    }
    // The sheet behind, then the card.
    dl->AddRectFilled(ImVec2(p.x + px(10), p.y - px(4)), ImVec2(e.x - px(10), p.y + px(8)), col::bg4, cardR);
    dl->AddRectFilled(p, e, picked ? IM_COL32(38, 38, 38, 255) : hov ? IM_COL32(35, 35, 35, 255) : col::bg2, cardR);
    if (picked) dl->AddRect(p, e, col::accent, cardR, px(1.5f));
    else if (hov) dl->AddRect(p, e, col::bg4, cardR);
    const std::vector<int64_t> members = lib_.setMembers(sid);
    // Name and count.
    drawIcon(dl, Icon::Layers, ImVec2(p.x + textPad + px(6), p.y + px(13)), px(12), col::text2);
    textClipped(dl, fonts.sans, px(13), ImVec2(p.x + textPad + px(18), p.y + px(6)), hov ? col::text : IM_COL32(215, 215, 215, 255),
                s->name.c_str(), tileW - textPad * 2 - px(18));
    const std::string meta = std::to_string(members.size()) + (members.size() == 1 ? " model" : " models");
    dl->AddText(fonts.mono, px(13), ImVec2(p.x + textPad, p.y + px(26)), col::text3, meta.c_str());
    // The pictures: up to four.
    const ImVec2 t0(p.x + pad, p.y + headerH), t1(e.x - pad, p.y + headerH + (tileW - pad * 2));
    dl->AddRectFilled(t0, t1, IM_COL32(19, 19, 19, 255), px(2));
    std::vector<GLuint> pics;
    for (int64_t id : members) {
      const Asset* a = lib_.find(id);
      if (!a || a->needsAnalysis() || !a->error.empty()) continue;
      if (const GLuint t = thumbs_->get(id)) pics.push_back(t);
      if (pics.size() == 4) break;
    }
    if (pics.empty()) {
      drawIcon(dl, Icon::Layers, ImVec2((t0.x + t1.x) * 0.5f, (t0.y + t1.y) * 0.5f), px(26), col::text3);
    } else if (pics.size() == 1) {
      dl->AddImage(static_cast<ImTextureID>(pics[0]), t0, t1);
    } else {
      // Two or more: a 2x2 grid (two: one row, in the middle; three: the
      // last one centered under the first two).
      const float cell = (t1.x - t0.x - px(2)) * 0.5f;
      const int rowsUsed = pics.size() > 2 ? 2 : 1;
      const float y0 = t0.y + ((t1.y - t0.y) - (rowsUsed * cell + (rowsUsed - 1) * px(2))) * 0.5f;
      for (size_t k = 0; k < pics.size(); ++k) {
        float x = t0.x + (k % 2) * (cell + px(2));
        if (pics.size() == 3 && k == 2) x = t0.x + (t1.x - t0.x - cell) * 0.5f;
        const ImVec2 c0(x, y0 + (k / 2) * (cell + px(2)));
        dl->AddImage(static_cast<ImTextureID>(pics[k]), c0, ImVec2(c0.x + cell, c0.y + cell));
      }
    }
    // A "SET" badge, like the format badge of a model.
    {
      const float fs = px(11);
      const ImVec2 bs = fonts.mono->CalcTextSizeA(fs, FLT_MAX, 0, "SET");
      const ImVec2 b0(t0.x + px(6), t0.y + px(6));
      dl->AddRectFilled(b0, ImVec2(b0.x + bs.x + px(10), b0.y + bs.y + px(6)), IM_COL32(230, 230, 230, 230), px(4));
      dl->AddText(fonts.mono, fs, ImVec2(b0.x + px(5), b0.y + px(3)), IM_COL32(10, 10, 10, 255), "SET");
    }
    if (hov && ImGui::GetCurrentContext()->HoveredIdTimer > 0.6f) tooltip((s->name + "  -  double-click to open").c_str());
    ImGui::PopID();
  }
  const int rows = (i + cols - 1) / cols;
  ImGui::SetCursorScreenPos(ImVec2(origin.x, origin.y + rows * (tileH + gap + px(4))));
  ImGui::Dummy(ImVec2(1, px(2)));
}

// The same sets in the list view: rows the height of the model rows, over
// the table (a click picks one, a double click opens it).
void App::drawSetRows(const std::vector<int64_t>& setIds) {
  const float rowH = px(listRowSize_) - px(8);  // (the table's rows: their height less the cell padding)
  const float w = ImGui::GetContentRegionAvail().x;
  ImDrawList* dl = ImGui::GetWindowDrawList();
  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, px(4)));
  for (int64_t sid : setIds) {
    const ModelSet* s = lib_.findSet(sid);
    if (!s) continue;
    ImGui::PushID(static_cast<int>(sid));
    const ImVec2 p = ImGui::GetCursorScreenPos();
    if (ImGui::InvisibleButton("##setRow", ImVec2(w, rowH))) {
      clearSelection();
      focusedSet_ = sid;
    }
    const bool hov = ImGui::IsItemHovered();
    if (hov && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
      openSet(sid, source_.kind == SourceKind::Collection ? source_.id : 0);
    }
    const bool picked = focusedSet_ == sid && selection_.empty();
    if (ImGui::BeginDragDropSource()) {
      ImGui::SetDragDropPayload("CC_SET", &sid, sizeof sid);
      ImGui::Text("Set: %s", s->name.c_str());
      ImGui::EndDragDropSource();
    }
    if (ImGui::BeginPopupContextItem("##setMenu")) {
      setContextMenu(sid);
      ImGui::EndPopup();
    }
    const ImVec2 e(p.x + w, p.y + rowH);
    dl->AddRectFilled(p, e, picked ? IM_COL32(38, 38, 38, 255) : hov ? IM_COL32(35, 35, 35, 255) : col::bg2, px(4));
    if (picked) dl->AddRect(p, e, col::accent, px(4), px(1.5f));  // (as the cards do)
    // Its first model's picture (or the set icon), the name, how many, "SET".
    const std::vector<int64_t> members = lib_.setMembers(sid);
    const float th = rowH - px(6);
    const ImVec2 t0(p.x + px(8), p.y + px(3));
    dl->AddRectFilled(t0, ImVec2(t0.x + th, t0.y + th), IM_COL32(19, 19, 19, 255), px(4));
    GLuint tex = 0;
    for (int64_t id : members) {
      const Asset* a = lib_.find(id);
      if (a && !a->needsAnalysis() && a->error.empty() && (tex = thumbs_->get(id))) break;
    }
    if (tex) {
      dl->AddImageRounded(static_cast<ImTextureID>(tex), t0, ImVec2(t0.x + th, t0.y + th), ImVec2(0, 0), ImVec2(1, 1),
                          IM_COL32_WHITE, px(4));
    } else {
      drawIcon(dl, Icon::Layers, ImVec2(t0.x + th * 0.5f, t0.y + th * 0.5f), std::max(px(12), th * 0.35f), col::text3);
    }
    const float cy = p.y + rowH * 0.5f;
    float x = t0.x + th + px(10);
    {
      const float fs = px(11);
      const ImVec2 bs = fonts.mono->CalcTextSizeA(fs, FLT_MAX, 0, "SET");
      const ImVec2 b0(x, cy - (bs.y + px(6)) * 0.5f);
      dl->AddRectFilled(b0, ImVec2(b0.x + bs.x + px(10), b0.y + bs.y + px(6)), IM_COL32(230, 230, 230, 230), px(4));
      dl->AddText(fonts.mono, fs, ImVec2(b0.x + px(5), b0.y + px(3)), IM_COL32(10, 10, 10, 255), "SET");
      x += bs.x + px(18);
    }
    const std::string meta = std::to_string(members.size()) + (members.size() == 1 ? " model" : " models");
    const float metaW = fonts.mono->CalcTextSizeA(monoSize(), FLT_MAX, 0, meta.c_str()).x;
    textClipped(dl, fonts.sans, textSize(), ImVec2(x, cy - textSize() * 0.5f), hov ? col::text : IM_COL32(215, 215, 215, 255),
                s->name.c_str(), e.x - x - metaW - px(24));
    dl->AddText(fonts.mono, monoSize(), ImVec2(e.x - metaW - px(12), cy - monoSize() * 0.5f), col::text3, meta.c_str());
    if (hov && ImGui::GetCurrentContext()->HoveredIdTimer > 0.6f) tooltip((s->name + "  -  double-click to open").c_str());
    ImGui::PopID();
  }
  ImGui::PopStyleVar();
  ImGui::Dummy(ImVec2(1, px(4)));
}

void App::assetContextMenu(int64_t clickedId) {
  if (!ImGui::BeginPopupContextItem("##assetMenu")) return;
  if (ImGui::IsWindowAppearing() && !isSelected(clickedId)) selectOnly(clickedId);
  const std::vector<int64_t> ids = isSelected(clickedId) ? selectedIds() : std::vector<int64_t>{clickedId};
  const Asset* a = lib_.find(clickedId);
  if (a) {
    if (menuItem("Open", Icon::External, "Enter")) openWithDefaultApp(a->path);
    if (menuItem("Show in Explorer", Icon::Reveal)) revealInExplorer(a->path);
    if (menuItem(ids.size() > 1 ? "Copy Paths" : "Copy Path", Icon::Copy, "Ctrl+C")) {
      std::string text;
      for (int64_t id : ids) {
        if (const Asset* b = lib_.find(id)) text += (text.empty() ? "" : "\r\n") + b->path;
      }
      ImGui::SetClipboardText(text.c_str());
    }
    ImGui::Separator();
  }
  if (beginMenu("Add to Collection", Icon::Collection)) {
    collectionMenuItems(ids);
    ImGui::EndMenu();
  }
  if (source_.kind == SourceKind::Collection && menuItem("Remove from This Collection", Icon::Minus)) {
    lib_.removeFromCollection(source_.id, ids);
  }
  if (beginMenu("Add to Set", Icon::Layers)) {
    setMenuItems(ids);
    ImGui::EndMenu();
  }
  if (source_.kind == SourceKind::Set && menuItem("Remove from This Set", Icon::Minus)) {
    lib_.removeFromSet(source_.id, ids);
  }
  if (a && !a->error.empty() && menuItem("Try Again", Icon::Refresh)) {
    lib_.setAnalysisError(a->id, "", 0);
  }
  ImGui::Separator();
  if (menuItem("Remove from Library", Icon::Close, "Del")) removeFromLibrary(ids);
  if (menuItem("Delete File...", Icon::Trash, "Shift+Del")) confirmDelete_ = ids;
  ImGui::EndPopup();
}

void App::drawBrowser(ImVec2 pos, ImVec2 size) {
  beginPanel("##browser", pos, size, col::bg0);
  const float barH = px(52);
  ImGui::SetCursorScreenPos(pos);
  ImGui::BeginChild("##toolbar", ImVec2(size.x, barH), 0, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
  drawBrowserToolbar(size.x);
  ImGui::EndChild();
  ImGui::GetWindowDrawList()->AddLine(ImVec2(pos.x, pos.y + barH - 1), ImVec2(pos.x + size.x, pos.y + barH - 1),
                                      col::line);

  ImGui::SetCursorScreenPos(ImVec2(pos.x, pos.y + barH));
  const float contentPad = viewMode_ == ViewMode::Grid && !visible_.empty() ? px(8) : px(16);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(contentPad, contentPad));
  ImGui::BeginChild("##content", ImVec2(size.x, size.y - barH), ImGuiChildFlags_AlwaysUseWindowPadding);
  ImGui::PopStyleVar();
  static std::string lastSource;
  const std::string srcSig = std::to_string(static_cast<int>(source_.kind)) + "|" + std::to_string(source_.id) + "|" + source_.sub;
  if (srcSig != lastSource) {
    lastSource = srcSig;
    ImGui::SetScrollY(0.0f);
    focusedSet_ = 0;  // (a set card picked belongs to the view it was picked in)
  }
  // A collection's sets come first, each as one card (the search filters
  // them by name too).
  std::vector<int64_t> sets;
  if (source_.kind == SourceKind::Collection) {
    for (int64_t sid : lib_.setsInCollection(source_.id)) {
      const ModelSet* s = lib_.findSet(sid);
      if (s && (!search_[0] || containsNoCase(s->name, search_))) sets.push_back(sid);
    }
  }
  if (!sets.empty()) {
    if (viewMode_ == ViewMode::List) drawSetRows(sets);
    else drawSetCards(sets);
  }
  // A set whose models left the library: it kept their files, they can come back.
  if (source_.kind == SourceKind::Set) {
    const std::vector<Library::SetItem> gone = lib_.setItemsGone(source_.id);
    if (!gone.empty()) {
      const std::string text = std::to_string(gone.size()) + (gone.size() == 1 ? " model" : " models") +
                               " of this set aren't in the library";
      ImGui::AlignTextToFramePadding();
      ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(col::text2));
      ImGui::TextUnformatted(text.c_str());
      ImGui::PopStyleColor();
      if (ImGui::IsItemHovered()) {
        std::string list;
        for (size_t i = 0; i < gone.size() && i < 15; ++i) list += gone[i].name + "   " + gone[i].path + "\n";
        if (gone.size() > 15) list += "... and " + std::to_string(gone.size() - 15) + " more";
        tooltip(list.c_str());
      }
      ImGui::SameLine(0, px(12));
      if (button("Restore", true, 0.0f, Icon::Refresh, true)) restoreSet(source_.id);
      if (ImGui::IsItemHovered()) tooltip("Brings them back into the library (and this set) from their files");
      ImGui::Dummy(ImVec2(0, px(8)));
    }
  }
  if (visible_.empty()) {
    if (sets.empty()) drawEmptyState(countAll_ == 0);
  } else if (viewMode_ == ViewMode::Grid) {
    drawGrid();
  } else {
    drawList();
  }
  ImGui::EndChild();
  endPanel();
}

void App::drawBrowserToolbar(float width) {
  ImDrawList* dl = ImGui::GetWindowDrawList();
  const ImVec2 p0 = ImGui::GetWindowPos();
  const float h = ImGui::GetWindowHeight();
  const float cy = p0.y + h * 0.5f;

  // Title: what's shown.
  std::string title = "All Models";
  switch (source_.kind) {
    case SourceKind::Recent:
      title = "Recently Added";
      break;
    case SourceKind::Missing:
      title = "Missing Files";
      break;
    case SourceKind::Folder: {
      const WatchedFolder* f = lib_.folder(source_.id);
      const std::string& p = source_.sub.empty() ? (f ? f->path : std::string()) : source_.sub;
      const size_t s = p.find_last_of('\\');
      title = s == std::string::npos ? p : p.substr(s + 1);
      break;
    }
    case SourceKind::Collection:
      for (const Collection& c : lib_.collections()) {
        if (c.id == source_.id) title = c.name;
      }
      break;
    case SourceKind::Set:
      if (const ModelSet* s = lib_.findSet(source_.id)) title = s->name;
      break;
    default:
      break;
  }

  // Right side first (it decides how much room the title gets).
  const float chipH = px(28);
  float rx = p0.x + width - px(12);
  auto place = [&](float w) {
    rx -= w;
    ImGui::SetCursorScreenPos(ImVec2(rx, cy - chipH * 0.5f));
    rx -= px(8);
  };
  // Fold / unfold the side panels: at the edges they belong to.
  ImGui::SetCursorScreenPos(ImVec2(p0.x + px(12), cy - chipH * 0.5f));
  if (iconButton("##sidebarToggle", Icon::PanelLeft, chipH, sidebarOpen_,
                 sidebarOpen_ ? "Hide the sidebar  (Ctrl+[)" : "Show the sidebar  (Ctrl+[)")) {
    sidebarOpen_ = !sidebarOpen_;
    uiStateDirtyAt_ = ImGui::GetTime();
  }
  place(chipH);
  // The preview at the right (split, as when its tab is dropped on Library),
  // or back in a tab of its own.
  if (iconButton("##inspectorToggle", Icon::PanelRight, chipH, previewDocked_,
                 previewDocked_ ? "Hide the preview  (Ctrl+])" : "Preview at the right  (Ctrl+])")) {
    togglePreviewSplit();
  }
  dl->AddLine(ImVec2(rx + px(2), cy - px(9)), ImVec2(rx + px(2), cy + px(9)), col::line);
  rx -= px(10);
  rx = drawAppActions(rx, cy);  // (empty now: Settings, Import and Rescan live elsewhere)
  const float titleX = p0.x + px(12) + chipH + px(10);
  // View: grid / list.
  place(chipH);
  if (iconButton("##list", Icon::List, chipH, viewMode_ == ViewMode::List, "List")) {
    viewMode_ = ViewMode::List;
    uiStateDirtyAt_ = ImGui::GetTime();
  }
  rx += px(6);
  place(chipH);
  if (iconButton("##grid", Icon::Grid, chipH, viewMode_ == ViewMode::Grid, "Tiles")) {
    viewMode_ = ViewMode::Grid;
    uiStateDirtyAt_ = ImGui::GetTime();
  }
  // Size: of the tiles, or of the list's rows (each view keeps its own).
  if (width > px(860)) {
    place(px(84));
    ImGui::SetNextItemWidth(px(84));
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(0, px(2)));
    ImGui::SetCursorScreenPos(ImVec2(rx + px(8), cy - px(7)));
    const bool grid = viewMode_ == ViewMode::Grid;
    if (grid ? ImGui::SliderFloat("##tile", &tileSize_, 110.0f, 300.0f, "")
             : ImGui::SliderFloat("##row", &listRowSize_, 28.0f, 120.0f, "")) {
      uiStateDirtyAt_ = ImGui::GetTime();
    }
    if (ImGui::IsItemHovered()) tooltip(grid ? "Tile size" : "Row size");
    ImGui::PopStyleVar();
  }
  // Sort.
  {
    const std::string label = std::string(sortName(sort_)) + (sortDesc_ ? "  \xE2\x86\x93" : "  \xE2\x86\x91");
    const float w = fonts.sans->CalcTextSizeA(smallSize(), FLT_MAX, 0, label.c_str()).x + px(16);
    place(w);
    if (chip((label + "##sort").c_str(), ImGui::IsPopupOpen("##sortMenu"), chipH)) ImGui::OpenPopup("##sortMenu");
    if (ImGui::IsItemHovered()) tooltip("Sort");
    ImGui::SetNextWindowPos(ImVec2(rx + px(8) + w, cy + chipH * 0.5f + px(4)), ImGuiCond_Always, ImVec2(1, 0));
    if (ImGui::BeginPopup("##sortMenu")) {
      for (SortBy s : {SortBy::Added, SortBy::Name, SortBy::Size, SortBy::Triangles}) {
        if (ImGui::MenuItem(sortName(s), nullptr, sort_ == s)) {
          if (sort_ != s) sortDesc_ = s != SortBy::Name;
          sort_ = s;
          uiStateDirtyAt_ = ImGui::GetTime();
        }
      }
      ImGui::Separator();
      if (ImGui::MenuItem("Ascending", nullptr, !sortDesc_)) sortDesc_ = false, uiStateDirtyAt_ = ImGui::GetTime();
      if (ImGui::MenuItem("Descending", nullptr, sortDesc_)) sortDesc_ = true, uiStateDirtyAt_ = ImGui::GetTime();
      ImGui::EndPopup();
    }
  }
  // Format.
  {
    const char* labels[] = {"All formats", "FBX", "OBJ", "glTF / GLB", "STL", "STEP", "3MF", "PLY", "COLLADA (DAE)", "3DS", "AMF", "OFF"};
    const char* keys[] = {"", "fbx", "obj", "gltf", "stl", "step", "3mf", "ply", "dae", "3ds", "amf", "off"};
    constexpr int kFormats = static_cast<int>(sizeof keys / sizeof keys[0]);
    const char* current = labels[0];
    for (int i = 0; i < kFormats; ++i) {
      if (format_ == keys[i]) current = labels[i];
    }
    const std::string label = std::string(current) + "     ";  // room for the chevron
    const float w = fonts.sans->CalcTextSizeA(smallSize(), FLT_MAX, 0, label.c_str()).x + px(16);
    place(w);
    if (chip((label + "##format").c_str(), ImGui::IsPopupOpen("##formatMenu") || !format_.empty(), chipH)) {
      ImGui::OpenPopup("##formatMenu");
    }
    drawIcon(dl, Icon::ChevronDown, ImVec2(ImGui::GetItemRectMax().x - px(13), cy), px(9), col::text3);
    if (ImGui::IsItemHovered()) tooltip("Format");
    ImGui::SetNextWindowPos(ImVec2(rx + px(8) + w, cy + chipH * 0.5f + px(4)), ImGuiCond_Always, ImVec2(1, 0));
    if (ImGui::BeginPopup("##formatMenu")) {
      for (int i = 0; i < kFormats; ++i) {
        if (i == 1) ImGui::Separator();
        if (ImGui::MenuItem(labels[i], nullptr, format_ == keys[i])) format_ = keys[i];
      }
      ImGui::EndPopup();
    }
  }
  // Search: right after the title and its count (placed below, once the
  // title's width is known); the title gets what's left of the room.
  const float searchW = std::clamp(
      rx - px(10) - (titleX + std::min(px(200), fonts.sans->CalcTextSizeA(px(15), FLT_MAX, 0, title.c_str()).x + px(70))),
      px(120), px(280));
  auto drawSearch = [&](const ImVec2 sp, const float w) {
    ImGui::SetCursorScreenPos(sp);
    const ImVec2 se(sp.x + w, sp.y + chipH);
    const bool focused = ImGui::GetID("##search") == ImGui::GetActiveID();
    dl->AddRectFilled(sp, se, col::bg2, px(6));
    dl->AddRect(sp, se, focused ? col::bg4 : col::line, px(6));
    drawIcon(dl, Icon::Search, ImVec2(sp.x + px(15), sp.y + chipH * 0.5f), px(12), col::text3);
    ImGui::SetCursorScreenPos(ImVec2(sp.x + px(28), sp.y + (chipH - ImGui::GetFrameHeight()) * 0.5f));
    ImGui::SetNextItemWidth(w - px(28) - (search_[0] ? px(26) : px(4)));
    ImGui::PushStyleColor(ImGuiCol_FrameBg, IM_COL32(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, IM_COL32(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_FrameBgActive, IM_COL32(0, 0, 0, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(px(2), ImGui::GetStyle().FramePadding.y));
    if (focusSearch_) {
      ImGui::SetKeyboardFocusHere();
      focusSearch_ = false;
    }
    ImGui::InputTextWithHint("##search", "Search  (Ctrl+F)", search_, sizeof search_);
    if (ImGui::IsItemActive() && ImGui::IsKeyPressed(ImGuiKey_Escape)) search_[0] = 0;
    ImGui::PopStyleVar();
    ImGui::PopStyleColor(3);
    if (search_[0]) {
      ImGui::SetCursorScreenPos(ImVec2(se.x - px(25), sp.y + (chipH - px(22)) * 0.5f));
      if (iconButton("##clearSearch", Icon::Close, px(22), false, "Clear")) search_[0] = 0;
    }
  };

  // Title and count. A set opened from a collection: "Collection / Set",
  // the collection's name a way back.
  const float ts = px(15);
  float tx = titleX;
  if (source_.kind == SourceKind::Set && setParent_) {
    std::string parent;
    for (const Collection& c : lib_.collections()) {
      if (c.id == setParent_) parent = c.name;
    }
    if (!parent.empty()) {
      const std::string prefix = parent + "  /  ";
      ImGui::SetCursorScreenPos(ImVec2(tx, cy - px(12)));
      const bool back = ImGui::InvisibleButton("##setBack", ImVec2(fonts.sans->CalcTextSizeA(ts, FLT_MAX, 0, parent.c_str()).x, px(24)));
      const bool hovBack = ImGui::IsItemHovered();
      if (hovBack) tooltip("Back to the collection  (Esc)");
      dl->AddText(fonts.sans, ts, ImVec2(tx, cy - ts * 0.55f), hovBack ? col::text : col::text3, prefix.c_str());
      tx += fonts.sans->CalcTextSizeA(ts, FLT_MAX, 0, prefix.c_str()).x;
      if (back) source_ = Source{SourceKind::Collection, setParent_, ""};
    }
  }
  const float searchGap = px(20);
  const float titleRoom = rx - tx - px(8) - searchW - searchGap;
  // (A collection counts its sets too, as one item each.)
  const size_t setCount = source_.kind == SourceKind::Collection ? lib_.setsInCollection(source_.id).size() : 0;
  const std::string count = formatCount(static_cast<int64_t>(visible_.size() + setCount));
  const float countW = fonts.mono->CalcTextSizeA(monoSize(), FLT_MAX, 0, count.c_str()).x;
  textClipped(dl, fonts.sans, ts, ImVec2(tx, cy - ts * 0.55f), col::text, title.c_str(),
              std::max(0.0f, titleRoom - countW - px(10)));
  const float tw = std::min(fonts.sans->CalcTextSizeA(ts, FLT_MAX, 0, title.c_str()).x, std::max(0.0f, titleRoom - countW - px(10)));
  float titleEnd = tx + tw;
  if (titleRoom > countW + px(30)) {
    dl->AddText(fonts.mono, monoSize(), ImVec2(tx + tw + px(10), cy - px(6)), col::text3, count.c_str());
    titleEnd += px(10) + countW;
  }
  drawSearch(ImVec2(std::min(titleEnd + searchGap, rx - searchW), cy - chipH * 0.5f), searchW);
}

void App::drawGrid() {
  const ImGuiStyle& st = ImGui::GetStyle();
  (void)st;
  const float avail = ImGui::GetContentRegionAvail().x;
  const float gap = px(6);
  const float want = px(tileSize_);
  const int cols = std::max(1, static_cast<int>((avail + gap) / (want + gap)));
  gridColumns_ = cols;
  const float tileW = std::floor((avail - gap * (cols - 1)) / cols);
  // Card: name and numbers on top, the picture (a square) below them.
  const float pad = px(4);          // card edge to picture
  const float textPad = px(9);      // card edge to the text
  const float headerH = px(46);     // the text block above the picture
  const float cardR = px(3);        // corner radius of the card
  const float picR = px(2);         // ... and of the picture
  const float tileH = headerH + (tileW - pad * 2) + pad;
  const int rows = (static_cast<int>(visible_.size()) + cols - 1) / cols;
  const ImVec2 origin = ImGui::GetCursorScreenPos();
  ImDrawList* dl = ImGui::GetWindowDrawList();

  if (scrollToFocus_) {
    scrollToFocus_ = false;
    auto it = std::find(visible_.begin(), visible_.end(), focused_);
    if (it != visible_.end()) {
      const int row = static_cast<int>(it - visible_.begin()) / cols;
      const float top = row * (tileH + gap);
      const float scroll = ImGui::GetScrollY(), viewH = ImGui::GetWindowHeight() - px(32);
      if (top < scroll) ImGui::SetScrollY(top);
      else if (top + tileH > scroll + viewH) ImGui::SetScrollY(top + tileH - viewH);
    }
  }

  ImGuiListClipper clipper;
  clipper.Begin(rows, tileH + gap);
  bool anyTileHovered = false;
  const double now = ImGui::GetTime();
  while (clipper.Step()) {
    for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) {
      for (int c = 0; c < cols; ++c) {
        const int index = row * cols + c;
        if (index >= static_cast<int>(visible_.size())) break;
        const int64_t id = visible_[index];
        const Asset* a = lib_.find(id);
        if (!a) continue;
        const ImVec2 p(origin.x + c * (tileW + gap), origin.y + row * (tileH + gap));
        ImGui::SetCursorScreenPos(p);
        ImGui::PushID(static_cast<int>(id));
        if (a->missing) ImGui::SetNextItemAllowOverlap();  // (its Find / Ignore buttons sit on it)
        ImGui::InvisibleButton("##tile", ImVec2(tileW, tileH));
        // (Over the tile or a button on it: the tile counts as hovered.)
        const bool hov = ImGui::IsItemHovered() ||
                         (a->missing && ImGui::IsMouseHoveringRect(p, ImVec2(p.x + tileW, p.y + tileH)) && ImGui::IsWindowHovered());
        anyTileHovered |= hov;
        if (ImGui::IsItemClicked(ImGuiMouseButton_Left)) clickSelect(id, index);
        if (hov && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) openWithDefaultApp(a->path);
        beginDragAssets(id);
        assetContextMenu(id);
        const bool sel = isSelected(id);
        const ImVec2 e(p.x + tileW, p.y + tileH);
        // Card.
        dl->AddRectFilled(p, e, sel ? IM_COL32(38, 38, 38, 255) : hov ? IM_COL32(35, 35, 35, 255) : col::bg2, cardR);
        if (sel) {
          dl->AddRect(p, e, id == focused_ ? col::accent : IM_COL32(170, 170, 170, 255), cardR, px(1.5f));
        } else if (hov) {
          dl->AddRect(p, e, col::bg4, cardR);
        }
        // Picture.
        const ImVec2 t0(p.x + pad, p.y + headerH), t1(p.x + tileW - pad, p.y + headerH + (tileW - pad * 2));
        dl->AddRectFilled(t0, t1, IM_COL32(19, 19, 19, 255), picR);
        const ImVec2 tc((t0.x + t1.x) * 0.5f, (t0.y + t1.y) * 0.5f);
        GLuint tex = 0;
        if (!a->needsAnalysis() && a->error.empty()) tex = thumbs_->get(id);
        if (tex) {
          dl->AddImageRounded(static_cast<ImTextureID>(tex), t0, t1, ImVec2(0, 0), ImVec2(1, 1), IM_COL32_WHITE, picR);
        } else if (!a->error.empty()) {
          drawIcon(dl, Icon::Warning, tc, px(22), col::text3);
          const char* msg = "Couldn't read";
          const ImVec2 ms = fonts.sans->CalcTextSizeA(px(13), FLT_MAX, 0, msg);
          dl->AddText(fonts.sans, px(13), ImVec2(tc.x - ms.x * 0.5f, tc.y + px(18)), col::text3, msg);
        } else {
          // Waiting for its thumbnail: a quiet pulse.
          const int alpha = a->needsAnalysis() ? 70 + static_cast<int>(50 * std::sin(now * 3.0 + index * 0.4)) : 90;
          drawIcon(dl, Icon::Box, tc, px(26), IM_COL32(200, 200, 200, alpha));
        }
        // Format badge.
        {
          const std::string fmt = upper(a->ext);
          const float fs = px(11);
          const ImVec2 bs = fonts.mono->CalcTextSizeA(fs, FLT_MAX, 0, fmt.c_str());
          const ImVec2 b0(t0.x + px(6), t0.y + px(6));
          dl->AddRectFilled(b0, ImVec2(b0.x + bs.x + px(10), b0.y + bs.y + px(6)), IM_COL32(10, 10, 10, 200), px(4));
          dl->AddText(fonts.mono, fs, ImVec2(b0.x + px(5), b0.y + px(3)), col::text2, fmt.c_str());
        }
        if (a->missing) {
          const char* m = "MISSING";
          const float fs = px(11);
          const ImVec2 bs = fonts.mono->CalcTextSizeA(fs, FLT_MAX, 0, m);
          const ImVec2 b0(t1.x - bs.x - px(16), t0.y + px(6));
          dl->AddRectFilled(b0, ImVec2(t1.x - px(6), b0.y + bs.y + px(6)), IM_COL32(230, 230, 230, 230), px(4));
          dl->AddText(fonts.mono, fs, ImVec2(b0.x + px(5), b0.y + px(3)), IM_COL32(10, 10, 10, 255), m);
          // Find it again / leave it out of the library.
          const float bgap = px(6);
          const float bw = std::floor((t1.x - t0.x - px(12) - bgap) * 0.5f);
          const ImVec2 bp(t0.x + px(6), t1.y - px(6) - px(30));
          const bool busy = finding_.count(id) != 0;
          ImGui::SetCursorScreenPos(bp);
          if (button(busy ? "Looking...##find" : "Find##find", true, bw, Icon::Search, true) && !busy) pendingFind_ = id;
          if (ImGui::IsItemHovered()) tooltip("Find the file again: in the library, in its folder, or pick it");
          ImGui::SetCursorScreenPos(ImVec2(bp.x + bw + bgap, bp.y));
          if (button("Ignore##ignore", false, bw, Icon::Close, true)) pendingIgnore_ = id;
          if (ImGui::IsItemHovered()) tooltip("Remove from the library (nothing is deleted)");
        }
        // Name and numbers.
        const float nameY = p.y + px(6);
        textClipped(dl, fonts.sans, px(13), ImVec2(p.x + textPad, nameY), sel || hov ? col::text : IM_COL32(215, 215, 215, 255),
                    a->name.c_str(), tileW - textPad * 2);
        std::string meta = a->triangles >= 0 ? shortCount(a->triangles) + " tris" : std::string("...");
        const std::string sizeText = formatBytes(a->size);
        const float ms = px(13);
        dl->AddText(fonts.mono, ms, ImVec2(p.x + textPad, nameY + px(20)), col::text3, meta.c_str());
        const float sw = fonts.mono->CalcTextSizeA(ms, FLT_MAX, 0, sizeText.c_str()).x;
        const float mw = fonts.mono->CalcTextSizeA(ms, FLT_MAX, 0, meta.c_str()).x;
        if (mw + sw + px(16) < tileW - textPad * 2) {
          dl->AddText(fonts.mono, ms, ImVec2(e.x - textPad - sw, nameY + px(20)), col::text3, sizeText.c_str());
        }
        if (hov && !ImGui::IsMouseDragging(ImGuiMouseButton_Left) && ImGui::GetCurrentContext()->HoveredIdTimer > 0.6f) {
          tooltip((a->name + "." + a->ext + "\n" + a->path).c_str());
        }
        ImGui::PopID();
      }
    }
  }
  clipper.End();
  ImGui::SetCursorScreenPos(ImVec2(origin.x, origin.y + rows * (tileH + gap)));
  ImGui::Dummy(ImVec2(1, px(8)));
  // A click on the empty space clears the selection.
  if (!anyTileHovered && ImGui::IsWindowHovered() && ImGui::IsMouseClicked(ImGuiMouseButton_Left) &&
      !ImGui::GetIO().KeyCtrl && !ImGui::GetIO().KeyShift) {
    clearSelection();
  }
}

void App::drawList() {
  const ImGuiTableFlags flags = ImGuiTableFlags_Resizable | ImGuiTableFlags_Sortable | ImGuiTableFlags_ScrollY |
                                ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingStretchProp;
  ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(px(8), px(4)));
  if (!ImGui::BeginTable("##list", 6, flags)) {
    ImGui::PopStyleVar();
    return;
  }
  const ImGuiTableColumnFlags none = ImGuiTableColumnFlags_NoSort;
  ImGui::TableSetupScrollFreeze(0, 1);
  ImGui::TableSetupColumn("NAME", ImGuiTableColumnFlags_WidthStretch | (sort_ == SortBy::Name ? ImGuiTableColumnFlags_DefaultSort : 0), 3.0f, 1);
  ImGui::TableSetupColumn("FORMAT", none, 0.7f, 0);
  ImGui::TableSetupColumn("TRIANGLES", sort_ == SortBy::Triangles ? ImGuiTableColumnFlags_DefaultSort : 0, 1.0f, 3);
  ImGui::TableSetupColumn("SIZE", sort_ == SortBy::Size ? ImGuiTableColumnFlags_DefaultSort : 0, 0.9f, 2);
  ImGui::TableSetupColumn("ADDED", sort_ == SortBy::Added ? ImGuiTableColumnFlags_DefaultSort : 0, 1.3f, 0);
  ImGui::TableSetupColumn("LOCATION", none, 2.4f, 0);
  // Header: small grey capitals.
  ImGui::TableNextRow(ImGuiTableRowFlags_Headers);
  for (int c = 0; c < 6; ++c) {
    ImGui::TableSetColumnIndex(c);
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(col::text3));
    ImGui::PushFont(nullptr, px(13));
    ImGui::TableHeader(ImGui::TableGetColumnName(c));
    ImGui::PopFont();
    ImGui::PopStyleColor();
  }
  if (ImGuiTableSortSpecs* specs = ImGui::TableGetSortSpecs()) {
    if (specs->SpecsDirty && specs->SpecsCount > 0) {
      const ImGuiTableColumnSortSpecs& s = specs->Specs[0];
      switch (s.ColumnIndex) {
        case 0:
          sort_ = SortBy::Name;
          break;
        case 2:
          sort_ = SortBy::Triangles;
          break;
        case 3:
          sort_ = SortBy::Size;
          break;
        case 4:
          sort_ = SortBy::Added;
          break;
        default:
          break;
      }
      sortDesc_ = s.SortDirection == ImGuiSortDirection_Descending;
      uiStateDirtyAt_ = ImGui::GetTime();
      specs->SpecsDirty = false;
    }
  }

  const float rowH = px(listRowSize_);
  if (scrollToFocus_) {
    scrollToFocus_ = false;
    auto it = std::find(visible_.begin(), visible_.end(), focused_);
    if (it != visible_.end()) {
      const float top = static_cast<float>(it - visible_.begin()) * rowH;
      const float scroll = ImGui::GetScrollY(), viewH = ImGui::GetWindowHeight() - rowH * 2;
      if (top < scroll) ImGui::SetScrollY(top);
      else if (top + rowH > scroll + viewH) ImGui::SetScrollY(top + rowH - viewH);
    }
  }
  ImGuiListClipper clipper;
  clipper.Begin(static_cast<int>(visible_.size()), rowH);
  while (clipper.Step()) {
    for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
      const int64_t id = visible_[i];
      const Asset* a = lib_.find(id);
      if (!a) continue;
      ImGui::TableNextRow(0, rowH);
      ImGui::TableSetColumnIndex(0);
      ImGui::PushID(static_cast<int>(id));
      const bool sel = isSelected(id);
      const ImVec2 rp = ImGui::GetCursorScreenPos();
      ImGui::PushStyleColor(ImGuiCol_Header, IM_COL32(37, 37, 37, 255));
      ImGui::PushStyleColor(ImGuiCol_HeaderHovered, IM_COL32(30, 30, 30, 255));
      if (ImGui::Selectable("##row", sel, ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowOverlap,
                            ImVec2(0, rowH - px(8)))) {
        clickSelect(id, i);
      }
      ImGui::PopStyleColor(2);
      if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) openWithDefaultApp(a->path);
      beginDragAssets(id);
      assetContextMenu(id);
      ImDrawList* dl = ImGui::GetWindowDrawList();
      // Small picture, then the name.
      const float th = rowH - px(10);
      const ImVec2 t0(rp.x, rp.y + (rowH - px(8) - th) * 0.5f);
      dl->AddRectFilled(t0, ImVec2(t0.x + th, t0.y + th), IM_COL32(19, 19, 19, 255), px(4));
      GLuint tex = (!a->needsAnalysis() && a->error.empty()) ? thumbs_->get(id) : 0;
      if (tex) {
        dl->AddImageRounded(static_cast<ImTextureID>(tex), t0, ImVec2(t0.x + th, t0.y + th), ImVec2(0, 0), ImVec2(1, 1),
                            IM_COL32_WHITE, px(4));
      } else {
        drawIcon(dl, a->error.empty() ? Icon::Box : Icon::Warning, ImVec2(t0.x + th * 0.5f, t0.y + th * 0.5f),
                 std::max(px(12), th * 0.35f), col::text3);
      }
      const float nameX = t0.x + th + px(10);
      const float colW = ImGui::GetContentRegionAvail().x;
      textClipped(dl, fonts.sans, textSize(), ImVec2(nameX, rp.y + (rowH - px(8) - textSize()) * 0.5f),
                  a->missing ? col::text3 : col::text, a->name.c_str(), colW - (nameX - rp.x));
      auto monoCell = [&](int column, const std::string& text, ImU32 color = col::text2) {
        ImGui::TableSetColumnIndex(column);
        const ImVec2 cp = ImGui::GetCursorScreenPos();
        textClipped(dl, fonts.mono, monoSize(), ImVec2(cp.x, rp.y + (rowH - px(8) - monoSize()) * 0.5f), color,
                    text.c_str(), ImGui::GetContentRegionAvail().x);
      };
      monoCell(1, upper(a->ext));
      monoCell(2, a->triangles >= 0 ? formatCount(a->triangles) : (a->error.empty() ? "..." : "error"));
      monoCell(3, formatBytes(a->size));
      monoCell(4, formatDate(a->added), col::text3);
      const size_t slash = a->path.find_last_of('\\');
      monoCell(5, a->missing ? "missing: " + a->path : (slash == std::string::npos ? a->path : a->path.substr(0, slash)),
               col::text3);
      ImGui::PopID();
    }
  }
  ImGui::EndTable();
  ImGui::PopStyleVar();
}

void App::drawEmptyState(bool libraryEmpty) {
  const ImVec2 avail = ImGui::GetContentRegionAvail();
  const ImVec2 p0 = ImGui::GetCursorScreenPos();
  ImDrawList* dl = ImGui::GetWindowDrawList();
  if (libraryUnavailable_) {
    // The library file couldn't be opened: what happened, and Retry.
    const ImVec2 c(p0.x + avail.x * 0.5f, p0.y + avail.y * 0.4f);
    drawIcon(dl, Icon::Warning, ImVec2(c.x, c.y - px(34)), px(30), col::warn);
    const char* title = "The library couldn't be opened";
    const ImVec2 ts = fonts.sans->CalcTextSizeA(px(17), FLT_MAX, 0, title);
    dl->AddText(fonts.sans, px(17), ImVec2(c.x - ts.x * 0.5f, c.y), col::text, title);
    // The reason: lines of its own, centered, wrapped to the panel.
    float y = c.y + px(32);
    const float wrap = std::min(avail.x - px(48), px(560));
    const char* s = libraryError_.c_str();
    while (*s) {
      const char* nl = std::strchr(s, '\n');
      const std::string para = nl ? std::string(s, nl) : std::string(s);
      s = nl ? nl + 1 : s + para.size();
      if (para.empty()) continue;
      const char* p = para.c_str();
      const char* end = p + para.size();
      while (p < end) {
        const char* lineEnd = fonts.sans->CalcWordWrapPosition(textSize(), p, end, wrap);
        if (lineEnd == p) lineEnd = end;
        const std::string line(p, lineEnd);
        const ImVec2 ls = fonts.sans->CalcTextSizeA(textSize(), FLT_MAX, 0, line.c_str());
        dl->AddText(fonts.sans, textSize(), ImVec2(c.x - ls.x * 0.5f, y), col::text2, line.c_str());
        y += px(22);
        p = lineEnd;
        while (p < end && *p == ' ') ++p;
      }
    }
    const float bw = px(132);
    ImGui::SetCursorScreenPos(ImVec2(c.x - bw * 0.5f, y + px(16)));
    if (button("Retry", true, bw, Icon::Refresh, true)) retryLibrary();
    return;
  }
  if (libraryEmpty) {
    // A big drop area: the first thing to do is bring models in.
    const ImVec2 b0(p0.x, p0.y), b1(p0.x + avail.x, p0.y + avail.y - px(4));
    const float dash = px(8);
    for (float x = b0.x + px(10); x < b1.x - px(10); x += dash * 2) {
      dl->AddLine(ImVec2(x, b0.y), ImVec2(std::min(x + dash, b1.x - px(10)), b0.y), col::bg4);
      dl->AddLine(ImVec2(x, b1.y), ImVec2(std::min(x + dash, b1.x - px(10)), b1.y), col::bg4);
    }
    for (float y = b0.y + px(10); y < b1.y - px(10); y += dash * 2) {
      dl->AddLine(ImVec2(b0.x, y), ImVec2(b0.x, std::min(y + dash, b1.y - px(10))), col::bg4);
      dl->AddLine(ImVec2(b1.x, y), ImVec2(b1.x, std::min(y + dash, b1.y - px(10))), col::bg4);
    }
    const ImVec2 c((b0.x + b1.x) * 0.5f, (b0.y + b1.y) * 0.5f - px(40));
    dl->AddRectFilled(ImVec2(c.x - px(30), c.y - px(30)), ImVec2(c.x + px(30), c.y + px(30)), col::bg2, px(12));
    dl->AddRect(ImVec2(c.x - px(30), c.y - px(30)), ImVec2(c.x + px(30), c.y + px(30)), col::line, px(12));
    drawIcon(dl, Icon::Box, c, px(28), col::text2);
    auto centered = [&](ImFont* f, float size, float y, ImU32 color, const char* text) {
      const ImVec2 ts = f->CalcTextSizeA(size, FLT_MAX, 0, text);
      dl->AddText(f, size, ImVec2(c.x - ts.x * 0.5f, y), color, text);
    };
    centered(fonts.sans, px(17), c.y + px(48), col::text, "Your library is empty");
    centered(fonts.sans, textSize(), c.y + px(76), col::text2, "Drop 3D files or whole folders anywhere in this window");
    const float bw = px(132);
    ImGui::SetCursorScreenPos(ImVec2(c.x - bw - px(5), c.y + px(110)));
    if (button("Add Folder", true, bw, Icon::FolderPlus, true)) {
      const std::string dir = pickFolderDialog(window_, "Add Folder");
      if (!dir.empty()) importPaths({dir});
    }
    ImGui::SetCursorScreenPos(ImVec2(c.x + px(5), c.y + px(110)));
    if (button("Add Files", false, bw, Icon::Import, true)) {
      std::vector<std::string> files = openModelFilesDialog(window_);
      if (!files.empty()) importPaths(files);
    }
    centered(fonts.mono, px(13), c.y + px(156), col::text3, "FBX  OBJ  GLTF  GLB  STL");
    return;
  }
  const ImVec2 c(p0.x + avail.x * 0.5f, p0.y + avail.y * 0.4f);
  const char* title = "Nothing here";
  const char* line = "";
  if (search_[0] || !format_.empty()) {
    title = "No models match";
    line = "Try another search or format";
  } else if (source_.kind == SourceKind::Collection) {
    title = "This collection is empty";
    line = "Drag models onto it in the sidebar, or drop files here while it's open";
  } else if (source_.kind == SourceKind::Recent) {
    line = "Nothing was added in the last 7 days";
  } else if (source_.kind == SourceKind::Set) {
    title = "This set is empty";
    line = "Select models, then right-click > Add to Set, or drag them onto it in the sidebar";
  }
  drawIcon(dl, Icon::Search, ImVec2(c.x, c.y - px(30)), px(24), col::text3);
  const ImVec2 ts = fonts.sans->CalcTextSizeA(px(15), FLT_MAX, 0, title);
  dl->AddText(fonts.sans, px(15), ImVec2(c.x - ts.x * 0.5f, c.y), col::text, title);
  const ImVec2 ls = fonts.sans->CalcTextSizeA(textSize(), FLT_MAX, 0, line);
  dl->AddText(fonts.sans, textSize(), ImVec2(c.x - ls.x * 0.5f, c.y + px(26)), col::text3, line);
  if (search_[0] || !format_.empty()) {
    ImGui::SetCursorScreenPos(ImVec2(c.x - px(60), c.y + px(60)));
    if (button("Clear Filters", false, px(120))) {
      search_[0] = 0;
      format_.clear();
    }
  }
}

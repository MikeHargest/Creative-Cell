// The window's frame: top bar, status bar, notes, dialogs and settings.
#include "app.h"  // (first: windows.h before GLFW)

#include <imgui_internal.h>

#include <GLFW/glfw3.h>

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <functional>

#include "file_dialog.h"
#include "shell_integration.h"
#include "util.h"

using namespace ui;

float App::drawAppActions(float rx, float cy) {
  // Nothing here any more: Settings is the gear tab at the left of the tab
  // strip; rescanning is by FOLDERS in the sidebar; models come in by a drop
  // on the window, Ctrl+I, the "+" by FOLDERS or the empty library's buttons
  // (copying on import: Settings > Import).
  (void)cy;
  return rx;
}

void App::drawStatusBar(ImVec2 pos, ImVec2 size) {
  beginPanel("##status", pos, size, col::bg0);
  ImDrawList* dl = ImGui::GetWindowDrawList();
  dl->AddLine(pos, ImVec2(pos.x + size.x, pos.y), col::line);
  const float fs = px(13);
  const float ty = pos.y + (size.y - fs) * 0.5f;
  char buf[160];
  float x = pos.x + px(14);
  if (!selection_.empty()) {
    std::snprintf(buf, sizeof buf, "%s selected", formatCount(static_cast<int64_t>(selection_.size())).c_str());
    dl->AddText(fonts.mono, fs, ImVec2(x, ty), col::text2, buf);
    x += fonts.mono->CalcTextSizeA(fs, FLT_MAX, 0, buf).x + px(16);
  }
  // A pulsing dot, then a bar (`frac` >= 0: how much is done), then the text;
  // `x` moves past them.
  auto activityItem = [&](const std::string& text, float frac) {
    const float r = px(3);
    const float phase = static_cast<float>(ImGui::GetTime() * 3.0);
    dl->AddCircleFilled(ImVec2(x + r, pos.y + size.y * 0.5f), r,
                        IM_COL32(220, 220, 220, static_cast<int>(120 + 120 * std::sin(phase))));
    float tx = x + px(12);
    if (frac >= 0.0f) {
      const float bw = px(120), bh = px(4);
      const float by = pos.y + (size.y - bh) * 0.5f;
      const float f = std::clamp(frac, 0.0f, 1.0f);
      dl->AddRectFilled(ImVec2(tx, by), ImVec2(tx + bw, by + bh), col::bg4, bh * 0.5f);
      if (f > 0.0f) dl->AddRectFilled(ImVec2(tx, by), ImVec2(tx + std::max(bh, bw * f), by + bh), col::text2, bh * 0.5f);
      tx += bw + px(10);
    }
    dl->AddText(fonts.mono, fs, ImVec2(tx, ty), col::text2, text.c_str());
    x = tx + fonts.mono->CalcTextSizeA(fs, FLT_MAX, 0, text.c_str()).x + px(20);
  };
  // Models being merged: reading them one by one, then the file.
  for (const auto& p : merging_) {
    const int stage = p->stage, done = p->done, total = p->total;
    std::string text = "Merging \"" + p->name + "\"  ";
    float frac = 1.0f;
    if (stage == 0) {
      text += "reading  " + formatCount(done) + " / " + formatCount(total);
      frac = total > 0 ? static_cast<float>(done) / total : 0.0f;
    } else if (stage == 2) {
      text += "writing the file";
    } else {
      text += "adding to the library";
    }
    activityItem(text, frac);
  }
  // Models being broken apart (Break into Set): what each is at.
  for (const auto& [id, p] : breaking_) {
    const int stage = p->stage, done = p->done, total = p->total;
    std::string text = "Breaking \"" + p->name + "\"  ";
    float frac = -1.0f;
    if (stage == 0) {
      text += "reading the file";
    } else if (stage == 1) {
      text += "finding its parts";
    } else if (stage == 2) {
      text += "writing parts  " + formatCount(done) + " / " + formatCount(total);
      frac = total > 0 ? static_cast<float>(done) / total : 0.0f;
    } else {
      text += "adding to the library";
      frac = 1.0f;
    }
    activityItem(text, frac);
  }
  // Background work.
  std::string activity;
  const bool building = scansInFlight_ == 0 && (countPending_ > 0 || !analyzing_.empty());
  const int pending = std::max(countPending_, 1);
  if (building) {
    if (thumbBatchTotal_ == 0) thumbBatchStart_ = ImGui::GetTime();
    if (pending > thumbBatchLast_) thumbBatchTotal_ += pending - thumbBatchLast_;  // (more came in)
    thumbBatchLast_ = pending;
  } else if (scansInFlight_ == 0) {
    thumbBatchTotal_ = thumbBatchLast_ = 0;
  }
  if (scansInFlight_ > 0) {
    activity = "Scanning folders";
  } else if (building) {
    const int done = std::max(0, thumbBatchTotal_ - pending);
    activity = "Building thumbnails  " + formatCount(done) + " / " + formatCount(thumbBatchTotal_);
    // Time left, from the pace so far (once there's a pace to go by).
    const double elapsed = ImGui::GetTime() - thumbBatchStart_;
    if (done >= 3 && elapsed > 2.0) {
      const double left = elapsed / done * pending;
      char eta[32];
      if (left < 60.0) std::snprintf(eta, sizeof eta, "  ~%d s left", std::max(1, static_cast<int>(left + 0.5)));
      else std::snprintf(eta, sizeof eta, "  ~%d min left", static_cast<int>(left / 60.0 + 0.5));
      activity += eta;
    }
  }
  if (!activity.empty()) {
    // The bar: how much of the thumbnails' batch is done.
    activityItem(activity, building && thumbBatchTotal_ > 0
                               ? static_cast<float>(thumbBatchTotal_ - pending) / thumbBatchTotal_
                               : -1.0f);
  }
  std::snprintf(buf, sizeof buf, "v%s", kAppVersion);
  const float vw = fonts.mono->CalcTextSizeA(fs, FLT_MAX, 0, buf).x;
  dl->AddText(fonts.mono, fs, ImVec2(pos.x + size.x - vw - px(14), ty), col::text3, buf);
  endPanel();
}

void App::drawToasts() {
  const double now = ImGui::GetTime();
  toasts_.erase(std::remove_if(toasts_.begin(), toasts_.end(), [&](const Toast& t) { return t.until < now; }),
                toasts_.end());
  const ImGuiIO& io = ImGui::GetIO();
  float y = io.DisplaySize.y - px(26) - px(14);
  for (int i = static_cast<int>(toasts_.size()) - 1; i >= 0; --i) {
    Toast& t = toasts_[i];
    const bool undo = !t.undoUnhide.empty();
    const float fs = textSize();
    const float tw = fonts.sans->CalcTextSizeA(fs, FLT_MAX, 0, t.text.c_str()).x;
    const float w = tw + px(32) + (undo ? px(64) : 0.0f), h = px(38);
    const ImVec2 p((io.DisplaySize.x - w) * 0.5f, y - h);
    char id[32];
    std::snprintf(id, sizeof id, "##toast%d", i);
    ImGui::SetNextWindowPos(p);
    ImGui::SetNextWindowSize(ImVec2(w, h));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, px(8));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.0f);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, IM_COL32(40, 40, 40, 250));
    ImGui::PushStyleColor(ImGuiCol_Border, col::bg4);
    ImGui::Begin(id, nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                     ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav);
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(3);
    ImGui::BringWindowToDisplayFront(ImGui::GetCurrentWindow());
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddText(fonts.sans, fs, ImVec2(p.x + px(16), p.y + (h - fs) * 0.5f), col::text, t.text.c_str());
    if (undo) {
      ImGui::SetCursorScreenPos(ImVec2(p.x + w - px(68), p.y + px(4)));
      if (chip("Undo", false, h - px(8))) {
        lib_.setHidden(t.undoUnhide, false);
        t.until = 0.0;
      }
    }
    ImGui::End();
    y -= h + px(8);
  }
}

void App::drawModals() {
  // New collection (optionally with assets going into it).
  if (newCollectionOpen_) {
    ImGui::OpenPopup("New Collection");
    newCollectionOpen_ = false;
  }
  if (renameCollection_ && !ImGui::IsPopupOpen("Rename Collection")) ImGui::OpenPopup("Rename Collection");
  if (newSetOpen_) {
    ImGui::OpenPopup("New Set");
    newSetOpen_ = false;
  }
  if (renameSet_ && !ImGui::IsPopupOpen("Rename Set")) ImGui::OpenPopup("Rename Set");
  if (mergeOpen_) {
    ImGui::OpenPopup("Merge");
    mergeOpen_ = false;
  }
  if (!confirmDelete_.empty() && !ImGui::IsPopupOpen("Delete Files")) ImGui::OpenPopup("Delete Files");

  const ImVec2 center = ImGui::GetMainViewport()->GetCenter();
  auto modal = [&](const char* name) {
    ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(px(380), 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(px(18), px(16)));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, px(8));
    ImGui::PushStyleColor(ImGuiCol_PopupBg, IM_COL32(36, 36, 36, 255));
    const bool open = ImGui::BeginPopupModal(name, nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize);
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(2);
    if (open) {
      ImGui::PushFont(nullptr, px(15));
      ImGui::TextUnformatted(name);
      ImGui::PopFont();
      ImGui::Spacing();
    }
    return open;
  };
  auto nameField = [&](bool appearing) {
    if (appearing) ImGui::SetKeyboardFocusHere();
    ImGui::SetNextItemWidth(-1);
    return ImGui::InputTextWithHint("##name", "Name", nameBuf_, sizeof nameBuf_, ImGuiInputTextFlags_EnterReturnsTrue);
  };
  auto buttons = [&](const char* ok, bool primaryOk) {
    ImGui::Spacing();
    const float bw = px(96);
    ImGui::SetCursorPosX(ImGui::GetWindowWidth() - 2 * bw - px(18) - px(8));
    bool cancel = button("Cancel", false, bw);
    ImGui::SameLine(0, px(8));
    bool accept = button(ok, primaryOk, bw);
    if (ImGui::IsKeyPressed(ImGuiKey_Escape)) cancel = true;
    return accept ? 1 : cancel ? -1 : 0;
  };

  if (modal("New Collection")) {
    const bool appearing = ImGui::IsWindowAppearing();
    if (appearing) nameBuf_[0] = 0;
    const bool enter = nameField(appearing);
    if (!newCollectionAssets_.empty()) {
      ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(col::text3));
      ImGui::Text("%zu selected model(s) will be added to it", newCollectionAssets_.size());
      ImGui::PopStyleColor();
    }
    const int r = buttons("Create", true);
    if ((r > 0 || enter) && nameBuf_[0]) {
      const int64_t id = lib_.createCollection(nameBuf_);
      if (!newCollectionAssets_.empty()) lib_.addToCollection(id, newCollectionAssets_);
      newCollectionAssets_.clear();
      ImGui::CloseCurrentPopup();
    } else if (r < 0) {
      newCollectionAssets_.clear();
      ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
  }

  if (modal("Rename Collection")) {
    const bool appearing = ImGui::IsWindowAppearing();
    if (appearing) {
      nameBuf_[0] = 0;
      for (const Collection& c : lib_.collections()) {
        if (c.id == renameCollection_) std::snprintf(nameBuf_, sizeof nameBuf_, "%s", c.name.c_str());
      }
    }
    const bool enter = nameField(appearing);
    const int r = buttons("Rename", true);
    if ((r > 0 || enter) && nameBuf_[0]) {
      lib_.renameCollection(renameCollection_, nameBuf_);
      renameCollection_ = 0;
      ImGui::CloseCurrentPopup();
    } else if (r < 0) {
      renameCollection_ = 0;
      ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
  }

  // A set from the selected models. Made while a collection is shown: it
  // can go into that collection in their place.
  if (modal("New Set")) {
    const bool appearing = ImGui::IsWindowAppearing();
    if (appearing) nameBuf_[0] = 0;
    const bool enter = nameField(appearing);
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(col::text3));
    if (newSetAssets_.empty()) ImGui::TextUnformatted("Empty for now: drag models onto it later");
    else ImGui::Text("%zu selected model(s) go into it", newSetAssets_.size());
    ImGui::PopStyleColor();
    // The collection it goes in: the one shown; else none (a set on its
    // own), or a new one by the name typed here.
    static char newColBuf[128] = "";
    if (appearing) {
      newColBuf[0] = 0;
      bool known = false;
      for (const Collection& c : lib_.collections()) known |= c.id == newSetCollection_;
      newSetShownCollection_ = source_.kind == SourceKind::Collection ? source_.id : 0;
      if (!known) newSetCollection_ = 0;
    }
    ImGui::Spacing();
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(col::text2));
    ImGui::TextUnformatted("In collection");
    ImGui::PopStyleColor();
    std::string collectionName = "No collection (a set on its own)";
    if (newSetCollection_ == kNewCollection) collectionName = "New collection...";
    for (const Collection& c : lib_.collections()) {
      if (c.id == newSetCollection_) collectionName = c.name;
    }
    ImGui::SetNextItemWidth(-1);
    if (ImGui::BeginCombo("##setCollection", collectionName.c_str())) {
      if (menuItem("No collection (a set on its own)", Icon::Layers, nullptr, newSetCollection_ == 0)) {
        newSetCollection_ = 0;
      }
      if (!lib_.collections().empty()) ImGui::Separator();
      for (const Collection& c : lib_.collections()) {
        if (menuItem(c.name.c_str(), Icon::Collection, nullptr, c.id == newSetCollection_)) newSetCollection_ = c.id;
      }
      ImGui::Separator();
      if (menuItem("New collection...", Icon::Plus, nullptr, newSetCollection_ == kNewCollection)) {
        newSetCollection_ = kNewCollection;
      }
      ImGui::EndCombo();
    }
    if (newSetCollection_ == kNewCollection) {
      ImGui::SetNextItemWidth(-1);
      ImGui::InputTextWithHint("##newCol", "Collection name", newColBuf, sizeof newColBuf);
    }
    if (!newSetAssets_.empty() && newSetCollection_ > 0 && newSetCollection_ == newSetShownCollection_) {
      ImGui::Spacing();
      ImGui::Checkbox("In place of these models (they leave the collection, the set holds them)",
                      &newSetIntoCollection_);
    }
    const int r = buttons("Create", true);
    if ((r > 0 || enter) && nameBuf_[0] && (newSetCollection_ != kNewCollection || newColBuf[0])) {
      const int64_t cid = newSetCollection_ == kNewCollection ? lib_.createCollection(newColBuf) : newSetCollection_;
      const int64_t id = lib_.createSet(nameBuf_);
      lib_.addToSet(id, newSetAssets_);
      if (cid > 0) lib_.addSetToCollection(cid, id);
      if (cid > 0 && cid == newSetShownCollection_ && newSetIntoCollection_) {
        lib_.removeFromCollection(cid, newSetAssets_);  // (they're in the set now)
      }
      if (newSetAssets_.empty()) toast("Set \"" + std::string(nameBuf_) + "\" made: drag models onto it");
      else toast("Set \"" + std::string(nameBuf_) + "\" made of " + std::to_string(newSetAssets_.size()) +
                 (newSetAssets_.size() == 1 ? " model" : " models"));
      if (cid > 0) expanded_.erase("colfold:" + std::to_string(cid));  // (its collection open, the set in sight)
      newSetAssets_.clear();
      clearSelection();
      ImGui::CloseCurrentPopup();
    } else if (r < 0) {
      newSetAssets_.clear();
      ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
  }

  // Merge: the models picked into one model (a new file), each part where it is.
  if (modal("Merge")) {
    const bool appearing = ImGui::IsWindowAppearing();
    if (appearing) {
      nameBuf_[0] = 0;
      // The name: the set they're in when it's shown, else the first one's.
      std::string guess;
      if (source_.kind == SourceKind::Set) {
        if (const ModelSet* s = lib_.findSet(source_.id)) guess = s->name;
      }
      if (guess.empty() && !mergeAssets_.empty()) {
        if (const Asset* a = lib_.find(mergeAssets_[0])) guess = a->name;
      }
      std::snprintf(nameBuf_, sizeof nameBuf_, "%s merged", guess.c_str());
    }
    const bool enter = nameField(appearing);
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(col::text3));
    ImGui::Text("%zu models become one, each part where it is", mergeAssets_.size());
    ImGui::TextUnformatted("(geometry only: a new file, in the library folder)");
    ImGui::PopStyleColor();
    ImGui::Spacing();
    ImGui::Checkbox("Move these models to the Trash", &mergeTrash_);
    const int r = buttons("Merge", true);
    if ((r > 0 || enter) && nameBuf_[0]) {
      mergeModels(mergeAssets_, nameBuf_, mergeTrash_);
      mergeAssets_.clear();
      ImGui::CloseCurrentPopup();
    } else if (r < 0) {
      mergeAssets_.clear();
      ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
  }

  if (modal("Rename Set")) {
    const bool appearing = ImGui::IsWindowAppearing();
    if (appearing) {
      nameBuf_[0] = 0;
      if (const ModelSet* s = lib_.findSet(renameSet_)) std::snprintf(nameBuf_, sizeof nameBuf_, "%s", s->name.c_str());
    }
    const bool enter = nameField(appearing);
    const int r = buttons("Rename", true);
    if ((r > 0 || enter) && nameBuf_[0]) {
      lib_.renameSet(renameSet_, nameBuf_);
      renameSet_ = 0;
      ImGui::CloseCurrentPopup();
    } else if (r < 0) {
      renameSet_ = 0;
      ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
  }

  if (modal("Delete Files")) {
    ImGui::PushTextWrapPos(ImGui::GetContentRegionAvail().x + ImGui::GetCursorPosX());
    if (confirmDelete_.size() == 1) {
      const Asset* a = lib_.find(confirmDelete_[0]);
      ImGui::Text("Move \"%s.%s\" to the Recycle Bin?", a ? a->name.c_str() : "", a ? a->ext.c_str() : "");
    } else {
      ImGui::Text("Move %zu files to the Recycle Bin?", confirmDelete_.size());
    }
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(col::text3));
    ImGui::TextUnformatted("The files are deleted from disk; they can be restored from the Recycle Bin.");
    ImGui::PopStyleColor();
    ImGui::PopTextWrapPos();
    const int r = buttons("Delete", true);
    if (r > 0) {
      deleteFiles(confirmDelete_);
      confirmDelete_.clear();
      ImGui::CloseCurrentPopup();
    } else if (r < 0) {
      confirmDelete_.clear();
      ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
  }
}

// The Settings tab: a page of its own (not a window over the library): a
// menu of the sections at the left, the sections at the right, one under
// another; a section picked in the menu is scrolled to, and the menu marks
// the one being read.
namespace {
const char* const kSettingsSections[] = {"Account", "Watched Folders", "Formats", "Import", "Viewer", "Matcaps",
                                          "Thumbnails & Cache",
                                          "Shortcuts", "Windows", "Later", "About"};
constexpr int kSettingsSectionCount = static_cast<int>(sizeof kSettingsSections / sizeof kSettingsSections[0]);
}  // namespace

void App::drawSettingsPage(ImVec2 pos, ImVec2 size) {
  beginPanel("##settingsPage", pos, size, col::bg0);
  ImDrawList* pageDl = ImGui::GetWindowDrawList();

  // --- the menu ---
  const float menuW = px(220);
  pageDl->AddLine(ImVec2(pos.x + menuW - 1, pos.y), ImVec2(pos.x + menuW - 1, pos.y + size.y), col::line);
  ImGui::SetCursorScreenPos(ImVec2(pos.x + px(18), pos.y + px(22)));
  ImGui::PushFont(nullptr, px(20));
  ImGui::TextUnformatted("Settings");
  ImGui::PopFont();
  {
    float y = pos.y + px(66);
    const float w = menuW - px(20), h = px(32);
    for (int i = 0; i < kSettingsSectionCount; ++i) {
      const ImVec2 p(pos.x + px(10), y), e(p.x + w, y + h);
      ImGui::SetCursorScreenPos(p);
      ImGui::PushID(i);
      if (ImGui::InvisibleButton("##settingsNav", ImVec2(w, h))) settingsJump_ = i;
      const bool hov = ImGui::IsItemHovered();
      ImGui::PopID();
      const bool on = i == settingsCurrent_;
      if (on) {
        pageDl->AddRectFilled(p, e, col::bg3, px(6));
        pageDl->AddRectFilled(ImVec2(p.x, p.y + px(8)), ImVec2(p.x + px(2.5f), e.y - px(8)), col::accent, px(2));
      } else if (hov) {
        pageDl->AddRectFilled(p, e, IM_COL32(30, 30, 30, 255), px(6));
      }
      pageDl->AddText(fonts.sans, textSize(), ImVec2(p.x + px(14), p.y + (h - textSize()) * 0.5f),
                      on || hov ? col::text : col::text2, kSettingsSections[i]);
      y += h + px(2);
    }
  }

  // --- the sections: a column of readable width next to the menu, the
  // whole area scrolled as one ---
  const float bodyX = pos.x + menuW;
  const float bodyW = size.x - menuW;
  const float colW = std::max(px(200), std::min(bodyW - px(80), px(720)));
  ImGui::SetCursorScreenPos(ImVec2(bodyX, pos.y));
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(px(40), px(14)));
  ImGui::BeginChild("##settingsBody", ImVec2(bodyW, size.y), ImGuiChildFlags_AlwaysUseWindowPadding);
  ImGui::PopStyleVar();
  const float colTop = ImGui::GetCursorPosY();  // (the column's top, in the scrolled area)
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
  ImGui::BeginChild("##settingsColumn", ImVec2(colW, 0), ImGuiChildFlags_AutoResizeY,
                    ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);  // (the wheel scrolls the page)
  ImGui::PopStyleVar();
  float sectionY[kSettingsSectionCount] = {};
  int sectionAt = 0;

  auto label = [](const char* text) {
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(col::text3));
    ImGui::TextUnformatted(text);
    ImGui::PopStyleColor();
  };
  auto gapAndHeader = [&](const char* title) {
    ImGui::Dummy(ImVec2(0, px(10)));
    if (sectionAt < kSettingsSectionCount) sectionY[sectionAt++] = ImGui::GetCursorPosY();
    sectionHeader(title);
    ImGui::Separator();
    ImGui::Dummy(ImVec2(0, px(4)));
  };

  gapAndHeader("ACCOUNT");
  {
    const float d = px(32);
    const ImVec2 p = ImGui::GetCursorScreenPos();
    ImGui::Dummy(ImVec2(d, d));
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddCircle(ImVec2(p.x + d * 0.5f, p.y + d * 0.5f), d * 0.5f, col::line, 0, 1.0f);
    drawIcon(dl, Icon::User, ImVec2(p.x + d * 0.5f, p.y + d * 0.5f), px(15), col::text3);
    ImGui::SameLine(0, px(12));
    ImGui::BeginGroup();
    ImGui::TextUnformatted("Not signed in");
    label("Accounts come in a later version, together with the marketplace.");
    ImGui::EndGroup();
  }

  gapAndHeader("WATCHED FOLDERS");
  label("Folders are indexed where they are; new and changed files are picked up on rescan and at start.");
  label("The eye on a subfolder hides it from the library (scans skip it, the files stay on disk) or shows it again.");
  ImGui::Dummy(ImVec2(0, px(4)));
  int64_t removeId = 0;
  std::string include;  // a hidden subfolder whose eye was clicked (done after the rows)
  // A watched folder's subfolders, hidden ones too (dimmed, a crossed-out eye).
  std::function<void(const std::vector<FolderNode>&, float)> drawSubfolders = [&](const std::vector<FolderNode>& nodes,
                                                                                  float indent) {
    for (const FolderNode& n : nodes) {
      ImGui::PushID(n.path.c_str());
      const bool open = settingsExpanded_.count(n.path) != 0;
      const RowState r = sideRow("##sub", Icon::Folder, n.name.c_str(), n.excluded ? -1 : n.count, false, indent,
                                 n.children.empty() ? 0 : open ? 2 : 1, n.excluded, n.excluded ? 2 : 1);
      if (r == RowState::Eye) {
        if (n.excluded) include = n.path;
        else pendingExclude_ = n.path;
      } else if (r == RowState::Toggled || (r == RowState::Clicked && !n.children.empty())) {
        if (open) settingsExpanded_.erase(n.path);
        else settingsExpanded_.insert(n.path);
      }
      if (open) drawSubfolders(n.children, indent + px(16));
      ImGui::PopID();
    }
  };
  for (const WatchedFolder& f : lib_.folders()) {
    ImGui::PushID(static_cast<int>(f.id));
    // The folder's card, on the subfolder rows' grid (sideRow): the chevron,
    // icon and name where theirs are, the last button over their eyes.
    // A click on it folds or unfolds its subfolders.
    const std::vector<FolderNode>& tree = folderTree(f.id);
    const bool folded = settingsFoldedRoots_.count(f.id) != 0;
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float w = ImGui::GetContentRegionAvail().x, h = px(36);
    const float cy = p.y + h * 0.5f;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImGui::SetNextItemAllowOverlap();
    if (ImGui::InvisibleButton("##card", ImVec2(w, h)) && !tree.empty()) {
      if (folded) settingsFoldedRoots_.erase(f.id);
      else settingsFoldedRoots_.insert(f.id);
    }
    const bool hov = ImGui::IsItemHovered();
    dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), hov && !tree.empty() ? col::bg3 : col::bg2, px(6));
    if (!tree.empty()) {
      drawIcon(dl, folded ? Icon::ChevronRight : Icon::ChevronDown, ImVec2(p.x + px(14), cy), px(10),
               hov ? col::text : col::text3);
    }
    drawIcon(dl, Icon::Folder, ImVec2(p.x + px(31), cy), px(14), col::text2);
    int n = 0;
    for (const auto& [fid, c] : folderCounts_) {
      if (fid == f.id) n = c;
    }
    const std::string count = formatCount(n);
    const float buttonsX = p.x + w - px(2) - px(28) * 3 - px(2) * 2;  // (the last one centered over the eyes)
    const float countW = fonts.mono->CalcTextSizeA(px(13), FLT_MAX, 0, count.c_str()).x;
    dl->AddText(fonts.mono, px(13), ImVec2(buttonsX - px(12) - countW, cy - px(6.5f)), col::text3, count.c_str());
    textClipped(dl, fonts.sans, textSize(), ImVec2(p.x + px(46), cy - textSize() * 0.5f), col::text, f.path.c_str(),
                buttonsX - px(12) - countW - px(8) - (p.x + px(46)));
    ImGui::SetCursorScreenPos(ImVec2(buttonsX, p.y + (h - px(28)) * 0.5f));
    if (iconButton("##rescan", Icon::Refresh, px(28), false, "Rescan")) scanFolder(f.id);
    ImGui::SameLine(0, px(2));
    if (iconButton("##reveal", Icon::Reveal, px(28), false, "Show in Explorer")) revealInExplorer(f.path);
    ImGui::SameLine(0, px(2));
    if (iconButton("##remove", Icon::Close, px(28), false, "Stop watching (files stay)")) removeId = f.id;
    ImGui::SetCursorScreenPos(ImVec2(p.x, p.y + h + px(4)));
    ImGui::Dummy(ImVec2(0, 0));
    if (!folded) drawSubfolders(tree, px(16));
    ImGui::Dummy(ImVec2(0, px(4)));
    ImGui::PopID();
  }
  if (removeId) lib_.removeFolder(removeId);
  // Hidden folders outside every watched folder (theirs stopped being
  // watched): only a way back.
  for (const std::string& path : lib_.excludedFolders()) {
    const auto& fs = lib_.folders();
    if (std::any_of(fs.begin(), fs.end(), [&](const WatchedFolder& f) { return pathInside(path, f.path); })) continue;
    ImGui::PushID(path.c_str());
    if (sideRow("##orphan", Icon::Folder, path.c_str(), -1, false, 0, 0, true, 2) == RowState::Eye) include = path;
    ImGui::PopID();
  }
  if (!include.empty()) {
    lib_.includeFolder(include);
    for (const WatchedFolder& f : lib_.folders()) {
      if (pathInside(include, f.path)) scanFolder(f.id);  // (its models come back)
    }
    toast("Shown again: " + pathU8(u8(include).filename()));
  }
  if (button("Add Folder...", false, 0, Icon::FolderPlus, true)) {
    const std::string dir = pickFolderDialog(window_, "Add Folder");
    if (!dir.empty()) {
      const bool keep = copyOnImport_;
      copyOnImport_ = false;  // a watched folder is always indexed in place
      importPaths({dir});
      copyOnImport_ = keep;
    }
  }
  ImGui::SameLine();
  if (button("Rescan All", false, 0, Icon::Refresh, true)) scanAll();

  gapAndHeader("FORMATS");
  label("The formats the library shows. One turned off is out of sight (its models stay indexed); on again, they're back.");
  ImGui::Dummy(ImVec2(0, px(4)));
  if (formatCountsRev_ != lib_.revision()) {
    formatCountsRev_ = lib_.revision();
    formatCounts_.clear();
    for (const Asset& a : lib_.assets()) {
      if (!a.hidden) ++formatCounts_[formatKeyOf(a.ext)];
    }
  }
  if (ImGui::BeginTable("##formats", 4, ImGuiTableFlags_SizingStretchProp)) {
    ImGui::TableSetupColumn("##on", ImGuiTableColumnFlags_WidthFixed);
    ImGui::TableSetupColumn("##ext", ImGuiTableColumnFlags_WidthFixed);
    ImGui::TableSetupColumn("##about", ImGuiTableColumnFlags_WidthStretch);
    ImGui::TableSetupColumn("##count", ImGuiTableColumnFlags_WidthFixed);
    for (int i = 0; i < kFormatCount; ++i) {
      const FormatInfo& f = kFormats[i];
      ImGui::PushID(f.key);
      ImGui::TableNextRow();
      ImGui::TableNextColumn();
      bool on = !hiddenFormats_.count(f.key);
      if (ImGui::Checkbox(f.name, &on)) setFormatShown(f.key, on);
      ImGui::TableNextColumn();
      ImGui::AlignTextToFramePadding();
      mono("%s", f.exts);
      ImGui::TableNextColumn();
      ImGui::AlignTextToFramePadding();
      ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(on ? col::text2 : col::text3));
      ImGui::TextUnformatted(f.about);
      ImGui::PopStyleColor();
      ImGui::TableNextColumn();
      ImGui::AlignTextToFramePadding();
      const auto c = formatCounts_.find(f.key);
      mono("%s", formatCount(c == formatCounts_.end() ? 0 : c->second).c_str());
      ImGui::PopID();
    }
    ImGui::EndTable();
  }
  ImGui::Dummy(ImVec2(0, px(4)));
  if (button("Show All Formats", false, 0, Icon::Eye, true)) {
    for (int i = 0; i < kFormatCount; ++i) setFormatShown(kFormats[i].key, true);
  }

  gapAndHeader("IMPORT");
  if (ImGui::Checkbox("Copy imported files into the library folder", &copyOnImport_)) uiStateDirtyAt_ = ImGui::GetTime();
  label("Off: dropped files stay where they are and are indexed in place.");
  label("On: they're copied into the library folder first (a glTF's .bin and textures, an OBJ's .mtl go along).");
  ImGui::Dummy(ImVec2(0, px(4)));
  label("Library folder");
  {
    const float w = ImGui::GetContentRegionAvail().x;
    ImGui::SetNextItemWidth(w - px(100) - px(8));
    char buf[512];
    std::snprintf(buf, sizeof buf, "%s", libraryDir_.c_str());
    ImGui::InputText("##libdir", buf, sizeof buf, ImGuiInputTextFlags_ReadOnly);
    ImGui::SameLine(0, px(8));
    if (button("Change...", false, px(100))) {
      const std::string dir = pickFolderDialog(window_, "Library Folder");
      if (!dir.empty()) {
        libraryDir_ = normalizePath(dir);
        uiStateDirtyAt_ = ImGui::GetTime();
      }
    }
  }

  gapAndHeader("VIEWER");
  if (ImGui::Checkbox("Show the FPS counter", &showFps_)) uiStateDirtyAt_ = ImGui::GetTime();
  label("Over the 3D view, right of the shading: its redraws per second and the GPU's time for one.");
  ImGui::Dummy(ImVec2(0, px(4)));
  if (ImGui::Checkbox("Uncapped frame rate", &uncappedFps_)) uiStateDirtyAt_ = ImGui::GetTime();
  label("Off: in step with the display, and only when something changes (the GPU rests when the picture is still).");
  label("On: no vsync, the view drawn again every frame, as fast as the GPU goes: its full FPS. The GPU");
  label("works flat out (fans, power) while a model is on screen; the library alone isn't affected.");

  gapAndHeader("MATCAPS");
  drawMatcapSettings();

  gapAndHeader("THUMBNAILS & CACHE");
  label(("Data and thumbnails: " + pathU8(dataDir())).c_str());
  ImGui::Dummy(ImVec2(0, px(2)));
  if (button("Rebuild Thumbnails", false, 0, Icon::Refresh, true)) rebuildThumbnails(thumbMatcap_);
  ImGui::SameLine();
  if (button("Open Data Folder", false, 0, Icon::Reveal, true)) openWithDefaultApp(pathU8(dataDir()));

  gapAndHeader("SHORTCUTS");
  const char* keys[][2] = {
      {"Ctrl+F", "Search"},
      {"Ctrl+I", "Add files"},
      {"Ctrl+A / Esc", "Select all / clear"},
      {"Arrows, Shift+Arrows", "Move / extend the selection"},
      {"Enter", "Open in the default app"},
      {"Ctrl+C", "Copy path(s)"},
      {"Delete", "Remove from library (files stay)"},
      {"Shift+Delete", "Delete files (Recycle Bin)"},
      {"F", "Frame the model"},
      {"1 2 3", "Solid / Solid + edges / Render"},
      {"G", "Floor grid"},
      {"M", "The model's materials on / off"},
      {"F11 / Esc", "3D view over the whole window / back"},
      {"Left / Right", "File tab: previous / next model in the folder"},
      {"Ctrl+Tab / Ctrl+W", "Next tab / close the file tab (Ctrl+1: Library)"},
      {"Ctrl+[", "Hide / show the sidebar"},
      {"Ctrl+]", "Preview at the library's right (split) / off"},
      {"Viewer: LMB / RMB / wheel", "Orbit / pan / zoom; double-click frames"},
      {"Space", "Animation: play / pause"},
      {"Home / End", "Animation: first / last frame"},
      {", / .", "Animation: frame back / forward"},
  };
  if (ImGui::BeginTable("##keys", 2, ImGuiTableFlags_SizingStretchProp)) {
    for (const auto& k : keys) {
      ImGui::TableNextRow();
      ImGui::TableNextColumn();
      mono("%s", k[0]);
      ImGui::TableNextColumn();
      ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(col::text2));
      ImGui::TextUnformatted(k[1]);
      ImGui::PopStyleColor();
    }
    ImGui::EndTable();
  }

  gapAndHeader("WINDOWS");
  {
    const bool on = shellIntegrationRegistered();
    label(on ? "Creative Cell opens 3D files from Explorer and draws their thumbnails there."
             : "Open FBX / OBJ / glTF / STL / STEP / 3MF / PLY / DAE / 3DS / AMF / OFF from Explorer in Creative Cell's viewer, with thumbnails.");
    label("Files opened from Explorer are only viewed: they don't go into the library.");
    ImGui::Dummy(ImVec2(0, px(2)));
    if (on && shellIntegrationByInstaller()) {
      label("Set up by the installer for every user (uninstalling removes it).");
    } else if (!on) {
      if (button("Use in Explorer", true, 0, Icon::Check, true)) {
        std::string error;
        if (registerShellIntegration(error)) toast("Registered: now pick Creative Cell in \"Open with\" once");
        else toast(error);
      }
    } else {
      if (button("Remove from Explorer", false, 0, Icon::Close, true)) {
        unregisterShellIntegration();
        toast("Removed from Explorer");
      }
    }
    ImGui::SameLine();
    if (button("Default Apps...", false, 0, Icon::External, true)) openDefaultAppsSettings();
    ImGui::Dummy(ImVec2(0, px(2)));
    label("To open on double-click: right-click a model > Open with > Choose another app >");
    label("Creative Cell > Always (once per format). Windows doesn't let programs set this themselves.");
    // Explorer keeps the thumbnails it was given: after a rebuild here (a new
    // matcap) its pictures of the library's files are made again on request.
    ImGui::Dummy(ImVec2(0, px(6)));
    label("Explorer shows a library file's thumbnail as the library draws it, and keeps it until the file changes.");
    ImGui::Dummy(ImVec2(0, px(2)));
    if (explorerRefreshing_) {
      ImGui::BeginDisabled();
      button("Refreshing Explorer's Thumbnails...", false, 0, Icon::Refresh, true);
      ImGui::EndDisabled();
    } else if (button("Refresh Explorer's Thumbnails", false, 0, Icon::Refresh, true)) {
      refreshExplorerThumbnailsOfLibrary();
    }
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
      tooltip("The library's files only: Explorer draws them again (the rest of its cache stays)");
    }
    ImGui::SameLine();
    if (button("Disk Cleanup...", false, 0, Icon::External, true)) openDiskCleanup();
    if (ImGui::IsItemHovered()) tooltip("Windows' Disk Cleanup: tick \"Thumbnails\" to clear Explorer's whole cache");
  }

  gapAndHeader("LATER");
  label("Quick export to Blender / Unreal / Unity and the marketplace have their places reserved");
  label("and come in later versions.");
  ImGui::Dummy(ImVec2(0, px(4)));
  label("Planned formats: Blender scenes (.blend) and Unreal Engine assets (.uasset / .umap),");
  label("in the library and the viewer.");

  gapAndHeader("ABOUT");
  label(("Creative Cell " + std::string(kAppVersion) + "  -  C++ / OpenGL / Dear ImGui / SQLite").c_str());
  ImGui::Dummy(ImVec2(0, px(10)));
  ImGui::EndChild();  // the column
  // Room under the last section, so it can be scrolled to the top too.
  ImGui::Dummy(ImVec2(0, std::max(px(10), size.y - px(160))));

  // A section picked in the menu: scrolled to. The menu marks the last
  // section whose header is at or above the top of the view. (Positions
  // are the column's own: offset by where the column starts.)
  if (settingsJump_ >= 0 && settingsJump_ < sectionAt) {
    ImGui::SetScrollY(std::max(0.0f, colTop + sectionY[settingsJump_] - px(14)));
    settingsCurrent_ = settingsJump_;
    settingsJump_ = -1;
  } else {
    const float top = ImGui::GetScrollY() + px(40);
    settingsCurrent_ = 0;
    for (int i = 0; i < sectionAt; ++i) {
      if (colTop + sectionY[i] <= top) settingsCurrent_ = i;
    }
  }
  ImGui::EndChild();
  endPanel();
}

// Settings > Matcaps: the looks of the Solid and Edges views as swatches —
// Clay (built in), the user's own images, then each pack (a subfolder of
// the matcaps folder). A click picks one; right-click: show it, remove it.
void App::drawMatcapSettings() {
  if (!matcaps_) return;
  auto label = [](const char* text) {
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(col::text3));
    ImGui::TextUnformatted(text);
    ImGui::PopStyleColor();
  };
  label("The look of the Solid and Edges views (Render keeps its sun and sky).");
  label("Your own: square PNG or JPEG pictures of a lit sphere; a folder of them comes in as a pack.");
  ImGui::Dummy(ImVec2(0, px(6)));

  const float d = px(64);              // a swatch
  const float cellW = d + px(14);      // with its name under it
  const float cellH = d + px(26);
  const float avail = ImGui::GetContentRegionAvail().x;
  const int perRow = std::max(1, static_cast<int>((avail + px(4)) / cellW));

  // Changes wait until the swatches are drawn (they change the list).
  std::string pick = viewer_.matcap, removeKey, removePack, reveal;
  bool picked = false;

  // One swatch; `tex` 0 with `clay`: the built-in look, drawn as a shaded ball.
  auto swatch = [&](int index, const char* id, const std::string& key, const std::string& name, GLuint tex, bool clay,
                    const std::string& tip, bool removable) {
    if (index % perRow) ImGui::SameLine(0, 0);
    ImGui::PushID(id);
    const ImVec2 p = ImGui::GetCursorScreenPos();
    ImGui::InvisibleButton("##swatch", ImVec2(cellW, cellH));
    const bool hov = ImGui::IsItemHovered();
    if (ImGui::IsItemClicked(ImGuiMouseButton_Left)) pick = key, picked = true;
    if (hov && !tip.empty()) tooltip(tip.c_str());
    if (!clay && ImGui::BeginPopupContextItem("##matcapMenu")) {
      if (menuItem("Show in Explorer", Icon::Reveal)) reveal = key;
      if (menuItem("Remove (Recycle Bin)", Icon::Trash, nullptr, false, removable)) removeKey = key;
      ImGui::EndPopup();
    }
    ImGui::PopID();

    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 c(p.x + cellW * 0.5f, p.y + d * 0.5f + px(2));
    const float r = d * 0.5f;
    if (clay) {
      // (A ball lit from the upper left, as the Clay lighting is.)
      dl->AddCircleFilled(c, r, IM_COL32(70, 70, 70, 255), 48);
      for (int i = 0; i < 10; ++i) {
        const float t = i / 10.0f;
        const float rr = r * (1.0f - t * 0.85f);
        const ImVec2 cc(c.x - r * 0.28f * t, c.y - r * 0.30f * t);
        const int v = 80 + static_cast<int>(t * 130.0f);
        dl->AddCircleFilled(cc, rr, IM_COL32(v, v, v, 255), 48);
      }
    } else if (tex) {
      dl->AddImageRounded(static_cast<ImTextureID>(tex), ImVec2(c.x - r, c.y - r), ImVec2(c.x + r, c.y + r),
                          ImVec2(0, 0), ImVec2(1, 1), IM_COL32_WHITE, r);
    } else {
      dl->AddCircleFilled(c, r, col::bg2, 48);  // (loading, or not readable)
    }
    const bool on = key == viewer_.matcap;
    if (on) dl->AddCircle(c, r + px(3), col::accent, 48, px(2));
    else if (hov) dl->AddCircle(c, r + px(3), col::bg4, 48, px(2));
    const ImVec2 ts = fonts.sans->CalcTextSizeA(smallSize(), FLT_MAX, 0, name.c_str());
    const float tw = std::min(ts.x, cellW - px(4));
    textClipped(dl, fonts.sans, smallSize(), ImVec2(c.x - tw * 0.5f, p.y + d + px(8)),
                on || hov ? col::text : col::text3, name.c_str(), cellW - px(4));
  };

  const std::vector<Matcap>& items = matcaps_->items();
  // Clay, then the loose ones in the same rows.
  int n = 0;
  swatch(n++, "##clay", "", "Clay", 0, true, "Clay (built in)", false);
  size_t i = 0;
  for (; i < items.size() && items[i].pack.empty(); ++i) {
    swatch(n++, items[i].key.c_str(), items[i].key, items[i].name, matcaps_->preview(i), false, items[i].name, true);
  }
  // Each pack: its name (with its own buttons), then its swatches.
  while (i < items.size()) {
    const std::string pack = items[i].pack;
    ImGui::Dummy(ImVec2(0, px(4)));
    ImGui::PushID(pack.c_str());
    const ImVec2 hp = ImGui::GetCursorScreenPos();
    const float w = ImGui::GetContentRegionAvail().x;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    drawIcon(dl, Icon::Folder, ImVec2(hp.x + px(8), hp.y + px(14)), px(13), col::text3);
    size_t end = i;
    while (end < items.size() && items[end].pack == pack) ++end;
    const std::string head = pack + "   " + std::to_string(end - i);
    textClipped(dl, fonts.sans, textSize(), ImVec2(hp.x + px(22), hp.y + px(6)), col::text2, head.c_str(),
                w - px(22) - px(70));
    ImGui::SetCursorScreenPos(ImVec2(hp.x + w - px(62), hp.y));
    if (iconButton("##revealPack", Icon::Reveal, px(28), false, "Show in Explorer")) reveal = "pack:" + pack;
    ImGui::SameLine(0, px(2));
    if (iconButton("##removePack", Icon::Trash, px(28), false, "Remove the pack (Recycle Bin)")) removePack = pack;
    ImGui::SetCursorScreenPos(ImVec2(hp.x, hp.y + px(32)));
    ImGui::PopID();
    for (int k = 0; i < end; ++i, ++k) {
      const std::string tip = pack + " / " + items[i].name;
      swatch(k, items[i].key.c_str(), items[i].key, items[i].name, matcaps_->preview(i), false, tip, true);
    }
  }
  if (!viewer_.matcap.empty() && !matcaps_->find(viewer_.matcap)) {
    ImGui::Dummy(ImVec2(0, px(2)));
    label(("\"" + viewer_.matcap + "\" isn't in the folder any more: the views use Clay.").c_str());
  }

  ImGui::Dummy(ImVec2(0, px(6)));
  if (button("Add Matcaps...", false, 0, Icon::Plus, true)) {
    const std::vector<std::string> files = openMatcapFilesDialog(window_);
    if (!files.empty()) {
      const int added = matcaps_->addFiles(files, "");
      toast(added ? "Matcaps added: " + std::to_string(added) : std::string("Nothing new: those are already in"));
    }
  }
  ImGui::SameLine();
  if (button("Add Pack (Folder)...", false, 0, Icon::FolderPlus, true)) {
    const std::string dir = pickFolderDialog(window_, "Add Matcap Pack");
    if (!dir.empty()) {
      const int added = matcaps_->addPack(dir);
      toast(added ? "Pack added: " + std::to_string(added) + " matcaps"
                  : std::string("No new PNG or JPEG images in that folder"));
    }
  }
  ImGui::SameLine();
  if (button("Open Folder", false, 0, Icon::Reveal, true)) openWithDefaultApp(pathU8(matcaps_->dir()));
  ImGui::SameLine();
  if (iconButton("##rescanMatcaps", Icon::Refresh, px(30), false, "Read the folder again (files put there by hand)")) {
    matcaps_->rescan();
  }
  label(("Kept in " + pathU8(matcaps_->dir())).c_str());

  // The library's thumbnails: drawn with a matcap of their own, which the
  // view's one becomes on a rebuild (until then new ones match the rest).
  ImGui::Dummy(ImVec2(0, px(8)));
  {
    auto nameOf = [&](const std::string& key) -> std::string {
      if (key.empty()) return "Clay";
      const Matcap* m = matcaps_->find(key);
      return m ? (m->pack.empty() ? m->name : m->pack + " / " + m->name) : key + " (gone: Clay)";
    };
    ImGui::TextUnformatted(("Thumbnails: " + nameOf(thumbMatcap_)).c_str());
    const bool differs = viewer_.matcap != thumbMatcap_;
    label(differs ? ("The view uses " + nameOf(viewer_.matcap) + ": rebuild to draw every thumbnail with it.").c_str()
                  : "The same as the view.");
    ImGui::Dummy(ImVec2(0, px(2)));
    if (button(differs ? "Rebuild Thumbnails with This Matcap" : "Rebuild Thumbnails", differs, 0, Icon::Refresh,
               true)) {
      rebuildThumbnails(viewer_.matcap);
    }
  }

  // --- what was asked for, now that the list isn't being drawn ---
  if (picked && pick != viewer_.matcap) {
    viewer_.matcap = pick;
    uiStateDirtyAt_ = ImGui::GetTime();
    // (Picking one is for the solid views: shown in one if Render is on.)
    if (viewer_.shading == Shading::Render) viewer_.shading = Shading::Solid;
  }
  if (!reveal.empty()) {
    if (reveal.rfind("pack:", 0) == 0) {
      revealInExplorer(pathU8(matcaps_->dir() / u8(reveal.substr(5))));
    } else if (const Matcap* m = matcaps_->find(reveal)) {
      revealInExplorer(pathU8(m->file));
    }
  }
  auto dropPicked = [&](bool gone) {
    if (gone) {
      viewer_.matcap.clear();
      uiStateDirtyAt_ = ImGui::GetTime();
    }
  };
  if (!removeKey.empty()) {
    const std::string name = matcaps_->find(removeKey) ? matcaps_->find(removeKey)->name : removeKey;
    if (matcaps_->remove(removeKey)) {
      dropPicked(viewer_.matcap == removeKey);
      toast("Moved to the Recycle Bin: " + name);
    } else {
      toast("Couldn't remove " + name);
    }
  }
  if (!removePack.empty()) {
    if (matcaps_->removePack(removePack)) {
      dropPicked(viewer_.matcap.rfind(removePack + "/", 0) == 0);
      toast("Pack moved to the Recycle Bin: " + removePack);
    } else {
      toast("Couldn't remove the pack " + removePack);
    }
  }
}

void App::rebuildThumbnails(const std::string& matcap) {
  thumbMatcap_ = matcap;
  uiStateDirtyAt_ = ImGui::GetTime();
  thumbs_->clearAll(customThumbs_);  // (the ones set by hand stay)
  {
    // (their links for Explorer went with the rest: made again)
    std::vector<std::pair<int64_t, std::filesystem::path>> files;
    for (int64_t id : customThumbs_) {
      if (const Asset* a = lib_.find(id)) files.emplace_back(id, u8(a->path));
    }
    if (!files.empty()) thumbs_->linkForExplorer(std::move(files), [] {});
  }
  lib_.resetAnalysis();  // (every model analyzed again: its thumbnail drawn then)
  toast(matcap.empty() ? std::string("Rebuilding every thumbnail")
                       : "Rebuilding every thumbnail with " + (matcaps_->find(matcap) ? matcaps_->find(matcap)->name
                                                                                      : matcap));
}

void App::refreshExplorerThumbnailsOfLibrary() {
  if (explorerRefreshing_) return;
  std::vector<std::string> paths;
  for (const Asset& a : lib_.assets()) {
    if (a.error.empty()) paths.push_back(a.path);
  }
  if (paths.empty()) {
    toast("No files in the library");
    return;
  }
  explorerRefreshing_ = true;
  toast("Refreshing Explorer's thumbnails of " + formatCount(static_cast<int64_t>(paths.size())) + " files");
  jobs_->run([this, paths = std::move(paths)] {
    const int n = refreshExplorerThumbnails(paths, [this] { return stopping_.load(); });
    if (stopping_) return;
    jobs_->post([this, n] {
      explorerRefreshing_ = false;
      toast("Explorer's thumbnails refreshed: " + formatCount(n) + " files");
    });
  });
}

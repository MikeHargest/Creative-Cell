// The viewer-only window: a file opened from Explorer, looked at without
// going into the library.
#include "app.h"  // (first: windows.h before GLFW)

#include <GLFW/glfw3.h>

#include <algorithm>
#include <fstream>
#include <iterator>

#include "scanner.h"
#include "stb/stb_image.h"
#include "ui_style.h"
#include "util.h"
#include "window_frame.h"

using namespace ui;

namespace {
// The app's icon, for the left end of the tab strip (0 when its file is
// missing: the strip just has no icon).
GLuint appIconTexture() {
  static GLuint tex = 0;
  static bool tried = false;
  if (tried) return tex;
  tried = true;
  std::ifstream f(u8(assetFile("app_icon.png")), std::ios::binary);
  if (!f) return 0;
  const std::string bytes((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
  int w = 0, h = 0, n = 0;
  stbi_uc* pixels = stbi_load_from_memory(reinterpret_cast<const stbi_uc*>(bytes.data()), static_cast<int>(bytes.size()), &w, &h, &n, 4);
  if (!pixels) return 0;
  glGenTextures(1, &tex);
  glBindTexture(GL_TEXTURE_2D, tex);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
  glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
  stbi_image_free(pixels);
  return tex;
}
}  // namespace

void App::stepSibling(int delta) {
  if (siblings_.empty()) return;
  const std::string cur = lower(viewer_.path);
  int i = 0;
  for (size_t k = 0; k < siblings_.size(); ++k) {
    if (lower(siblings_[k]) == cur) i = static_cast<int>(k);
  }
  const int n = static_cast<int>(siblings_.size());
  const std::string next = siblings_[((i + delta) % n + n) % n];
  if (activeTab_ >= 0) tabs_[activeTab_] = next;  // the tab walks with it
  openInViewer(next);
}

void App::openTabs(const std::vector<std::string>& paths) {
  int last = -1;
  for (const std::string& raw : paths) {
    const std::string p = normalizePath(raw);
    auto it = std::find_if(tabs_.begin(), tabs_.end(), [&](const std::string& t) { return lower(t) == lower(p); });
    if (it == tabs_.end()) {
      tabs_.push_back(p);
      it = tabs_.end() - 1;
    }
    last = static_cast<int>(it - tabs_.begin());
  }
  if (last >= 0) activateTab(last);
}

void App::activateTab(int index) {
  if (index == kSettingsTab) {
    activeTab_ = kSettingsTab;
    viewerMax_ = false;
    glfwSetWindowTitle(window_, "Settings  -  Creative Cell");
    return;
  }
  if (index >= static_cast<int>(tabs_.size()) || index < -1) index = -1;
  activeTab_ = index;
  viewerMax_ = false;
  if (index < 0) {
    glfwSetWindowTitle(window_, "Creative Cell");
    if (!libraryStarted_) {
      libraryStarted_ = true;
      scanAll();
    }
    return;
  }
  openInViewer(tabs_[index]);
}

void App::closeTab(int index) {
  if (index < 0 || index >= static_cast<int>(tabs_.size())) return;
  tabs_.erase(tabs_.begin() + index);
  if (activeTab_ == index) {
    // As a browser: the tab on the right takes over, else the one on the
    // left; none left — the library.
    const int n = static_cast<int>(tabs_.size());
    activateTab(n == 0 ? -1 : std::min(index, n - 1));
  } else if (activeTab_ > index) {
    --activeTab_;
  }
}

void App::tabShortcuts() {
  if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_1)) activateTab(-1);
  if (tabs_.empty() && activeTab_ != kSettingsTab) return;
  const int n = static_cast<int>(tabs_.size());
  if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_W) && activeTab_ >= 0) closeTab(activeTab_);
  // Ctrl+Tab goes round: library, files, library... (from Settings: the library)
  if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_Tab)) {
    activateTab(activeTab_ == kSettingsTab || activeTab_ + 1 >= n ? -1 : activeTab_ + 1);
  }
  if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiMod_Shift | ImGuiKey_Tab)) {
    activateTab(activeTab_ == kSettingsTab || n == 0 ? -1 : activeTab_ < 0 ? n - 1 : activeTab_ - 1);
  }
}

void App::openSettings() {
  if (activeTab_ == kSettingsTab) return;
  tabBeforeSettings_ = activeTab_;
  activateTab(kSettingsTab);
}

void App::toggleSettings() {
  if (activeTab_ == kSettingsTab) activateTab(tabBeforeSettings_);
  else openSettings();
}

void App::settingsFrame(float top) {
  const ImGuiIO& io = ImGui::GetIO();
  const float W = io.DisplaySize.x, H = io.DisplaySize.y;
  if (W <= 0 || H <= 0) return;
  // The library's background work goes on meanwhile (e.g. Rebuild Thumbnails);
  // its counts (the watched folders' here) stay current.
  if (libraryStarted_) {
    pumpAnalysis();
    renderPendingThumbnails();
  }
  refreshVisible();
  drawSettingsPage(ImVec2(0, top), ImVec2(W, H - top));
  drawModals();
  drawToasts();
  if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_Comma)) {
    toggleSettings();
  } else if (ImGui::IsKeyPressed(ImGuiKey_Escape) && !io.WantTextInput &&
             !ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId)) {
    activateTab(tabBeforeSettings_);  // Esc: back where Settings was opened from
  } else {
    tabShortcuts();
  }
  thumbs_->endFrame();
  if (uiStateDirtyAt_ > 0.0 && ImGui::GetTime() - uiStateDirtyAt_ > 1.0) saveUiState();
}

void App::drawTabBar(ImVec2 pos, ImVec2 size) {
  beginPanel("##tabs", pos, size, col::tabStrip);
  ImDrawList* dl = ImGui::GetWindowDrawList();
  const float h = size.y;
  dl->AddLine(ImVec2(pos.x, pos.y + h - 1), ImVec2(pos.x + size.x, pos.y + h - 1), col::tabLine);
  // This strip is the window's title bar too (the system one is gone): the
  // tabs from the left edge (the Library tab carries the app's icon), the
  // window buttons at the right, and what is left of the strip drags the
  // window. `controls` are the parts that don't.
  std::vector<RECT> controls;
  auto addControl = [&](ImVec2 a, ImVec2 b) {
    controls.push_back(RECT{static_cast<LONG>(a.x), static_cast<LONG>(a.y), static_cast<LONG>(b.x), static_cast<LONG>(b.y)});
  };
  const float btnW = px(46);
  float x = pos.x + px(2);
  int closeIndex = -1, activate = -2;
  // One tab: the library first (no close), then the files.
  auto tab = [&](int index, const char* label, Icon icon, float width, const char* tip) {
    const bool active = activeTab_ == index;
    const ImVec2 p0(x, pos.y + px(5)), p1(x + width, pos.y + h);
    addControl(p0, p1);
    ImGui::PushID(index);
    ImGui::SetCursorScreenPos(p0);
    ImGui::SetNextItemAllowOverlap();  // (the close button on top of it takes its clicks)
    ImGui::InvisibleButton("##tab", ImVec2(width, p1.y - p0.y));
    const bool tabHov = ImGui::IsItemHovered();  // (not over the close button)
    // Over the tab or its close button: the button's hover is the tab's too.
    const bool hov = ImGui::IsMouseHoveringRect(p0, p1) && ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem);
    if (ImGui::IsItemClicked(ImGuiMouseButton_Left)) activate = index;
    if (index >= 0 && hov && ImGui::IsMouseReleased(ImGuiMouseButton_Middle)) closeIndex = index;
    if (tabHov && tip) tooltip(tip);
    // The active tab is the page's own color and joins it, outlined along
    // its sides and top (the outline runs on into the strip's bottom line).
    if (!active && hov) {
      dl->AddRectFilled(p0, p1, IM_COL32(46, 46, 46, 255), px(6), ImDrawFlags_RoundCornersTop);
    }
    if (active) {
      const float r = px(6);
      dl->AddRectFilled(p0, p1, col::bg0, r, ImDrawFlags_RoundCornersTop);
      // (On pixel centers: a 1 px line stays sharp.)
      const float x0 = std::floor(p0.x) + 0.5f, x1 = std::floor(p1.x) - 0.5f, y0 = std::floor(p0.y) + 0.5f;
      // Over the strip's bottom line; the Library keeps it: the sidebar's
      // divider ends on it, instead of running up into the tab.
      if (index != -1) dl->AddLine(ImVec2(x0 + 1.0f, p1.y - 1), ImVec2(x1 - 1.0f, p1.y - 1), col::bg0, 2.0f);
      else dl->AddLine(ImVec2(x0, p1.y - 1), ImVec2(x1, p1.y - 1), col::tabLine);
      dl->PathLineTo(ImVec2(x0, p1.y));
      dl->PathArcToFast(ImVec2(x0 + r, y0 + r), r, 6, 9);   // left side up, round the top-left corner
      dl->PathArcToFast(ImVec2(x1 - r, y0 + r), r, 9, 12);  // the top, round the top-right corner
      dl->PathLineTo(ImVec2(x1, p1.y));
      dl->PathStroke(col::tabLine, 1.0f);
    }
    const float cy = (p0.y + p1.y) * 0.5f;
    const ImU32 fg = active ? col::text : hov ? col::text : col::text2;
    const GLuint appIcon = index == -1 ? appIconTexture() : 0;
    if (appIcon) {
      // The Library tab: the app's own icon.
      const float is = px(16);
      const ImVec2 i0(p0.x + px(8), std::round(cy - is * 0.5f));
      dl->AddImage(static_cast<ImTextureID>(appIcon), i0, ImVec2(i0.x + is, i0.y + is));
    } else if (!label || !*label) {
      drawIcon(dl, icon, ImVec2((p0.x + p1.x) * 0.5f, cy), px(14), fg);  // an icon-only tab (Settings)
    } else {
      drawIcon(dl, icon, ImVec2(p0.x + px(16), cy), px(13), fg);
    }
    const float closeW = index >= 0 ? px(22) : 0.0f;
    if (label && *label) {
      textClipped(dl, fonts.sans, px(13), ImVec2(p0.x + px(30), cy - px(6.5f)), fg, label, width - px(36) - closeW);
    }
    if (index >= 0 && (active || hov)) {
      ImGui::SetCursorScreenPos(ImVec2(p1.x - px(24), cy - px(10)));
      if (iconButton("##close", Icon::Close, px(20), false, "Close  (Ctrl+W)")) closeIndex = index;
    }
    ImGui::PopID();
    x += width + px(2);
  };
  // Settings: the icon alone, then the Library and the files.
  tab(kSettingsTab, "", Icon::Gear, px(40), "Settings  (Ctrl+,)");
  // Split (the library toolbar's preview button), Library and Preview are
  // one tab of two halves, as Chrome's split tabs.
  const float halfW = px(112);
  tab(-1, "Library", Icon::Layers, previewDocked_ ? halfW * 2 : halfW, nullptr);
  if (previewDocked_) {
    const ImVec2 h0(x - px(2) - halfW, pos.y + px(5)), h1(x - px(2), pos.y + h);
    const float dx = std::floor(h0.x) + 0.5f;
    dl->AddLine(ImVec2(dx, pos.y + px(12)), ImVec2(dx, pos.y + h - px(8)), col::tabLine, 1.0f);
    ImGui::SetCursorScreenPos(h0);
    ImGui::PushID("##previewHalf");
    ImGui::InvisibleButton("##half", ImVec2(h1.x - h0.x, h1.y - h0.y));
    const bool hovHalf = ImGui::IsItemHovered();
    if (ImGui::IsItemClicked(ImGuiMouseButton_Left)) activate = -1;
    if (hovHalf) tooltip("Split with the Library: its preview button (Ctrl+]) ends it");
    ImGui::PopID();
    const bool on = activeTab_ == -1;
    const ImU32 fgHalf = on || hovHalf ? col::text : col::text2;
    const float hy = (h0.y + h1.y) * 0.5f;
    drawIcon(dl, Icon::Frame, ImVec2(h0.x + px(16), hy), px(13), fgHalf);
    dl->AddText(fonts.sans, px(13), ImVec2(h0.x + px(30), hy - px(6.5f)), fgHalf, "Preview");
  }
  // (No Preview tab of its own: the preview is only the split.)
  const float room = pos.x + size.x - x - px(8) - btnW * 3;
  const float fileW = tabs_.empty() ? 0.0f : std::clamp(room / tabs_.size() - px(2), px(90), px(220));
  for (size_t i = 0; i < tabs_.size(); ++i) {
    const std::string name = pathU8(u8(tabs_[i]).filename());
    tab(static_cast<int>(i), name.c_str(), Icon::Box, fileW, tabs_[i].c_str());
  }

  // Window buttons: minimize, maximize / restore, close.
  {
    const bool maximized = glfwGetWindowAttrib(window_, GLFW_MAXIMIZED) != 0;
    enum { Min, Max, Close };
    for (int b = Min; b <= Close; ++b) {
      const ImVec2 b0(pos.x + size.x - btnW * (3 - b), pos.y), b1(b0.x + btnW, pos.y + h - 1);
      addControl(b0, b1);
      ImGui::SetCursorScreenPos(b0);
      ImGui::PushID(1000 + b);
      const bool clicked = ImGui::InvisibleButton("##winbtn", ImVec2(btnW, h - 1));
      const bool hov = ImGui::IsItemHovered();
      ImGui::PopID();
      const bool isClose = b == Close;
      if (hov) dl->AddRectFilled(b0, b1, isClose ? IM_COL32(196, 43, 28, 255) : IM_COL32(52, 52, 52, 255));
      const ImU32 fg = isClose && hov ? IM_COL32(255, 255, 255, 255) : hov ? col::text : col::text2;
      const ImVec2 c((b0.x + b1.x) * 0.5f, (b0.y + b1.y) * 0.5f);
      const float g = px(5), t = std::max(1.0f, px(1.0f));
      if (b == Min) {
        dl->AddLine(ImVec2(c.x - g, std::floor(c.y) + 0.5f), ImVec2(c.x + g, std::floor(c.y) + 0.5f), fg, t);
      } else if (b == Max) {
        if (maximized) {
          // Restore: two squares, one behind the other.
          const float s = g * 0.8f, o = px(2);
          dl->AddRect(ImVec2(c.x - s, c.y - s + o), ImVec2(c.x + s - o, c.y + s), fg, 0.0f, t);
          dl->AddLine(ImVec2(c.x - s + o, c.y - s + o), ImVec2(c.x - s + o, c.y - s), fg, t);
          dl->AddLine(ImVec2(c.x - s + o, c.y - s), ImVec2(c.x + s, c.y - s), fg, t);
          dl->AddLine(ImVec2(c.x + s, c.y - s), ImVec2(c.x + s, c.y + s - o), fg, t);
          dl->AddLine(ImVec2(c.x + s, c.y + s - o), ImVec2(c.x + s - o, c.y + s - o), fg, t);
        } else {
          dl->AddRect(ImVec2(c.x - g, c.y - g), ImVec2(c.x + g, c.y + g), fg, 0.0f, t);
        }
      } else {
        dl->AddLine(ImVec2(c.x - g, c.y - g), ImVec2(c.x + g, c.y + g), fg, t);
        dl->AddLine(ImVec2(c.x - g, c.y + g), ImVec2(c.x + g, c.y - g), fg, t);
      }
      if (clicked) {
        if (b == Min) glfwIconifyWindow(window_);
        else if (b == Max) maximized ? glfwRestoreWindow(window_) : glfwMaximizeWindow(window_);
        else glfwSetWindowShouldClose(window_, GLFW_TRUE);
      }
    }
  }
  endPanel();
  winframe::setCaption(h, controls);
  if (closeIndex >= 0) {
    closeTab(closeIndex);
  } else if (activate == kSettingsTab) {
    openSettings();
  } else if (activate != -2 && activate != activeTab_) {
    activateTab(activate);
  }
}

void App::viewerModeFrame(float top) {
  const ImGuiIO& io = ImGui::GetIO();
  const float W = io.DisplaySize.x, H = io.DisplaySize.y;
  if (W <= 0 || H <= 0) return;
  const float barH = px(52);
  drawViewerModeBar(ImVec2(0, top), ImVec2(W, barH));
  beginPanel("##viewerOnly", ImVec2(0, top + barH), ImVec2(W, H - top - barH), col::bg0);
  drawViewer(ImVec2(0, top + barH), ImVec2(W, H - top - barH));
  endPanel();
  drawModals();
  drawToasts();

  if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_Comma)) toggleSettings();
  tabShortcuts();
  if (!io.WantTextInput && !ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId)) {
    if (ImGui::IsKeyPressed(ImGuiKey_RightArrow) || ImGui::IsKeyPressed(ImGuiKey_PageDown)) stepSibling(1);
    if (ImGui::IsKeyPressed(ImGuiKey_LeftArrow) || ImGui::IsKeyPressed(ImGuiKey_PageUp)) stepSibling(-1);
    if (ImGui::IsKeyPressed(ImGuiKey_F, false)) {
      if (viewer_.uvOpen && viewer_.setId == 0) viewer_.uvScale = 0.0f;  // (the UVs: the whole square)
      else frameViewer();
    }
    if (ImGui::IsKeyPressed(ImGuiKey_G, false)) viewer_.grid = !viewer_.grid, uiStateDirtyAt_ = ImGui::GetTime();
    if (ImGui::IsKeyPressed(ImGuiKey_M, false)) viewer_.materials = !viewer_.materials, uiStateDirtyAt_ = ImGui::GetTime();
    if (ImGui::IsKeyPressed(ImGuiKey_U, false) && !io.KeyCtrl) setUvOpen(!viewer_.uvOpen);
    const ImGuiKey shadeKeys[3] = {ImGuiKey_1, ImGuiKey_2, ImGuiKey_3};
    const Shading shadeModes[3] = {Shading::Solid, Shading::SolidWire, Shading::Render};
    for (int i = 0; i < 3; ++i) {
      if (ImGui::IsKeyPressed(shadeKeys[i], false) && !ImGui::GetIO().KeyCtrl) {
        viewer_.shading = shadeModes[i];
        uiStateDirtyAt_ = ImGui::GetTime();
      }
    }
  }
  thumbs_->endFrame();
  if (uiStateDirtyAt_ > 0.0 && ImGui::GetTime() - uiStateDirtyAt_ > 1.0) saveUiState();
}

void App::drawViewerModeBar(ImVec2 pos, ImVec2 size) {
  beginPanel("##viewerBar", pos, size, col::bg0);
  ImDrawList* dl = ImGui::GetWindowDrawList();
  dl->AddLine(ImVec2(pos.x, pos.y + size.y - 1), ImVec2(pos.x + size.x, pos.y + size.y - 1), col::line);
  const float cy = pos.y + size.y * 0.5f;
  const float b = px(28);

  // Previous / next model in the folder.
  float x = pos.x + px(12);
  const bool many = siblings_.size() > 1;
  ImGui::SetCursorScreenPos(ImVec2(x, cy - b * 0.5f));
  if (iconButton("##prev", Icon::ChevronLeft, b, false, "Previous in the folder  (Left)", many)) stepSibling(-1);
  x += b + px(2);
  ImGui::SetCursorScreenPos(ImVec2(x, cy - b * 0.5f));
  if (iconButton("##next", Icon::ChevronRight, b, false, "Next in the folder  (Right)", many)) stepSibling(1);
  x += b + px(8);
  if (many) {
    int i = 0;
    const std::string cur = lower(viewer_.path);
    for (size_t k = 0; k < siblings_.size(); ++k) {
      if (lower(siblings_[k]) == cur) i = static_cast<int>(k);
    }
    char buf[32];
    std::snprintf(buf, sizeof buf, "%d / %zu", i + 1, siblings_.size());
    dl->AddText(fonts.mono, monoSize(), ImVec2(x, cy - px(6)), col::text3, buf);
    x += fonts.mono->CalcTextSizeA(monoSize(), FLT_MAX, 0, buf).x + px(16);
  }

  // Right side: what can be done with it.
  float rx = pos.x + size.x - px(4);
  auto action = [&](const char* label, Icon icon, bool primary) {
    const float w = fonts.sans->CalcTextSizeA(textSize(), FLT_MAX, 0, label).x + px(44);
    rx -= w + px(8);
    ImGui::SetCursorScreenPos(ImVec2(rx, cy - px(15)));
    return button(label, primary, w, icon, true);
  };
  const Asset* inLib = lib_.findByPath(viewer_.path);
  const bool inLibrary = inLib && !inLib->hidden;
  if (inLibrary) {
    // Right of it: to the model in the library (selected, scrolled to).
    rx -= b + px(8);
    ImGui::SetCursorScreenPos(ImVec2(rx, cy - b * 0.5f));
    if (iconButton("##goToLibrary", Icon::External, b, false, "Go to it in the library")) {
      const int64_t id = inLib->id;
      activateTab(-1);
      source_ = Source{};  // (All Models, nothing filtered out: it's in sight)
      search_[0] = 0;
      format_.clear();
      selectOnly(id);
      scrollToFocus_ = true;
    }
    const char* label = "In Library";
    const float w = fonts.sans->CalcTextSizeA(textSize(), FLT_MAX, 0, label).x + px(44);
    rx -= w + px(8);
    const ImVec2 p(rx, cy - px(15));
    dl->AddRect(p, ImVec2(p.x + w, p.y + px(30)), col::line, px(5));
    drawIcon(dl, Icon::Check, ImVec2(p.x + px(18), cy), px(12), col::text2);
    dl->AddText(fonts.sans, textSize(), ImVec2(p.x + px(30), cy - textSize() * 0.5f), col::text2, label);
    // Its library thumbnail from this view.
    const int64_t id = inLib->id;
    const bool can = canThumbFromView(id);
    if (action("Thumbnail from View", Icon::Frame, false) && can) thumbnailFromView(id);
    if (ImGui::IsItemHovered() && can) thumbFrameHint_ = true;
    if (customThumbs_.count(id)) {
      rx -= b + px(8);
      ImGui::SetCursorScreenPos(ImVec2(rx, cy - b * 0.5f));
      if (iconButton("##thumbReset", Icon::Refresh, b, false, "Back to the automatic thumbnail")) resetThumbnail(id);
    }
  } else if (action("Add to Library", Icon::Plus, true)) {
    FileEntry e;
    if (statFile(viewer_.path, e)) {
      lib_.addFile(e);
      toast("Added to the library");
    }
  }
  if (action("Show in Folder", Icon::Reveal, false)) revealInExplorer(viewer_.path);

  // The name, in what's left between (its numbers are in the view, bottom left).
  const float room = rx - x - px(16);
  const std::string name = pathU8(u8(viewer_.path).filename());
  textClipped(dl, fonts.sans, px(15), ImVec2(x, cy - px(15) * 0.5f), col::text, name.c_str(), room);
  endPanel();
}

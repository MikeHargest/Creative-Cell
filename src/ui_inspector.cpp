// The right panel: the focused model in 3D, and what's known about it.
#include "app.h"  // (first: windows.h before GLFW)

#include <imgui_internal.h>

#include <GLFW/glfw3.h>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/type_ptr.hpp>

#include <algorithm>
#include <cmath>

#include "nav_cube.h"
#include "util.h"

using namespace ui;

namespace {
// A label over a value, in a dark card (the inspector's numbers).
void statCard(const char* label, const std::string& value, float width) {
  ImDrawList* dl = ImGui::GetWindowDrawList();
  const ImVec2 p = ImGui::GetCursorScreenPos();
  const float h = px(52);
  ImGui::Dummy(ImVec2(width, h));
  dl->AddRectFilled(p, ImVec2(p.x + width, p.y + h), col::bg2, px(6));
  dl->AddText(fonts.sans, px(12), ImVec2(p.x + px(10), p.y + px(8)), col::text3, label);
  textClipped(dl, fonts.mono, px(14), ImVec2(p.x + px(10), p.y + px(26)), col::text, value.c_str(), width - px(20));
}

void dimText(const char* text) {
  ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(col::text3));
  ImGui::TextUnformatted(text);
  ImGui::PopStyleColor();
}
}  // namespace

void App::drawInspector(ImVec2 pos, ImVec2 size) {
  beginPanel("##inspector", pos, size, col::bg0);
  ImDrawList* dl = ImGui::GetWindowDrawList();
  dl->AddLine(pos, ImVec2(pos.x, pos.y + size.y), col::line);
  const float minViewer = px(180), minInfo = px(160);
  const float viewerH =
      infoHidden_ ? size.y : std::clamp(size.y * viewerFrac_, minViewer, std::max(minViewer, size.y - minInfo));
  drawViewer(ImVec2(pos.x + 1, pos.y), ImVec2(size.x - 1, viewerH));
  // Fold / unfold the info: bottom middle of the view.
  {
    const ImVec2 bs(px(40), px(20));
    const ImVec2 b0(pos.x + (size.x - bs.x) * 0.5f, pos.y + viewerH - bs.y - px(8));
    dl->AddRectFilled(b0, ImVec2(b0.x + bs.x, b0.y + bs.y), IM_COL32(16, 16, 16, 220), px(6));
    ImGui::SetCursorScreenPos(b0);
    if (ImGui::InvisibleButton("##infoToggle", bs)) {
      infoHidden_ = !infoHidden_;
      uiStateDirtyAt_ = ImGui::GetTime();
    }
    const bool hov = ImGui::IsItemHovered();
    if (hov) dl->AddRectFilled(b0, ImVec2(b0.x + bs.x, b0.y + bs.y), col::bg3, px(6));
    drawIcon(dl, infoHidden_ ? Icon::ChevronUp : Icon::ChevronDown, ImVec2(b0.x + bs.x * 0.5f, b0.y + bs.y * 0.5f),
             px(12), hov ? col::text : col::text2);
    if (hov) tooltip(infoHidden_ ? "Show the details" : "Hide the details");
  }
  if (infoHidden_) {
    endPanel();
    return;
  }

  // Info below, scrolling.
  drawInfo(ImVec2(pos.x + 1, pos.y + viewerH), ImVec2(size.x - 1, size.y - viewerH));
  endPanel();

  // Between the view and the info.
  float frac = viewerFrac_ * size.y;
  if (splitter("##split_viewer", ImVec2(pos.x + 1, pos.y + viewerH - ui::px(2)), ImVec2(size.x - 1, ui::px(5)), false,
               frac, 1.0f, minViewer, size.y - minInfo)) {
    viewerFrac_ = std::clamp(frac / size.y, 0.15f, 0.9f);
    uiStateDirtyAt_ = ImGui::GetTime();
  }
}

// The details of what's shown: a model, several, a set; in the current window.
void App::drawInfo(ImVec2 pos, ImVec2 size) {
  ImGui::SetCursorScreenPos(pos);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(px(16), px(14)));
  ImGui::BeginChild("##info", size, ImGuiChildFlags_AlwaysUseWindowPadding);
  ImGui::PopStyleVar();
  const std::vector<int64_t> sel = selectedIds();
  const Asset* a = lib_.find(focused_);
  if (sel.size() > 1) {
    drawMultiInfo(sel);
  } else if (a && isSelected(a->id)) {
    drawAssetInfo(*a);
  } else if (viewer_.setId && lib_.findSet(viewer_.setId)) {
    drawSetInfo(viewer_.setId);
  } else {
    const ImVec2 avail = ImGui::GetContentRegionAvail();
    const char* t = previewDocked_ ? "Select a model to see it here" : "Select a model in the Library to see it here";
    const ImVec2 ts = fonts.sans->CalcTextSizeA(textSize(), FLT_MAX, 0, t);
    const ImVec2 p = ImGui::GetCursorScreenPos();
    ImGui::GetWindowDrawList()->AddText(fonts.sans, textSize(),
                                        ImVec2(p.x + (avail.x - ts.x) * 0.5f, p.y + px(30)), col::text3, t);
  }
  ImGui::EndChild();
}

ViewParams App::viewerParams(float aspect, float fovY) const {
  const Viewer& v = viewer_;
  const glm::vec3 eye = v.camera.position();
  const float dist = glm::length(eye - v.camera.target());
  const float r = v.mesh.valid() ? std::max(v.mesh.radius(), 1e-4f) : 1.0f;
  ViewParams p;
  p.view = v.camera.viewMatrix();
  const float nearZ = std::max(dist * 0.002f, r * 0.0005f);
  const float farZ = dist + r * 40.0f + v.gridStep * 400.0f;
  p.proj = glm::perspective(glm::radians(fovY), aspect, nearZ, farZ);
  p.shading = v.shading;
  p.ao = v.ao;
  // The solid views' matcap (0: Clay, or the picked one can't be read).
  const bool solidView = v.shading == Shading::Solid || v.shading == Shading::SolidWire;
  p.matcap = solidView && matcaps_ ? matcaps_->texture(v.matcap) : 0;
  p.materials = v.materials && v.mesh.hasMaterials();
  p.grid = v.grid && v.mesh.valid();
  p.floorY = v.floorY;
  p.gridStep = v.gridStep;
  p.soloPart = v.soloPart;
  if (viewerAnimated() && !v.anim.palette.empty()) {
    p.palette = v.anim.palette.data();
    p.paletteSize = static_cast<int>(v.anim.palette.size());
    p.poseSerial = v.anim.poseSerial;
  }
  // Render: a lighter floor, so the shadow on it reads.
  p.background = glm::vec3(v.shading == Shading::Render ? 0.15f : 0.043f);
  return p;
}

void App::drawViewer(ImVec2 pos, ImVec2 size) {
  const ImGuiIO& io = ImGui::GetIO();
  ImDrawList* dl = ImGui::GetWindowDrawList();
  const ImVec2 end(pos.x + size.x, pos.y + size.y);
  Viewer& v = viewer_;
  v.camera.setFreeOrbit(v.freeOrbit);  // (a no-op unless it changed; a kept camera follows too)
  v.camera.update(io.DeltaTime);
  if (v.turntable && v.mesh.valid()) v.camera.orbit(-io.DeltaTime * 60.0f, 0.0f);
  updateViewerAnim(io.DeltaTime);
  // The preview shows the model, or its UV layout (a set: always the model).
  const bool uvMode = v.uvOpen && v.setId == 0;
  // An animated model: the timeline along the bottom; the overlays keep above it.
  // The timeline belongs to the 3D view: the UV layout has none.
  const float timelineH = (viewerAnimated() && !uvMode) ? px(64) : 0.0f;
  const float bottom = end.y - timelineH;

  // Input over the whole view (the overlays are drawn later and win).
  ImGui::SetCursorScreenPos(pos);
  ImGui::SetNextItemAllowOverlap();
  ImGui::InvisibleButton("##view", size,
                         ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonRight |
                             ImGuiButtonFlags_MouseButtonMiddle);
  const bool hovered = ImGui::IsItemHovered();
  const bool active = ImGui::IsItemActive();
  if (active && !uvMode) {
    const ImVec2 d = io.MouseDelta;
    if (ImGui::IsMouseDown(ImGuiMouseButton_Left) && !io.KeyShift) {
      v.camera.orbit(d.x, d.y);
      v.turntable = false;
    } else if (ImGui::IsMouseDown(ImGuiMouseButton_Right) || ImGui::IsMouseDown(ImGuiMouseButton_Middle) ||
               (ImGui::IsMouseDown(ImGuiMouseButton_Left) && io.KeyShift)) {
      v.camera.pan(d.x, d.y);
    }
  }
  if (!uvMode && hovered && io.MouseWheel != 0.0f) v.camera.dolly(-io.MouseWheel * 0.15f);
  if (!uvMode && hovered && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) && v.mesh.valid()) {
    frameViewer();
  }

  // The picture.
  const float fbScale = io.DisplayFramebufferScale.x > 0.0f ? io.DisplayFramebufferScale.x : 1.0f;
  const int w = std::max(1, static_cast<int>(size.x * fbScale)), h = std::max(1, static_cast<int>(size.y * fbScale));
  if (!uvMode) v.viewW = w, v.viewH = h;
  v.aspect = static_cast<float>(w) / h;
  if (v.reframe && v.mesh.valid()) {
    v.reframe = false;
    frameViewer();
  }
  if (uvMode) {
    // The UV layout: a drag pans (any button), the wheel zooms about the
    // cursor, a double-click shows the whole square.
    if (v.uvScale <= 0.0f) {
      v.uvScale = std::min(w, h) * 0.86f;
      v.uvCenter = glm::vec2(0.5f);
    }
    if (active) {
      v.uvCenter.x -= io.MouseDelta.x * fbScale / v.uvScale;
      v.uvCenter.y += io.MouseDelta.y * fbScale / v.uvScale;
    }
    if (hovered && io.MouseWheel != 0.0f) {
      const glm::vec2 m((io.MousePos.x - (pos.x + size.x * 0.5f)) * fbScale,
                        -(io.MousePos.y - (pos.y + size.y * 0.5f)) * fbScale);
      const glm::vec2 under = v.uvCenter + m / v.uvScale;
      v.uvScale = std::clamp(v.uvScale * std::pow(1.2f, io.MouseWheel), 8.0f, 1.0e7f);
      v.uvCenter = under - m / v.uvScale;
    }
    if (hovered && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) v.uvScale = 0.0f;
    const GLuint picture = v.uvPicture >= 0 && v.uvPicture < static_cast<int>(v.mesh.textures.size())
                               ? v.mesh.textures[v.uvPicture]
                               : 0;
    std::vector<float> uvSig = {static_cast<float>(w), static_cast<float>(h), v.uvCenter.x, v.uvCenter.y, v.uvScale,
                                static_cast<float>(v.hoverPart), static_cast<float>(v.soloPart),
                                static_cast<float>(picture), static_cast<float>(v.mesh.serial % 1000000),
                                v.mesh.valid() ? 1.0f : 0.0f};
    if (uvSig != v.uvSig || v.uvTarget.width() != w || v.uvTarget.height() != h || !v.uvTarget.texture()) {
      if (v.uvTarget.resize(w, h, 4)) {
        v.uvSig = std::move(uvSig);
        UvViewParams p;
        p.center = v.uvCenter;
        p.scale = v.uvScale;
        p.width = w;
        p.height = h;
        p.highlightPart = v.hoverPart;
        p.soloPart = v.soloPart;
        p.texture = picture;
        v.uvTarget.bind();
        renderer_.drawUv(v.mesh, p);
        v.uvTarget.resolve();
        v.drawnAt.push_back(ImGui::GetTime());
        glViewport(0, 0, static_cast<int>(io.DisplaySize.x * fbScale), static_cast<int>(io.DisplaySize.y * fbScale));
      }
    }
    if (v.uvTarget.texture()) {
      dl->AddImage(static_cast<ImTextureID>(v.uvTarget.texture()), pos, end, ImVec2(0, 1), ImVec2(1, 0));
    }
  }
  // Drawn again only when something it shows changed: a still view of a
  // heavy model costs nothing.
  const glm::mat4 viewM = v.camera.viewMatrix();
  std::vector<float> sig(glm::value_ptr(viewM), glm::value_ptr(viewM) + 16);
  // The solid views' matcap (0: Clay, or the picked one can't be read).
  const bool solidView = v.shading == Shading::Solid || v.shading == Shading::SolidWire;
  const GLuint matcapTex = solidView && matcaps_ ? matcaps_->texture(v.matcap) : 0;
  sig.push_back(matcapTex ? static_cast<float>(matcaps_->textureSerial(v.matcap) % 1000000) : -1.0f);
  const bool materials = v.materials && v.mesh.hasMaterials();
  for (float f : {static_cast<float>(w), static_cast<float>(h), static_cast<float>(v.shading), v.grid ? 1.0f : 0.0f,
                  v.ao ? 1.0f : 0.0f, materials ? 1.0f : 0.0f, static_cast<float>(v.hoverPart),
                  static_cast<float>(v.soloPart), v.floorY,
                  v.gridStep, static_cast<float>(v.mesh.serial), static_cast<float>(v.anim.poseSerial % 1000000)}) {
    sig.push_back(f);
  }
  // Uncapped (Settings > Viewer): drawn every frame, to see how fast it can go.
  if (!uvMode) viewerDrawnFrame_ = ImGui::GetFrameCount();
  const bool fresh = !uncappedFps_ && sig == v.drawnSig && v.target.texture() && v.target.width() == w &&
                     v.target.height() == h;
  if (uvMode) {
    // (the model's picture waits: drawn again on the way back)
  } else if (fresh) {
    dl->AddImage(static_cast<ImTextureID>(v.target.texture()), pos, end, ImVec2(0, 1), ImVec2(1, 0));
  } else if (v.target.resize(w, h, 8)) {
    v.drawnSig = std::move(sig);
    ViewParams p = viewerParams(static_cast<float>(w) / h);
    p.highlightPart = v.hoverPart;
    // The GPU's time for the draw: time stamps around it (the last one's
    // still unread: this draw isn't measured).
    const bool timed = glx::GenQueries && glx::QueryCounter && glx::GetQueryObjectui64v && !v.gpuPending;
    if (timed && !v.gpuQueries[0]) glx::GenQueries(2, v.gpuQueries);
    if (timed) glx::QueryCounter(v.gpuQueries[0], GL_TIMESTAMP);
    v.target.bind();
    renderer_.draw(v.mesh, p);
    v.target.resolve();
    if (timed) {
      glx::QueryCounter(v.gpuQueries[1], GL_TIMESTAMP);
      v.gpuPending = true;
    }
    v.drawnAt.push_back(ImGui::GetTime());
    glViewport(0, 0, static_cast<int>(io.DisplaySize.x * fbScale), static_cast<int>(io.DisplaySize.y * fbScale));
    dl->AddImage(static_cast<ImTextureID>(v.target.texture()), pos, end, ImVec2(0, 1), ImVec2(1, 0));
  }
  dl->AddLine(ImVec2(pos.x, end.y - 1), ImVec2(end.x, end.y - 1), col::line);
  // The thumbnail button hovered: the square it takes (the middle of the
  // picture), the rest dimmed.
  if (thumbFrameHint_ && !uvMode && v.mesh.valid()) {
    const float s = std::min(size.x, size.y);
    const ImVec2 q0(pos.x + (size.x - s) * 0.5f, pos.y + (size.y - s) * 0.5f), q1(q0.x + s, q0.y + s);
    const ImU32 dim = IM_COL32(0, 0, 0, 140);
    dl->AddRectFilled(pos, ImVec2(end.x, q0.y), dim);
    dl->AddRectFilled(ImVec2(pos.x, q1.y), end, dim);
    dl->AddRectFilled(ImVec2(pos.x, q0.y), ImVec2(q0.x, q1.y), dim);
    dl->AddRectFilled(ImVec2(q1.x, q0.y), ImVec2(end.x, q1.y), dim);
    dl->AddRect(q0, q1, IM_COL32(255, 255, 255, 160), 0.0f, px(1.0f));
  }
  thumbFrameHint_ = false;
  // The measured draw, once the GPU has done it (never waited for).
  if (v.gpuPending) {
    unsigned long long ready = 0;
    glx::GetQueryObjectui64v(v.gpuQueries[1], GL_QUERY_RESULT_AVAILABLE, &ready);
    if (ready) {
      unsigned long long t0 = 0, t1 = 0;
      glx::GetQueryObjectui64v(v.gpuQueries[0], GL_QUERY_RESULT, &t0);
      glx::GetQueryObjectui64v(v.gpuQueries[1], GL_QUERY_RESULT, &t1);
      v.gpuMs = t1 > t0 ? static_cast<float>((t1 - t0) / 1.0e6) : 0.0f;
      v.gpuPending = false;
    }
  }
  while (!v.drawnAt.empty() && ImGui::GetTime() - v.drawnAt.front() > 1.0) v.drawnAt.pop_front();

  // Center: loading / error / nothing.
  const ImVec2 c((pos.x + end.x) * 0.5f, (pos.y + end.y) * 0.5f);
  auto centerText = [&](const char* text, float dy, ImU32 color) {
    const ImVec2 ts = fonts.sans->CalcTextSizeA(textSize(), FLT_MAX, 0, text);
    dl->AddText(fonts.sans, textSize(), ImVec2(c.x - ts.x * 0.5f, c.y + dy), color, text);
  };
  if (v.loading && ImGui::GetTime() - v.loadStarted > 0.12) {
    const float t = static_cast<float>(ImGui::GetTime());
    for (int i = 0; i < 3; ++i) {
      const int alpha = 80 + static_cast<int>(150 * std::max(0.0f, std::sin(t * 5.0f - i * 0.8f)));
      dl->AddCircleFilled(ImVec2(c.x + (i - 1) * px(12), c.y - px(6)), px(3), IM_COL32(230, 230, 230, alpha));
    }
    // A set: how many of its models are read.
    std::string label = "Loading";
    if (v.setId && v.setLoadTotal > 1 && v.setLoadDone) {
      label += "  " + formatCount(v.setLoadDone->load()) + " / " + formatCount(v.setLoadTotal);
    }
    centerText(label.c_str(), px(8), col::text3);
  } else if (!v.error.empty()) {
    drawIcon(dl, Icon::Warning, ImVec2(c.x, c.y - px(16)), px(22), col::text3);
    centerText(v.error.c_str(), px(4), col::text2);
  } else if (!v.mesh.valid() && v.assetId == 0 && v.setId == 0) {
    drawIcon(dl, Icon::Box, ImVec2(c.x, c.y - px(14)), px(30), IM_COL32(60, 60, 60, 255));
    centerText("No model selected", px(14), col::text3);
  } else if (uvMode && v.mesh.valid() && !v.mesh.hasUvLayout()) {
    centerText(v.uvRequested ? "This model has no UVs" : "Loading the UVs", px(-8), col::text3);
  }

  if (!v.mesh.valid()) return;

  // Overlays: what the preview shows (the model or its UVs), under it the
  // shading (or the UVs' texture), then the outliner (top left); the cube
  // with the view tools under it (top right).
  const float chipH = px(24);
  float rowY = pos.y + px(10);
  // (the bar's dark back, behind chips laid out from `b0`, `width` wide)
  auto barBack = [&](ImVec2 b0, float width) {
    dl->AddRectFilled(ImVec2(b0.x - px(3), b0.y - px(3)), ImVec2(b0.x + width + px(3), b0.y + chipH + px(3)),
                      IM_COL32(16, 16, 16, 220), px(7));
  };
  auto chipW = [&](const char* label) { return fonts.sans->CalcTextSizeA(smallSize(), FLT_MAX, 0, label).x + px(16); };
  if (v.setId == 0) {
    const ImVec2 b0(pos.x + px(10), rowY);
    barBack(b0, chipW("MODEL") + chipW("UV"));
    ImGui::SetCursorScreenPos(b0);
    if (chip("MODEL", !uvMode, chipH)) setUvOpen(false);
    if (ImGui::IsItemHovered()) tooltip("The model in 3D  (U: the model / its UVs)");
    ImGui::SameLine(0, 0);
    if (chip("UV", uvMode, chipH)) setUvOpen(true);
    if (ImGui::IsItemHovered()) tooltip("The UV layout: drag to move, wheel to zoom, double-click: the whole square  (U)");
    rowY += chipH + px(10);
  }
  // The UVs: which of the model's textures is under them (a click on the lit one: none).
  if (uvMode) {
    std::vector<int> pics;
    for (size_t i = 0; i < v.mesh.textures.size() && v.mesh.uvVbo; ++i) {
      if (v.mesh.textures[i]) pics.push_back(static_cast<int>(i));
    }
    if (!pics.empty()) {
      std::vector<std::string> labels;
      float total = 0.0f;
      for (size_t k = 0; k < pics.size(); ++k) {
        labels.push_back(pics.size() == 1 ? std::string("TEXTURE") : "TEXTURE " + std::to_string(k + 1));
        total += chipW(labels.back().c_str());
      }
      const ImVec2 b0(pos.x + px(10), rowY);
      barBack(b0, total);
      ImGui::SetCursorScreenPos(b0);
      for (size_t k = 0; k < pics.size(); ++k) {
        if (k) ImGui::SameLine(0, 0);
        ImGui::PushID(static_cast<int>(k));
        const bool on = v.uvPicture == pics[k];
        if (chip(labels[k].c_str(), on, chipH)) v.uvPicture = on ? -1 : pics[k];
        if (ImGui::IsItemHovered()) tooltip(on ? "The texture under the UVs (click: none)" : "This texture under the UVs");
        ImGui::PopID();
      }
      rowY += chipH + px(10);
    }
  }
  ImGui::SetCursorScreenPos(ImVec2(pos.x + px(10), rowY));
  if (!uvMode) {
    const ImVec2 b0 = ImGui::GetCursorScreenPos();
    // (Wire and Points are gone from the bar: the renderer still has them.)
    const char* names[] = {"SOLID", "EDGES", "RENDER"};
    const Shading modes[] = {Shading::Solid, Shading::SolidWire, Shading::Render};
    // AO: a switch for the solid views (Render always has it). Materials:
    // one for every view, when the model has any.
    const bool aoChip = v.shading == Shading::Solid || v.shading == Shading::SolidWire;
    const bool matChip = v.mesh.hasMaterials();
    const bool zChip = v.setId == 0;  // (a set: its models as their files are)
    const float sep = px(9);  // a divider before the switches
    float total = aoChip || matChip || zChip ? sep : 0.0f;
    if (zChip) total += checkChipWidth("Z UP");
    if (aoChip) total += checkChipWidth("AO");
    if (matChip) total += checkChipWidth("MATERIALS");
    for (const char* n : names) total += fonts.sans->CalcTextSizeA(smallSize(), FLT_MAX, 0, n).x + px(16);
    dl->AddRectFilled(ImVec2(b0.x - px(3), b0.y - px(3)), ImVec2(b0.x + total + px(3), b0.y + chipH + px(3)),
                      IM_COL32(16, 16, 16, 220), px(7));
    for (int i = 0; i < 3; ++i) {
      if (i) ImGui::SameLine(0, 0);
      if (chip(names[i], v.shading == modes[i], chipH)) {
        v.shading = modes[i];
        uiStateDirtyAt_ = ImGui::GetTime();
      }
      if (ImGui::IsItemHovered()) {
        const char* tips[] = {"Solid  (1)", "Solid with edges  (2)", "Render: sun, shadows, ambient occlusion  (3)"};
        tooltip(tips[i]);
      }
    }
    if (aoChip || matChip || zChip) {
      ImGui::SameLine(0, 0);
      const ImVec2 sp = ImGui::GetCursorScreenPos();
      dl->AddLine(ImVec2(sp.x + px(4), sp.y + px(6)), ImVec2(sp.x + px(4), sp.y + chipH - px(6)), col::line);
      ImGui::SetCursorScreenPos(ImVec2(sp.x + sep, sp.y));
    }
    if (matChip) {
      if (checkChip("MATERIALS", v.materials, chipH)) {
        v.materials = !v.materials;
        uiStateDirtyAt_ = ImGui::GetTime();
      }
      if (ImGui::IsItemHovered()) {
        char tip[96];
        std::snprintf(tip, sizeof tip, "The model's materials: colors and textures (%zu)  (M)", v.mesh.materials.size());
        tooltip(tip);
      }
      if (aoChip) ImGui::SameLine(0, 0);
    }
    if (aoChip) {
      if (checkChip("AO", v.ao, chipH)) {
        v.ao = !v.ao;
        uiStateDirtyAt_ = ImGui::GetTime();
      }
      if (ImGui::IsItemHovered()) tooltip("Ambient occlusion: creases and contacts darker");
    }
    if (zChip) {
      if (aoChip || matChip) ImGui::SameLine(0, 0);
      if (checkChip("Z UP", v.zUp, chipH)) setViewerZUp(!v.zUp);
      if (ImGui::IsItemHovered()) tooltip("Z up (CAD, most STL): the model turned to stand. Kept for this model");
    }
    // The FPS counter, right of the bar: the picture's redraws in the past
    // second ("—": a still picture, nothing drawn) and the GPU's time for one.
    // (Settings > Viewer turns it off.)
    if (showFps_) {
      char fps[64];
      const int n = static_cast<int>(v.drawnAt.size());
      int len = n > 0 ? std::snprintf(fps, sizeof fps, "%d FPS", n) : std::snprintf(fps, sizeof fps, "\xE2\x80\x94 FPS");
      if (v.gpuMs >= 0.0f) std::snprintf(fps + len, sizeof fps - len, "   %.1f ms GPU", v.gpuMs);
      const float fs = px(13);
      const ImVec2 tp(b0.x + total + px(14), b0.y + (chipH - fs) * 0.5f);
      dl->AddText(fonts.mono, fs, tp, col::text3, fps);
      const ImVec2 ts = fonts.mono->CalcTextSizeA(fs, FLT_MAX, 0, fps);
      if (ImGui::IsMouseHoveringRect(tp, ImVec2(tp.x + ts.x, tp.y + ts.y))) {
        tooltip(uncappedFps_
                    ? "Redraws of the view in the past second, uncapped (Settings > Viewer), and the GPU's time for one"
                    : "Redraws of the view in the past second (\xE2\x80\x94 when the picture is still: the app draws "
                      "only when something changes), and the GPU's time for the last one.\nSettings > Viewer: "
                      "uncapped, or off");
      }
    }
    rowY += chipH + px(10);
  }
  // Outliner: the model's meshes, under the shading; hover lights one up, a
  // click shows only it.
  v.hoverPart = -1;
  const float outlinerTop = rowY;
  const float outlinerBottom = bottom - px(12);
  if (v.mesh.parts.size() > 1 && outlinerBottom - outlinerTop > px(40)) {
    const float headH = px(28), rowH = px(24);
    const bool open = !(infoFolded_ & 8);
    const float listH = open ? std::min(rowH * v.mesh.parts.size() + px(4), outlinerBottom - outlinerTop - headH - px(8))
                             : 0.0f;
    ImGui::SetCursorScreenPos(ImVec2(pos.x + px(7), outlinerTop));
    ImGui::PushStyleColor(ImGuiCol_ChildBg, IM_COL32(16, 16, 16, 220));
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, px(7));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(px(3), px(3)));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, 0));
    ImGui::BeginChild("##outliner", ImVec2(std::min(px(240), size.x * 0.45f), headH + listH + px(6)),
                      ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    char header[64];
    std::snprintf(header, sizeof header, "MESHES  %zu", v.mesh.parts.size());
    bool nowOpen = open;
    foldHeader(header, nowOpen);
    if (nowOpen != open) {
      infoFolded_ ^= 8;
      uiStateDirtyAt_ = ImGui::GetTime();
    }
    if (open) {
      ImGui::PushStyleColor(ImGuiCol_ChildBg, IM_COL32(0, 0, 0, 0));
      ImGui::BeginChild("##outlinerList", ImVec2(0, listH), 0);
      ImDrawList* odl = ImGui::GetWindowDrawList();
      const float w = ImGui::GetContentRegionAvail().x;
      for (size_t i = 0; i < v.mesh.parts.size(); ++i) {
        const RenderMesh::Part& part = v.mesh.parts[i];
        ImGui::PushID(static_cast<int>(i));
        const ImVec2 p = ImGui::GetCursorScreenPos();
        const bool solo = v.soloPart == static_cast<int>(i);
        ImGui::InvisibleButton("##part", ImVec2(w, rowH));
        const bool hov = ImGui::IsItemHovered();
        if (hov) v.hoverPart = static_cast<int>(i);
        if (ImGui::IsItemClicked()) v.soloPart = solo ? -1 : static_cast<int>(i);
        if (hov) tooltip(solo ? "Click: show all" : "Click: show only this one");
        if (solo || hov) odl->AddRectFilled(p, ImVec2(p.x + w, p.y + rowH), solo ? col::bg4 : col::bg3, px(5));
        drawIcon(odl, Icon::Layers, ImVec2(p.x + px(13), p.y + rowH * 0.5f), px(12), solo ? col::text : col::text3);
        const std::string tris = formatCount(part.indexCount / 3);
        const float tw = fonts.mono->CalcTextSizeA(px(13), FLT_MAX, 0, tris.c_str()).x;
        textClipped(odl, fonts.sans, px(13), ImVec2(p.x + px(26), p.y + (rowH - px(13)) * 0.5f),
                    solo || hov ? col::text : col::text2, part.name.empty() ? "(unnamed)" : part.name.c_str(),
                    w - px(40) - tw);
        odl->AddText(fonts.mono, px(13), ImVec2(p.x + w - tw - px(8), p.y + (rowH - px(13)) * 0.5f), col::text3,
                     tris.c_str());
        ImGui::PopID();
      }
      ImGui::EndChild();
      ImGui::PopStyleColor();
    }
    ImGui::EndChild();
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor();
  }
  if (uvMode) {
    // The UVs: one tool, top right (no cube: the view is flat).
    const float b = px(28);
    const ImVec2 b0(end.x - px(8) - px(84) * 0.5f - b * 0.5f, pos.y + px(10));
    dl->AddRectFilled(ImVec2(b0.x - px(3), b0.y - px(3)), ImVec2(b0.x + b + px(3), b0.y + b + px(3)),
                      IM_COL32(16, 16, 16, 220), px(7));
    ImGui::SetCursorScreenPos(b0);
    if (iconButton("##uvFit", Icon::Frame, b, false, "The whole square  (F, double-click)")) v.uvScale = 0.0f;
  } else {
    // A column centred under the cube.
    const float b = px(28);
    const ImVec2 b0(end.x - px(8) - px(84) * 0.5f - b * 0.5f, pos.y + px(8) + px(84) + px(6));
    // (Full window has no button here: F11, Esc to come back.)
    dl->AddRectFilled(ImVec2(b0.x - px(3), b0.y - px(3)), ImVec2(b0.x + b + px(3), b0.y + 4 * b + px(3)),
                      IM_COL32(16, 16, 16, 220), px(7));
    int slot = 0;
    auto next = [&]() { ImGui::SetCursorScreenPos(ImVec2(b0.x, b0.y + b * slot++)); };
    next();
    if (iconButton("##frame", Icon::Frame, b, false, "Frame the model  (F, double-click)")) {
      frameViewer();
    }
    next();
    if (iconButton("##gridToggle", Icon::Grid, b, v.grid, "Floor grid  (G)")) {
      v.grid = !v.grid;
      uiStateDirtyAt_ = ImGui::GetTime();
    }
    next();
    if (iconButton("##turn", Icon::Refresh, b, v.turntable, "Turntable")) v.turntable = !v.turntable;
    next();
    {
      // Free orbit: a ball with a tilted ring (a gyroscope), lit when on.
      const ImVec2 p = ImGui::GetCursorScreenPos();
      if (ImGui::InvisibleButton("##freeOrbit", ImVec2(b, b))) {
        v.freeOrbit = !v.freeOrbit;
        uiStateDirtyAt_ = ImGui::GetTime();
      }
      const bool hov = ImGui::IsItemHovered(), held = ImGui::IsItemActive();
      if (v.freeOrbit || hov || held) {
        dl->AddRectFilled(p, ImVec2(p.x + b, p.y + b), v.freeOrbit || held ? col::bg4 : col::bg3, px(5));
      }
      const ImU32 c = v.freeOrbit || hov ? col::text : col::text2;
      const ImVec2 cc(p.x + b * 0.5f, p.y + b * 0.5f);
      dl->AddCircle(cc, px(6.5f), c, 0, px(1.3f));
      dl->AddEllipse(cc, ImVec2(px(10), px(3.5f)), c, -0.5f, 0, px(1.3f));
      if (hov) {
        tooltip(v.freeOrbit ? "Free orbit: turns over the top and rolls, like ZBrush / CAD  (click: keep the floor level)"
                            : "Turntable orbit: the floor stays level  (click: free orbit, like ZBrush / CAD)");
      }
    }
  }
  // Size of the grid cell and the triangle count, bottom right.
  {
    char buf[96];
    const Asset* a = lib_.find(v.assetId);
    const bool metric = a ? a->metric : viewer_.statsValid && viewer_.stats.metric;
    const float fs = px(13);
    if (viewerOnly_) {
      // A file tab: the model's numbers bottom left, the grid cell bottom right.
      std::snprintf(buf, sizeof buf, "grid %s", formatLength(v.gridStep, metric).c_str());
      std::string meta = formatBytes(v.fileSize);
      if (v.statsValid) {
        const ModelStats& s = v.stats;
        meta = formatCount(s.triangles) + " tris   " + formatCount(s.parts) + (s.parts == 1 ? " mesh   " : " meshes   ") +
               formatLength(s.size.x, s.metric) + " x " + formatLength(s.size.y, s.metric) + " x " +
               formatLength(s.size.z, s.metric) + "   " + meta;
      }
      const ImVec2 ms = fonts.mono->CalcTextSizeA(fs, FLT_MAX, 0, meta.c_str());
      dl->AddText(fonts.mono, fs, ImVec2(pos.x + px(12), bottom - ms.y - px(12)), col::text3, meta.c_str());
    } else {
      std::snprintf(buf, sizeof buf, "%s tris   grid %s",
                    formatCount(static_cast<int64_t>(v.mesh.indexCount / 3)).c_str(),
                    formatLength(v.gridStep, metric).c_str());
    }
    // (the UVs: no floor grid to tell the size of)
    if (uvMode) {
      if (viewerOnly_) buf[0] = 0;
      else std::snprintf(buf, sizeof buf, "%s tris", formatCount(static_cast<int64_t>(v.mesh.indexCount / 3)).c_str());
    }
    const ImVec2 ts = fonts.mono->CalcTextSizeA(fs, FLT_MAX, 0, buf);
    dl->AddText(fonts.mono, fs, ImVec2(end.x - ts.x - px(12), bottom - ts.y - px(12)), col::text3, buf);
  }
  if (!uvMode) {
    const float cube = px(84);
    navCube("##cube", ImVec2(end.x - cube - px(8), pos.y + px(8)), cube, v.camera.viewMatrix(), v.camera);
  }
  if (timelineH > 0.0f) drawTimeline(ImVec2(pos.x, bottom), size.x);
}

void App::drawAssetInfo(const Asset& a) {
  ImDrawList* dl = ImGui::GetWindowDrawList();
  const float w = ImGui::GetContentRegionAvail().x;
  // A section's header; returns whether it's unfolded (`button`: its + was clicked).
  auto section = [&](const char* label, int bit, bool* button = nullptr, const char* tip = nullptr) {
    bool open = !(infoFolded_ & bit);
    const bool clicked = foldHeader(label, open, Icon::Plus, button != nullptr, tip);
    if (button) *button = clicked;
    if (open != !(infoFolded_ & bit)) {
      infoFolded_ ^= bit;
      uiStateDirtyAt_ = ImGui::GetTime();
    }
    return open;
  };

  // Name and kind.
  ImGui::PushFont(nullptr, px(16));
  ImGui::PushTextWrapPos(0.0f);
  ImGui::TextUnformatted(a.name.c_str());
  ImGui::PopTextWrapPos();
  ImGui::PopFont();
  {
    std::string kind = a.ext;
    for (char& ch : kind) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    mono("%s  \xC2\xB7  %s", kind.c_str(), formatBytes(a.size).c_str());
  }
  // Path: a click copies it.
  {
    const ImVec2 p = ImGui::GetCursorScreenPos();
    ImGui::InvisibleButton("##path", ImVec2(w, px(18)));
    const bool hov = ImGui::IsItemHovered();
    textClipped(dl, fonts.mono, px(13), ImVec2(p.x, p.y + px(2)), hov ? col::text2 : col::text3, a.path.c_str(), w);
    if (hov) tooltip((a.path + "\n\nClick to copy").c_str());
    if (ImGui::IsItemClicked()) {
      ImGui::SetClipboardText(a.path.c_str());
      toast("Path copied");
    }
  }
  ImGui::Dummy(ImVec2(0, px(4)));

  // Actions.
  // (Opening in the default app: Enter, or a double-click on the card.)
  const float bw = w - px(8) - px(34);
  if (button("Show in Folder", false, bw, Icon::Reveal, true)) revealInExplorer(a.path);
  ImGui::SameLine(0, px(8));
  {
    const ImVec2 bp = ImGui::GetCursorScreenPos();
    dl->AddRect(bp, ImVec2(bp.x + px(34), bp.y + px(30)), col::line, px(5));
    if (iconButton("##more", Icon::Dots, px(30), false, "More")) ImGui::OpenPopup("##moreMenu");
  }
  if (ImGui::BeginPopup("##moreMenu")) {
    if (menuItem("Copy Path", Icon::Copy, "Ctrl+C")) ImGui::SetClipboardText(a.path.c_str());
    if (beginMenu("Add to Collection", Icon::Collection)) {
      collectionMenuItems({a.id});
      ImGui::EndMenu();
    }
    if (beginMenu("Add to Set", Icon::Layers)) {
      setMenuItems({a.id});
      ImGui::EndMenu();
    }
    ImGui::Separator();
    if (a.hidden) {
      if (menuItem("Restore", Icon::Refresh)) restoreFromTrash({a.id});
    } else if (menuItem("Move to Trash", Icon::Close, "Del")) {
      removeFromLibrary({a.id});
    }
    if (menuItem("Delete File...", Icon::Trash, "Shift+Del")) confirmDelete_ = {a.id};
    ImGui::EndPopup();
  }
  // The library's thumbnail from the view as it is now (its angle, shading,
  // AO, materials); a thumbnail set so: back to the automatic one.
  {
    const bool can = canThumbFromView(a.id);
    const bool custom = customThumbs_.count(a.id) != 0;
    const float tw = custom ? bw : w;
    ImGui::BeginDisabled(!can);
    if (button("Thumbnail from View", false, tw, Icon::Frame, true)) thumbnailFromView(a.id);
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
      if (can) thumbFrameHint_ = true;
      tooltip(can ? "The library's picture of this model: the view's middle square, as it's shown now"
                  : "Open the model in the view first");
    }
    if (custom) {
      ImGui::SameLine(0, px(8));
      const ImVec2 bp = ImGui::GetCursorScreenPos();
      dl->AddRect(bp, ImVec2(bp.x + px(34), bp.y + px(30)), col::line, px(5));
      if (iconButton("##thumbReset", Icon::Refresh, px(30), false, "Back to the automatic thumbnail")) {
        resetThumbnail(a.id);
      }
    }
  }
  ImGui::Dummy(ImVec2(0, px(6)));

  if (a.missing) {
    const ImVec2 p = ImGui::GetCursorScreenPos();
    dl->AddRect(p, ImVec2(p.x + w, p.y + px(62)), col::bg4, px(6));
    drawIcon(dl, Icon::Warning, ImVec2(p.x + px(18), p.y + px(20)), px(14), col::text2);
    dl->AddText(fonts.sans, textSize(), ImVec2(p.x + px(34), p.y + px(12)), col::text, "File missing");
    dl->AddText(fonts.sans, px(13), ImVec2(p.x + px(34), p.y + px(33)), col::text3, "Moved or deleted outside the app");
    ImGui::Dummy(ImVec2(w, px(70)));
    // Find it again / leave it out of the library.
    const float bw = std::floor((w - px(8)) * 0.5f);
    const bool busy = finding_.count(a.id) != 0;
    if (button(busy ? "Looking...##findInsp" : "Find File##findInsp", true, bw, Icon::Search, true) && !busy) {
      pendingFind_ = a.id;
    }
    ImGui::SameLine(0, px(8));
    if (button("Ignore##ignoreInsp", false, bw, Icon::Close, true)) pendingIgnore_ = a.id;
    ImGui::Dummy(ImVec2(w, px(6)));
  } else if (!a.error.empty()) {
    const ImVec2 p = ImGui::GetCursorScreenPos();
    dl->AddRect(p, ImVec2(p.x + w, p.y + px(62)), col::bg4, px(6));
    drawIcon(dl, Icon::Warning, ImVec2(p.x + px(18), p.y + px(20)), px(14), col::text2);
    dl->AddText(fonts.sans, textSize(), ImVec2(p.x + px(34), p.y + px(12)), col::text, "Couldn't read this file");
    textClipped(dl, fonts.sans, px(13), ImVec2(p.x + px(34), p.y + px(33)), col::text3, a.error.c_str(), w - px(44));
    ImGui::Dummy(ImVec2(w, px(70)));
  }

  // Numbers.
  if (section("GEOMETRY", 1)) {
    const float cw = (w - px(8)) * 0.5f;
    auto count = [](int64_t n) { return n >= 0 ? formatCount(n) : std::string("—"); };
    statCard("TRIANGLES", count(a.triangles), cw);
    ImGui::SameLine(0, px(8));
    statCard("VERTICES", count(a.vertices), cw);
    statCard("MESHES", count(a.parts), cw);
    ImGui::SameLine(0, px(8));
    statCard("MATERIALS", count(a.materials), cw);
    if (a.triangles >= 0) {
      const std::string dims = formatLength(a.dims.x, a.metric) + "  \xC3\x97  " + formatLength(a.dims.y, a.metric) +
                               "  \xC3\x97  " + formatLength(a.dims.z, a.metric);
      statCard(a.metric ? "SIZE  (X \xC3\x97 Y \xC3\x97 Z)" : "SIZE  (X \xC3\x97 Y \xC3\x97 Z, FILE UNITS)", dims, w);
    }
  }

  ImGui::Dummy(ImVec2(0, px(6)));
  if (section("FILE", 2)) {
    auto row = [&](const char* label, const std::string& value) {
      const ImVec2 p = ImGui::GetCursorScreenPos();
      ImGui::Dummy(ImVec2(w, px(24)));
      dl->AddText(fonts.sans, px(13), ImVec2(p.x + px(4), p.y + px(4)), col::text3, label);
      const float vw = fonts.mono->CalcTextSizeA(monoSize(), FLT_MAX, 0, value.c_str()).x;
      const float room = w - px(100);
      textClipped(dl, fonts.mono, monoSize(), ImVec2(p.x + w - std::min(vw, room) - px(4), p.y + px(4)), col::text2,
                  value.c_str(), room);
    };
    row("Size on disk", formatBytes(a.size));
    row("Added", formatDate(a.added));
    row("Modified", formatDate(a.mtime));
    if (const WatchedFolder* f = lib_.folder(a.folderId)) {
      const size_t s = f->path.find_last_of('\\');
      row("Watched folder", s == std::string::npos ? f->path : f->path.substr(s + 1));
    }
  }

  // Collections.
  ImGui::Dummy(ImVec2(0, px(6)));
  bool addToCol = false;
  const bool colsOpen = section("COLLECTIONS", 4, &addToCol, "Add to a collection");
  if (addToCol) ImGui::OpenPopup("##addToCol");
  if (ImGui::BeginPopup("##addToCol")) {
    collectionMenuItems({a.id});
    ImGui::EndPopup();
  }
  const std::vector<int64_t> cols = lib_.collectionsOf(a.id);
  if (!colsOpen) {
  } else if (cols.empty()) {
    dimText("  In no collection");
  } else {
    float x = 0.0f;
    for (int64_t cid : cols) {
      std::string name;
      for (const Collection& c : lib_.collections()) {
        if (c.id == cid) name = c.name;
      }
      const float cwid = fonts.sans->CalcTextSizeA(smallSize(), FLT_MAX, 0, name.c_str()).x + px(36);
      if (x > 0.0f && x + cwid < w) {
        ImGui::SameLine(0, px(6));
      } else {
        x = 0.0f;
      }
      x += cwid + px(6);
      ImGui::PushID(static_cast<int>(cid));
      const ImVec2 p = ImGui::GetCursorScreenPos();
      ImGui::InvisibleButton("##chip", ImVec2(cwid - px(22), px(26)));
      const bool hov = ImGui::IsItemHovered();
      if (ImGui::IsItemClicked()) source_ = Source{SourceKind::Collection, cid, ""};
      if (hov) tooltip("Show this collection");
      dl->AddRectFilled(p, ImVec2(p.x + cwid, p.y + px(26)), hov ? col::bg3 : col::bg2, px(13));
      dl->AddRect(p, ImVec2(p.x + cwid, p.y + px(26)), col::line, px(13));
      dl->AddText(fonts.sans, smallSize(), ImVec2(p.x + px(12), p.y + px(6)), col::text, name.c_str());
      ImGui::SameLine(0, 0);
      if (iconButton("##rm", Icon::Close, px(22), false, "Remove from this collection")) {
        lib_.removeFromCollection(cid, {a.id});
      }
      ImGui::PopID();
    }
  }

  ImGui::Dummy(ImVec2(0, px(10)));
}

// A set shown in the view: its name, what's in it, and the way into it.
void App::drawSetInfo(int64_t setId) {
  const ModelSet* s = lib_.findSet(setId);
  if (!s) return;
  const float w = ImGui::GetContentRegionAvail().x;
  const std::vector<int64_t> members = lib_.setMembers(setId);
  int64_t bytes = 0;
  for (int64_t id : members) {
    if (const Asset* a = lib_.find(id)) bytes += a->size;
  }
  ImGui::PushFont(nullptr, px(16));
  ImGui::TextUnformatted(s->name.c_str());
  ImGui::PopFont();
  dimText(s->inPlace ? ("Set of " + std::to_string(members.size()) + " parts of one model, put together where they are")
                           .c_str()
                     : ("Set of " + std::to_string(members.size()) + (members.size() == 1 ? " model" : " models") +
                        ", laid out side by side in the view")
                           .c_str());
  if (s->inPlace) dimText("Pick several parts (Ctrl / Shift) to see just them.");
  ImGui::Dummy(ImVec2(0, px(6)));
  const float cw = (w - px(8)) * 0.5f;
  statCard("TOTAL TRIANGLES", viewer_.statsValid ? formatCount(viewer_.stats.triangles) : std::string("—"), cw);
  ImGui::SameLine(0, px(8));
  statCard("TOTAL SIZE", formatBytes(bytes), cw);
  if (viewer_.statsValid) {
    char buf[96];
    const glm::vec3 d = viewer_.stats.size;
    std::snprintf(buf, sizeof buf, "%.2f x %.2f x %.2f", d.x, d.y, d.z);
    statCard(s->inPlace ? (viewer_.stats.metric ? "SIZE (M)" : "SIZE (FILE UNITS)")
                        : (viewer_.stats.metric ? "LAYOUT SIZE (M)" : "LAYOUT SIZE (FILE UNITS)"),
             buf, w);
  }
  ImGui::Dummy(ImVec2(0, px(6)));
  const bool inside = source_.kind == SourceKind::Set && source_.id == setId;
  if (!inside && button("Open Set", true, w, Icon::Layers, true)) {
    openSet(setId, source_.kind == SourceKind::Collection ? source_.id : 0);
  }
  if (!inside) ImGui::Dummy(ImVec2(0, px(2)));
  if (button("Rename...", false, w)) renameSet_ = setId;
}

void App::drawMultiInfo(const std::vector<int64_t>& ids) {
  ImDrawList* dl = ImGui::GetWindowDrawList();
  const float w = ImGui::GetContentRegionAvail().x;
  int64_t tris = 0, bytes = 0;
  int known = 0;
  for (int64_t id : ids) {
    if (const Asset* a = lib_.find(id)) {
      bytes += a->size;
      if (a->triangles >= 0) tris += a->triangles, ++known;
    }
  }
  ImGui::PushFont(nullptr, px(16));
  ImGui::Text("%s models selected", formatCount(static_cast<int64_t>(ids.size())).c_str());
  ImGui::PopFont();
  dimText("The view shows the last one clicked");
  ImGui::Dummy(ImVec2(0, px(6)));
  const float cw = (w - px(8)) * 0.5f;
  statCard("TOTAL TRIANGLES", known ? formatCount(tris) : std::string("—"), cw);
  ImGui::SameLine(0, px(8));
  statCard("TOTAL SIZE", formatBytes(bytes), cw);
  ImGui::Dummy(ImVec2(0, px(6)));
  if (source_.kind == SourceKind::Trash) {
    if (button("Restore", true, w, Icon::Refresh, true)) restoreFromTrash(ids);
    ImGui::Dummy(ImVec2(0, px(2)));
    if (button("Delete Files...", false, w, Icon::Trash, true)) confirmDelete_ = ids;
    (void)dl;
    return;
  }
  if (button("Merge into One  (Ctrl+M)", true, w, Icon::Layers, true)) {
    mergeAssets_ = ids;
    mergeOpen_ = true;
  }
  ImGui::Dummy(ImVec2(0, px(2)));
  if (button("Add to Collection", false, w, Icon::Collection, true)) ImGui::OpenPopup("##multiCol");
  if (ImGui::BeginPopup("##multiCol")) {
    collectionMenuItems(ids);
    ImGui::EndPopup();
  }
  ImGui::Dummy(ImVec2(0, px(2)));
  if (button("Make a Set  (Ctrl+G)", false, w, Icon::Layers, true)) newSetFrom(ids);
  ImGui::Dummy(ImVec2(0, px(2)));
  if (button("Move to Trash  (Del)", false, w, Icon::Close, true)) removeFromLibrary(ids);
  ImGui::Dummy(ImVec2(0, px(2)));
  if (button("Delete Files...", false, w, Icon::Trash, true)) confirmDelete_ = ids;
  (void)dl;
}

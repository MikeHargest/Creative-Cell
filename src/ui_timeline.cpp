// The animation under the 3D view: playback, and the timeline bar —
// a ruler in frames with the file's keyframes and the playhead (drag to
// scrub), the transport, the time, the clip, the speed, looping.
#include <glm/gtc/matrix_transform.hpp>

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdio>

#include "app.h"
#include "util.h"

using namespace ui;

void App::resetViewerAnim() {
  // Where this file's animation is left, for coming back to it.
  if (viewer_.anim.rig && !viewer_.path.empty()) {
    viewer_.animPlaces[lower(normalizePath(viewer_.path))] = {viewer_.anim.clip, viewer_.anim.time,
                                                              viewer_.anim.playing || (viewer_.anim.scrubbing && viewer_.anim.wasPlaying)};
  }
  // (speed and looping are the user's: they stay from model to model)
  const float speed = viewer_.anim.speed;
  const bool loop = viewer_.anim.loop;
  viewer_.anim = Viewer::Anim();
  viewer_.anim.speed = speed;
  viewer_.anim.loop = loop;
}

void App::updateViewerAnim(float dt) {
  Viewer::Anim& a = viewer_.anim;
  if (!viewerAnimated()) return;
  const Rig& rig = *a.rig;
  a.clip = std::clamp(a.clip, 0, static_cast<int>(rig.clips.size()) - 1);
  const double dur = rig.clips[a.clip].duration;
  if (a.playing && !a.scrubbing && dur > 0.0) {
    a.time += static_cast<double>(dt) * a.speed;
    if (a.time >= dur || a.time < 0.0) {
      if (a.loop) {
        a.time = std::fmod(a.time, dur);
        if (a.time < 0.0) a.time += dur;
      } else {
        a.time = std::clamp(a.time, 0.0, dur);
        a.playing = false;
      }
    }
  }
  a.time = std::clamp(a.time, 0.0, dur);
  if (a.clip == a.poseClip && a.time == a.poseTime && viewer_.zUp == a.poseZUp && !a.palette.empty()) return;
  evaluateRig(rig, a.clip, static_cast<float>(a.time), a.palette);
  if (viewer_.zUp) {
    // The mesh was turned to stand up (Z up -> Y up): the pose turns with it.
    const glm::mat4 r = glm::rotate(glm::mat4(1.0f), glm::radians(-90.0f), glm::vec3(1, 0, 0));
    const glm::mat4 ri = glm::transpose(r);
    for (glm::mat4& m : a.palette) m = r * m * ri;
  }
  a.poseClip = a.clip, a.poseTime = a.time, a.poseZUp = viewer_.zUp;
  ++a.poseSerial;
}

namespace {
std::string clockText(double seconds) {
  char buf[32];
  const int m = static_cast<int>(seconds / 60.0);
  std::snprintf(buf, sizeof buf, "%d:%05.2f", m, seconds - m * 60.0);
  return buf;
}
}  // namespace

void App::drawTimeline(ImVec2 pos, float width) {
  Viewer::Anim& a = viewer_.anim;
  if (!viewerAnimated()) return;
  const Rig& rig = *a.rig;
  const AnimClip& clip = rig.clips[std::clamp(a.clip, 0, static_cast<int>(rig.clips.size()) - 1)];
  const double dur = std::max(static_cast<double>(clip.duration), 1e-4);
  const double fps = rig.fps > 0.0f ? rig.fps : 30.0;
  const int lastFrame = std::max(1, static_cast<int>(std::lround(dur * fps)));
  const ImGuiIO& io = ImGui::GetIO();
  ImDrawList* dl = ImGui::GetWindowDrawList();
  const float h = px(64);
  const ImVec2 end(pos.x + width, pos.y + h);
  dl->AddRectFilled(pos, end, IM_COL32(14, 14, 14, 235));
  dl->AddLine(pos, ImVec2(end.x, pos.y), col::line);

  auto setTime = [&](double t) {
    a.time = std::clamp(t, 0.0, dur);
  };
  auto stepFrames = [&](int n) {
    a.playing = false;
    const double f = std::round(a.time * fps) + n;
    setTime(std::clamp(f, 0.0, static_cast<double>(lastFrame)) / fps);
  };
  auto togglePlay = [&]() {
    if (!a.playing && !a.loop && a.time >= dur - 1e-6) a.time = 0.0;  // (at the end: from the start)
    a.playing = !a.playing;
  };

  // --- the ruler: frames, the file's keys, the playhead ---
  const float padX = px(14);
  const float x0 = pos.x + padX, x1 = end.x - padX;
  const float rulerTop = pos.y + px(4), rulerBot = pos.y + px(28);
  const float trackW = std::max(x1 - x0, 1.0f);
  auto xOf = [&](double t) { return x0 + static_cast<float>(t / dur) * trackW; };
  ImGui::SetCursorScreenPos(ImVec2(x0 - px(6), rulerTop));
  ImGui::InvisibleButton("##scrub", ImVec2(trackW + px(12), rulerBot - rulerTop + px(4)));
  const bool scrubHover = ImGui::IsItemHovered();
  if (ImGui::IsItemActivated()) {
    a.wasPlaying = a.playing;
    a.playing = false;
    a.scrubbing = true;
  }
  if (ImGui::IsItemActive()) {
    // To a whole frame (Shift: between frames too).
    double t = std::clamp((io.MousePos.x - x0) / trackW, 0.0f, 1.0f) * dur;
    if (!io.KeyShift) t = std::round(t * fps) / fps;
    setTime(t);
  }
  if (ImGui::IsItemDeactivated()) {
    a.scrubbing = false;
    a.playing = a.wasPlaying;
  }
  dl->AddRectFilled(ImVec2(x0, rulerTop + px(2)), ImVec2(x1, rulerBot), scrubHover || a.scrubbing ? IM_COL32(30, 30, 30, 255)
                                                                                                   : IM_COL32(24, 24, 24, 255),
                    px(4));
  // Frame ticks: a labelled one every `major` frames (room for its number), small ones between.
  {
    const float pxPerFrame = trackW / lastFrame;
    int major = 1;
    for (int base = 1;; base *= 10) {
      bool found = false;
      for (int k : {1, 2, 5}) {
        if (pxPerFrame * base * k >= px(46)) {
          major = base * k;
          found = true;
          break;
        }
      }
      if (found || base > 1000000) break;
    }
    const int minor = major >= 10 ? major / (major % 5 == 0 && major >= 5 ? 5 : 2) : (major >= 2 ? 1 : 0);
    if (minor > 0 && pxPerFrame * minor >= px(5)) {
      for (int f = 0; f <= lastFrame; f += minor) {
        const float x = x0 + f * pxPerFrame;
        dl->AddLine(ImVec2(x, rulerBot - px(4)), ImVec2(x, rulerBot), IM_COL32(70, 70, 70, 255));
      }
    }
    for (int f = 0; f <= lastFrame; f += major) {
      const float x = x0 + f * pxPerFrame;
      dl->AddLine(ImVec2(x, rulerBot - px(9)), ImVec2(x, rulerBot), IM_COL32(95, 95, 95, 255));
      char buf[16];
      std::snprintf(buf, sizeof buf, "%d", f);
      const float tw = fonts.mono->CalcTextSizeA(px(11), FLT_MAX, 0, buf).x;
      if (x + px(3) + tw < x1) dl->AddText(fonts.mono, px(11), ImVec2(x + px(3), rulerTop + px(2)), col::text3, buf);
    }
  }
  // The keys: small diamonds along the bottom of the ruler.
  {
    float lastX = -1e9f;
    for (float k : clip.keyTimes) {
      const float x = xOf(k);
      if (x - lastX < px(2)) continue;  // (packed keys: one mark)
      lastX = x;
      const float y = rulerBot - px(2), r = px(2.6f);
      const ImVec2 d[] = {ImVec2(x, y - r), ImVec2(x + r, y), ImVec2(x, y + r), ImVec2(x - r, y)};
      dl->AddConvexPolyFilled(d, 4, IM_COL32(210, 170, 70, 230));
    }
  }
  // The playhead: a line over the ruler, its frame on a tab at the top.
  {
    const float x = xOf(a.time);
    dl->AddLine(ImVec2(x, rulerTop), ImVec2(x, rulerBot + px(2)), col::accent, px(1.5f));
    char buf[16];
    std::snprintf(buf, sizeof buf, "%d", static_cast<int>(std::lround(a.time * fps)));
    const ImVec2 ts = fonts.mono->CalcTextSizeA(px(11), FLT_MAX, 0, buf);
    const float tx = std::clamp(x - ts.x * 0.5f - px(4), x0 - px(6), x1 + px(6) - ts.x - px(8));
    dl->AddRectFilled(ImVec2(tx, rulerTop), ImVec2(tx + ts.x + px(8), rulerTop + ts.y + px(2)), col::accent, px(3));
    dl->AddText(fonts.mono, px(11), ImVec2(tx + px(4), rulerTop + px(1)), IM_COL32(10, 10, 10, 255), buf);
  }
  if (scrubHover && !a.scrubbing) tooltip("Drag to scrub (to whole frames; Shift: between them)");

  // --- the transport, the time, and the clip, speed, loop ---
  const float b = px(26);
  const float rowY = pos.y + px(34);
  float x = pos.x + px(8);
  auto button = [&](const char* id, Icon icon, bool on, const char* tip) {
    ImGui::SetCursorScreenPos(ImVec2(x, rowY));
    const bool r = iconButton(id, icon, b, on, tip);
    x += b + px(2);
    return r;
  };
  if (button("##animStart", Icon::SkipStart, false, "To the start  (Home)")) a.playing = false, setTime(0.0);
  if (button("##animBack", Icon::StepBack, false, "A frame back  (,)")) stepFrames(-1);
  if (button("##animPlay", a.playing ? Icon::Pause : Icon::Play, a.playing, a.playing ? "Pause  (Space)" : "Play  (Space)")) {
    togglePlay();
  }
  if (button("##animFwd", Icon::StepForward, false, "A frame on  (.)")) stepFrames(1);
  if (button("##animEnd", Icon::SkipEnd, false, "To the end  (End)")) a.playing = false, setTime(dur);
  // Time: the frame and the clock.
  {
    char buf[96];
    std::snprintf(buf, sizeof buf, "%d / %d   %s / %s", static_cast<int>(std::lround(a.time * fps)), lastFrame,
                  clockText(a.time).c_str(), clockText(dur).c_str());
    const float fs = px(12);
    const float tw = fonts.mono->CalcTextSizeA(fs, FLT_MAX, 0, buf).x;
    // (on a narrow view, only the frame)
    const float rightW = px(26) + px(56) + px(8);
    if (x + px(10) + tw < end.x - rightW - px(70)) {
      dl->AddText(fonts.mono, fs, ImVec2(x + px(10), rowY + (b - fs) * 0.5f), col::text2, buf);
      x += px(10) + tw;
    } else {
      std::snprintf(buf, sizeof buf, "%d/%d", static_cast<int>(std::lround(a.time * fps)), lastFrame);
      dl->AddText(fonts.mono, fs, ImVec2(x + px(8), rowY + (b - fs) * 0.5f), col::text2, buf);
      x += px(8) + fonts.mono->CalcTextSizeA(fs, FLT_MAX, 0, buf).x;
    }
  }
  // Right: loop, speed, then the clip in what's left.
  float rx = end.x - px(8) - b;
  ImGui::SetCursorScreenPos(ImVec2(rx, rowY));
  if (iconButton("##animLoop", Icon::Loop, b, a.loop, a.loop ? "Looping (click: play once)" : "Plays once (click: loop)")) {
    a.loop = !a.loop;
  }
  ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(px(8), (b - ImGui::GetFontSize()) * 0.5f));
  ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, px(5));
  {
    const float sw = px(56);
    rx -= sw + px(6);
    ImGui::SetCursorScreenPos(ImVec2(rx, rowY));
    ImGui::SetNextItemWidth(sw);
    char label[16];
    std::snprintf(label, sizeof label, "%gx", a.speed);
    if (ImGui::BeginCombo("##animSpeed", label, ImGuiComboFlags_NoArrowButton)) {
      for (float s : {0.1f, 0.25f, 0.5f, 1.0f, 1.5f, 2.0f, 4.0f}) {
        char l[16];
        std::snprintf(l, sizeof l, "%gx", s);
        if (ImGui::Selectable(l, a.speed == s)) a.speed = s;
      }
      ImGui::EndCombo();
    }
    if (ImGui::IsItemHovered()) tooltip("Playback speed");
  }
  {
    const float cw = rx - px(8) - (x + px(12));
    if (cw >= px(60)) {
      rx -= cw + px(8);
      ImGui::SetCursorScreenPos(ImVec2(rx, rowY));
      ImGui::SetNextItemWidth(cw);
      const std::string name = clip.name.empty() ? "Animation" : clip.name;
      if (rig.clips.size() > 1) {
        if (ImGui::BeginCombo("##animClip", name.c_str())) {
          for (size_t i = 0; i < rig.clips.size(); ++i) {
            const AnimClip& c = rig.clips[i];
            char l[256];
            std::snprintf(l, sizeof l, "%s   %s##clip%zu", c.name.empty() ? "Animation" : c.name.c_str(),
                          clockText(c.duration).c_str(), i);
            if (ImGui::Selectable(l, static_cast<int>(i) == a.clip)) {
              a.clip = static_cast<int>(i);
              a.time = 0.0;
            }
          }
          ImGui::EndCombo();
        }
        if (ImGui::IsItemHovered()) tooltip("The file's animations");
      } else {
        textClipped(dl, fonts.sans, px(13), ImVec2(rx + px(4), rowY + (b - px(13)) * 0.5f), col::text3, name.c_str(),
                    cw - px(4));
      }
    }
  }
  ImGui::PopStyleVar(2);

  // Keys: Space plays / pauses, Home / End, comma / period a frame.
  if (!io.WantTextInput && !io.KeyCtrl && !ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId)) {
    if (ImGui::IsKeyPressed(ImGuiKey_Space, false)) togglePlay();
    if (ImGui::IsKeyPressed(ImGuiKey_Home, false)) a.playing = false, setTime(0.0);
    if (ImGui::IsKeyPressed(ImGuiKey_End, false)) a.playing = false, setTime(dur);
    if (ImGui::IsKeyPressed(ImGuiKey_Comma)) stepFrames(-1);
    if (ImGui::IsKeyPressed(ImGuiKey_Period)) stepFrames(1);
  }
}

#include "animation.h"

#include <glm/gtc/matrix_transform.hpp>

#include <algorithm>
#include <cmath>

namespace {
// The key at or before `t`, and how far towards the next one.
template <typename T, typename Mix>
T sample(const std::vector<float>& times, const std::vector<T>& values, float t, bool step, T rest, Mix mix) {
  if (times.empty() || values.empty()) return rest;
  const size_t n = std::min(times.size(), values.size());
  if (t <= times[0]) return values[0];
  if (t >= times[n - 1]) return values[n - 1];
  const size_t hi = static_cast<size_t>(std::upper_bound(times.begin(), times.begin() + n, t) - times.begin());
  const size_t lo = hi - 1;
  if (step) return values[lo];
  const float span = times[hi] - times[lo];
  const float f = span > 0.0f ? (t - times[lo]) / span : 0.0f;
  return mix(values[lo], values[hi], f);
}
}  // namespace

void evaluateRig(const Rig& rig, int clip, float time, std::vector<glm::mat4>& palette) {
  const size_t n = rig.nodes.size();
  std::vector<glm::vec3> t(n), s(n);
  std::vector<glm::quat> r(n);
  for (size_t i = 0; i < n; ++i) t[i] = rig.nodes[i].t, r[i] = rig.nodes[i].r, s[i] = rig.nodes[i].s;
  if (clip >= 0 && clip < static_cast<int>(rig.clips.size())) {
    const AnimClip& c = rig.clips[clip];
    const float at = std::clamp(time, 0.0f, c.duration);
    auto lerp3 = [](const glm::vec3& a, const glm::vec3& b, float f) { return a + (b - a) * f; };
    auto slerp = [](const glm::quat& a, const glm::quat& b, float f) { return glm::slerp(a, b, f); };
    for (const AnimTrack& k : c.tracks) {
      if (k.node < 0 || k.node >= static_cast<int>(n)) continue;
      t[k.node] = sample(k.tTimes, k.tValues, at, k.tStep, t[k.node], lerp3);
      r[k.node] = sample(k.rTimes, k.rValues, at, k.rStep, r[k.node], slerp);
      s[k.node] = sample(k.sTimes, k.sValues, at, k.sStep, s[k.node], lerp3);
    }
  }
  std::vector<glm::mat4> world(n);
  for (size_t i = 0; i < n; ++i) {
    glm::mat4 local = glm::translate(glm::mat4(1.0f), t[i]) * glm::mat4_cast(glm::normalize(r[i])) *
                      glm::scale(glm::mat4(1.0f), s[i]);
    const int p = rig.nodes[i].parent;
    world[i] = p >= 0 && p < static_cast<int>(i) ? world[p] * local : local;
  }
  palette.resize(rig.slots.size());
  for (size_t i = 0; i < rig.slots.size(); ++i) {
    const AnimSlot& sl = rig.slots[i];
    palette[i] = sl.node >= 0 && sl.node < static_cast<int>(n) ? world[sl.node] * sl.bind : glm::mat4(1.0f);
  }
}

void finishClip(AnimClip& clip) {
  std::sort(clip.keyTimes.begin(), clip.keyTimes.end());
  // (keys closer than a millisecond are one)
  std::vector<float> unique;
  for (float k : clip.keyTimes) {
    if (unique.empty() || k - unique.back() > 1e-3f) unique.push_back(k);
  }
  clip.keyTimes.swap(unique);
  float end = 0.0f;
  for (const AnimTrack& k : clip.tracks) {
    for (const auto* v : {&k.tTimes, &k.rTimes, &k.sTimes}) {
      if (!v->empty()) end = std::max(end, v->back());
    }
  }
  if (clip.duration <= 0.0f) clip.duration = end;
}

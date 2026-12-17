#pragma once

#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>

#include <string>
#include <vector>

// A file's animation: its node tree, the clips that move the nodes, and the
// "slots" the meshes' vertices follow.
//
// The meshes stay where the loader put them (the file's rest pose, world
// space). Each vertex follows up to four slots; a slot is a node and a bind
// matrix, and its matrix at a time t is
//     world(node, t) * bind
// so that at the rest pose it is the identity (or the skin's bind offset).
// A mesh that hangs on one node (a door, a wheel) has one slot, weight 1; a
// skinned mesh has a slot per bone.
struct AnimNode {
  std::string name;
  int parent = -1;  // an index before this one (parents come first)
  glm::vec3 t{0.0f};
  glm::quat r{1.0f, 0.0f, 0.0f, 0.0f};
  glm::vec3 s{1.0f};
};

// Keys of one node in one clip; a channel with no keys keeps the rest value.
struct AnimTrack {
  int node = 0;
  std::vector<float> tTimes, rTimes, sTimes;  // seconds, rising
  std::vector<glm::vec3> tValues, sValues;
  std::vector<glm::quat> rValues;
  bool tStep = false, rStep = false, sStep = false;  // no blending between keys
};

struct AnimClip {
  std::string name;
  float duration = 0.0f;  // seconds; the clip runs from 0
  std::vector<AnimTrack> tracks;
  std::vector<float> keyTimes;  // the file's own keyframes (for the timeline), rising, unique
};

struct AnimSlot {
  int node = 0;
  glm::mat4 bind{1.0f};
};

struct Rig {
  std::vector<AnimNode> nodes;
  std::vector<AnimSlot> slots;
  std::vector<AnimClip> clips;
  float fps = 30.0f;  // the file's frame rate (for frame numbers)
  bool empty() const { return clips.empty() || slots.empty(); }
};

// The slots' matrices for `clip` at `time` (seconds, clamped to the clip).
void evaluateRig(const Rig& rig, int clip, float time, std::vector<glm::mat4>& palette);

// Times made unique and sorted; helpers for the loaders.
void finishClip(AnimClip& clip);

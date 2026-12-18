#pragma once

// Breaking a model into parts and writing a part as a file of its own
// (geometry only): "Break into Set".

#include <cstddef>
#include <filesystem>
#include <string>
#include <vector>

#include "model_loader.h"

// A mesh's loose parts: triangles that touch (share a corner's position,
// whatever the normals or UVs there) are one part. Each comes out as a mesh
// of its own, compact (only its positions), in place, its triangles in the
// order they were; named `name` and a number. Asked for more than
// `maxParts`: none, `tooMany` set (`count` is how many there are either way).
std::vector<SubMesh> splitLooseParts(const SubMesh& mesh, const std::string& name, size_t maxParts, bool& tooMany,
                                     size_t& count);

// A part as a GLB (glTF: meters, Y up; the loader's space for FBX and glTF):
// positions, its normals when it has them, the triangles. Nothing else.
bool writeGlb(const std::filesystem::path& file, const SubMesh& mesh, std::string& error);
// A part as a binary STL (no unit: the numbers as they are).
bool writeStl(const std::filesystem::path& file, const SubMesh& mesh, std::string& error);

// A part's name made fit for a file name (no \ / : * ? " < > |, no control
// characters, not too long); empty: `fallback`.
std::string fileNameFor(const std::string& name, const std::string& fallback);

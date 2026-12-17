#pragma once

#include <string>

#include "model_loader.h"

// The formats past the big four (formats.cpp). Each reads the file's bytes
// into `out` (positions as the file has them, apart from COLLADA, which says
// its unit and up axis: meters, Y up). False with `error` when it can't be
// read; kCancelled when `cancel` said so.
bool loadPly(const std::string& data, Model& out, std::string& error, const CancelFn& cancel);
bool loadOff(const std::string& data, Model& out, std::string& error, const CancelFn& cancel);
bool load3ds(const std::string& data, Model& out, std::string& error, const CancelFn& cancel);
bool load3mf(const std::string& data, Model& out, std::string& error, const CancelFn& cancel);
bool loadAmf(const std::string& data, Model& out, std::string& error, const CancelFn& cancel);
bool loadDae(const std::string& data, Model& out, std::string& error, const CancelFn& cancel);
// STEP (step.cpp): its solids cut into triangles by hand; meters, Y up.
bool loadStep(const std::string& data, Model& out, std::string& error, const CancelFn& cancel);

// cc_loadbench <model> [--no-materials]: how long a file takes to load and to
// become a render mesh, and the most memory the process held meanwhile.
// cc_loadbench <folder> [--threads N]: its models read as a set in place.
#include <windows.h>
#include <psapi.h>
#include <shellapi.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#include "model_loader.h"

namespace {
double nowMs() {
  using namespace std::chrono;
  return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
}

// Committed memory: now and the peak so far, in MB.
void memory(double& now, double& peak) {
  PROCESS_MEMORY_COUNTERS pmc = {};
  pmc.cb = sizeof pmc;
  GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof pmc);
  now = pmc.PagefileUsage / 1048576.0;
  peak = pmc.PeakPagefileUsage / 1048576.0;
}

void report(const char* step, double ms) {
  double now = 0, peak = 0;
  memory(now, peak);
  std::printf("%-14s %9.0f ms   memory %7.0f MB   peak %7.0f MB\n", step, ms, now, peak);
}
}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    std::fprintf(stderr, "usage: cc_loadbench <model> [--no-materials]\n"
                         "       cc_loadbench <folder> [--threads N]   (its models as a set in place)\n");
    return 2;
  }
  const bool materials = !(argc > 2 && std::strcmp(argv[2], "--no-materials") == 0);
  // (the path as UTF-8: the command line's own code page is ANSI)
  int wargc = 0;
  LPWSTR* wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
  std::string path;
  if (wargv && wargc > 1) {
    const int n = WideCharToMultiByte(CP_UTF8, 0, wargv[1], -1, nullptr, 0, nullptr, nullptr);
    path.resize(n > 0 ? n - 1 : 0);
    WideCharToMultiByte(CP_UTF8, 0, wargv[1], -1, path.data(), n, nullptr, nullptr);
  }
  LocalFree(wargv);

  // A folder: its models as a set in place (as the view shows a broken-apart
  // model), with `--threads N` (default: all but one).
  if (std::filesystem::is_directory(std::filesystem::u8path(path))) {
    int threads = static_cast<int>(std::max(1u, std::thread::hardware_concurrency() - 1));
    for (int i = 2; i + 1 < argc; ++i) {
      if (std::strcmp(argv[i], "--threads") == 0) threads = std::atoi(argv[i + 1]);
    }
    std::vector<std::string> paths, names;
    std::vector<int64_t> sizes;
    for (const auto& f : std::filesystem::directory_iterator(std::filesystem::u8path(path))) {
      if (!f.is_regular_file()) continue;
      paths.push_back(f.path().u8string());
      names.push_back(f.path().stem().u8string());
      sizes.push_back(static_cast<int64_t>(f.file_size()));
    }
    std::atomic<int> done{0};
    const double t0 = nowMs();
    SetLoad s = loadModelsAsParts(paths, sizes, names, true, threads, 768ll << 20, &done, {});
    report("set", nowMs() - t0);
    std::printf("  %d threads, %zu files, %d shown, %d failed, %lld triangles, oom %d\n", threads, paths.size(),
                s.total.parts, s.failed, static_cast<long long>(s.total.triangles), s.outOfMemory ? 1 : 0);
    return 0;
  }

  Model model;
  std::string error;
  double t = nowMs();
  if (!loadModel(path, model, error, {}, false, materials)) {
    std::printf("load failed: %s\n", error.c_str());
    return 1;
  }
  report("load", nowMs() - t);
  std::printf("  %zu meshes, %zu triangles, %zu positions, %zu materials\n", model.meshes.size(),
              model.triangleCount(), model.vertexCount(), model.materialList.size());

  t = nowMs();
  RenderMesh rm = buildRenderMesh(model);
  report("render mesh", nowMs() - t);
  std::printf("  %zu vertices, %zu indices, %zu edge lines, %zu uv floats\n", rm.vertices.size() / 6, rm.indices.size(),
              rm.edges.size() / 2, rm.uvs.size());
  model = Model();
  report("model freed", 0);
  return 0;
}
